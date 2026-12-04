// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * The scaler's interrupts as mi_scl uses them: which Linux line a pipe raises, which of its six groups are open,
 * and what an interrupt says (a frame started, the scaler is done, the encoder started, a line matched).
 * Specification: mhal-scl-jpe-cmdq.md §3.5, §3.12.
 */
#include <linux/export.h>
#include <linux/kernel.h>
#include <linux/string.h>

#include "scl_inst.h"

/* The caller's view of a pipe's interrupt line: {+0 ?, +4 mode, +8 pipe, +0xc sub, +0x10/+0x14 masks, +0x18 on}. */
struct irq_cfg {
	u32 unused;
	u32 mode;
	u32 pipe;
	u32 sub;
	u32 mask0, mask1;
	u8 on;
};

/* one of the four interrupt tops and the bits its pipe has there */
struct irq_line {
	u8 top;
	u16 vsync;		/* low word; 0: none */
	u16 done;		/* low word, or the high word when done_hi */
	bool done_hi;
	u32 blank;		/* the register whose blanking bit VSYNC clears and DONE sets */
	u16 blank_bit;
};

enum { IRQ_ISP, IRQ_VIF, IRQ_RDMA0, IRQ_RDMA1, IRQ_ROT, IRQ_LINES };

static const struct irq_line lines[IRQ_LINES] = {
	[IRQ_ISP]   = { 0, 0x0001, 0x0200, false, R(HVSP(0), 0x59), 0x0002 },
	[IRQ_VIF]   = { 1, 0x0002, 0x0400, false, R(HVSP(3), 0x59), 0x0002 },
	[IRQ_RDMA0] = { 2, 0x0004, 0x0800, false, R(HVSP(2), 0x59), 0x0001 },
	[IRQ_RDMA1] = { 3, 0x0008, 0x1000, false, R(HVSP(2), 0x5a), 0x0001 },
	[IRQ_ROT]   = { 3, 0, 0x8000, true, 0, 0 },
};

/* the statistics' interrupt types: ISP, M2M (read DMA 0), VIF, DIP (read DMA 1), ROT */
static const u8 line_type[IRQ_LINES] = { [IRQ_ISP] = 0, [IRQ_RDMA0] = 1, [IRQ_VIF] = 2, [IRQ_RDMA1] = 3, [IRQ_ROT] = 4 };

#define VENCST		0x0040	/* high word */
#define MATCH(i)	(0x0100 << (i))
#define OPEN_ALL	0x20	/* mode bit: every group, not only DONE */

static struct {
	bool on;
	u32 mode;
	u8 match;		/* the line-match groups the last opening named */
	u8 ports;		/* the output ports the last opening named */
} irq_state[IRQ_LINES];

/* the pipe each line serves */
static const u8 line_pipe[IRQ_LINES] = { [IRQ_ISP] = PIPE_ISP, [IRQ_VIF] = PIPE_VIF, [IRQ_RDMA0] = PIPE_RDMA0,
					 [IRQ_RDMA1] = PIPE_RDMA1, [IRQ_ROT] = PIPE_ROT };

static int line_of(const struct irq_cfg *c)
{
	switch (c->pipe) {
	case 1:
		return c->sub == 0 ? IRQ_RDMA0 : c->sub == 1 ? IRQ_RDMA1 : IRQ_ISP;
	case 2:
		return IRQ_VIF;
	case 3:
		return IRQ_ROT;
	}
	return IRQ_ISP;
}

int MHalVpeSclGetIrqNum(u32 *irq, const struct irq_cfg *c)
{
	*irq = scl_irq_ids[lines[line_of(c)].top];
	return 1;
}
EXPORT_SYMBOL(MHalVpeSclGetIrqNum);

/* A group opens (unmasked, its pending clear dropped) or closes (masked, cleared with a pulse). */
static void group_set(const struct irq_line *l, bool hi, u16 bit, bool open)
{
	u32 mask = R(TOP, (hi ? 0x42 : 0x40) + 0x10 * l->top);
	u32 clear = R(TOP, hi ? 0x4b : 0x49);

	if (open) {
		riu_w16(mask, 0, bit);
		riu_w16(clear, 0, 0xffff);
	} else {
		riu_w16(mask, bit, bit);
		riu_w16(clear, bit, bit);
		riu_w16(clear, 0, 0xffff);
	}
}

int MHalVpeSclEnableIrq(const struct irq_cfg *c)
{
	int n = line_of(c);
	const struct irq_line *l = &lines[n];
	bool all = c->on && (c->mode & OPEN_ALL);
	u32 i;

	if (c->on && irq_state[n].on) {
		pr_err("scl: interrupt %d already on\n", n);
		return 0;
	}
	if (!c->on && !irq_state[n].on)
		return 1;
	irq_state[n].on = c->on;
	irq_state[n].mode = c->mode;
	irq_state[n].match = c->on ? c->mask1 & 7 : 0;
	irq_state[n].ports = c->on ? c->mask0 & 0x3f : 0;
	if (c->on)
		scl_stats_open(line_type[n], (c->mode & 0xff) | (c->mask1 & 0xff) << 8 | (c->mask0 & 0xff) << 16);
	if (l->vsync)
		group_set(l, false, l->vsync, all);
	group_set(l, l->done_hi, l->done, c->on);
	group_set(l, true, VENCST, all);
	if (c->on)
		for (i = 0; i < 3; i++)
			if (c->mask1 & BIT(i))
				group_set(l, true, MATCH(i), all);
	if (n == IRQ_ROT)
		riu_w16(R(ROT, 0x1e), c->on ? 0 : 0x0030, 0x0030);
	return 1;
}
EXPORT_SYMBOL(MHalVpeSclEnableIrq);

/* What an interrupt of a pipe says; its flags are cleared here, the open groups reported. */
u32 MHalVpeSclCheckIrq(const struct irq_cfg *c)
{
	int n = line_of(c);
	const struct irq_line *l = &lines[n];
	bool on = irq_state[n].on, all = on && (irq_state[n].mode & OPEN_ALL), rot_done = false, vsync;
	u16 lo, hi, clr_lo = 0, clr_hi = 0;
	u32 ret = 0, i;

	lo = riu_r16(R(TOP, 0x46 + 0x10 * l->top));
	hi = riu_r16(R(TOP, 0x48 + 0x10 * l->top));
	vsync = l->vsync && (lo & l->vsync);
	if (vsync) {
		clr_lo |= l->vsync;
		if (all) {
			ret |= 0x01;
			riu_w16(l->blank, 0, l->blank_bit);
		}
	}
	if ((l->done_hi ? hi : lo) & l->done) {
		/* mode bit 0: a done that comes with a frame start waits for the next check */
		bool later = (irq_state[n].mode & 1) && (ret & 0x01);

		if (!later) {
			if (l->done_hi)
				clr_hi |= l->done;
			else
				clr_lo |= l->done;
			if (on && l->blank)
				riu_w16(l->blank, l->blank_bit, l->blank_bit);
			if (n == IRQ_ROT)
				rot_done = true;
		}
		if (on)
			ret |= 0x02;
	}
	if (hi & VENCST) {
		clr_hi |= VENCST;
		if (all)
			ret |= 0x08;
	}
	for (i = 0; i < 3; i++) {
		if ((irq_state[n].match & BIT(i)) && (hi & MATCH(i))) {
			clr_hi |= MATCH(i);
			if (all)
				ret |= 0x10 << i;
		}
	}
	/* the statistics take what the flags said, the line open or not; a done left for the next check waits */
	scl_stats_irq(line_type[n], vsync, (l->done_hi ? clr_hi : clr_lo) & l->done);
	if (clr_lo)
		riu_w16(R(TOP, 0x49), clr_lo, clr_lo);
	if (clr_hi)
		riu_w16(R(TOP, 0x4b), clr_hi, clr_hi);
	if (rot_done) {
		riu_w16(R(ROT, 0x1e), 0x0300, 0x0300);
		riu_w16(R(WDMA(5), 0x40), 0, 0x0001);
	}
	return ret;
}
EXPORT_SYMBOL(MHalVpeSclCheckIrq);

/* Clearing is CheckIrq's. */
int MHalVpeSclClearIrq(void)
{
	return 1;
}
EXPORT_SYMBOL(MHalVpeSclClearIrq);

/* The address a DMA's register pair holds; it counts 16-byte units. */
static u64 plane_now(u32 bank, u8 reg)
{
	return (u64)(riu_r16(R(bank, reg)) | (u32)riu_r16(R(bank, reg + 1)) << 16) << 4;
}

/*
 * Each port as the hardware holds it at this moment: the Y and C planes its write DMA starts at, and whether a frame
 * is armed on it by the pipe whose open interrupt line names it. The input port answers nothing.
 */
int MHalVpeSclGetActiveBuf(struct scl_frame_desc *bufs)
{
	static const u8 mi_port[SCL_PORTS] = { 0, 1, 2, 3, 4, 5, 10, 9 };
	struct scl_frame_desc *b;
	u32 p, n;

	for (p = 0; p < SCL_PORTS; p++) {
		b = &bufs[mi_port[p]];
		b->en = 0;
		b->addr[0] = b->addr[1] = 0;
		if (p == SCL_PORT_ROT) {	/* the rotate engine's destination planes */
			b->addr[0] = plane_now(ROT, 0x10);
			b->addr[1] = plane_now(ROT, 0x12);
		} else if (p < SCL_OUT_PORTS) {
			b->addr[0] = plane_now(WDMA(p), 0x08);
			b->addr[1] = plane_now(WDMA(p), 0x10);
		}
		for (n = 0; n < IRQ_LINES && p < SCL_OUT_PORTS; n++) {
			if (irq_state[n].on && (irq_state[n].ports & BIT(p))) {
				b->en = !!(hw_armed_ports(line_pipe[n]) & BIT(p));
				break;
			}
		}
	}
	return 1;
}
EXPORT_SYMBOL(MHalVpeSclGetActiveBuf);


bool scl_irq_type_open(u8 type)
{
	u32 n;

	for (n = 0; n < IRQ_LINES; n++)
		if (line_type[n] == type)
			return irq_state[n].on;
	return false;
}

void scl_irq_reset(void)
{
	memset(irq_state, 0, sizeof(irq_state));
}
