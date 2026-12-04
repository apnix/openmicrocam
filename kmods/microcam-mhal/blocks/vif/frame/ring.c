/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <linux/module.h>
#include <linux/rcupdate.h>
#include <linux/spinlock.h>
#include <microcam_linux.h>
#include <mhal/isrcb.h>

#include "frame.h"

enum slot_state { QUEUED, WRITING, READY, FREE_SLOT, DROPPED };

struct slot {
	u32 address, second;
	u16 pitch, x, y, width, height;
	u32 cookie, pixel, precision;
	u64 time, sequence;
	u8 state, parity, done_field;
	bool fields, dual, retrigger, mismatch, bad;
};

struct capture_ring {
	struct slot slot[VIF_SLOTS];
	u64 sequence;
	u32 starts, completed, drops, generation;
	u8 fill, queue, read, samples;
	bool started, working;
};

struct rate_sample {
	u32 sum, average;
	u8 count;
	bool exceeded;
};

static DEFINE_SPINLOCK(frame_lock);
static struct capture_ring rings[VIF_RINGS];
static struct rate_sample rates[VIF_CHNS];
static struct vif_ring_elem event_buffer[VIF_CHNS];
static void *completion[VIF_RINGS];
static u64 sensor_count[VIF_RINGS];
static u32 total_count[VIF_CHNS];
static vif_pts_fn read_pts;
static bool rings_live;

int frame_pipe_for_channel(u32 ch)
{
	u32 pipe;

	if (ch >= VIF_CHNS)
		return -1;
	for (pipe = 0; pipe < VIF_PIPES; pipe++)
		if (READ_ONCE(vif.pipe[pipe].ch) == ch)
			return pipe;
	return -1;
}

static u8 advance(u8 index)
{
	return (index + 1) % VIF_SLOTS;
}

static u32 ring_channel(u32 ring)
{
	return READ_ONCE(vif.pipe[ring % VIF_PIPES].ch);
}

static u32 completion_id(u32 ring)
{
	if (ring >= VIF_PIPES)
		return MHAL_IRQ_WDMA0_P1_DONE + ring - VIF_PIPES;
	if (ring >= 4)
		return MHAL_IRQ_WDMA4_DONE + ring - 4;
	return MHAL_IRQ_WDMA0_DONE + ring;
}

static void finish_with_callback(u32 ch)
{
	unsigned long flags;

	vif_ev_fire(ch, 1, &event_buffer[ch]);
	spin_lock_irqsave(&frame_lock, flags);
	total_count[ch]++;
	spin_unlock_irqrestore(&frame_lock, flags);
}

static void completion_irq(void *context)
{
	u32 ring = (uintptr_t)context - 1;
	u32 ch;

	if (ring >= VIF_RINGS)
		return;
	ch = ring_channel(ring);
	if (ch < VIF_CHNS && READ_ONCE(rings[ring].working) && READ_ONCE(rings[ring].started) &&
	    READ_ONCE(vif.channel[ch].work) == VIF_FRAME)
		finish_with_callback(ch);
}

static void unsubscribe(u32 ring)
{
	void *handle = completion[ring];

	if (!handle)
		return;
	completion[ring] = NULL;
	mhal_irq_cb_unregister(handle);
	/* The producer can already have loaded the callback in hard IRQ. */
	synchronize_rcu();
}

static void clear_ring(struct capture_ring *r)
{
	u32 generation = r->generation + 1;
	u32 i;

	memset(r, 0, sizeof(*r));
	r->generation = generation;
	for (i = 0; i < VIF_SLOTS; i++)
		r->slot[i].state = FREE_SLOT;
}

void vif_frame_ring_reset(u32 ring)
{
	unsigned long flags;

	spin_lock_irqsave(&frame_lock, flags);
	clear_ring(&rings[ring]);
	spin_unlock_irqrestore(&frame_lock, flags);
	unsubscribe(ring);
}

void vif_frame_rings_init(void)
{
	unsigned long flags;
	u32 ring;

	spin_lock_irqsave(&frame_lock, flags);
	for (ring = 0; ring < VIF_RINGS; ring++)
		clear_ring(&rings[ring]);
	rings_live = true;
	spin_unlock_irqrestore(&frame_lock, flags);
}

void vif_frame_rings_release(void)
{
	unsigned long flags;

	spin_lock_irqsave(&frame_lock, flags);
	rings_live = false;
	read_pts = NULL;
	spin_unlock_irqrestore(&frame_lock, flags);
	frame_debug_reset();
}

int vif_frame_wdma_open(void)
{
	return 0;
}

void vif_frame_wdma_close(void)
{
	unsigned long flags;
	u32 ring;

	spin_lock_irqsave(&frame_lock, flags);
	rings_live = false;
	for (ring = 0; ring < VIF_RINGS; ring++) {
		if (rings[ring].working)
			frame_dma_raw_off(ring);
		rings[ring].working = false;
	}
	spin_unlock_irqrestore(&frame_lock, flags);
	for (ring = 0; ring < VIF_RINGS; ring++)
		unsubscribe(ring);
}

int vif_frame_port_config(u32 pipe, u32 port, u32 ch, u32 input,
			  const struct vif_port_cfg *cfg, u32 width, u32 height)
{
	unsigned long flags;
	u32 ring = frame_ring_id(pipe, port);
	u32 intf = READ_ONCE(vif.group[ch / 4].intf);
	bool bt = intf == VIF_BT656 || intf == VIF_BT1120 ||
		  intf == VIF_BT1120_INTERLEAVED;
	int ret;

	spin_lock_irqsave(&frame_lock, flags);
	ret = frame_dma_config(ring, width, height,
			       cfg->fbc ? 10 : input, cfg->fbc,
			       bt && input == 2 && !cfg->fbc && cfg->both_fields);
	spin_unlock_irqrestore(&frame_lock, flags);
	if (cfg->rate > 5 && (intf != VIF_MIPI || port))
		pr_warn("vif: unsupported frame rate selector %u\n", cfg->rate);
	return ret;
}

void vif_frame_port_arm(u32 pipe, u32 port)
{
	unsigned long flags;
	u32 ring = frame_ring_id(pipe, port);

	if (!completion[ring])
		completion[ring] = mhal_irq_cb_register(completion_id(ring), completion_irq,
						      (void *)(uintptr_t)(ring + 1));
	spin_lock_irqsave(&frame_lock, flags);
	rings[ring].working = true;
	spin_unlock_irqrestore(&frame_lock, flags);
}

int vif_frame_port_on(u32 pipe, u32 port, u32 ch, u32 input,
		      const struct vif_port_cfg *cfg)
{
	struct vif_ch_info info = { 0 };
	struct vif_size size = { 0 };
	unsigned long flags;
	u32 intf = READ_ONCE(vif.group[ch / 4].intf);
	int ret;

	if (cfg->work == VIF_REALTIME) {
		spin_lock_irqsave(&frame_lock, flags);
		frame_dma_raw_off(frame_ring_id(pipe, port));
		spin_unlock_irqrestore(&frame_lock, flags);
		return 0;
	}
	if (port) {
		size.width = cfg->out_width;
		size.height = cfg->out_height;
	} else if (intf == VIF_BT656 || intf == VIF_BT1120 ||
		   intf == VIF_BT1120_INTERLEAVED) {
		vif_bus_bt_size(ch, &size);
	} else {
		HalVif_GetInfo(ch, &info);
		size.width = info.crop_width;
		size.height = info.crop_height;
	}
	ret = vif_frame_port_config(pipe, port, ch, input, cfg, size.width, size.height);
	if (!ret)
		vif_frame_port_arm(pipe, port);
	return ret;
}

void vif_frame_auto_off(u32 ring)
{
	unsigned long flags;

	spin_lock_irqsave(&frame_lock, flags);
	rings[ring].working = false;
	rings[ring].generation++;
	frame_dma_stop(ring);
	spin_unlock_irqrestore(&frame_lock, flags);
}

void vif_frame_port_off(u32 pipe, u32 port, enum vif_interface intf,
			const struct vif_port_cfg *cfg)
{
	u32 ring = frame_ring_id(pipe, port);
	u32 dma = intf == VIF_PARALLEL ? pipe : ring;
	unsigned long flags;

	spin_lock_irqsave(&frame_lock, flags);
	frame_dma_fbc_off(ring);
	frame_dma_raw_off(dma);
	if (bt_input(intf))
		frame_dma_index(ring, 0);
	spin_unlock_irqrestore(&frame_lock, flags);
	unsubscribe(dma);
}

void vif_frame_hdr_off(u32 ring)
{
	unsigned long flags;

	spin_lock_irqsave(&frame_lock, flags);
	rings[ring].working = false;
	rings[ring].generation++;
	frame_dma_raw_off(ring);
	spin_unlock_irqrestore(&frame_lock, flags);
	unsubscribe(ring);
}

static void queue_slot(struct slot *slot, const struct vif_ring_elem *elem, bool dual)
{
	u16 pitch = elem->stride[0] >> 4;
	bool fields = elem->field == 3;

	*slot = (struct slot) {
		.address = elem->addr[0],
		.pitch = fields ? 2 * pitch : pitch,
		.x = elem->x, .y = elem->y,
		.width = elem->width, .height = elem->height,
		.cookie = elem->cookie, .pixel = elem->pixel, .precision = elem->precision,
		.time = elem->pts, .state = QUEUED, .fields = fields, .dual = dual,
	};
	if (dual)
		slot->second = slot->address + elem->stride[0] * elem->height;
	else if (fields)
		slot->second = slot->address + elem->stride[0];
}

static void read_slot(const struct slot *slot, u32 ring, struct vif_ring_elem *elem)
{
	elem->addr[0] = slot->address;
	elem->addr[1] = 0;
	elem->stride[0] = slot->pitch << 4;
	elem->stride[1] = 0;
	elem->x = slot->x;
	elem->y = slot->y;
	elem->width = slot->width;
	elem->height = slot->height;
	elem->pts = slot->time;
	elem->status = slot->state;
	elem->field = slot->fields ? 0 : slot->parity;
	elem->cookie = slot->cookie;
	elem->pixel = slot->pixel;
	elem->precision = slot->precision;
	elem->frame_lo = slot->sequence;
	elem->frame_hi_ring = (u32)(slot->sequence >> 32) | ring << 24;
	elem->error = slot->bad;
}

static void discard_dropped(struct capture_ring *r)
{
	while (r->slot[r->read].state == DROPPED) {
		r->slot[r->read].state = FREE_SLOT;
		r->read = advance(r->read);
	}
}

int MHal_VIF_QueueFrameBuffer(u32 dev, u32 port, const struct vif_ring_elem *elem)
{
	u8 ch;
	int pipe;
	unsigned long flags;
	struct capture_ring *r;
	u32 hdr;

	if (!elem || port >= VIF_PORTS || DrvVif_Dev2ChnID(dev, &ch))
		return -1;
	pipe = frame_pipe_for_channel(ch);
	if (pipe < 0)
		return -1;
	hdr = READ_ONCE(vif.group[ch / 4].hdr);
	r = &rings[frame_ring_id(pipe, port)];

	spin_lock_irqsave(&frame_lock, flags);
	if (!rings_live || r->slot[r->queue].state != FREE_SLOT) {
		spin_unlock_irqrestore(&frame_lock, flags);
		pr_warn("vif: queue full for pipe %d port %u\n", pipe, port);
		return -1;
	}
	queue_slot(&r->slot[r->queue], elem, hdr == 1 || hdr == 2);
	if (vif_pipe_debug(pipe))
		pr_info("vif: queued pipe %d port %u slot %u\n", pipe, port, r->queue);
	r->queue = advance(r->queue);
	discard_dropped(r);
	spin_unlock_irqrestore(&frame_lock, flags);
	return 0;
}
EXPORT_SYMBOL(MHal_VIF_QueueFrameBuffer);

int MHal_VIF_QueryFrames(u32 ch, u32 port, u32 *count)
{
	int pipe = frame_pipe_for_channel(ch);
	unsigned long flags;
	struct capture_ring *r;
	u8 i;
	u32 n = 0;

	if (pipe < 0 || port >= VIF_PORTS || !count)
		return -1;
	r = &rings[frame_ring_id(pipe, port)];
	spin_lock_irqsave(&frame_lock, flags);
	discard_dropped(r);
	i = r->read;
	while (n < VIF_SLOTS && r->slot[i].state == READY) {
		n++;
		i = advance(i);
	}
	*count = n;
	spin_unlock_irqrestore(&frame_lock, flags);
	return 0;
}
EXPORT_SYMBOL(MHal_VIF_QueryFrames);

int MHal_VIF_DequeueFrameBuffer(u32 ch, u32 port, struct vif_ring_elem *elem)
{
	int pipe = frame_pipe_for_channel(ch);
	unsigned long flags;
	struct capture_ring *r;
	u32 ring, n;
	u8 i;

	if (pipe < 0 || port >= VIF_PORTS || !elem)
		return -1;
	ring = frame_ring_id(pipe, port);
	r = &rings[ring];
	spin_lock_irqsave(&frame_lock, flags);
	i = r->read;
	for (n = 0; n < VIF_SLOTS; n++, i = advance(i)) {
		if (r->slot[i].state == DROPPED) {
			r->slot[i].state = FREE_SLOT;
			r->read = advance(r->read);
		} else if (r->slot[i].state == READY) {
			break;
		}
	}
	if (n == VIF_SLOTS)
		i = r->read;
	read_slot(&r->slot[i], ring, elem);
	r->slot[i].state = FREE_SLOT;
	r->read = advance(r->read);
	spin_unlock_irqrestore(&frame_lock, flags);
	return 0;
}
EXPORT_SYMBOL(MHal_VIF_DequeueFrameBuffer);

int MHal_VIF_RegisterGetPtsCallback(vif_pts_fn fn)
{
	unsigned long flags;

	spin_lock_irqsave(&frame_lock, flags);
	read_pts = fn;
	spin_unlock_irqrestore(&frame_lock, flags);
	return 0;
}
EXPORT_SYMBOL(MHal_VIF_RegisterGetPtsCallback);

u64 DrvVif_GetSensorFrmCnt64(int ch)
{
	unsigned long flags;
	u64 count;

	if (ch == -1)
		return 0;
	spin_lock_irqsave(&frame_lock, flags);
	count = sensor_count[(u32)ch & 0xf];
	spin_unlock_irqrestore(&frame_lock, flags);
	return count & 0xffffffffffffULL;
}
EXPORT_SYMBOL(DrvVif_GetSensorFrmCnt64);

u64 MHal_Vif_GetSensorFrmCnt64(u32 dev)
{
	u8 ch;

	if (DrvVif_Dev2ChnID(dev, &ch))
		return U64_MAX;
	return DrvVif_GetSensorFrmCnt64(ch);
}
EXPORT_SYMBOL(MHal_Vif_GetSensorFrmCnt64);

void DrvVif_DoVifFrameEndCb(u32 ch)
{
	if (ch < VIF_CHNS)
		finish_with_callback(ch);
}
EXPORT_SYMBOL(DrvVif_DoVifFrameEndCb);

void DrvVif_ResetTotalFrameCount(void)
{
	unsigned long flags;

	spin_lock_irqsave(&frame_lock, flags);
	memset(total_count, 0, sizeof(total_count));
	spin_unlock_irqrestore(&frame_lock, flags);
}
EXPORT_SYMBOL(DrvVif_ResetTotalFrameCount);

u32 DrvVif_GetTotalFrameCount(u32 ch)
{
	return ch < VIF_CHNS ? READ_ONCE(total_count[ch]) : 0;
}
EXPORT_SYMBOL(DrvVif_GetTotalFrameCount);

void *DrvVifGetRtHdrBufHandle(void)
{
	return NULL;
}
EXPORT_SYMBOL(DrvVifGetRtHdrBufHandle);

int MHal_VIF_DevReset(u32 dev, u32 kind)
{
	unsigned long flags;
	u8 ch;
	int pipe;

	if (kind > 2 || DrvVif_Dev2ChnID(dev, &ch))
		return -1;
	spin_lock_irqsave(&frame_lock, flags);
	switch (kind) {
	case 1:
		vif_wdma_reset(ch);
		break;
	case 2:
		pipe = frame_pipe_for_channel(ch);
		if (pipe >= 0) {
			if (READ_ONCE(vif.pipe[pipe].port_on[0]))
				vif_wdma_reset(pipe);
			if (READ_ONCE(vif.pipe[pipe].port_on[1]))
				vif_wdma_reset(frame_ring_id(pipe, 1));
		}
		vif_aff_reset(ch / 4);
		break;
	}
	spin_unlock_irqrestore(&frame_lock, flags);
	return 0;
}
EXPORT_SYMBOL(MHal_VIF_DevReset);

int MHal_VIF_PortStatQuery(u32 pipe, u32 port, struct vif_port_stat *stat)
{
	struct vif_size input = { 0 }, dma;
	unsigned long flags;
	struct capture_ring *r;
	u32 ring, ch, i;

	if (pipe >= VIF_PIPES || port >= VIF_PORTS || !stat)
		return -1;
	ring = frame_ring_id(pipe, port);
	r = &rings[ring];
	ch = ring_channel(ring);
	if (ch < VIF_CHNS) {
		const struct vif_group *group = &vif.group[ch / 4];

		vif_ch_received(ch, &input);
		if (bt_input(group->intf))
			input.width >>= min(group->mux, 2U);
	}
	spin_lock_irqsave(&frame_lock, flags);
	frame_dma_size(pipe, &dma);
	stat->vb_fail = 0;
	stat->fill = r->fill;
	stat->queue = r->queue;
	stat->dequeue = r->read;
	stat->starts = r->starts;
	stat->done = r->completed;
	stat->dropped = r->drops;
	stat->received_width = input.width;
	stat->received_height = input.height;
	stat->dma_width = dma.width;
	stat->dma_height = dma.height;
	stat->sub_width = 0;
	stat->sub_height = 0;
	for (i = 0; i < VIF_SLOTS; i++)
		stat->slots[i] = r->slot[i].state;
	spin_unlock_irqrestore(&frame_lock, flags);
	return 0;
}
EXPORT_SYMBOL(MHal_VIF_PortStatQuery);

static void mask_capped_irqs(u32 ch)
{
	vif_ch_irq(ch, 3, true);
	vif_ch_irq_clear(ch, 0xf);
}

static int cap_locked(u32 pipe, bool on)
{
	u32 ch = READ_ONCE(vif.pipe[pipe].ch);
	struct vif_ch_info info = { 0 };
	struct rate_sample *rate;
	u32 irq[5], i, total = 0;
	bool dual;

	if (!(vif_efuse(0x101f4c) & BIT(2)) || ch >= VIF_CHNS)
		return 1;
	rate = &rates[ch];
	dual = READ_ONCE(vif.group[ch / 4].hdr) != 0 && ch + 1 < VIF_CHNS;
	if (!on) {
		*rate = (struct rate_sample) { 0 };
		return 1;
	}
	if (dual && (ch & 3))
		return 1;
	if (rate->exceeded) {
		mask_capped_irqs(ch);
		if (dual)
			mask_capped_irqs(ch + 1);
		vif_ch_enable(ch, false);
		*rate = (struct rate_sample) { 0 };
		return 0;
	}
	HalVif_GetInfo(ch, &info);
	DrvVif_IntGet(ch, irq);
	if (!irq[0] || rate->count >= 5)
		return 1;
	rate->sum += (u8)(1000000000U / irq[0]) * info.crop_width *
		     info.crop_height * (dual ? 2 : 1);
	if (++rate->count < 5)
		return 1;
	rate->average = rate->sum / rate->count;
	for (i = 0; i < VIF_CHNS; i++)
		total += rates[i].average;
	if (total <= 0x9fc9000 && rate->average <= 0x9fc9000)
		return 1;
	vif_ch_mask(ch, true);
	if (dual)
		vif_ch_mask(ch + 1, true);
	rate->exceeded = true;
	pr_warn("vif: capture rate above the hardware limit on channel %u\n", ch);
	return 0;
}

int vif_frame_cap(u32 pipe, bool on)
{
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&frame_lock, flags);
	ret = cap_locked(pipe, on);
	spin_unlock_irqrestore(&frame_lock, flags);
	return ret;
}

static void arm_slot(u32 ring, struct capture_ring *r, u8 i, bool first)
{
	struct slot *slot = &r->slot[i];

	slot->state = WRITING;
	slot->retrigger = slot->fields;
	r->sequence++;
	if (vif_pipe_debug(ring % VIF_PIPES))
		pr_info("vif: arm engine %u slot %u address %x\n", ring, i, slot->address);
	frame_dma_arm(ring, slot->address, slot->second, slot->pitch, i, slot->fields, first);
	if (slot->dual && ring % VIF_PIPES < VIF_PIPES - 1)
		frame_dma_arm(ring + 1, slot->second, 0, slot->pitch, i, false, first);
}

void vif_frame_on_line(u32 ring)
{
	struct capture_ring *r = &rings[ring];
	u32 ch = ring_channel(ring);
	struct slot *slot, *next;
	unsigned long flags;
	u8 i;
	bool skip = false;

	if (ch >= VIF_CHNS)
		return;
	spin_lock_irqsave(&frame_lock, flags);
	slot = &r->slot[r->fill];
	if (r->fill == r->queue || !r->working) {
		r->drops++;
		goto out;
	}
	slot->parity = vif_bus_field(ch);
	if (slot->retrigger) {
		frame_dma_trigger(ring);
		slot->retrigger = false;
		skip = true;
		goto out;
	}
	if (slot->state == QUEUED) {
		if (!r->started && READ_ONCE(vif.channel[ch].stream_mask))
			goto out;
		arm_slot(ring, r, r->fill, !r->started);
		r->started = true;
		goto out;
	}
	i = advance(r->fill);
	next = &r->slot[i];
	if (slot->state == WRITING && i != r->queue && next->state == QUEUED &&
	    !((slot->address ^ next->address) & BIT(31))) {
		arm_slot(ring, r, i, false);
	} else if (next->state != WRITING && i == r->queue) {
		frame_dma_invalidate(ring);
		r->drops++;
	}
out:
	spin_unlock_irqrestore(&frame_lock, flags);
	if (skip)
		vif_ch_skip_start(ch);
}

void vif_frame_on_start(u32 ring)
{
	struct capture_ring *r = &rings[ring];
	struct slot *slot, *next;
	unsigned long flags;
	u32 generation, fence, second_fence = 0;
	u64 pts = 0;
	u8 i, fields_seen = 0;
	vif_pts_fn callback;

	spin_lock_irqsave(&frame_lock, flags);
	r->starts++;
	sensor_count[ring] = r->sequence;
	if (!r->working || r->fill == r->queue)
		goto out;
	if (r->samples < 8 && ++r->samples >= 3 && !cap_locked(ring % VIF_PIPES, true))
		goto out;

	i = r->fill;
	slot = &r->slot[i];
	next = &r->slot[advance(i)];
	if (slot->fields) {
		u32 done = frame_dma_done(ring);
		bool later_field = done == (slot->second & 0x7ffffff0) ||
				   (next->state == WRITING &&
				    done == (next->second & 0x7ffffff0));
		u8 field = later_field ? BIT(0) : BIT(1);

		fields_seen = slot->done_field | field;
		slot->done_field = field;
	}
	fence = frame_dma_fence(ring);
	if (vif_pipe_debug(ring % VIF_PIPES))
		pr_info("vif: start engine %u slot %u fence %u\n", ring, i, fence);
	if (slot->state != WRITING || next->state != WRITING)
		goto out;
	if (slot->dual && ring % VIF_PIPES < VIF_PIPES - 1)
		second_fence = frame_dma_fence(ring + 1);
	callback = read_pts;
	generation = r->generation;
	spin_unlock_irqrestore(&frame_lock, flags);
	if (callback)
		callback(&pts);
	spin_lock_irqsave(&frame_lock, flags);
	if (r->generation != generation || r->fill != i || slot->state != WRITING ||
	    next->state != WRITING)
		goto out;

	slot->time = pts;
	if (!(slot->address & 0x7fffffff)) {
		slot->state = DROPPED;
	} else if (!slot->fields && fence != i && !slot->mismatch) {
		slot->mismatch = true;
		goto out;
	} else {
		slot->state = READY;
		slot->bad = slot->mismatch || (slot->dual && second_fence != i) ||
			    (slot->fields && fields_seen != (BIT(0) | BIT(1)));
		slot->sequence = r->sequence;
	}
	r->completed++;
	r->fill = advance(i);
out:
	spin_unlock_irqrestore(&frame_lock, flags);
}
