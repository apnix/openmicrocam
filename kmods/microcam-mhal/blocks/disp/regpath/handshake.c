// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * DISP regpath: what the caller's three register exports do on a channel — the access mode, the flip and the
 * wait-done handshakes with the CMDQ, the DMA flip — and the counts dbgmg shows (§5.4).
 */
#include <linux/kernel.h>
#include "regpath.h"

#define INTF_MCU_FLM	0x200000	/* the MCU interface whose wait-done polls the panel's FLM first */
#define INTF_MCU	0x800000
#define INTF_LCD_CLASS	0xfd0000	/* TTL, BT, MIPI, SRGB and the MCU ones: their LCD misc gate */

#define BUSY_BIT	0x0100		/* "CMDQ in process", MOP dummy 0F of bank 1172 / 1177 */

static u16 top(u8 dev)
{
	return dev ? 0x1160 : 0x1150;
}

static u16 mop_dummy(u8 dev)
{
	return dev ? 0x1177 : 0x1172;
}

static bool busy(u8 dev)
{
	return disp_r16(DISP_REG(mop_dummy(dev), 0x0F)) & BUSY_BIT;
}

static bool is_mcu(u32 intf)
{
	return intf & (INTF_MCU | INTF_MCU_FLM);
}

int disp_ch_access(struct disp_ch *ch, const MHAL_DISP_RegAccessConfig_t *c)
{
	if (!ch)
		return DISP_CFGERR;
	if (c->cmdq)
		ch->cq = c->cmdq;	/* without one the channel keeps its table */
	ch->cmdq = c->type == 1;
	disp_mop_force_write(ch, ch->id, false);
	return DISP_OK;
}

/* a table for any id is taken and answered; a channel keeps its table when none comes, and an id past the three
 * channels is dropped (a store there would land on other data) */
int disp_ch_set_iface(u32 dev, const MHAL_DISP_CmdqInfConfig_t *c)
{
	if (dev < RP_CHANNELS && c->cmdq)
		rp_ch[dev].cq = c->cmdq;
	return DISP_OK;
}

/* the counts run 1 … 0xfffe, then from 1 again */
static u16 count_up(u16 n)
{
	return n + 1 < 0xffff ? n + 1 : 1;
}

/* a flip with enable 0 zeroes the counts; what is batched stays for the next kick */
static void zero_counts(struct disp_ch *ch)
{
	ch->flips = ch->waitdones = ch->syncs = 0;
	ch->sync_on = false;
}

int disp_ch_flip(struct disp_ch *ch, u8 dev, u32 intf, const MHAL_DISP_RegFlipConfig_t *c)
{
	if (!ch)
		return DISP_CFGERR;
	ch->cq = c->cmdq;		/* the table comes with every flip */
	if (!c->enable) {
		zero_counts(ch);
		return DISP_OK;
	}
	if (ch->cmdq && ch->cq) {
		if (!busy(dev)) {
			disp_w16(ch, DISP_REG(mop_dummy(dev), 0x0F), BUSY_BIT, BUSY_BIT);
			if (!is_mcu(intf))
				disp_poll(ch, DISP_REG(top(dev), 0x42), 0x0008, 0x0008, 2000000000, true);
		}
	}
	if (disp_kick(ch))
		return DISP_CFGERR;
	disp_mop_latch(ch, dev);
	if (ch->cmdq && ch->cq) {
		if (disp_kick(ch))	/* with no table the strobe waits in the queue */
			return DISP_CFGERR;
		ch->flips = count_up(ch->flips);
	}
	return DISP_OK;
}

/* the MCU frame fences, one pair for both devices: the one the CMDQ writes to 1171:0F as it starts a frame, and the
 * one 1171:1F must reach (the frame-end interrupt writes it there). Their writes go to the queue past the shadow. */
static u16 mcu_started, mcu_awaited;

/* clear the FLM flag, write the fence, pulse 1156:00 bit 0, then send the batch with the fence written again before
 * each of five kicks, and start the MCU refresh */
static int mcu_frame_start(struct disp_ch *ch, u8 dev)
{
	int k;

	rp_queue_add(ch, DISP_REG(0x1154, 0x0D), 0x0200, 0x0200);
	mcu_started++;
	rp_queue_add(ch, DISP_REG(0x1171, 0x0F), mcu_started, 0xffff);
	rp_queue_add(ch, DISP_REG(top(dev), 0x00), 0, 0x1100);
	rp_queue_add(ch, DISP_REG(0x1156, 0x00), 1, 1);
	rp_queue_add(ch, DISP_REG(0x1156, 0x00), 0, 1);
	for (k = 0; k < 5; k++) {
		rp_queue_add(ch, DISP_REG(0x1171, 0x0F), mcu_started, 0xffff);
		if (disp_kick(ch))
			return DISP_CFGERR;
	}
	rp_queue_add(ch, DISP_REG(0x1154, 0x00), 0x0042, 0x0042);
	return disp_kick(ch);
}

/* the end-of-frame writes, then the in-process flag down */
static int mcu_frame_end(struct disp_ch *ch, u8 dev)
{
	rp_queue_add(ch, DISP_REG(top(dev), 0x00), 0x0100, 0x0100);
	rp_queue_add(ch, DISP_REG(0x1150, 0x25), 0, 0x0010);
	rp_queue_add(ch, DISP_REG(0x1156, 0x30), 0x000e, 0x000e);
	rp_queue_add(ch, DISP_REG(0x1156, 0x00), 1, 1);
	rp_queue_add(ch, DISP_REG(0x1156, 0x00), 0, 1);
	rp_queue_add(ch, DISP_REG(0x1156, 0x30), 0, 0x000e);
	rp_queue_add(ch, DISP_REG(0x1150, 0x25), 0x0010, 0x0010);
	rp_queue_add(ch, DISP_REG(mop_dummy(dev), 0x0F), 0, BUSY_BIT);
	return disp_kick(ch);
}

/* an MCU panel's frame is done when 1171:1F reaches the awaited fence; the channel is in CMDQ mode with a table */
static int waitdone_mcu(struct disp_ch *ch, u8 dev, u32 intf)
{
	if (intf & INTF_MCU_FLM)
		disp_poll(ch, DISP_REG(0x1154, 0x0B), 0x0200, 0x0200, 0, true);
	if (mcu_frame_start(ch, dev))
		return DISP_CFGERR;
	mcu_awaited++;
	disp_poll(ch, DISP_REG(0x1171, 0x1F), mcu_awaited, 0xffff, 0, true);
	return mcu_frame_end(ch, dev);
}

int disp_ch_waitdone(struct disp_ch *ch, u8 dev, u32 intf, const MHAL_DISP_RegWaitDoneConfig_t *c)
{
	if (!ch)
		return DISP_CFGERR;
	ch->cq = c->cmdq;
	if (!ch->cmdq || !ch->cq)
		return DISP_OK;		/* the CPU wrote everything already, or no table came: nothing waits */
	if (!busy(dev))
		ch->sync_on = true;
	ch->waitdones = count_up(ch->waitdones);
	if (is_mcu(intf))
		return waitdone_mcu(ch, dev, intf);

	disp_w16_cmdq_now(ch, DISP_REG(top(dev), 0x40), 0x0002, 0x0002);
	disp_w16_cmdq_now(ch, DISP_REG(top(dev), 0x41), 0xfffd, 0xffff);
	disp_wait_event(ch);
	disp_w16_cmdq_now(ch, DISP_REG(top(dev), 0x40), 0x0002, 0x0002);
	disp_w16(ch, DISP_REG(mop_dummy(dev), 0x1F), (u16)(ch->waitdones << 8), 0xff00);
	disp_w16(ch, DISP_REG(mop_dummy(dev), 0x0F), 0, BUSY_BIT);
	if (disp_kick(ch))
		return DISP_CFGERR;
	if (intf & INTF_LCD_CLASS)
		disp_w16_cmdq_now(ch, DISP_REG(0x1156, 0x23), 0, 0x0010);
	return DISP_OK;
}

/* ---- the DMA's channel: DMA 0 has channel 2; no other DMA has one ---- */

#define DMA_CH	2

static bool dma_has_ch(u32 dma)
{
	if (dma)
		rp_err("DMA %u has no channel", dma);
	return !dma;
}

int disp_ch_open_dma(u32 dma)
{
	return dma_has_ch(dma) ? disp_ch_open(DMA_CH) : DISP_CFGERR;
}

void disp_ch_close_dma(u32 dma)
{
	if (!dma)
		disp_ch_close(DMA_CH);
}

bool disp_ch_is_dma(const struct disp_ch *ch)
{
	return ch == &rp_ch[DMA_CH];
}

struct disp_ch *disp_ch_of_dma(u32 dma)
{
	return dma_has_ch(dma) ? disp_ch(DMA_CH) : NULL;
}

int disp_ch_dma_access(u32 dma, const MHAL_DISP_RegAccessConfig_t *c)
{
	return disp_ch_access(disp_ch_of_dma(dma), c);
}

/* the DMA's frame end is not waited for: its flip polls for it */
int disp_ch_dma_waitdone(u32 dma)
{
	return disp_ch_of_dma(dma) ? DISP_OK : DISP_CFGERR;
}

/* the DMA has written a frame when its line count (1158:4D) reaches the output height */
int disp_ch_dma_flip(u32 dma, u8 src_dev, u16 out_h, const MHAL_DISP_RegFlipConfig_t *c)
{
	struct disp_ch *dma_ch = disp_ch_of_dma(dma);

	if (!dma_ch)
		return DISP_CFGERR;
	dma_ch->cq = c->cmdq;
	if (!dma_ch->cmdq)
		return DISP_OK;		/* the CPU wrote the DMA's settings already; nothing waits */
	if (disp_r16(DISP_REG(0x1158, 0x01)) & 0x8000) {
		if (!disp_poll(dma_ch, DISP_REG(top(src_dev), 0x02), 0x0004, 0x0004, 2000000000, true) && !dma_ch->cq)
			goto timeout;
		if (!disp_poll(dma_ch, DISP_REG(0x1158, 0x4D), out_h, 0xffff, 2000000000, true) && !dma_ch->cq)
			goto timeout;
	}
	return disp_kick(dma_ch);

timeout:
	rp_queue_discard(dma_ch);
	return DISP_CFGERR;
}

void disp_ch_mcu_reset(u8 dev)
{
	mcu_started = mcu_awaited = 0;
}

void disp_ch_counts(unsigned id, struct disp_ch_counts *out)
{
	const struct disp_ch *ch = &rp_ch[id];

	out->flip = ch->flips;
	out->waitdone = ch->waitdones;
	out->sync = ch->syncs;
	out->sync_on = ch->sync_on;
}

void disp_ch_vde_fall(unsigned id)
{
	if (id < RP_CHANNELS && rp_ch[id].sync_on)
		rp_ch[id].syncs = count_up(rp_ch[id].syncs);
}
