/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * The interrupt decode [R isp-1-hal.md §4.3, §4.5]: read the seven groups, count every
 * handled bit, run the work of the bits that have some in a fixed order, acknowledge the
 * handled bits and return the events (§4.4). Runs in the hard interrupt.
 */
#include <linux/ktime.h>
#include <linux/module.h>
#include "hal.h"

#define INT_GROUPS	7
#define ISR_NO_EV		0xff

/* Every handled bit is counted; these are what a bit does beyond its count. */
enum isr_how {
	ISR_EVENT,	/* only its event */
	ISR_STAMP,	/* time stamp, time since frame start */
	ISR_OWN,	/* time stamp, period since its own last one */
	ISR_LINE,	/* save the input line count */
	ISR_LINE_STAMP,
	ISR_VSYNC, ISR_IDLE, ISR_RDMA0, ISR_DONE, ISR_FIFO, ISR_ROT, ISR_AF,
};

struct isr_step {
	u8 group, bit, how, ev;
};

/* The bits each group handles: counted and acknowledged. */
static const u16 isr_handled[INT_GROUPS] = { 0xf7ff, 0x7dff, 0x00ff, 0x0fbf, 0x06db, 0x06db, 0x007c };

/*
 * The work, in the order it must run: frame start stamps the reference first, idle and
 * RDMA0 set what frame end checks, the resets reach the ISP in this order. The events
 * after them only gather into the returned word.
 */
static const struct isr_step isr_steps[] = {
	{ 0, 12, ISR_VSYNC, 0 }, { 0, 0, ISR_OWN, ISR_NO_EV }, { 0, 9, ISR_STAMP, ISR_NO_EV },
	{ 0, 10, ISR_IDLE, ISR_NO_EV }, { 2, 3, ISR_RDMA0, ISR_NO_EV }, { 1, 14, ISR_DONE, 1 },
	{ 3, 1, ISR_LINE_STAMP, ISR_NO_EV }, { 3, 5, ISR_LINE, ISR_NO_EV }, { 3, 2, ISR_LINE, ISR_NO_EV },
	{ 0, 6, ISR_FIFO, 24 }, { 0, 7, ISR_FIFO, 25 }, { 0, 8, ISR_FIFO, 26 }, { 6, 2, ISR_FIFO, 27 },
	{ 2, 0, ISR_STAMP, ISR_NO_EV }, { 1, 10, ISR_STAMP, ISR_NO_EV }, { 1, 11, ISR_ROT, ISR_NO_EV },
	{ 3, 9, ISR_AF, ISR_NO_EV },
	{ 2, 4, ISR_EVENT, 5 }, { 2, 6, ISR_EVENT, 7 },
	{ 4, 0, ISR_EVENT, 2 }, { 4, 1, ISR_EVENT, 8 }, { 4, 3, ISR_EVENT, 3 }, { 4, 4, ISR_EVENT, 9 },
	{ 4, 6, ISR_EVENT, 11 }, { 4, 7, ISR_EVENT, 10 }, { 4, 9, ISR_EVENT, 12 }, { 4, 10, ISR_EVENT, 13 },
	{ 5, 0, ISR_EVENT, 16 }, { 5, 1, ISR_EVENT, 20 }, { 5, 3, ISR_EVENT, 17 }, { 5, 4, ISR_EVENT, 21 },
	{ 5, 6, ISR_EVENT, 18 }, { 5, 7, ISR_EVENT, 22 }, { 5, 9, ISR_EVENT, 19 }, { 5, 10, ISR_EVENT, 23 },
};

/* The ISP reset each pipe's FIFO overflow asks for, realtime and frame mode [R §5.3]. */
static const u16 fifo_reset[4] = { 0x101, 0x212, 0x400, 0x800 };
#define FIFO_RESET_FRAME_MODE(pipe)	(0x80 | (0x100 << (pipe)))
#define ROT_RESET			1

#define LOG_DMA_ERR	0x1	/* isp_mid_log_mask bits */
#define LOG_ERR		0x2
#define LOG_STAMP	0x4
#define LOG_FRAME	0x8

#define NS_PER_S	1000000000u
#define PERIOD_MAX_NS	(NS_PER_S / 2 - 1)
#define IDLE_BIT	0x400	/* group 1 */
#define MISC_GATE	0x10	/* 1302.04 bit 4 holds the misc-done log back */

struct isr_now {
	struct isp_hal *hal;
	u32 line, fifo, ext_line, fence0, fence1;
};

int isp_hal_record_irq_time(u32 group, u32 bit)
{
	struct isp_irq_info *info = &isp_irq_state;
	struct timespec64 now;

	if (group >= INT_GROUPS || bit >= 16)
		return -1;
	ktime_get_real_ts64(&now);
	info->stamp[ISP_IRQ_ID(group, bit)].s = now.tv_sec;
	info->stamp[ISP_IRQ_ID(group, bit)].ns = now.tv_nsec;
	return 0;
}

int isp_hal_record_irq_line(u32 group, u32 bit, u32 line)
{
	if (group >= INT_GROUPS || bit >= 16 || line >= 16)
		return -1;
	isp_irq_line_history[ISP_IRQ_ID(group, bit)][line]++;
	return 0;
}

/*
 * The time from the reference event's last stamp (or its own previous one) to this
 * one, in the nanosecond parts with a one-second wrap; kept only under half a second.
 */
static void isr_interval(u32 id, u32 ref)
{
	struct isp_irq_info *info = &isp_irq_state;
	u32 now = info->stamp[id].ns;
	u32 then = id == ref ? info->interval[id].prev : info->stamp[ref].ns;
	u32 d = now > then ? now - then : NS_PER_S + now - then;

	if (!now)
		info->interval[id].period = 0;
	else if (d <= PERIOD_MAX_NS)
		info->interval[id].period = d;
	info->interval[id].prev = now;
}

static void isr_stamp(u32 id, u32 ref)
{
	isp_hal_record_irq_time(id / 16, id % 16);
	isr_interval(id, ref);
}

static bool frame_mode(void)
{
	return isp_irq_state.fence6 != 0;
}

static u32 isr_fifo_full(const struct isr_now *n, u32 pipe, u32 ev)
{
	struct isp_irq_info *info = &isp_irq_state;

	info->reset_req = frame_mode() ? FIFO_RESET_FRAME_MODE(pipe) : fifo_reset[pipe];
	isp_hal_read_reset_request(n->hal, &info->reset_req);
	return frame_mode() ? BIT(ev) : 0;
}

/* Frame end: the worker's argument, and frame mode's per-channel counts. */
static void isr_frame_done(const struct isr_now *n, u32 *event_arg)
{
	struct isp_irq_info *info = &isp_irq_state;
	u32 f0 = isp_dma_read_fence(n->hal, 0);
	u32 f1 = isp_dma_read_fence(n->hal, 1);
	u32 ch = f1 & 0x1f;
	u32 period = info->interval[ISP_IRQ_ID(1, 14)].period;

	*event_arg = f0 + (ch << 16) + (period / 100000) * 0x100000;	/* 100 µs units */
	if (!frame_mode())
		return;
	info->ch_frames[ch]++;
	info->ch_period[ch] = period / 1000;
	if (info->rdma0_seen && !(isp_hal_irq_status1(n->hal) & IDLE_BIT) &&
	    !(*(volatile u8 *)&n->hal->bank[0][8] & MISC_GATE) && (isp_mid_log_mask() & LOG_DMA_ERR))
		printk("isp: frame end without idle, misc 0x%x\n", isp_hal_debug_misc_done(n->hal));
}

static u32 isr_step_run(const struct isr_step *s, const struct isr_now *n, u32 *event_arg)
{
	struct isp_irq_info *info = &isp_irq_state;
	u32 id = ISP_IRQ_ID(s->group, s->bit);
	u32 ev = s->ev == ISR_NO_EV ? 0 : BIT(s->ev);

	switch (s->how) {
	case ISR_EVENT:
		break;
	case ISR_LINE:
	case ISR_LINE_STAMP:
		info->line[id] = n->line;
		if (s->how == ISR_LINE_STAMP)
			isr_stamp(id, ISP_IRQ_VSYNC);
		break;
	case ISR_STAMP:
	case ISR_OWN:
		isr_stamp(id, s->how == ISR_OWN ? id : ISP_IRQ_VSYNC);
		break;
	case ISR_VSYNC:
		isr_stamp(id, id);
		info->line[id] = n->line;
		isp_hal_record_irq_line(s->group, s->bit, n->line);
		info->frame_copy = ++info->frames;
		if (isp_mid_log_mask() & LOG_FRAME)
			printk("\nisp: frame start, fifo %u, fence %u / %u\n", n->fifo, n->fence0, n->fence1);
		if (isp_mid_log_mask() & LOG_STAMP)
			isp_mid_log_time("isp fs\n");
		break;
	case ISR_IDLE:
		info->rdma0_seen = 0;
		if (!frame_mode())
			isp_hal_read_reset_request(n->hal, &isp_irq_reset_flags);
		isr_stamp(id, ISP_IRQ_VSYNC);
		if (isp_mid_log_mask() & LOG_FRAME)
			printk("isp: idle, fifo %u, fence %u / %u\n\n", n->fifo, n->fence0, n->fence1);
		break;
	case ISR_RDMA0:
		info->rdma0_seen = 1;
		break;
	case ISR_DONE:
		isr_stamp(id, ISP_IRQ_VSYNC);
		isr_frame_done(n, event_arg);
		if (isp_mid_log_mask() & LOG_STAMP)
			isp_mid_log_time("isp fe");
		break;
	case ISR_FIFO:
		ev = isr_fifo_full(n, s->ev - 24, s->ev);
		if (!(isp_mid_log_mask() & LOG_ERR))
			break;
		if (s->ev == 24)
			printk("isp: pipe 0 FIFO overflow, line %u, ext-WDMA line %u\n", n->line, n->ext_line);
		else
			printk("isp: pipe %u FIFO overflow\n", s->ev - 24);
		break;
	case ISR_ROT:
		info->reset_req = ROT_RESET;
		isp_hal_read_reset_request(n->hal, &info->reset_req);
		if (isp_mid_log_mask() & LOG_ERR)
			printk("isp: rotation error, output line %u\n", isp_dma_rotator_lines(n->hal));
		break;
	case ISR_AF:
		if (isp_mid_log_mask() & LOG_ERR)
			printk("isp: autofocus statistics DMA failed\n");
		break;
	}
	return ev;
}

u32 isp_hal_dispatch_irqs(struct isp_hal *hal, u32 *event_arg)
{
	static u32 (*const status[INT_GROUPS])(struct isp_hal *) = {
		isp_hal_irq_status1, isp_hal_irq_status2, isp_hal_irq_status3, isp_hal_irq_status4,
		isp_hal_irq_status5, isp_hal_irq_status6, isp_hal_irq_status7,
	};
	static struct isp_hal *(*const ack[INT_GROUPS])(struct isp_hal *, u32) = {
		isp_hal_ack_irq1, isp_hal_ack_irq2, isp_hal_ack_irq3, isp_hal_ack_irq4,
		isp_hal_ack_irq5, isp_hal_ack_irq6, isp_hal_ack_irq7,
	};
	struct isp_irq_info *info = &isp_irq_state;
	u32 handled[INT_GROUPS], events = 0, g, b, i;
	struct isr_now n = { .hal = hal };

	for (g = 0; g < INT_GROUPS; g++)
		handled[g] = status[g](hal) & isr_handled[g];
	n.line = isp_hal_input_lines(hal);
	n.fifo = isp_hal_fifo_peak(hal, 0);
	n.ext_line = isp_dma_output_lines(hal);
	n.fence0 = isp_hal_read_debug_fence(hal, 0);
	n.fence1 = isp_hal_read_debug_fence(hal, 1);
	info->fence6 = isp_hal_read_debug_fence(hal, 6);
	info->fence7 = isp_hal_read_debug_fence(hal, 7);

	for (g = 0; g < INT_GROUPS; g++)
		for (b = 0; b < 16; b++)
			if (handled[g] & BIT(b))
				info->count[ISP_IRQ_ID(g, b)]++;
	for (i = 0; i < ARRAY_SIZE(isr_steps); i++) {
		const struct isr_step *s = &isr_steps[i];

		if (handled[s->group] & BIT(s->bit))
			events |= isr_step_run(s, &n, event_arg);
	}
	for (g = 0; g < INT_GROUPS; g++)
		ack[g](hal, handled[g]);
	return events;
}

/* [R isp-1-hal.md §4.3]: the low 8 bits of 1302.27 and 5 bits above them. */
u32 isp_hal_input_lines(struct isp_hal *hal)
{
	volatile u8 *r = (volatile u8 *)&hal->bank[0][0x4e];

	return r[0] | (r[1] & 0x1f) << 8;
}

/* The FIFO's highest fill of a pipe: 1302.19, .1A, .1B, then pipe 3 at 1302.17. */
u32 isp_hal_fifo_peak(struct isp_hal *hal, u32 pipe)
{
	static const u8 reg[4] = { 0x19, 0x1a, 0x1b, 0x17 };

	return pipe < 4 ? hal->bank[0][reg[pipe] * 2] : 0;
}
