// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * DISP regpath: the channels, the write paths, the queue of batched writes with its marks, and how a queue leaves —
 * to the caller's CMDQ table, or replayed by the CPU when there is none (§5.2, §5.3).
 */
#include <linux/delay.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <mhal/core.h>
#include "regpath.h"

#define CPU_FRAME_MS	16

struct disp_ch rp_ch[RP_CHANNELS] = {
	{ .id = 0, .cmdq = true }, { .id = 1, .cmdq = true }, { .id = 2, .cmdq = true },
};
static unsigned rp_open_mask;	/* the shadow is taken in when the first channel opens */

static void __iomem *riu_at(u32 reg)
{
	return (void __iomem *)(MHAL_RIU_VIRT_BASE + ((reg & ~1u) << 1) + (reg & 1));
}

/* ---- the channels ---- */

struct disp_ch *disp_ch(unsigned id)
{
	return id < RP_CHANNELS && rp_ch[id].open ? &rp_ch[id] : NULL;
}

int disp_ch_open(unsigned id)
{
	struct disp_ch *ch;

	if (id >= RP_CHANNELS) {
		rp_err("no channel %u", id);
		return DISP_CFGERR;
	}
	ch = &rp_ch[id];
	if (!(rp_open_mask & BIT(id))) {
		if (!rp_open_mask)
			rp_shadow_fill();
		mutex_init(&ch->lock);
		rp_open_mask |= BIT(id);
	}
	ch->open = true;
	return DISP_OK;
}

/* a closed channel drops its table, its batch and its counts; its access mode stays */
int disp_ch_close(unsigned id)
{
	struct disp_ch *ch;

	if (id >= RP_CHANNELS || !(rp_open_mask & BIT(id)))
		return DISP_OK;
	ch = &rp_ch[id];
	ch->open = false;
	mutex_destroy(&ch->lock);
	ch->cq = NULL;
	ch->nq = ch->nmarks = 0;
	ch->overflow = false;
	ch->flips = ch->waitdones = ch->syncs = 0;
	ch->sync_on = false;
	rp_open_mask &= ~BIT(id);
	return DISP_OK;
}

bool disp_ch_is_cmdq(const struct disp_ch *ch)
{
	return ch && ch->cmdq;
}

void disp_ch_unmask(struct disp_ch *ch)
{
	if (ch)
		disp_w16_now(DISP_REG(ch->id ? 0x1160 : 0x1150, 0x41), 0xfffd, 0xffff);
}

/* ---- register writes ---- */

void rp_riu16(u32 reg, u16 val, u16 mask)
{
	void __iomem *p = riu_at(reg);

	writew(mask == 0xFFFF ? val : (readw(p) & ~mask) | (val & mask), p);	/* a full word is not read first */
}

void rp_riu8(u32 reg, u8 val, u8 mask)
{
	void __iomem *p = riu_at(reg);

	writeb((readb(p) & ~mask) | (val & mask), p);
}

u16 disp_r16(u32 reg)
{
	return readw(riu_at(reg));
}

void disp_w16_now(u32 reg, u16 val, u16 mask)
{
	rp_shadow_note16(reg, val, mask);
	rp_riu16(reg, val, mask);
}

void disp_w16_raw(u32 reg, u16 val, u16 mask)
{
	rp_riu16(reg, val, mask);
}

void disp_w8_raw(u32 reg, u8 val, u8 mask)
{
	rp_riu8(reg, val, mask);
}

void rp_queue_add(struct disp_ch *ch, u32 reg, u16 val, u16 mask)
{
	mutex_lock(&ch->lock);
	if (ch->nq < RP_QUEUE) {
		struct cq_reg_masked *e = &ch->q[ch->nq++];

		e->addr = reg;
		e->value = val;
		e->mask = mask;
	} else {
		ch->overflow = true;
		rp_err("channel %u: batch full", ch->id);
	}
	mutex_unlock(&ch->lock);
}

void disp_w16(struct disp_ch *ch, u32 reg, u16 val, u16 mask)
{
	if (!ch || !ch->cmdq) {
		disp_w16_now(reg, val, mask);
		return;
	}
	rp_shadow_note16(reg, val, mask);
	rp_queue_add(ch, reg, val, mask);
}

void disp_w8(struct disp_ch *ch, u32 reg, u8 val, u8 mask)
{
	rp_shadow_note8(reg, val, mask);
	if (!ch || !ch->cmdq) {
		rp_riu8(reg, val, mask);
		return;
	}
	/* a byte goes to the queue as its half of the word */
	if (reg & 1)
		rp_queue_add(ch, reg & ~1u, (u16)val << 8, (u16)mask << 8);
	else
		rp_queue_add(ch, reg, val, mask);
}

/* ---- the CMDQ engine through the caller's table ---- */

/* a table without its status slot takes no writes */
static void cq_send(struct cq_iface *cq, struct cq_reg_masked *e, u32 n)
{
	u32 st;

	if (!cq->read_status) {
		rp_err("CMDQ table without a status read, %u writes dropped", n);
		return;
	}
	while (!cq->check_avail(cq, n + 10)) {
		cq->read_status(cq, &st);
		if (st & 0x1700) {
			rp_err("CMDQ status %#x, engine reset", st);
			cq->reset_eng(cq);
		}
	}
	cq->write_mask_multi(cq, e, n);
}

void disp_w16_cmdq_now(struct disp_ch *ch, u32 reg, u16 val, u16 mask)
{
	struct cq_reg_masked e = { .addr = reg, .value = val, .mask = mask };

	if (ch && ch->cq)
		cq_send(ch->cq, &e, 1);
	else
		rp_riu16(reg, val, mask);
}

/* the CPU polls itself: the register's masked bits equal (eq) or differ from val's, looked at within ns, in at most
 * about CPU_POLL_LOOKS steps */
#define CPU_POLL_LOOKS	100

static bool cpu_poll(u32 reg, u16 val, u16 mask, u32 ns, bool eq)
{
	u32 limit = ns / 1000, step = max(limit / CPU_POLL_LOOKS, 1u), waited;

	for (waited = 0; ((disp_r16(reg) & mask) == (val & mask)) != eq; waited += step) {
		if (waited >= limit)
			return false;
		usleep_range(step, step);
	}
	return true;
}

/* the engine answers 0 when it took the poll; ns 0 is a poll without a time limit. A table that cannot poll
 * leaves the poll to the CPU. */
static bool cq_poll(struct cq_iface *cq, u32 reg, u16 val, u16 mask, u32 ns, bool eq)
{
	int r;

	if (!cq || !cq->poll_bits)
		return cpu_poll(reg, val, mask, ns, eq);
	r = ns ? cq->poll_by_time(cq, reg, val, mask, eq, ns) : cq->poll_bits(cq, reg, val, mask, eq);
	if (r)
		rp_err("CMDQ refused a poll of %06x", reg);
	return !r;
}

int disp_poll(struct disp_ch *ch, u32 reg, u16 val, u16 mask, u32 ns, bool eq)
{
	return ch && cq_poll(ch->cq, reg, val, mask, ns, eq);
}

void disp_delay(struct disp_ch *ch, u32 us)
{
	if (ch && ch->cmdq && ch->cq && ch->cq->cmd_delay)
		ch->cq->cmd_delay(ch->cq, us * 1000);
}

void disp_wait_event(struct disp_ch *ch)
{
	if (ch && ch->cmdq && ch->cq && ch->cq->add_wait)
		ch->cq->add_wait(ch->cq, ch->id ? 0x20 : 0x1f);
}

/* in CMDQ mode a mark joins the batch before its next write; in CPU mode a delay sleeps and a poll waits at once */
static void mark(struct disp_ch *ch, const struct rp_mark *m)
{
	if (!ch)
		return;
	if (!ch->cmdq) {
		if (m->kind == RP_DELAY)
			msleep(m->time);
		else if (m->kind == RP_POLL)
			cpu_poll(m->reg, m->val, m->mask, m->time, m->eq);
		return;
	}
	mutex_lock(&ch->lock);
	if (ch->nmarks < RP_MARKS) {
		ch->marks[ch->nmarks] = *m;
		ch->marks[ch->nmarks++].before = ch->nq;
	} else {
		ch->overflow = true;
		rp_err("channel %u: marks full", ch->id);
	}
	mutex_unlock(&ch->lock);
}

void disp_mark_delay(struct disp_ch *ch, u32 units)
{
	mark(ch, &(struct rp_mark){ .kind = RP_DELAY, .time = units });
}

void disp_mark_poll(struct disp_ch *ch, u32 reg, u16 val, u16 mask, u32 ns, bool eq)
{
	mark(ch, &(struct rp_mark){ .kind = RP_POLL, .reg = reg, .val = val, .mask = mask, .time = ns, .eq = eq });
}

void disp_mark_frame(struct disp_ch *ch)
{
	mark(ch, &(struct rp_mark){ .kind = RP_FRAME });
}

/* a batched mark when the batch is replayed by the CPU, or sent to the engine */
static bool do_cpu_mark(const struct rp_mark *m)
{
	if (m->kind == RP_POLL)
		return cpu_poll(m->reg, m->val, m->mask, m->time, m->eq);
	msleep(m->kind == RP_DELAY ? m->time : CPU_FRAME_MS);
	return true;
}

static bool do_mark(struct disp_ch *ch, const struct rp_mark *m)
{
	if (m->kind == RP_POLL)
		return cq_poll(ch->cq, m->reg, m->val, m->mask, m->time, m->eq);
	if (m->kind == RP_DELAY)
		disp_delay(ch, m->time);
	else
		disp_wait_event(ch);
	return true;
}

static void clear_batch(struct disp_ch *ch)
{
	ch->nq = ch->nmarks = 0;
	ch->overflow = false;
}

void rp_queue_discard(struct disp_ch *ch)
{
	mutex_lock(&ch->lock);
	clear_batch(ch);
	mutex_unlock(&ch->lock);
}

int disp_kick(struct disp_ch *ch)
{
	u32 done = 0, i, k;
	int ret = DISP_CFGERR;

	if (!ch)
		return DISP_CFGERR;
	mutex_lock(&ch->lock);
	if (ch->overflow)
		goto clear;
	if (!ch->nq)
		goto sent;
	if (ch->cmdq && ch->cq && ch->cq->write_mask_multi) {
		for (k = 0; k <= ch->nmarks; k++) {
			u32 upto = k < ch->nmarks ? ch->marks[k].before : ch->nq;

			if (upto > done) {
				cq_send(ch->cq, &ch->q[done], upto - done);
				done = upto;
			}
			if (k < ch->nmarks && !do_mark(ch, &ch->marks[k]))
				goto clear;
		}
	} else {
		for (i = 0, k = 0; i <= ch->nq; i++) {
			while (k < ch->nmarks && ch->marks[k].before == i)
				if (!do_cpu_mark(&ch->marks[k++]))
					goto clear;
			if (i < ch->nq)
				rp_riu16(ch->q[i].addr, ch->q[i].value, ch->q[i].mask);
		}
	}
sent:
	ret = DISP_OK;
clear:
	clear_batch(ch);
	mutex_unlock(&ch->lock);
	return ret;
}

/* §5.3: wait n frames */
void disp_frames(struct disp_ch *ch, unsigned n)
{
	unsigned i;

	if (!ch)
		return;
	if (!ch->cmdq) {
		msleep(CPU_FRAME_MS * n);
		return;
	}
	for (i = 0; i < n; i++) {
		disp_mark_frame(ch);
		disp_w16(ch, DISP_REG(ch->id ? 0x1160 : 0x1150, 0x40), 0xffff, 0xffff);
	}
}
