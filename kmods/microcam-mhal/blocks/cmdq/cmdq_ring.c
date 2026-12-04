// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * CMDQ pool allocator, ID allocator, ring-buffer command queueing, direct mode,
 * host/slave control, and early-run lifecycle for the YIZHAN 4K microscope
 * camera (SigmaStar SSC8836 / Mercury6).
 *
 * Specification: docs/firmware/components/mhal-scl-jpe-cmdq.md §2.2–§2.11.
 */
#include <linux/ktime.h>
#include <linux/delay.h>
#include <linux/export.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <microcam_linux.h>

#include <mhal/core.h>
#include "cmdq_priv.h"

struct cq_engine cq_engines[CQ_ENGINE_COUNT];
struct cq_iface cq_hw_ifaces[CQ_ENGINE_COUNT];
u32 cq_early_mask;
u32 cq_dbg_level;

static DEFINE_MUTEX(cq_pool_lock);
static DEFINE_MUTEX(cq_id_lock);
static LIST_HEAD(cq_pool_list);
static bool cq_pool_ready;
static bool cq_ifaces_ready;
static bool cq_early_setup_done;
static u32 cq_id_bitmap;

bool cq_pool_is_ready(void)
{
	return cq_pool_ready;
}

/* ---- Pool allocator (best-fit split and adjacent-block merge) ---- */

static struct cq_pool_chunk *cq_pool_alloc(u32 owner_id, u32 req_size, u16 align)
{
	struct cq_pool_chunk *pos, *best = NULL;
	u32 aligned_sz;

	if (!req_size || !align)
		return NULL;

	aligned_sz = ((req_size + align - 1U) / align) * align;

	list_for_each_entry(pos, &cq_pool_list, node) {
		if (pos->owner_id >= 0 || pos->size < aligned_sz)
			continue;
		if (!best || pos->size < best->size)
			best = pos;
	}
	if (!best)
		return NULL;

	if (best->size > aligned_sz) {
		struct cq_pool_chunk *tail = kzalloc(sizeof(*tail), GFP_KERNEL);

		if (!tail)
			return NULL;
		tail->miu_addr = best->miu_addr + aligned_sz;
		tail->virt_addr = best->virt_addr + aligned_sz;
		tail->size = best->size - aligned_sz;
		tail->owner_id = -1;
		best->size = aligned_sz;
		list_add(&tail->node, &best->node);
	}

	best->owner_id = (s32)owner_id;
	return best;
}

static void cq_pool_release(u32 owner_id)
{
	struct cq_pool_chunk *pos, *target = NULL;

	list_for_each_entry(pos, &cq_pool_list, node) {
		if (pos->owner_id == (s32)owner_id) {
			target = pos;
			break;
		}
	}
	if (!target)
		return;

	target->owner_id = -1;

	/* Coalesce with the following free chunk if contiguous. */
	if (target->node.next != &cq_pool_list) {
		struct cq_pool_chunk *nxt = list_entry(target->node.next,
						       struct cq_pool_chunk,
						       node);
		if (nxt->owner_id < 0 &&
		    target->miu_addr + target->size == nxt->miu_addr) {
			target->size += nxt->size;
			list_del(&nxt->node);
			kfree(nxt);
		}
	}

	/* Coalesce with the preceding free chunk if contiguous. */
	if (target->node.prev != &cq_pool_list) {
		struct cq_pool_chunk *prv = list_entry(target->node.prev,
						       struct cq_pool_chunk,
						       node);
		if (prv->owner_id < 0 &&
		    prv->miu_addr + prv->size == target->miu_addr) {
			prv->size += target->size;
			list_del(&target->node);
			kfree(target);
		}
	}
}

/* ---- Ring buffer primitives ---- */

static u8 *cq_ring_miu_to_va(const struct cq_engine *eng, u32 miu)
{
	return eng->buf_va + (miu - eng->start_miu);
}

static void cq_ring_tally(struct cq_cmd_stats *st, u8 op)
{
	switch (op) {
	case CQ_OP_NULL:
		st->cnt_null++;
		break;
	case CQ_OP_WRITE:
		st->cnt_write++;
		break;
	case CQ_OP_WAIT:
		st->cnt_wait++;
		break;
	case CQ_OP_POLL_EQ:
		st->cnt_polleq++;
		break;
	case CQ_OP_POLL_NEQ:
		st->cnt_pollneq++;
		break;
	default:
		st->cnt_invalid++;
		break;
	}
}

/* One command at the write pointer, counted in the engine's statistics by its opcode; the pointer wraps past the end. */
static void cq_ring_push_cmd(struct cq_engine *eng, u8 op, u32 riu_addr,
			     u16 val, u16 mask_field)
{
	u8 *slot = cq_ring_miu_to_va(eng, eng->write_miu);

	if (op == CQ_OP_NULL)
		cq_encode_null(slot);
	else
		cq_encode_cmd(slot, op, riu_addr, val, mask_field);
	cq_dbg(CQ_DBG_SETUP, "engine %u queues %08x %08x at 0x%08x\n", eng->id,
	       *(u32 *)(slot + 4), *(u32 *)slot, eng->write_miu);
	cq_ring_tally(&eng->stats, op);
	eng->write_miu += 8U;
	if (eng->write_miu > eng->end_miu + 8U) {
		cq_dbg(CQ_DBG_WRAP, "engine %u write pointer back to the ring start\n", eng->id);
		eng->write_miu = eng->start_miu;
	}
	eng->pending_cmds++;
}

static void cq_ring_push_null(struct cq_engine *eng)
{
	cq_ring_push_cmd(eng, CQ_OP_NULL, 0U, 0U, 0U);
}

/* Free command slots between the write pointer and the engine's read pointer; 0 when that pointer is off the ring. */
static u32 cq_ring_free(struct cq_engine *eng)
{
	u32 rd_miu = eng->start_miu;

	if (!eng->capacity)
		return 0;
	if (eng->kicked) {
		rd_miu = cq_hw_latch_read_ptr(eng->bank, eng->start_miu);
		cq_dbg(CQ_DBG_SETUP, "engine %u read pointer 0x%08x\n", eng->id, rd_miu);
	}
	if (rd_miu < eng->start_miu || rd_miu > eng->end_miu) {
		pr_warn("mhal-cmdq: engine %u read pointer 0x%08x off the ring 0x%08x-0x%08x\n",
			eng->id, rd_miu, eng->start_miu, eng->end_miu);
		return 0;
	}

	if (rd_miu == eng->write_miu)
		return eng->capacity;
	if (rd_miu > eng->write_miu)
		return (rd_miu - eng->write_miu) >> 3;
	return eng->capacity - 1U - ((eng->write_miu - rd_miu) >> 3);
}

/* The free slots when they hold n commands rounded up to whole 16-byte lines, else 0. */
static u32 cq_ring_room(struct cq_engine *eng, u32 n)
{
	u32 avail = cq_ring_free(eng);

	return avail >= n + (n & 1U) ? avail : 0;
}

/*
 * The 16-byte line at which the engine stopped, read through its debug port, then the command decoded; a stuck ring
 * shows it.
 */
static void cq_ring_show_stuck(struct cq_engine *eng)
{
	pr_warn("mhal-cmdq: engine %u ring s=0x%08x e=0x%08x w=0x%08x r=0x%08x, %u queued, kicked %u\n",
		eng->id, eng->start_miu, eng->end_miu, eng->write_miu,
		cq_hw_latch_read_ptr(eng->bank, eng->start_miu),
		eng->pending_cmds, eng->kicked);
	cq_proc_dump_stuck_cmd(eng);
}

/* Room for n commands, waiting CQ_BUF_WAIT_TRIES times 10 ms for the engine to read; 0 when it never comes. */
static u32 cq_ring_wait_room(struct cq_engine *eng, u32 n)
{
	u32 avail = cq_ring_room(eng, n);
	u32 tries = CQ_BUF_WAIT_TRIES;

	while (!avail) {
		msleep(10);
		if (!--tries) {
			pr_warn("mhal-cmdq: engine %u no room for %u commands\n",
				eng->id, n);
			cq_ring_show_stuck(eng);
			dump_stack();
			return 0;
		}
		avail = cq_ring_room(eng, n);
	}
	return avail;
}

/* One command under the engine's lock, once the ring has room for it. */
static s32 cq_ring_put(struct cq_engine *eng, u8 op, u32 riu_addr,
		       u16 val, u16 mask_field)
{
	s32 ret = 0;

	mutex_lock(&eng->lock);
	if (cq_ring_wait_room(eng, 1U))
		cq_ring_push_cmd(eng, op, riu_addr, val, mask_field);
	else
		ret = -1;
	mutex_unlock(&eng->lock);
	return ret;
}

/* A register write; a full ring also shows where the engine stopped. */
static s32 cq_ring_put_write(struct cq_engine *eng, u32 riu_addr, u16 val,
			     u16 mask_field)
{
	if (!cq_ring_put(eng, CQ_OP_WRITE, riu_addr, val, mask_field))
		return 0;
	cq_proc_dump_stuck_cmd(eng);
	return -1;
}

/* How many of a list's left writes go in now: the slots free past a reserve of four, none when the ring is full. */
static u32 cq_ring_batch(struct cq_engine *eng, u32 left)
{
	u32 avail = cq_ring_room(eng, 1U);

	return avail > 4U ? min(avail - 4U, left) : 0U;
}

static void cq_ring_record_kick(struct cq_engine *eng, u32 start_miu,
				u32 end_miu, u32 ncmds)
{
	struct cq_kick_record *rec = &eng->hist[eng->hist_head];
	struct timespec64 now;

	rec->start_miu = start_miu;
	rec->end_miu = end_miu;
	rec->cmd_cnt = ncmds;
	ktime_get_raw_ts64(&now);
	rec->at = (struct cq_mono_time){ now.tv_sec, now.tv_nsec };
	eng->hist_head = (eng->hist_head + 1U) % CQ_HISTORY_DEPTH;
}

/* ---- Hardware interface table callbacks (23 slots) ---- */

/* A direct engine has no ring: a call that needs one does nothing; dbglvl's events bit names it. */
static bool cq_ring_is_direct(const struct cq_engine *eng, const char *call)
{
	if (!eng->force_riu)
		return false;
	cq_dbg(CQ_DBG_EVENTS, "engine %u is direct, %s does nothing\n", eng->id, call);
	return true;
}

static struct cq_engine *cq_get_hw_eng(struct cq_iface *ifc)
{
	if (!ifc || ifc->type != CQ_TYPE_HW)
		return NULL;
	return ifc->ctx;
}

static s32 cq_op_check_avail(struct cq_iface *ifc, u32 ncmds)
{
	struct cq_engine *eng = cq_get_hw_eng(ifc);

	if (!eng)
		return 0;
	if (cq_ring_is_direct(eng, "CheckBufAvailable"))
		return (s32)ncmds;
	return (s32)cq_ring_wait_room(eng, ncmds);
}

static s32 cq_op_write_dummy(struct cq_iface *ifc, u16 val)
{
	struct cq_engine *eng = cq_get_hw_eng(ifc);

	if (!eng)
		return -1;
	if (eng->force_riu) {
		cq_hw_wr16_pair(eng->bank, 0x78U, val);
		return 0;
	}
	return cq_ring_put(eng, CQ_OP_WRITE, cq_bank_reg_addr(eng->bank, 0x78U),
			   val, 0xFFFFU);
}

static s32 cq_op_read_dummy(struct cq_iface *ifc, u16 *out)
{
	struct cq_engine *eng = cq_get_hw_eng(ifc);

	if (!eng || !out)
		return -1;
	*out = cq_hw_rd16(eng->bank, 0x78U);
	return 0;
}

static s32 cq_op_write_mask(struct cq_iface *ifc, u32 addr, u16 val, u16 mask)
{
	struct cq_engine *eng;

	if (!ifc)
		return -1;
	if (ifc->type == CQ_TYPE_SCRIPT)
		return cq_script_write_inline(ifc, addr, val, mask, false);

	eng = ifc->ctx;
	if (!eng)
		return -1;
	if (eng->force_riu) {
		cq_hw_riu_rmw16(addr, val, mask);
		return 0;
	}
	return cq_ring_put_write(eng, addr, val,
				 mask == 0xFFFFU ? 0xFFFFU : (u16)~mask);
}

static u32 cq_op_write_mask_multi(struct cq_iface *ifc,
				  struct cq_reg_masked *items, u16 count)
{
	struct cq_engine *eng = cq_get_hw_eng(ifc);
	u32 done = 0, n;

	if (!eng || !items)
		return 0;
	if (eng->force_riu) {
		for (; done < count; done++)
			cq_hw_riu_rmw16(items[done].addr, items[done].value,
					items[done].mask);
		return 0;
	}
	mutex_lock(&eng->lock);
	while (done < count && (n = cq_ring_batch(eng, count - done)))
		for (; n; n--, done++)
			cq_ring_push_cmd(eng, CQ_OP_WRITE, items[done].addr,
					 items[done].value,
					 (u16)~items[done].mask);
	mutex_unlock(&eng->lock);
	if (done < count)
		pr_warn("mhal-cmdq: engine %u ring full after %u of %u writes\n",
			eng->id, done, count);
	return done;
}

static s32 cq_op_write_reg(struct cq_iface *ifc, u32 addr, u16 val)
{
	struct cq_engine *eng;

	if (!ifc)
		return -1;
	if (ifc->type == CQ_TYPE_SCRIPT)
		return cq_script_write_inline(ifc, addr, val, 0xFFFFU, true);

	eng = ifc->ctx;
	if (!eng)
		return -1;
	if (eng->force_riu) {
		cq_hw_riu_wr16(addr, val);
		return 0;
	}
	return cq_ring_put_write(eng, addr, val, 0xFFFFU);
}

static u32 cq_op_write_multi(struct cq_iface *ifc,
			     struct cq_reg_pair *items, u16 count)
{
	struct cq_engine *eng = cq_get_hw_eng(ifc);
	u32 done = 0, n;

	if (!eng || !items)
		return 0;
	if (eng->force_riu) {
		for (; done < count; done++)
			cq_hw_riu_wr16(items[done].addr, (u16)items[done].value);
		return 0;
	}
	mutex_lock(&eng->lock);
	while (done < count && (n = cq_ring_batch(eng, count - done)))
		for (; n; n--, done++)
			cq_ring_push_cmd(eng, CQ_OP_WRITE, items[done].addr,
					 (u16)items[done].value, 0x0000U);
	mutex_unlock(&eng->lock);
	if (done < count)
		pr_warn("mhal-cmdq: engine %u ring full after %u of %u writes\n",
			eng->id, done, count);
	return done;
}

static s32 cq_op_poll_bits(struct cq_iface *ifc, u32 addr, u16 val,
			   u16 mask, u8 eq)
{
	struct cq_engine *eng;

	if (!ifc)
		return -1;
	if (ifc->type == CQ_TYPE_SCRIPT)
		return cq_script_poll_inline(ifc, addr, val, mask, eq);

	eng = ifc->ctx;
	if (!eng)
		return -1;
	if (cq_ring_is_direct(eng, "a poll"))
		return 0;
	return cq_ring_put(eng, eq ? CQ_OP_POLL_EQ : CQ_OP_POLL_NEQ, addr, val,
			   (u16)~mask);
}

/* Four writes of the bits to the trigger-clear register, under one lock once all four have room. */
static s32 cq_ring_clear_trigger(struct cq_engine *eng, u16 bits)
{
	u32 clr_addr = cq_bank_reg_addr(eng->bank, 0x54U);
	s32 ret = 0;
	int k;

	mutex_lock(&eng->lock);
	if (cq_ring_wait_room(eng, 4U)) {
		for (k = 0; k < 4; k++)
			cq_ring_push_cmd(eng, CQ_OP_WRITE, clr_addr, bits, 0x0000U);
	} else {
		ret = -1;
	}
	mutex_unlock(&eng->lock);
	return ret;
}

static s32 cq_op_add_wait(struct cq_iface *ifc, u32 event)
{
	struct cq_engine *eng;
	u16 bits;

	if (!ifc)
		return -1;
	if (ifc->type == CQ_TYPE_SCRIPT)
		return cq_script_wait_inline(ifc, event);

	eng = ifc->ctx;
	if (!eng)
		return -1;
	if (eng->force_riu)
		return 0;

	bits = cq_trig_event_bits((u8)event);
	if (cq_ring_put(eng, CQ_OP_WAIT, 0U, 0U, (u16)~bits))
		return -1;
	cq_ring_clear_trigger(eng, bits);
	return 0;
}

static s32 cq_op_abort_buf(struct cq_iface *ifc)
{
	struct cq_engine *eng;

	if (!ifc)
		return -1;
	if (ifc->type == CQ_TYPE_SCRIPT)
		return cq_script_abort_buf(ifc);

	eng = ifc->ctx;
	if (!eng)
		return -1;
	if (cq_ring_is_direct(eng, "AbortBuf"))
		return 0;

	mutex_lock(&eng->lock);
	eng->write_miu = eng->fire_miu;
	eng->pending_cmds = 0;
	mutex_unlock(&eng->lock);
	return 0;
}

static s32 cq_op_reset_eng(struct cq_iface *ifc)
{
	struct cq_engine *eng = cq_get_hw_eng(ifc);

	if (!eng)
		return -1;

	mutex_lock(&eng->lock);
	eng->write_miu = eng->start_miu;
	eng->fire_miu = eng->start_miu;
	eng->prev_fire_miu = eng->start_miu;
	eng->pending_cmds = 0;
	eng->kicked = 0;
	cq_hw_soft_reset(eng->bank);
	mutex_unlock(&eng->lock);
	return 0;
}

static s32 cq_op_read_status(struct cq_iface *ifc, u32 *out)
{
	struct cq_engine *eng = cq_get_hw_eng(ifc);
	u16 raw;

	if (!eng || !out)
		return -1;
	mutex_lock(&eng->lock);
	raw = cq_hw_rd16(eng->bank, 0x45U);
	mutex_unlock(&eng->lock);
	*out = cq_hw_decode_status(eng->bank, raw);
	return 0;
}

/*
 * Hands the queued commands to the engine, its lock held: a NULL pads them to a 16-byte line, then an error the engine
 * still holds refuses the kick (status_reg 0x44 is read again before it counts, 0x45 once); the pad stays queued then.
 */
s32 cq_ring_fire(struct cq_engine *eng, u8 status_reg, bool whole_flush)
{
	u32 cnt, st;

	if (eng->write_miu & 0x0FU) {
		if (!cq_ring_free(eng)) {
			pr_warn("mhal-cmdq: engine %u no room for the pad\n", eng->id);
			return -1;
		}
		cq_ring_push_null(eng);
	}

	st = cq_hw_decode_status(eng->bank, cq_hw_rd16(eng->bank, status_reg));
	if ((st & CQ_ERR_MASK_ALL) && status_reg == 0x44U)
		st = cq_hw_decode_status(eng->bank, cq_hw_rd16(eng->bank, 0x44U));
	if (st & CQ_ERR_MASK_ALL) {
		pr_warn("mhal-cmdq: engine %u kick refused, error 0x%04x\n",
			eng->id, st);
		return -1;
	}

	cnt = eng->pending_cmds;
	cq_ring_record_kick(eng, eng->fire_miu, eng->write_miu, cnt);
	eng->prev_fire_miu = eng->fire_miu;
	eng->fire_miu = eng->write_miu;
	eng->pending_cmds = 0;
	eng->kicked = 1;

	if (whole_flush)
		mhal_mem_flush(eng->buf_va, eng->buf_size);
	else
		mc_miu_flush();

	cq_hw_set_write_and_kick(eng->bank, eng->fire_miu);
	return (s32)cnt;
}

static s32 cq_do_kick(struct cq_engine *eng, u8 status_reg, bool whole_flush)
{
	s32 ret;

	mutex_lock(&eng->lock);
	ret = cq_ring_fire(eng, status_reg, whole_flush);
	mutex_unlock(&eng->lock);
	return ret;
}

static s32 cq_op_kick_off(struct cq_iface *ifc)
{
	struct cq_engine *eng = cq_get_hw_eng(ifc);

	if (!eng)
		return -1;
	if (cq_ring_is_direct(eng, "KickOff"))
		return 0;
	return cq_do_kick(eng, 0x44U, false);
}

static s32 cq_op_clear_trigger(struct cq_iface *ifc)
{
	struct cq_engine *eng = cq_get_hw_eng(ifc);

	if (!eng)
		return -1;
	if (eng->force_riu)
		return 0;
	return cq_ring_clear_trigger(eng, 0xFFFFU);
}

static s32 cq_op_is_idle(struct cq_iface *ifc, u8 *out)
{
	struct cq_engine *eng = cq_get_hw_eng(ifc);
	u16 raw;

	if (!eng || !out)
		return -1;
	if (cq_ring_is_direct(eng, "IsIdle")) {
		*out = 1;
		return 0;
	}
	mutex_lock(&eng->lock);
	raw = cq_hw_rd16(eng->bank, 0x45U);
	mutex_unlock(&eng->lock);
	*out = (raw & 0x0800U) ? 1 : 0;
	return 0;
}

static s32 cq_op_kick_by_tag(struct cq_iface *ifc, u16 tag)
{
	struct cq_engine *eng = cq_get_hw_eng(ifc);

	if (!eng)
		return -1;
	if (cq_ring_is_direct(eng, "KickOffByTag"))
		return 0;
	pr_warn("mhal-cmdq: tag abort unsupported (tag 0x%04x)\n", tag);
	return cq_do_kick(eng, 0x45U, true);
}

/*
 * A wait of ns in the ring: the engine's timer counts it down with its interrupts masked, the ring polls the timer's
 * done bit, then the timer and its interrupt are cleared and the mask the engine had is put back.
 */
static s32 cq_op_cmd_delay(struct cq_iface *ifc, u32 ns)
{
	struct cq_engine *eng = cq_get_hw_eng(ifc);
	u32 base = 1U, amt = 1U;
	u16 b, saved_mask;

	if (!eng)
		return -1;
	if (cq_ring_is_direct(eng, "CmdDelay"))
		return 0;

	b = eng->bank;
	cq_hw_calc_timeout(ns, eng->clk_mhz, &base, &amt);
	cq_dbg(CQ_DBG_EVENTS, "engine %u waits %u ns (count %u, base %u)\n", eng->id, ns, amt, base);
	saved_mask = cq_hw_rd16(b, 0x47U);

	cq_ring_put_write(eng, cq_bank_reg_addr(b, 0x47U), 0xFFFFU, 0xFFFFU);
	cq_ring_put_write(eng, cq_bank_reg_addr(b, 0x28U), (u16)amt, 0xFFFFU);
	cq_ring_put_write(eng, cq_bank_reg_addr(b, 0x29U),
			  (u16)((base << 8) | 0x0080U | ((amt >> 16) & 0x0FU)),
			  0xFFFFU);
	cq_ring_put(eng, CQ_OP_NULL, 0U, 0U, 0U);
	cq_ring_put(eng, CQ_OP_POLL_EQ, cq_bank_reg_addr(b, 0x01U), 0xFFFFU,
		    0x0000U);
	cq_ring_put_write(eng, cq_bank_reg_addr(b, 0x28U), 0x0000U, 0xFFFFU);
	cq_ring_put_write(eng, cq_bank_reg_addr(b, 0x29U), 0xFF07U, 0xFFFFU);
	cq_ring_put_write(eng, cq_bank_reg_addr(b, 0x48U), 0xFFFFU, 0xFFFFU);
	cq_ring_put_write(eng, cq_bank_reg_addr(b, 0x47U), saved_mask, 0xFFFFU);
	return 0;
}

static u32 cq_op_cur_cmd_cnt(struct cq_iface *ifc)
{
	struct cq_engine *eng = cq_get_hw_eng(ifc);

	if (!eng || eng->force_riu)
		return 0;
	return eng->pending_cmds;
}

static s32 cq_op_poll_by_time(struct cq_iface *ifc, u32 addr, u16 val,
			      u16 mask, u8 eq, u32 ns)
{
	struct cq_engine *eng = cq_get_hw_eng(ifc);
	u32 base = 1U, amt = 1U;
	u16 b;

	if (!eng)
		return -1;
	if (cq_ring_is_direct(eng, "a timed poll"))
		return 0;

	b = eng->bank;
	cq_hw_calc_timeout(ns, eng->clk_mhz, &base, &amt);

	cq_ring_put_write(eng, cq_bank_reg_addr(b, 0x28U), (u16)amt, 0xFFFFU);
	cq_ring_put_write(eng, cq_bank_reg_addr(b, 0x29U),
			  (u16)((base << 8) | ((amt >> 16) & 0x0FU)), 0xFFFFU);
	if (cq_ring_put(eng, eq ? CQ_OP_POLL_EQ : CQ_OP_POLL_NEQ, addr, val,
			(u16)~mask))
		return -1;
	cq_ring_put_write(eng, cq_bank_reg_addr(b, 0x28U), 0x0000U, 0xFFFFU);
	cq_ring_put_write(eng, cq_bank_reg_addr(b, 0x29U), 0xFF07U, 0xFFFFU);
	return 0;
}

static s32 cq_op_app_dummy_addr(struct cq_iface *ifc)
{
	struct cq_engine *eng = cq_get_hw_eng(ifc);

	if (!eng)
		return -1;
	return (s32)cq_bank_reg_addr(eng->bank, 0x77U);
}

static s32 cq_op_set_weight(struct cq_iface *ifc, u32 weight)
{
	struct cq_engine *eng = cq_get_hw_eng(ifc);

	if (!eng)
		return -1;
	cq_hw_set_weight(eng->id, weight);
	return 0;
}

static s32 cq_op_reg_isr_cb(struct cq_iface *ifc, cq_err_isr_fn cb)
{
	struct cq_engine *eng = cq_get_hw_eng(ifc);

	if (!eng)
		return -1;
	eng->err_cb = cb;
	return 0;
}

static s32 cq_op_del_isr_cb(struct cq_iface *ifc)
{
	struct cq_engine *eng = cq_get_hw_eng(ifc);

	if (!eng)
		return -1;
	eng->err_cb = NULL;
	return 0;
}

void cq_ring_init_hw_iface(struct cq_iface *ifc)
{
	memset(ifc, 0, sizeof(*ifc));
	ifc->check_avail = cq_op_check_avail;
	ifc->write_dummy = cq_op_write_dummy;
	ifc->read_dummy = cq_op_read_dummy;
	ifc->write_mask = cq_op_write_mask;
	ifc->write_mask_multi = cq_op_write_mask_multi;
	ifc->write_reg = cq_op_write_reg;
	ifc->write_multi = cq_op_write_multi;
	ifc->poll_bits = cq_op_poll_bits;
	ifc->add_wait = cq_op_add_wait;
	ifc->abort_buf = cq_op_abort_buf;
	ifc->reset_eng = cq_op_reset_eng;
	ifc->read_status = cq_op_read_status;
	ifc->kick_off = cq_op_kick_off;
	ifc->clear_trigger = cq_op_clear_trigger;
	ifc->is_idle = cq_op_is_idle;
	ifc->kick_by_tag = cq_op_kick_by_tag;
	ifc->cmd_delay = cq_op_cmd_delay;
	ifc->cur_cmd_cnt = cq_op_cur_cmd_cnt;
	ifc->poll_by_time = cq_op_poll_by_time;
	ifc->app_dummy_addr = cq_op_app_dummy_addr;
	ifc->set_weight = cq_op_set_weight;
	ifc->type = CQ_TYPE_HW;
	ifc->reg_isr_cb = cq_op_reg_isr_cb;
	ifc->del_isr_cb = cq_op_del_isr_cb;
}

static void cq_ensure_tables_and_proc(void)
{
	u32 i;

	if (!cq_ifaces_ready) {
		for (i = 0; i < CQ_ENGINE_COUNT; i++) {
			cq_engines[i].id = i;
			cq_engines[i].bank = cq_hw_bank(i);
			mutex_init(&cq_engines[i].lock);
			cq_ring_init_hw_iface(&cq_hw_ifaces[i]);
		}
		cq_ifaces_ready = true;
	}
	cq_proc_setup();
}

static bool cq_any_engine_active(void)
{
	u32 i;

	for (i = 0; i < CQ_ENGINE_COUNT; i++) {
		if (cq_engines[i].active)
			return true;
	}
	return false;
}

/* Every engine's kick history and command counts start again. */
static void cq_ring_clear_stats(void)
{
	u32 i;

	for (i = 0; i < CQ_ENGINE_COUNT; i++) {
		cq_engines[i].hist_head = 0;
		memset(cq_engines[i].hist, 0, sizeof(cq_engines[i].hist));
		memset(&cq_engines[i].stats, 0, sizeof(cq_engines[i].stats));
	}
}

/* ---- Exported pool, ID, and service APIs ---- */

u32 MHAL_CMDQ_GetCmdqHWNumber(void)
{
	return CQ_ENGINE_COUNT;
}
EXPORT_SYMBOL(MHAL_CMDQ_GetCmdqHWNumber);

s32 MHAL_CMDQ_GetFreeId(void)
{
	u32 i;
	s32 picked = -1;

	mutex_lock(&cq_id_lock);
	for (i = 0; i < CQ_ENGINE_COUNT; i++) {
		if (!(cq_id_bitmap & BIT(i))) {
			cq_id_bitmap |= BIT(i);
			picked = (s32)i;
			break;
		}
	}
	mutex_unlock(&cq_id_lock);
	return picked;
}
EXPORT_SYMBOL(MHAL_CMDQ_GetFreeId);

s32 MHAL_CMDQ_GetSpecificId(s32 id)
{
	s32 res = -1;

	if (id < 0 || (u32)id >= CQ_ENGINE_COUNT)
		return -1;

	mutex_lock(&cq_id_lock);
	if (!(cq_id_bitmap & BIT(id))) {
		cq_id_bitmap |= BIT(id);
		res = id;
	}
	mutex_unlock(&cq_id_lock);
	return res;
}
EXPORT_SYMBOL(MHAL_CMDQ_GetSpecificId);

void MHAL_CMDQ_ReleaseId(s32 id)
{
	if (id < 0 || (u32)id >= CQ_ENGINE_COUNT)
		return;

	mutex_lock(&cq_id_lock);
	cq_id_bitmap &= ~BIT(id);
	mutex_unlock(&cq_id_lock);
}
EXPORT_SYMBOL(MHAL_CMDQ_ReleaseId);

/*
 * The flush of what mhal writes for a device and reads from one: mi_sys's own, handed beside the CMDQ buffer (it knows
 * the heaps' mappings it made); under a mi_sys that hands none, the kernel's.
 */
static int (*heap_flush)(void *va, u32 size);

/* mi_sys's flush; exported on 7.3 only (MC_EXPORT_NEW): on 4.9 mi_sys finds it by name */
void MHAL_CMDQ_SetMemFlush(int (*flush)(void *va, u32 size))
{
	WRITE_ONCE(heap_flush, flush);
}
MC_EXPORT_NEW(MHAL_CMDQ_SetMemFlush);

void mhal_mem_flush(void *va, u32 size)
{
	int (*flush)(void *va, u32 size) = READ_ONCE(heap_flush);

	if (flush)
		flush(va, size);
	else
		mc_mhal_flush_unhanded(va, size);
}

s32 MHAL_CMDQ_InitCmdqMmapInfo(struct cq_mmap_info *info)
{
	struct cq_pool_chunk *root;

	if (!info)
		return -1;

	mutex_lock(&cq_pool_lock);
	if (cq_pool_ready) {
		cq_ring_clear_stats();
		mutex_unlock(&cq_pool_lock);
		return 0;
	}

	INIT_LIST_HEAD(&cq_pool_list);
	root = kzalloc(sizeof(*root), GFP_KERNEL);
	if (!root) {
		mutex_unlock(&cq_pool_lock);
		return -1;
	}

	root->miu_addr = info->miu_addr;
	root->virt_addr = info->virt_addr;
	root->size = info->size;
	root->owner_id = -1;
	list_add(&root->node, &cq_pool_list);
	cq_pool_ready = true;

	mutex_unlock(&cq_pool_lock);
	return 0;
}
EXPORT_SYMBOL(MHAL_CMDQ_InitCmdqMmapInfo);

s32 MHAL_CMDQ_DeinitCmdqMmapInfo(void)
{
	struct cq_pool_chunk *pos, *tmp;

	mutex_lock(&cq_pool_lock);
	if (!cq_pool_ready) {
		mutex_unlock(&cq_pool_lock);
		return 0;
	}

	list_for_each_entry(pos, &cq_pool_list, node) {
		if (pos->owner_id >= 0) {
			mutex_unlock(&cq_pool_lock);
			pr_warn("mhal-cmdq: pool still held by engine %d\n",
				pos->owner_id);
			return -1;
		}
	}

	list_for_each_entry_safe(pos, tmp, &cq_pool_list, node) {
		list_del(&pos->node);
		kfree(pos);
	}
	cq_pool_ready = false;
	cq_proc_teardown();

	mutex_unlock(&cq_pool_lock);
	return 0;
}
EXPORT_SYMBOL(MHAL_CMDQ_DeinitCmdqMmapInfo);


struct cq_iface *MHAL_CMDQ_GetSysCmdqService(s32 id, struct cq_buf_req *desc,
					     u8 force_riu)
{
	struct cq_engine *eng;
	bool first;
	struct cq_pool_chunk *chunk;

	mutex_lock(&cq_pool_lock);
	if (!cq_pool_ready || !desc || id < 0 || (u32)id >= CQ_ENGINE_COUNT) {
		mutex_unlock(&cq_pool_lock);
		return NULL;
	}

	cq_ensure_tables_and_proc();

	eng = &cq_engines[id];
	if (eng->active || cq_hw_ifaces[id].ctx) {
		mutex_unlock(&cq_pool_lock);
		pr_warn("mhal-cmdq: engine %d already allocated\n", id);
		return NULL;
	}

	/* the first service since all were released sets every engine up */
	chunk = cq_pool_alloc((u32)id, desc->size, desc->align);
	if (!chunk) {
		mutex_unlock(&cq_pool_lock);
		pr_warn("mhal-cmdq: engine %d pool alloc failed (size %u align %u)\n",
			id, desc->size, desc->align);
		return NULL;
	}

	first = !cq_any_engine_active();
	eng->mode = CQ_MODE_RING;
	eng->force_riu = force_riu ? 1 : 0;
	eng->active = 1;
	eng->kicked = 0;
	eng->pending_cmds = 0;
	eng->hist_head = 0;
	memset(eng->hist, 0, sizeof(eng->hist));
	memset(&eng->stats, 0, sizeof(eng->stats));

	if (cq_hw_setup_engine(eng, CQ_MODE_RING, first) < 0) {
		cq_pool_release((u32)id);
		eng->active = 0;
		mutex_unlock(&cq_pool_lock);
		return NULL;
	}

	eng->buf_miu = chunk->miu_addr;
	eng->buf_va = chunk->virt_addr;
	eng->buf_size = chunk->size;
	eng->start_miu = chunk->miu_addr;
	eng->end_miu = chunk->miu_addr + chunk->size - 16U;
	eng->write_miu = chunk->miu_addr;
	eng->fire_miu = chunk->miu_addr;
	eng->prev_fire_miu = chunk->miu_addr;
	eng->capacity = chunk->size >> 3;

	cq_hw_program_ring(eng->bank, eng->start_miu, eng->end_miu, true);
	cq_dbg(CQ_DBG_SETUP, "engine %u ring 0x%08x-0x%08x\n", eng->id, eng->start_miu, eng->end_miu);
	cq_hw_ifaces[id].ctx = eng;

	mutex_unlock(&cq_pool_lock);
	return &cq_hw_ifaces[id];
}
EXPORT_SYMBOL(MHAL_CMDQ_GetSysCmdqService);

void MHAL_CMDQ_ReleaseSysCmdqService(s32 id)
{
	struct cq_engine *eng;

	if (id < 0 || (u32)id >= CQ_ENGINE_COUNT)
		return;

	mutex_lock(&cq_pool_lock);
	eng = &cq_engines[id];
	if (eng->active) {
		cq_hw_teardown_engine(eng);
		cq_pool_release((u32)id);
		eng->active = 0;
		eng->buf_miu = 0;
		eng->buf_va = NULL;
		eng->buf_size = 0;
		eng->start_miu = 0;
		eng->end_miu = 0;
		eng->write_miu = 0;
		eng->fire_miu = 0;
		eng->capacity = 0;
		eng->pending_cmds = 0;
		eng->err_cb = NULL;
		cq_hw_ifaces[id].ctx = NULL;
		if (!cq_any_engine_active())
			cq_proc_teardown();
	}
	mutex_unlock(&cq_pool_lock);
}
EXPORT_SYMBOL(MHAL_CMDQ_ReleaseSysCmdqService);

/*
 * Non-exported global called directly by mhal's ISP index-mode path; the engine queues in its ring whatever
 * unused_force_riu asks.
 */
struct cq_iface *MHAL_CMDQ_GetSysCmdqServiceBufferDirectMode(s32 id,
							     u8 unused_force_riu)
{
	struct cq_engine *eng;
	bool first;

	mutex_lock(&cq_pool_lock);
	if (!cq_pool_ready || id < 0 || (u32)id >= CQ_ENGINE_COUNT) {
		mutex_unlock(&cq_pool_lock);
		return NULL;
	}

	cq_ensure_tables_and_proc();

	eng = &cq_engines[id];
	if (eng->active || cq_hw_ifaces[id].ctx) {
		mutex_unlock(&cq_pool_lock);
		return NULL;
	}

	/* the first service since all were released sets every engine up */
	first = !cq_any_engine_active();
	eng->mode = CQ_MODE_DIRECT;
	eng->force_riu = 0;
	eng->active = 1;
	eng->kicked = 0;
	eng->buf_miu = 0;
	eng->buf_va = NULL;
	eng->buf_size = 0;
	eng->start_miu = 0;
	eng->end_miu = 0;
	eng->write_miu = 0;
	eng->fire_miu = 0;
	eng->capacity = 0;
	eng->pending_cmds = 0;

	if (cq_hw_setup_engine(eng, CQ_MODE_DIRECT, first) < 0) {
		eng->active = 0;
		mutex_unlock(&cq_pool_lock);
		return NULL;
	}
	cq_hw_ifaces[id].ctx = eng;

	mutex_unlock(&cq_pool_lock);
	return &cq_hw_ifaces[id];
}

void MHAL_CMDQ_ReleaseSysCmdqServiceBufferDirectMode(s32 id)
{
	struct cq_engine *eng;

	if (id < 0 || (u32)id >= CQ_ENGINE_COUNT)
		return;

	mutex_lock(&cq_pool_lock);
	eng = &cq_engines[id];
	if (eng->active) {
		cq_hw_teardown_engine(eng);
		eng->active = 0;
		eng->err_cb = NULL;
		cq_hw_ifaces[id].ctx = NULL;
	}
	mutex_unlock(&cq_pool_lock);
}
EXPORT_SYMBOL(MHAL_CMDQ_ReleaseSysCmdqServiceBufferDirectMode);

/* ---- Host / slave direct-mode helpers ---- */

s32 MHAL_CMDQ_HostControlSlave(struct cq_iface *host_ifc, void *slave_va,
			       u32 slave_phys, u32 ncmds, s32 slave_id)
{
	u8 *buf = slave_va;
	u32 pad_cnt, total_cmds, miu, start_s4, end_s4;
	uintptr_t flush_addr;
	u16 sb;

	if (!host_ifc || !buf || slave_id < 0 ||
	    (u32)slave_id >= CQ_ENGINE_COUNT)
		return -1;
	if (slave_phys & 0x0FU) {
		pr_warn("mhal-cmdq: slave buffer 0x%08x not on a 16-byte line\n", slave_phys);
		return -1;
	}

	pad_cnt = (ncmds & 1U) ? 1U : 2U;
	cq_encode_null(buf + (ncmds << 3));
	if (pad_cnt == 2U)
		cq_encode_null(buf + ((ncmds + 1U) << 3));

	total_cmds = ncmds + pad_cnt;
	flush_addr = ((uintptr_t)buf + (ncmds << 3)) & ~(uintptr_t)63U;
	{
		uintptr_t flush_end = ((uintptr_t)buf + (total_cmds << 3) + 63U) &
				      ~(uintptr_t)63U;

		mhal_mem_flush((void *)flush_addr, (u32)(flush_end - flush_addr));
	}

	miu = mhal_phys_to_miu(slave_phys);
	start_s4 = miu >> 4;
	end_s4 = (miu + (total_cmds << 3)) >> 4;
	sb = cq_hw_bank((u32)slave_id);

	host_ifc->write_reg(host_ifc, cq_bank_reg_addr(sb, 0x04U),
			    (u16)(start_s4 & 0xFFFFU));
	host_ifc->write_reg(host_ifc, cq_bank_reg_addr(sb, 0x05U),
			    (u16)(start_s4 >> 16));
	host_ifc->write_reg(host_ifc, cq_bank_reg_addr(sb, 0x06U),
			    (u16)(end_s4 & 0xFFFFU));
	host_ifc->write_reg(host_ifc, cq_bank_reg_addr(sb, 0x07U),
			    (u16)(end_s4 >> 16));
	host_ifc->write_mask(host_ifc, cq_bank_reg_addr(sb, 0x31U),
			     0x0000U, 0x0001U);
	host_ifc->write_mask(host_ifc, cq_bank_reg_addr(sb, 0x31U),
			     0x0001U, 0x0001U);
	host_ifc->write_mask(host_ifc, cq_bank_reg_addr(sb, 0x03U),
			     0x0002U, 0x0002U);
	return 0;
}
EXPORT_SYMBOL(MHAL_CMDQ_HostControlSlave);

s32 MHAL_CMDQ_HostAddWaitSlaveIdle(struct cq_iface *host_ifc, s32 slave_id)
{
	u16 sb;

	if (!host_ifc || slave_id < 0 || (u32)slave_id >= CQ_ENGINE_COUNT)
		return -1;

	sb = cq_hw_bank((u32)slave_id);
	return host_ifc->poll_bits(host_ifc, cq_bank_reg_addr(sb, 0x45U),
				   0x0800U, 0x0800U, 1);
}
EXPORT_SYMBOL(MHAL_CMDQ_HostAddWaitSlaveIdle);

/* ---- Early-run hand-over and byte-mode command builder ---- */

s32 MHAL_CMDQ_DirectModeEarlyRun(s32 id, struct cq_mmap_info *info)
{
	u16 b;
	u8 *buffer;

	if (id < 0 || (u32)id >= CQ_ENGINE_COUNT || !info)
		return -1;
	buffer = info->virt_addr;
	if (!buffer || info->size < 16U || (info->size & 0x0FU))
		return -1;

	if (!cq_early_setup_done) {
		cq_hw_global_setup(false);
		cq_early_setup_done = true;
	}
	b = cq_hw_bank((u32)id);
	cq_hw_enable_engine(b, 0x0000U);

	/* Append completion sentinel write (0xA55A -> dummy reg 78). */
	cq_encode_cmd(buffer + info->size - 16U, CQ_OP_WRITE,
		      cq_bank_reg_addr(b, 0x78U), 0xA55AU, 0x0000U);
	mhal_mem_flush(buffer, info->size);

	/* the reset that loads the ring also takes the engine's settings */
	cq_hw_program_ring(b, info->miu_addr, info->miu_addr + info->size, false);
	cq_early_mask |= BIT(id);
	cq_hw_rmw16_pair(b, 0x03U, 0x0000U, 0x0002U);
	return 0;
}
EXPORT_SYMBOL(MHAL_CMDQ_DirectModeEarlyRun);

s32 MHAL_CMDQ_DirectModeEarlyRunStop(s32 id)
{
	u16 b;
	int k;

	if (id < 0 || (u32)id >= CQ_ENGINE_COUNT)
		return -1;

	b = cq_hw_bank((u32)id);
	for (k = 0; k < 3; k++)
		cq_hw_wr16_pair(b, 0x54U, 0xFFFFU);
	cq_hw_soft_reset(b);
	cq_early_mask &= ~BIT(id);
	return 0;
}
EXPORT_SYMBOL(MHAL_CMDQ_DirectModeEarlyRunStop);

u32 MHAL_CMDQ_GetEarlyRunStatus(s32 id)
{
	u16 b;

	if (id < 0 || (u32)id >= CQ_ENGINE_COUNT)
		return CQ_EARLY_DONE;
	if (!(cq_early_mask & BIT(id)))
		return CQ_EARLY_DONE;

	b = cq_hw_bank((u32)id);
	return (cq_hw_rd16(b, 0x45U) & 0x0800U) ? CQ_EARLY_DONE : CQ_EARLY_BUSY;
}
EXPORT_SYMBOL(MHAL_CMDQ_GetEarlyRunStatus);

s32 MHAL_CMDQ_DirectModeByteModeCmd(s32 id, u32 byte_sel, void *out_cmd)
{
	u16 b;
	u16 val;

	if (id < 0 || (u32)id >= CQ_ENGINE_COUNT || !out_cmd || byte_sel == 1U)
		return -1;

	b = cq_hw_bank((u32)id);
	val = (byte_sel == 2U) ? 0x00C7U : 0x00FFU;
	cq_encode_cmd(out_cmd, CQ_OP_WRITE, cq_bank_reg_addr(b, 0x20U),
		      val, 0xFFC3U);
	return 1;
}
EXPORT_SYMBOL(MHAL_CMDQ_DirectModeByteModeCmd);
