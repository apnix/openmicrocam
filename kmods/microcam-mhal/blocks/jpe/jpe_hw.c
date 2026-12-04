// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Bank 0x1620 hardware engine programming, CMDQ recording/replay, ISR status
 * decoding, output-window chaining, and job-list management for Mercury6 JPE.
 */
#include <linux/io.h>
#include <linux/kernel.h>

#include "jpe_priv.h"

/* ---- Low-level RIU and CMDQ emission helpers ---- */

static inline u32 jpe_reg_cmdq_addr(struct jpe_dev *dev, u8 reg)
{
	unsigned long va = (unsigned long)(dev->bank_va + ((u32)reg << 2));

	return (u32)((va & 0x00FFFFFFUL) >> 1);
}

static inline u16 jpe_rd16(struct jpe_dev *dev, u8 reg)
{
	return readw(dev->bank_va + ((u32)reg << 2));
}

static inline void jpe_wr16_direct(struct jpe_dev *dev, u8 reg, u16 val)
{
	writew(val, dev->bank_va + ((u32)reg << 2));
}

static void jpe_emit_cmd(struct jpe_dev *dev, struct jpe_chan *ch,
			 u8 reg, u16 val, u16 poll_mask)
{
	struct jpe_cmd *c;

	if (ch->cmdq_total >= JPE_CMDQ_REC_CAP)
		return;
	c = &ch->cmdq_recs[ch->cmdq_total++];
	c->addr = jpe_reg_cmdq_addr(dev, reg);
	c->val = val;
	c->poll_mask = poll_mask;
}

static void jpe_emit_wr(struct jpe_dev *dev, struct jpe_chan *ch,
			bool via_cmdq, u8 reg, u16 val)
{
	if (via_cmdq)
		jpe_emit_cmd(dev, ch, reg, val, 0U);
	else
		jpe_wr16_direct(dev, reg, val);
}

void jpe_hw_set_bank(struct jpe_dev *dev, void __iomem *bank_va)
{
	dev->bank_va = bank_va;
	/* No job numbered yet: the engine starts counting from 0. */
	if (bank_va)
		jpe_wr16_direct(dev, JPE_REG_JOB_TAG, 0x0000U);
}

/* ---- Q-tables through the TBC port (8x8, stored column by column) ---- */

/*
 * Reads of the port's done flag (reg 49 bit 2). A write the port finishes only
 * at the last read still fails the table.
 */
#define JPE_TBC_POLLS	10U
/* Writes of one entry while its read-back disagrees; then it is let pass. */
#define JPE_TBC_TRIES	10U

/* The read that found the port done, 0 for none. */
static u32 jpe_tbc_wait(struct jpe_dev *dev)
{
	u32 n;

	for (n = 1; n <= JPE_TBC_POLLS; n++) {
		if (jpe_rd16(dev, JPE_REG_TBC_CMD) & 0x0004U)
			return n;
	}
	return 0;
}

/* Direct: the entry goes in, comes back out, and goes in again until it reads right. */
static int jpe_tbc_put(struct jpe_dev *dev, u16 port, u8 val)
{
	u32 tries, n;

	for (tries = 0; tries < JPE_TBC_TRIES; tries++) {
		jpe_wr16_direct(dev, JPE_REG_TBC_WDATA, val);
		jpe_wr16_direct(dev, JPE_REG_TBC_CMD, port | 0x0001U);
		jpe_wr16_direct(dev, JPE_REG_TBC_TRIG, 0x1000U);
		n = jpe_tbc_wait(dev);
		if (!n)
			return -EIO;
		jpe_wr16_direct(dev, JPE_REG_TBC_CMD, port | 0x0003U);
		if (n == JPE_TBC_POLLS)
			return -EIO;

		jpe_wr16_direct(dev, JPE_REG_TBC_CMD, port);
		jpe_wr16_direct(dev, JPE_REG_TBC_TRIG, 0x1000U);
		if (jpe_tbc_wait(dev)) {
			jpe_wr16_direct(dev, JPE_REG_TBC_CMD, port | 0x0002U);
			if ((u8)jpe_rd16(dev, JPE_REG_TBC_RDATA) == val)
				break;
		}
	}
	return 0;
}

/* Queued: the queue itself waits for the port; nothing is read back. */
static void jpe_tbc_queue(struct jpe_dev *dev, struct jpe_chan *ch,
			  u16 port, u8 val)
{
	jpe_emit_cmd(dev, ch, JPE_REG_TBC_WDATA, val, 0U);
	jpe_emit_cmd(dev, ch, JPE_REG_TBC_CMD, port | 0x0001U, 0U);
	jpe_emit_cmd(dev, ch, JPE_REG_TBC_TRIG, 0x1000U, 0U);
	jpe_emit_cmd(dev, ch, JPE_REG_TBC_CMD, port | 0x0005U, 0x0003U);
	jpe_emit_cmd(dev, ch, JPE_REG_TBC_CMD, port | 0x0003U, 0U);
}

/* Entries 0..63 luma, 64..127 chroma; port bits 15:8 name the entry. */
static int jpe_load_tbc_table(struct jpe_dev *dev, struct jpe_chan *ch,
			      bool via_cmdq, const u8 q_luma[64],
			      const u8 q_chroma[64])
{
	u32 entry;

	for (entry = 0; entry < 128U; entry++) {
		const u8 *table = (entry < 64U) ? q_luma : q_chroma;
		u32 pos = entry & 63U;
		u8 val = table[(pos & 7U) * 8U + (pos >> 3)];
		u16 port = (u16)(entry << 8);

		if (via_cmdq)
			jpe_tbc_queue(dev, ch, port, val);
		else if (jpe_tbc_put(dev, port, val))
			return -EIO;
	}
	return 0;
}

/* ---- Output window (regs 0x3b..0x3e): start and end in 4-byte words ---- */

static void jpe_emit_out_window(struct jpe_dev *dev, struct jpe_chan *ch,
				bool via_cmdq, u64 phys, u32 size)
{
	u32 first = (u32)(phys >> 2);
	u32 last = (u32)((phys + size) >> 2) - 1U;

	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_OUT_CTL, 0x0400U);
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_OUT_ADDR_LO, (u16)first);
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_OUT_ADDR_HI, (u16)((first >> 16) & 0x1FFFU));
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_OUT_STROBE, 0x0001U);
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_OUT_ADDR_LO, (u16)last);
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_OUT_ADDR_HI,
		    (u16)(0x4000U | ((last >> 16) & 0x1FFFU)));
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_OUT_STROBE, 0x0001U);
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_OUT_CTL, 0x0001U);
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_OUT_CTL, 0x0400U);
}

/* ---- Frame fire sequence ---- */

static u8 jpe_alloc_tag(struct jpe_dev *dev)
{
	dev->next_tag++;
	if (dev->next_tag == 0U)
		dev->next_tag = 1U;
	return dev->next_tag;
}

int jpe_hw_fire_job(struct jpe_dev *dev, struct jpe_chan *ch, struct jpe_job *job)
{
	bool via_cmdq = job->via_cmdq;
	bool is_422 = jpe_fmt_is_422(ch->pix_fmt);
	bool is_ring = (job->input_mode == JPE_IN_RING2);
	bool is_imi = (job->input_mode == JPE_IN_IMI);
	bool has_fidx = (is_ring || is_imi);
	u32 crop_w = ch->crop_w ? ch->crop_w : ch->width;
	u32 crop_h = ch->crop_h ? ch->crop_h : ch->height;
	u32 aligned_w = ALIGN(crop_w, 16U);
	u32 aligned_h = is_422 ? ALIGN(crop_h, 8U) : ALIGN(crop_h, 16U);
	u32 pitch_px = is_422 ? (job->pitch_bytes >> 1) : job->pitch_bytes;
	u32 pitch_mb;
	u64 dump_phys = 0;
	u16 mode_bits, loader_val, rst_lo = 0, rst_hi = 0;
	int i;
	unsigned long flags;

	if (pitch_px < crop_w)
		pitch_px = crop_w;
	pitch_mb = pitch_px >> 4;

	if (job->area >= 0)
		dump_phys = ch->albuf_phys + (u64)job->area * JPE_DUMP_AREA_BYTES;

	job->tag = jpe_alloc_tag(dev);
	spin_lock_irqsave(&dev->job_lock, flags);
	list_add_tail(&job->node, &dev->active_jobs);
	dev->fired_cmdq = via_cmdq;
	spin_unlock_irqrestore(&dev->job_lock, flags);

	if (via_cmdq)
		ch->cmdq_total = 0;

	mode_bits = (is_422 ? 0x0008U : 0x0000U) |
		    (has_fidx ? ((u16)(job->frame_idx & 0x0FU) << 4) : 0x0000U);
	loader_val = 0x0104U |
		     (jpe_fmt_chroma_swap(ch->pix_fmt) ? 0x8000U : 0x0000U) |
		     (is_imi ? 0x4000U : 0x0000U);

	if (ch->restart_mcu > 0U) {
		rst_lo = (u16)(((ch->restart_mcu & 0x7FFFU) << 1) | 1U);
		rst_hi = (u16)(((u32)(ch->restart_irq & 1U) << 11) |
			       ((ch->restart_mcu >> 15) & 0x07FFU));
	}

	/* Interrupts: nothing pending from the last frame, the IP side quiet. */
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_IRQ_IP_CLR, 0x0000U);
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_IRQ_CLR, 0x07FFU);
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_IRQ_IP_CTL, 0x07FFU);

	/*
	 * Reset: a pulse of the start bit, then the reset held for five writes
	 * (the engine's clock is slow) and let go; IMI input holds the VIU too.
	 */
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_CTRL, mode_bits | 0x0001U);
	if (is_imi)
		jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_BUF_MODE, 0x00FCU);
	for (i = 0; i < 5; i++)
		jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_CTRL, mode_bits);
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_CTRL, mode_bits | 0x0002U);
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_BUF_MODE, 0x80FCU);

	/* Q-tables, with the TBC window open. A dead port ends the frame here. */
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_TBC_MODE, 0x0001U);
	if (jpe_load_tbc_table(dev, ch, via_cmdq, ch->scaled_q_y, ch->scaled_q_c)) {
		jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_TBC_MODE, 0x0041U);
		return JPE_ERR_FAIL;
	}
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_Q_LAST, 0x0000U);
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_TBC_MODE, 0x0041U);

	/* The picture: its size in blocks, its pitch, the edge padding, its memory. */
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_PIC_W, (u16)aligned_w);
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_PIC_H, (u16)aligned_h);
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_PITCH_LO,
		    (u16)(((pitch_mb & 0xFFU) << 8) | (pitch_mb & 0xFFU)));
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_PITCH_HI,
		    (u16)((((pitch_mb >> 8) & 0xFFU) << 8) | ((pitch_mb >> 8) & 0xFFU)));
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_PAD_WH,
		    (u16)(((aligned_h - crop_h) << 12) | ((aligned_w - crop_w) << 8)));
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_MIU_SEL, job->miu1 ? 0x0020U : 0x0000U);
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_MISC_7D, 0x0000U);

	/* The input: its planes, the loader, the handshake, the ring's rows. */
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_Y_LO, (u16)((job->hw_y_addr >> 8) & 0xFFFFU));
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_Y_HI, (u16)((job->hw_y_addr >> 24) & 0x00FFU));
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_C_LO,
		    is_422 ? 0x0000U : (u16)((job->hw_c_addr >> 8) & 0xFFFFU));
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_C_HI,
		    is_422 ? 0x0000U : (u16)((job->hw_c_addr >> 24) & 0x00FFU));
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_LOADER_CTL, loader_val);
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_HS_CTL,
		    (job->input_mode == JPE_IN_FRAME) ? 0x8001U : 0x0001U);
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_RING_MODE, is_ring ? 0x0001U : 0x0000U);
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_RING_Y_LO,
		    is_ring ? (u16)((job->ring_y_start >> 8) & 0xFFFFU) : 0x0000U);
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_RING_Y_HI,
		    is_ring ? (u16)((job->ring_y_start >> 24) & 0x00FFU) : 0x0000U);
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_RING_C_LO,
		    (is_ring && !is_422) ? (u16)((job->ring_c_start >> 8) & 0xFFFFU) : 0x0000U);
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_RING_C_HI,
		    (is_ring && !is_422) ? (u16)((job->ring_c_start >> 24) & 0x00FFU) : 0x0000U);
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_RING_REM,
		    is_ring ? (u16)((job->ring_last_row - job->ring_start_row) & 0x07FFU) : 0x0001U);
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_RING_LAST,
		    is_ring ? (u16)(job->ring_last_row & 0x07FFU) : 0x0001U);
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_MISC_6A,
		    (u16)(0x3F00U | (is_ring ? 0x0020U : 0x0000U)));

	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_RST_LO, rst_lo);
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_RST_HI, rst_hi);

	/* The output: the area for the engine's result registers, the first window. */
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_DUMP_LO, (u16)((dump_phys >> 4) & 0xFFFFU));
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_DUMP_HI,
		    (u16)(0x8000U | ((dump_phys >> 20) & 0x07FFU)));
	jpe_emit_out_window(dev, ch, via_cmdq, job->out_body_phys, job->out_body_size);

	/* Start: the job's number, its interrupts open, the start bit last. */
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_JOB_TAG, (u16)(0x0100U | job->tag));
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_IRQ_MASK, 0x07FEU);
	jpe_emit_wr(dev, ch, via_cmdq, JPE_REG_CTRL, mode_bits | 0x0003U);

	return JPE_OK;
}

/*
 * Polls the queue for room, JPE_CMDQ_LAST_POLL + 1 times at most and with no
 * pause (the queue's call does the waiting).  Returns the number of the poll
 * that found room; past the last one: none did.
 */
static u32 jpe_cmdq_poll_room(struct cq_iface *q, u32 needed)
{
	u32 poll = 0;

	while (poll <= JPE_CMDQ_LAST_POLL && q->check_avail(q, needed) == 0U)
		poll++;
	return poll;
}

int jpe_hw_replay_cmdq(struct jpe_chan *ch)
{
	struct cq_iface *q = ch->cmdq;
	u32 i;

	if (!q || ch->cmdq_total == 0U)
		return JPE_OK;

	/*
	 * Only room found by the very last poll refuses a frame: one the queue
	 * never had room for is written all the same.
	 */
	if (jpe_cmdq_poll_room(q, ch->cmdq_total) == JPE_CMDQ_LAST_POLL)
		return JPE_ERR_CMDQ_FULL;

	for (i = 0; i < ch->cmdq_total; i++) {
		const struct jpe_cmd *c = &ch->cmdq_recs[i];

		if (c->poll_mask)
			q->poll_bits(q, c->addr, c->val, c->poll_mask, 1U);
		else
			q->write_reg(q, c->addr, c->val);
	}
	return JPE_OK;
}

int jpe_hw_barrier(struct jpe_chan *ch)
{
	struct jpe_dev *dev = ch->dev;
	struct cq_iface *q = ch->cmdq;

	if (!ch->cmdq_enabled || !q)
		return JPE_OK;

	/* A barrier needs its room before the last poll. */
	if (jpe_cmdq_poll_room(q, JPE_CMDQ_BARRIER_NEED) >= JPE_CMDQ_LAST_POLL)
		return JPE_ERR_CMDQ_FULL;

	q->add_wait(q, JPE_CMDQ_WAIT_EVENT);
	q->write_mask(q, jpe_reg_cmdq_addr(dev, JPE_REG_JOB_TAG), 0x0000U, 0x0100U);
	q->write_reg(q, jpe_reg_cmdq_addr(dev, JPE_REG_IRQ_FORCE), 0x0001U);
	q->write_mask(q, jpe_reg_cmdq_addr(dev, JPE_REG_CTRL), 0x00F0U, 0x00F0U);
	q->write_reg(q, jpe_reg_cmdq_addr(dev, JPE_REG_IRQ_IP_CLR), 0x0000U);
	q->write_reg(q, jpe_reg_cmdq_addr(dev, JPE_REG_IRQ_IP_CTL), 0x07FFU);
	return JPE_OK;
}

/* ---- Jobs: each is running until the engine's job number passes it ---- */

/* Finished: at most 32 numbers behind the engine's, or so far ahead that the count wrapped. */
static bool tag_not_after(u8 tag, u8 limit)
{
	int ahead = (int)tag - (int)limit;

	return ahead > 32 || (ahead <= 0 && ahead >= -32);
}

static u8 tag_prev(u8 tag)
{
	return (tag <= 1U) ? 255U : (u8)(tag - 1U);
}

/* The newest finished number: while its high byte is set, reg 7f names a running job. */
static u8 jpe_finished_tag(u16 tag_reg)
{
	u8 tag = (u8)(tag_reg & 0xFFU);

	return (tag_reg & 0xFF00U) ? (u8)(tag - 1U) : tag;
}

static struct jpe_job *jpe_job_on_list(struct list_head *list, u8 tag)
{
	struct jpe_job *j;

	list_for_each_entry(j, list, node) {
		if (j->tag == tag)
			return j;
	}
	return NULL;
}

/* The frame-done interrupt also finds a job a caller has already moved to the done list. */
static struct jpe_job *jpe_find_job_by_tag(struct jpe_dev *dev, u8 tag)
{
	struct jpe_job *j = jpe_job_on_list(&dev->active_jobs, tag);

	return j ? j : jpe_job_on_list(&dev->done_jobs, tag);
}

static struct jpe_job *jpe_first_of_chan(struct list_head *list,
					 const struct jpe_chan *ch)
{
	struct jpe_job *j;

	list_for_each_entry(j, list, node) {
		if (j->owner == ch)
			return j;
	}
	return NULL;
}

/*
 * Moves what the engine has finished to the done list. Only a caller that asks
 * about a channel's jobs does this; the interrupt leaves the lists alone.
 */
static void jpe_retire_finished(struct jpe_dev *dev)
{
	u8 limit = jpe_finished_tag(jpe_rd16(dev, JPE_REG_JOB_TAG));
	struct jpe_job *j, *tmp;

	list_for_each_entry_safe(j, tmp, &dev->active_jobs, node) {
		if (tag_not_after(j->tag, limit))
			list_move_tail(&j->node, &dev->done_jobs);
	}
}

/* ---- Interrupt handling ---- */

static u32 jpe_rd_out_ptr(struct jpe_dev *dev)
{
	return (u32)jpe_rd16(dev, JPE_REG_OUT_WP_LO) |
	       ((u32)(jpe_rd16(dev, JPE_REG_OUT_WP_HI) & 0x3FFFU) << 16);
}

/*
 * Bytes the engine wrote into its current output window.  While bit 13 is up,
 * regs 0x44/0x45 show the window's start; once it is down again, the write
 * pointer.  Bits 12:11 pick the first window's pointer.
 */
static u32 jpe_latch_window_bytes(struct jpe_dev *dev)
{
	u16 ctl = jpe_rd16(dev, JPE_REG_OUT_CTL) & ~0x3800U;
	u32 start_w, end_w;

	jpe_wr16_direct(dev, JPE_REG_OUT_CTL, ctl | 0x2000U);
	start_w = jpe_rd_out_ptr(dev);
	jpe_wr16_direct(dev, JPE_REG_OUT_CTL, ctl);
	end_w = jpe_rd_out_ptr(dev);
	return ((end_w - start_w) << 2) +
	       (jpe_rd16(dev, JPE_REG_OUT_BYTE_IDX) & 0x0003U) + 1U;
}

/* A job's first piece counts its header too. */
static u32 jpe_piece_bytes(const struct jpe_job *job, u32 win_bytes)
{
	return job->accum_bytes ? win_bytes : win_bytes + job->hdr_bytes;
}

static void jpe_fill_report(struct jpe_dev *dev, const struct jpe_job *job,
			    u32 bytes)
{
	struct jpe_report *r = &dev->report;

	r->in_y_phys = job->raw_y_phys;
	r->win_phys = job->cur_win_phys;
	r->body_phys = job->out_body_phys;
	r->bytes = bytes;
	r->chan_slot = (int)job->owner->slot_id;
}

/* IMI input overran: the running job and the one before it are lost. */
static u32 jpe_isr_imi_overflow(struct jpe_dev *dev)
{
	u8 cur = (u8)(jpe_rd16(dev, JPE_REG_JOB_TAG) & 0xFFU);
	u8 prev = tag_prev(cur);
	struct jpe_job *j;

	jpe_wr16_direct(dev, JPE_REG_IRQ_CLR, 0x0100U);
	list_for_each_entry(j, &dev->active_jobs, node) {
		if (j->tag == cur || j->tag == prev)
			j->dropped = true;
	}
	list_for_each_entry(j, &dev->done_jobs, node) {
		if (j->tag == cur || j->tag == prev)
			j->dropped = true;
	}
	return JPE_ENG_IMI_OVF;
}

static u32 jpe_isr_frame_done(struct jpe_dev *dev)
{
	u32 win_bytes = jpe_latch_window_bytes(dev);
	struct jpe_job *job;
	u16 tag_reg;
	u8 tag;

	jpe_wr16_direct(dev, JPE_REG_IRQ_FORCE, 0x0000U);
	jpe_wr16_direct(dev, JPE_REG_IRQ_CLR, 0x0001U);
	tag_reg = jpe_rd16(dev, JPE_REG_JOB_TAG);
	if (dev->fired_cmdq) {
		tag = jpe_finished_tag(tag_reg);
	} else {
		/* A direct job leaves the running flag for the CPU to clear. */
		tag = (u8)(tag_reg & 0xFFU);
		jpe_wr16_direct(dev, JPE_REG_JOB_TAG, tag);
	}

	job = jpe_find_job_by_tag(dev, tag);
	if (job) {
		jpe_fill_report(dev, job, jpe_piece_bytes(job, win_bytes));
		job->owner->ts_isr_ns = jpe_mono_ns();
	} else {
		dev->report.win_phys = dev->report.body_phys;
		dev->report.bytes = 0U;
		dev->report.chan_slot = -1;
	}
	return JPE_ENG_DONE;
}

/* A piece of the running job's output is ready: window full or restart chunk. */
static u32 jpe_isr_piece(struct jpe_dev *dev, u16 bit, u32 state)
{
	u32 win_bytes = jpe_latch_window_bytes(dev);
	u8 tag = (u8)(jpe_rd16(dev, JPE_REG_JOB_TAG) & 0xFFU);
	struct jpe_job *job = jpe_job_on_list(&dev->active_jobs, tag);
	u32 bytes;

	if (job) {
		bytes = jpe_piece_bytes(job, win_bytes);
		jpe_fill_report(dev, job, bytes);
		job->accum_bytes += bytes;
	}
	jpe_wr16_direct(dev, JPE_REG_IRQ_CLR, bit);
	return job ? state : JPE_ENG_ERR;
}

/* One pending cause per call, in this order of priority. */
static u32 jpe_isr_dispatch(struct jpe_dev *dev)
{
	u16 irq = jpe_rd16(dev, JPE_REG_IRQ_STAT) & 0x07FFU;

	if (irq == 0U)
		return JPE_ENG_DONE;

	if (list_empty(&dev->active_jobs)) {
		/* Nothing is encoding: silence the engine. */
		jpe_wr16_direct(dev, JPE_REG_IRQ_FORCE, 0x0000U);
		jpe_wr16_direct(dev, JPE_REG_IRQ_CLR, 0x07FFU);
		return JPE_ENG_DONE;
	}

	if (irq & 0x0100U)
		return jpe_isr_imi_overflow(dev);
	if (irq & 0x0001U)
		return jpe_isr_frame_done(dev);
	if (irq & 0x0002U)
		return jpe_isr_piece(dev, 0x0002U, JPE_ENG_OUT_FULL);
	if (irq & 0x0008U) {
		/* Second out-buffer: the report stays as it was. */
		jpe_wr16_direct(dev, JPE_REG_IRQ_CLR, 0x0008U);
		return JPE_ENG_OUT_FULL;
	}
	if (irq & 0x0200U)
		return jpe_isr_piece(dev, 0x0200U, JPE_ENG_RST_PIECE);

	jpe_wr16_direct(dev, JPE_REG_IRQ_CLR, 0x07FFU);
	return JPE_ENG_ERR;
}

/* The status words of the caller; the second word is not written. */
static void jpe_write_status(struct jpe_dev *dev, u32 state,
			     struct jpe_eng_status_abi *st)
{
	const struct jpe_report *r = &dev->report;
	bool has_buffer, has_owner;
	struct jpe_chan *owner = NULL;

	st->status = state;
	has_buffer = (state == JPE_ENG_OUT_FULL || state == JPE_ENG_RST_PIECE);
	has_owner = (state != JPE_ENG_IMI_OVF && state != JPE_ENG_ERR);

	/* The out-buffer 1 cause reports a buffer state with an older report. */
	st->in_y_phys = has_buffer ? r->in_y_phys : 0ULL;
	st->out_phys = has_buffer ? r->win_phys : 0ULL;
	st->chunk_bytes = has_buffer ? r->bytes : 0U;
	if (has_owner && r->chan_slot >= 0)
		owner = dev->chans[r->chan_slot];
	st->chan_handle = (u32)(unsigned long)owner;
}

void jpe_hw_handle_isr(struct jpe_dev *dev, struct jpe_eng_status_abi *st)
{
	u32 state;
	unsigned long flags;

	spin_lock_irqsave(&dev->job_lock, flags);
	state = jpe_isr_dispatch(dev);
	dev->isr_state = state;

	dev->cnt_isr++;
	if (state == JPE_ENG_DONE)
		dev->cnt_isr_done++;
	else if (state == JPE_ENG_OUT_FULL)
		dev->cnt_isr_buf_full++;
	else if (state == JPE_ENG_IMI_OVF)
		dev->cnt_isr_ring_full++;

	jpe_write_status(dev, state, st);
	spin_unlock_irqrestore(&dev->job_lock, flags);
}

/* ---- Output-window chaining, cancel and the per-channel questions ---- */

int jpe_hw_add_outbuf(struct jpe_dev *dev, const struct jpe_addbuf_abi *b)
{
	struct jpe_job *job;
	u16 tag_reg;
	unsigned long flags;

	if ((b->phys & 15ULL) || (b->size & 15U))
		return JPE_ERR_PARAM;

	if (dev->isr_state != JPE_ENG_OUT_FULL &&
	    dev->isr_state != JPE_ENG_RST_PIECE)
		return JPE_ERR_NULL;

	/* No job running: there is nothing to give the window to. */
	tag_reg = jpe_rd16(dev, JPE_REG_JOB_TAG);
	if ((tag_reg & 0xFF00U) == 0U)
		return JPE_OK;

	spin_lock_irqsave(&dev->job_lock, flags);
	job = jpe_job_on_list(&dev->active_jobs, (u8)(tag_reg & 0xFFU));
	if (job) {
		job->cur_win_phys = b->phys;
		/* An added window joins only a list a frame started. */
		if (job->owner->dump_out_win_cnt)
			jpe_note_out_win(job->owner, b->phys, b->size);
	}
	jpe_emit_out_window(dev, NULL, false, b->phys, b->size);
	spin_unlock_irqrestore(&dev->job_lock, flags);
	return JPE_OK;
}

/*
 * Stops whatever the engine is doing, whichever channel asked. The engine
 * busy with no job of ours on the list: nothing is written, JPE_ERR_NO_JOB.
 */
int jpe_hw_cancel(struct jpe_dev *dev)
{
	struct jpe_job *job;
	u16 tag_reg;
	unsigned long flags;
	int ret = JPE_OK;

	spin_lock_irqsave(&dev->job_lock, flags);
	tag_reg = jpe_rd16(dev, JPE_REG_JOB_TAG);
	if ((tag_reg & 0xFF00U) == 0U)
		goto out;

	job = list_first_entry_or_null(&dev->active_jobs, struct jpe_job, node);
	if (!job) {
		ret = JPE_ERR_NO_JOB;
		goto out;
	}

	if (dev->fired_cmdq) {
		/* The queue goes on; only the IP-side interrupt control is hit. */
		jpe_wr16_direct(dev, JPE_REG_IRQ_IP_CLR, 0x0001U);
		goto out;
	}

	/* Direct: end an IMI handshake, clear the running flag, drop the job. */
	if (jpe_rd16(dev, JPE_REG_LOADER_CTL) & 0x4000U) {
		u16 ctrl = jpe_rd16(dev, JPE_REG_CTRL);

		jpe_wr16_direct(dev, JPE_REG_CTRL, (ctrl & ~0x0001U) | 0x00F0U);
	}
	jpe_wr16_direct(dev, JPE_REG_JOB_TAG, tag_reg & 0x00FFU);
	job->dropped = true;
out:
	spin_unlock_irqrestore(&dev->job_lock, flags);
	return ret;
}

/* MCU rows of the encoded picture: 8 pixel rows each in 4:2:2, 16 in 4:2:0. */
static u32 jpe_mcu_rows(const struct jpe_chan *ch)
{
	u32 h = ch->crop_h ? ch->crop_h : ch->height;

	return DIV_ROUND_UP(h, jpe_fmt_is_422(ch->pix_fmt) ? 8U : 16U);
}

u32 jpe_hw_check_chan_status(struct jpe_dev *dev, struct jpe_chan *ch)
{
	struct jpe_job *j;
	u32 ret = 0U;
	unsigned long flags;

	spin_lock_irqsave(&dev->job_lock, flags);
	jpe_retire_finished(dev);

	j = jpe_first_of_chan(&dev->done_jobs, ch);
	if (j) {
		ret = j->dropped ? 4U : 2U;
	} else if (jpe_first_of_chan(&dev->active_jobs, ch)) {
		u16 col = jpe_rd16(dev, JPE_REG_MCU_COL) & 0x01FFU;
		u16 row = jpe_rd16(dev, JPE_REG_MCU_ROW) & 0x01FFU;

		/* Stalled: in the same MCU as at the last look, neither the first nor in the last row. */
		ret = ((col || row) && row != jpe_mcu_rows(ch) &&
		       col == ch->seen_col && row == ch->seen_row) ? 3U : 1U;
		ch->seen_col = col;
		ch->seen_row = row;
		goto out;
	}
	/* No frame of this channel in the engine: the next frame's first look compares with nothing. */
	ch->seen_col = 0U;
	ch->seen_row = 0U;
out:
	spin_unlock_irqrestore(&dev->job_lock, flags);
	return ret;
}

/* The channel's oldest finished job, off the lists. */
struct jpe_job *jpe_hw_take_done_job(struct jpe_dev *dev, struct jpe_chan *ch)
{
	struct jpe_job *j;
	unsigned long flags;

	spin_lock_irqsave(&dev->job_lock, flags);
	jpe_retire_finished(dev);
	j = jpe_first_of_chan(&dev->done_jobs, ch);
	if (j)
		list_del_init(&j->node);
	spin_unlock_irqrestore(&dev->job_lock, flags);
	return j;
}

bool jpe_hw_encoding(struct jpe_dev *dev)
{
	bool busy;
	unsigned long flags;

	spin_lock_irqsave(&dev->job_lock, flags);
	busy = !list_empty(&dev->active_jobs);
	spin_unlock_irqrestore(&dev->job_lock, flags);
	return busy;
}

void jpe_hw_count_jobs(struct jpe_dev *dev, const struct jpe_chan *ch,
		       struct jpe_depth *d)
{
	struct jpe_job *j;
	unsigned long flags;

	spin_lock_irqsave(&dev->job_lock, flags);
	list_for_each_entry(j, &dev->active_jobs, node) {
		d->dev_encoding++;
		d->chan_encoding += (j->owner == ch);
	}
	list_for_each_entry(j, &dev->done_jobs, node) {
		d->dev_done++;
		d->chan_done += (j->owner == ch);
	}
	spin_unlock_irqrestore(&dev->job_lock, flags);
}
