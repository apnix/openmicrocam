/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/spinlock.h>
#include <linux/time.h>
#include <linux/ktime.h>
#include <linux/delay.h>

#include "capture.h"

/* Shared mask, counters and IRQ delivery: mhal-vif.md §§9.6, 10.6, 11. */
static DEFINE_SPINLOCK(mask_lock);
static u8 mask_users[VIF_CHNS];
static u16 pending_mask;
void vif_reset_masks(void)
{
	unsigned long flags;

	spin_lock_irqsave(&mask_lock, flags);
	memset(mask_users, 0, sizeof(mask_users));
	pending_mask = 0;
	spin_unlock_irqrestore(&mask_lock, flags);
}

static int change_mask(u32 ch, u32 on, u32 user, bool sync)
{
	unsigned long flags;
	u8 bit = user < 8 ? BIT(user) : 0;
	int old = 0;

	if (ch >= VIF_CHNS)
		return sync ? 0 : -1;
	spin_lock_irqsave(&mask_lock, flags);
	WRITE_ONCE(vif.channel[ch].stream_mask, on);
	if (on)
		mask_users[ch] |= bit;
	else
		mask_users[ch] &= ~bit;
	if (!sync)
		old = vif_hw_set_mask(ch, mask_users[ch] != 0);
	spin_unlock_irqrestore(&mask_lock, flags);
	return old;
}

void vif_ch_mask(u32 ch, bool masked)
{
	unsigned long flags;

	if (ch >= VIF_CHNS)
		return;
	spin_lock_irqsave(&mask_lock, flags);
	vif_hw_set_mask(ch, masked);
	spin_unlock_irqrestore(&mask_lock, flags);
}

int DrvVif_InputMask(u32 ch, u32 on, u32 user)
{
	return change_mask(ch, on, user, false);
}
EXPORT_SYMBOL(DrvVif_InputMask);

int DrvVif_InputMaskFrameSync(u32 ch, u32 on, u32 user)
{
	return change_mask(ch, on, user, true);
}
EXPORT_SYMBOL(DrvVif_InputMaskFrameSync);

void DrvVif_TriggerMaskChange(u32 ch)
{
	unsigned long flags;

	if (ch >= VIF_CHNS)
		return;
	spin_lock_irqsave(&mask_lock, flags);
	pending_mask |= BIT(ch);
	spin_unlock_irqrestore(&mask_lock, flags);
}
EXPORT_SYMBOL(DrvVif_TriggerMaskChange);

static void apply_pending(u32 ch)
{
	unsigned long flags;

	if (channel_slot(ch) || !paired_hdr(READ_ONCE(vif.group[ch / 4].hdr)))
		return;
	spin_lock_irqsave(&mask_lock, flags);
	if (pending_mask & BIT(ch)) {
		vif_hw_set_mask(ch, mask_users[ch] != 0);
		vif_hw_set_mask(ch + 1, mask_users[ch + 1] != 0);
		pending_mask &= ~BIT(ch);
	}
	spin_unlock_irqrestore(&mask_lock, flags);
}

int DrvVif_CheckMaskStatus(u32 ch)
{
	return ch < VIF_CHNS ? vif_hw_mask(ch) : -1;
}
EXPORT_SYMBOL(DrvVif_CheckMaskStatus);

int DrvVif_CheckInputMask(u32 ch, u32 masked)
{
	unsigned int retry;

	if (ch >= VIF_CHNS)
		return -1;
	for (retry = 0; retry < 2000; retry++) {
		if (vif_hw_mask(ch) == masked)
			return 0;
		usleep_range(500, 500 + 10);
	}
	return -1;
}
EXPORT_SYMBOL(DrvVif_CheckInputMask);

int DrvVif_GetStreamMask(u32 dev)
{
	return dev < VIF_CHNS ? READ_ONCE(vif.channel[dev].stream_mask) : 0;
}
EXPORT_SYMBOL(DrvVif_GetStreamMask);

static bool mask_is_paired(u32 dev)
{
	u32 hdr = READ_ONCE(vif.group[dev / 4].hdr);

	return dev + 1 < VIF_CHNS &&
	       (hdr == 1 || hdr == 2 ||
		(hdr == 4 && READ_ONCE(vif.channel[dev].work) == VIF_REALTIME));
}

int MHal_VIF_InputMask(u32 dev, u32 masked)
{
	if (dev >= VIF_CHNS)
		return -1;
	if (vif_hw_mask(dev) == masked)
		return 0;
	if (!mask_is_paired(dev)) {
		DrvVif_InputMask(dev, masked, 0);
		return DrvVif_CheckInputMask(dev, masked);
	}

	/* Publish both users and the trigger in one section. The poll may sleep. */
	{
		unsigned long flags;
		u32 ch;

		spin_lock_irqsave(&mask_lock, flags);
		for (ch = dev; ch <= dev + 1; ch++) {
			WRITE_ONCE(vif.channel[ch].stream_mask, masked);
			mask_users[ch] = (mask_users[ch] & ~1) | !!masked;
		}
		pending_mask |= BIT(dev);
		spin_unlock_irqrestore(&mask_lock, flags);
	}
	if (DrvVif_CheckInputMask(dev, masked))
		return -1;
	return DrvVif_CheckInputMask(dev + 1, masked);
}
EXPORT_SYMBOL(MHal_VIF_InputMask);

int MHal_VIF_GetInputMask(u32 dev, u8 *masked)
{
	if (dev >= VIF_CHNS || !masked)
		return -1;
	*masked = vif_hw_mask(dev);
	if (mask_is_paired(dev))
		*masked &= vif_hw_mask(dev + 1);
	return 0;
}
EXPORT_SYMBOL(MHal_VIF_GetInputMask);

enum vif_event {
	FRAME_START, FRAME_END, LINE_TRIGGER, FIFO_FULL,
	EVENTS_PER_CHANNEL,
};

struct listener {
	vif_event_fn function;
	void *context;
};

struct irq_counts {
	u32 count[4];
	u32 previous_start;
	u32 interval;
};

static DEFINE_SPINLOCK(event_lock);
static struct listener listeners[VIF_CHNS][EVENTS_PER_CHANNEL];
static struct irq_counts irq_counts[VIF_CHNS];
static void *fifo_handles[VIF_GROUPS];
static u8 pipe_debug;

int MHal_VIF_RegisterEventCallback(u32 dev, u32 type, vif_event_fn fn, u32 reserved,
				  void *context)
{
	unsigned long flags;
	struct listener *entry;

	if (type == 4)
		type = FIFO_FULL;
	else if (type > LINE_TRIGGER)
		return -1;
	if (dev >= VIF_CHNS)
		return 0;
	spin_lock_irqsave(&event_lock, flags);
	entry = &listeners[dev][type];
	entry->function = fn;
	entry->context = context;
	spin_unlock_irqrestore(&event_lock, flags);
	return 0;
}
EXPORT_SYMBOL(MHal_VIF_RegisterEventCallback);

void vif_ev_fire(u32 ch, u32 type, struct vif_ring_elem *elem)
{
	unsigned long flags;
	struct listener target;
	u32 slot = type;

	if (ch >= VIF_CHNS)
		return;
	if (type == 4)
		slot = FIFO_FULL;
	else if (type == 3)
		slot = LINE_TRIGGER;
	if (slot >= EVENTS_PER_CHANNEL)
		return;

	spin_lock_irqsave(&event_lock, flags);
	target = listeners[ch][slot];
	spin_unlock_irqrestore(&event_lock, flags);
	if (target.function)
		target.function(ch, type, elem, target.context);
}

static void fifo_full(void *cookie)
{
	u32 group = (uintptr_t)cookie;

	if (!smp_load_acquire(&vif_live) || group >= VIF_GROUPS)
		return;
	vif_ev_fire(group, 4, NULL);
}

int vif_fifo_subscribe(u32 group, bool on)
{
	void **handle = &fifo_handles[group];

	if (on) {
		if (!*handle)
			*handle = mhal_irq_cb_register(MHAL_IRQ_ISP_PIPE0_FIFO_FULL + group,
						      fifo_full, (void *)(uintptr_t)group);
		return *handle ? 0 : -1;
	}
	if (*handle) {
		mhal_irq_cb_unregister(*handle);
		*handle = NULL;
	}
	return 0;
}

void vif_reset_events(void)
{
	unsigned long flags;

	spin_lock_irqsave(&event_lock, flags);
	memset(irq_counts, 0, sizeof(irq_counts));
	memset(listeners, 0, sizeof(listeners));
	spin_unlock_irqrestore(&event_lock, flags);
}

void vif_stop_events(void)
{
	unsigned long flags;
	u32 group;

	spin_lock_irqsave(&event_lock, flags);
	memset(listeners, 0, sizeof(listeners));
	spin_unlock_irqrestore(&event_lock, flags);
	for (group = 0; group < VIF_GROUPS; group++)
		vif_fifo_subscribe(group, false);
}

void VIFPipeDbgSetEn(u32 pipe, u32 on)
{
	unsigned long flags;

	if (pipe >= VIF_PIPES)
		return;
	spin_lock_irqsave(&event_lock, flags);
	if (on)
		pipe_debug |= BIT(pipe);
	else
		pipe_debug &= ~BIT(pipe);
	spin_unlock_irqrestore(&event_lock, flags);
}
EXPORT_SYMBOL(VIFPipeDbgSetEn);

bool vif_pipe_debug(u32 pipe)
{
	return pipe < VIF_PIPES && (READ_ONCE(pipe_debug) & BIT(pipe));
}

u32 vif_irq_total_pixels(u32 ch)
{
	return ch < VIF_CHNS ? READ_ONCE(irq_counts[ch].count[3]) : 0;
}

int DrvVif_IntGet(u32 ch, u32 *counts)
{
	unsigned long flags;
	struct irq_counts value = { { 0 } };

	if (!counts)
		return -1;
	spin_lock_irqsave(&event_lock, flags);
	if (ch < VIF_CHNS)
		value = irq_counts[ch];
	spin_unlock_irqrestore(&event_lock, flags);

	counts[0] = value.interval;
	counts[1] = value.count[0];
	counts[3] = value.count[1];
	counts[4] = value.count[2];
	return 0;
}
EXPORT_SYMBOL(DrvVif_IntGet);

void vif_ch_skip_start(u32 dev)
{
	unsigned long flags;

	if (dev >= VIF_CHNS)
		return;
	spin_lock_irqsave(&event_lock, flags);
	vif.channel[dev].skip_start = true;
	spin_unlock_irqrestore(&event_lock, flags);
}

static bool consume_skip(u32 ch)
{
	unsigned long flags;
	bool skip;

	spin_lock_irqsave(&event_lock, flags);
	skip = vif.channel[ch].skip_start;
	vif.channel[ch].skip_start = false;
	spin_unlock_irqrestore(&event_lock, flags);
	return skip;
}

static void port_event(u32 ch, void (*handle)(u32))
{
	u32 pipe = vif_route_for_channel(ch);
	u32 port;

	if (pipe == VIF_UNROUTED)
		return;
	for (port = 0; port < VIF_PORTS; port++)
		if (READ_ONCE(vif.pipe[pipe].port_on[port]))
			handle(port_ring(pipe, port));
}

static void frame_started(u32 ch)
{
	if (READ_ONCE(vif.channel[ch].hdr_pair)) {
		if (!channel_slot(ch))
			return;
		if (channel_slot(ch) == 1)
			ch--;
	}
	port_event(ch, vif_frame_on_start);
	if (!consume_skip(ch)) {
		vif_ev_fire(ch, 0, NULL);
		mhal_irq_cb_dispatch(MHAL_IRQ_VIF_CH0_FRAME_START + ch);
	}
}

static void count_irq(u32 ch, unsigned int bit, u32 stamp)
{
	unsigned long flags;
	struct irq_counts *stats = &irq_counts[ch];

	spin_lock_irqsave(&event_lock, flags);
	if (bit == 0) {
		stats->interval = stamp - stats->previous_start;
		stats->previous_start = stamp;
	}
	stats->count[bit]++;
	spin_unlock_irqrestore(&event_lock, flags);
}

irqreturn_t vif_handle_irq(int irq, void *data)
{
	struct timespec64 now;
	u32 ch, stamp;

	if (!smp_load_acquire(&vif_live))
		return IRQ_HANDLED;

	ktime_get_real_ts64(&now);
	stamp = (u32)now.tv_sec * NSEC_PER_SEC + now.tv_nsec;
	for (ch = 0; ch < VIF_CHNS; ch++) {
		u32 bank, shift;
		u16 event;

		if (!READ_ONCE(vif.channel[ch].active))
			continue;
		bank = channel_bank(ch);
		shift = 4 * channel_slot(ch);
		event = ((vif_read(bank, 0x70) & ~vif_read(bank, 0x60)) >> shift) & 0xf;
		if (!event)
			continue;

		if (event & BIT(0)) {
			frame_started(ch);
			count_irq(ch, 0, stamp);
		}
		if (event & BIT(1)) {
			apply_pending(ch);
			port_event(ch, vif_frame_on_line);
			mhal_irq_cb_dispatch(MHAL_IRQ_VIF_CH0_FRAME_END + ch);
			count_irq(ch, 1, stamp);
		}
		if (event & BIT(2)) {
			vif_ev_fire(ch, 3, NULL);
			count_irq(ch, 2, stamp);
		}
		if (event & BIT(3))
			count_irq(ch, 3, stamp);
		vif_ch_irq_clear(ch, event);
	}
	return IRQ_HANDLED;
}
