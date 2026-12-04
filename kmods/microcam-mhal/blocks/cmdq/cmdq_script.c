// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Software-recorded MemScript command queues and sequence-keyed hash table
 * for partial in-place command updates on SigmaStar SSC8836 / Mercury6.
 *
 * Specification: docs/firmware/components/mhal-scl-jpe-cmdq.md §2.9.
 */
#include <linux/export.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/slab.h>

#include <mhal/core.h>
#include "cmdq_priv.h"

#define CQ_MAP_INIT_CAP		16U

#define CQ_KEY_WRITE		0ULL
#define CQ_KEY_WAIT		1ULL
#define CQ_KEY_POLL_NEQ		2ULL
#define CQ_KEY_POLL_EQ		3ULL

static DEFINE_MUTEX(cq_script_lock);
static struct cq_script_slot cq_scripts[CQ_SCRIPT_LIMIT];

/* ---- Compact chained hash map (u64 key -> u32 byte offset) ---- */

static u32 cq_map_bucket(u64 key, u32 cap)
{
	u32 lo = (u32)key;
	u32 hi = (u32)(key >> 32);
	u32 h = (lo ^ (hi * 2654435761U)) * 2246822519U;

	return (h ^ (h >> 16)) & (cap - 1U);
}

static int cq_map_init(struct cq_map *m)
{
	m->buckets = kcalloc(CQ_MAP_INIT_CAP, sizeof(*m->buckets), GFP_KERNEL);
	if (!m->buckets)
		return -ENOMEM;
	m->cap = CQ_MAP_INIT_CAP;
	m->count = 0;
	return 0;
}

static void cq_map_clear(struct cq_map *m)
{
	u32 i;

	if (!m->buckets)
		return;
	for (i = 0; i < m->cap; i++) {
		struct cq_map_entry *e = m->buckets[i];

		while (e) {
			struct cq_map_entry *nxt = e->next;

			kfree(e);
			e = nxt;
		}
		m->buckets[i] = NULL;
	}
	m->count = 0;
}

static void cq_map_destroy(struct cq_map *m)
{
	cq_map_clear(m);
	kfree(m->buckets);
	m->buckets = NULL;
	m->cap = 0;
}

static int cq_map_grow(struct cq_map *m)
{
	u32 new_cap = m->cap << 1;
	struct cq_map_entry **nb = kcalloc(new_cap, sizeof(*nb), GFP_KERNEL);
	u32 i;

	if (!nb)
		return -ENOMEM;

	for (i = 0; i < m->cap; i++) {
		struct cq_map_entry *e = m->buckets[i];

		while (e) {
			struct cq_map_entry *nxt = e->next;
			u32 idx = cq_map_bucket(e->key, new_cap);

			e->next = nb[idx];
			nb[idx] = e;
			e = nxt;
		}
	}
	kfree(m->buckets);
	m->buckets = nb;
	m->cap = new_cap;
	return 0;
}

static bool cq_map_find(const struct cq_map *m, u64 key, u32 *off_out)
{
	struct cq_map_entry *e;

	if (!m->buckets || !m->cap)
		return false;

	e = m->buckets[cq_map_bucket(key, m->cap)];
	while (e) {
		if (e->key == key) {
			*off_out = e->offset;
			return true;
		}
		e = e->next;
	}
	return false;
}

static int cq_map_put(struct cq_map *m, u64 key, u32 offset)
{
	u32 idx;
	struct cq_map_entry *e;

	if (!m->buckets)
		return -EINVAL;
	if (m->count >= m->cap)
		cq_map_grow(m);

	idx = cq_map_bucket(key, m->cap);
	for (e = m->buckets[idx]; e; e = e->next) {
		if (e->key == key) {
			e->offset = offset;
			return 0;
		}
	}

	e = kmalloc(sizeof(*e), GFP_KERNEL);
	if (!e)
		return -ENOMEM;
	e->key = key;
	e->offset = offset;
	e->next = m->buckets[idx];
	m->buckets[idx] = e;
	m->count++;
	return 0;
}

static inline u64 cq_make_key(u64 kind, u32 id_or_addr, u16 seq)
{
	return (kind << 40) | ((u64)seq << 24) | ((u64)id_or_addr & 0xFFFFFFULL);
}

/* ---- Script buffer helpers ---- */

static struct cq_script_slot *cq_get_script(struct cq_iface *ifc)
{
	if (!ifc || ifc->type != CQ_TYPE_SCRIPT)
		return NULL;
	return ifc->ctx;
}

/*
 * Free command slots from the write position to the end, reckoned as for a ring whose read side stays at the start:
 * nothing reads a script while it is written. The last slot before the end counts as plenty, as on the engine.
 */
static u32 cq_script_free(const struct cq_script_slot *s)
{
	if (!s->cur_pos)
		return s->size >> 3;
	return ((s->size - 16U - s->cur_pos) >> 3) + 1U;
}

/* Room for n commands rounded up to whole 16-byte lines; nothing frees a script, so a full one fails at once. */
static bool cq_script_room(const struct cq_script_slot *s, u32 n)
{
	if (cq_script_free(s) >= n + (n & 1U))
		return true;
	pr_warn("mhal-cmdq: script 0x%08x full at 0x%x of 0x%x bytes\n",
		s->miu_addr, s->cur_pos, s->size);
	return false;
}

/* One command at the write position, which wraps to the start at the buffer's end; appending, the script grows. */
static void cq_script_push(struct cq_script_slot *s, u8 op, u32 riu_addr,
			   u16 val, u16 mask_field)
{
	cq_encode_cmd(s->virt_addr + s->cur_pos, op, riu_addr, val, mask_field);
	s->cur_pos += 8U;
	if (s->appending)
		s->used_cmds++;
	if (s->cur_pos >= s->size)
		s->cur_pos = 0;
}

/* One command under the script's lock, when it has room. */
static s32 cq_script_put(struct cq_script_slot *s, u8 op, u32 riu_addr,
			 u16 val, u16 mask_field)
{
	s32 ret = -1;

	mutex_lock(&s->lock);
	if (cq_script_room(s, 1U)) {
		cq_script_push(s, op, riu_addr, val, mask_field);
		ret = 0;
	}
	mutex_unlock(&s->lock);
	return ret;
}

/*
 * The write position at the key's command; a new key gets the script's end, recorded, and the commands placed there
 * lengthen the script.
 */
static void cq_script_seek_key(struct cq_script_slot *s, u64 key)
{
	u32 off;

	if (cq_map_find(&s->key_map, key, &off)) {
		s->appending = 0;
		s->cur_pos = off;
		return;
	}
	s->cur_pos = s->used_cmds << 3;
	cq_map_put(&s->key_map, key, s->cur_pos);
	s->appending = 1;
}

/* One command at its key's place, under the script's lock. */
static s32 cq_script_put_keyed(struct cq_script_slot *s, u64 key, u8 op,
			       u32 riu_addr, u16 val, u16 mask_field)
{
	s32 ret = -1;

	mutex_lock(&s->lock);
	cq_script_seek_key(s, key);
	if (cq_script_room(s, 1U)) {
		cq_script_push(s, op, riu_addr, val, mask_field);
		ret = 0;
	}
	mutex_unlock(&s->lock);
	return ret;
}

/* The four writes that clear a waited event's bits, under the script's lock when all four have room. */
static void cq_script_clear_trigger(struct cq_script_slot *s, u16 bits)
{
	u32 clr_addr = cq_bank_reg_addr(cq_hw_bank(0), 0x54U);
	int k;

	mutex_lock(&s->lock);
	if (cq_script_room(s, 4U))
		for (k = 0; k < 4; k++)
			cq_script_push(s, CQ_OP_WRITE, clr_addr, bits, 0x0000U);
	mutex_unlock(&s->lock);
}

static s32 cq_ms_write_seq(struct cq_iface *ifc, u32 addr, u16 seq, u16 val);

/* ---- Inline hooks used when HW slots target a MemScript handle ---- */

/* A register write; WriteRegCmdq in a partial update with lookup goes to the update's key, every other at the position. */
s32 cq_script_write_inline(struct cq_iface *ifc, u32 addr,
			   u16 val, u16 mask, bool full_write)
{
	struct cq_script_slot *s = cq_get_script(ifc);

	if (!s)
		return -1;
	if (full_write && s->partial_lookup)
		return cq_ms_write_seq(ifc, addr, s->partial_seq, val);
	return cq_script_put(s, CQ_OP_WRITE, addr, val,
			     (full_write || mask == 0xFFFFU) ? 0xFFFFU : (u16)~mask);
}

s32 cq_script_poll_inline(struct cq_iface *ifc, u32 addr,
			  u16 val, u16 mask, u8 eq)
{
	struct cq_script_slot *s = cq_get_script(ifc);

	if (!s)
		return -1;
	return cq_script_put(s, eq ? CQ_OP_POLL_EQ : CQ_OP_POLL_NEQ, addr, val,
			     (u16)~mask);
}

/* A wait for the event's low byte at the position, then its clearing writes; only the wait's own room decides. */
s32 cq_script_wait_inline(struct cq_iface *ifc, u32 event)
{
	struct cq_script_slot *s = cq_get_script(ifc);
	u16 bits;

	if (!s)
		return -1;
	bits = cq_trig_event_bits((u8)event);
	if (cq_script_put(s, CQ_OP_WAIT, 0U, 0U, (u16)~bits))
		return -1;
	cq_script_clear_trigger(s, bits);
	return 0;
}

/* ---- MemScript interface table callbacks ---- */

/*
 * Writes at their keys in batches as long as the free slots past a reserve of four; the count written when the script
 * fills, -1 at a seq of 0 (the writes before it stay).
 */
static u32 cq_ms_write_mask_multi(struct cq_iface *ifc,
				  struct cq_script_reg_masked *items, u16 count)
{
	struct cq_script_slot *s = cq_get_script(ifc);
	u32 done = 0, n, avail;

	if (!s || !items)
		return (u32)-1;

	mutex_lock(&s->lock);
	while (done < count) {
		avail = cq_script_free(s);
		avail = avail > 4U ? avail - 4U : 0U;
		if (!avail) {
			pr_warn("mhal-cmdq: script 0x%08x full after %u of %u writes\n",
				s->miu_addr, done, count);
			break;
		}
		for (n = min_t(u32, avail, count - done); n; n--, done++) {
			if (!items[done].seq) {
				mutex_unlock(&s->lock);
				return (u32)-1;
			}
			cq_script_seek_key(s, cq_make_key(CQ_KEY_WRITE, items[done].addr,
							  items[done].seq));
			cq_script_push(s, CQ_OP_WRITE, items[done].addr,
				       items[done].value, (u16)~items[done].mask);
		}
	}
	mutex_unlock(&s->lock);
	return done;
}

static s32 cq_ms_write_seq(struct cq_iface *ifc, u32 addr, u16 seq, u16 val)
{
	struct cq_script_slot *s = cq_get_script(ifc);

	if (!s || !seq)
		return -1;
	return cq_script_put_keyed(s, cq_make_key(CQ_KEY_WRITE, addr, seq),
				   CQ_OP_WRITE, addr, val, 0xFFFFU);
}

static s32 cq_ms_write_seq_mask(struct cq_iface *ifc, u32 addr,
				u16 seq, u16 val, u16 mask)
{
	struct cq_script_slot *s = cq_get_script(ifc);

	if (!s || !seq)
		return -1;
	return cq_script_put_keyed(s, cq_make_key(CQ_KEY_WRITE, addr, seq),
				   CQ_OP_WRITE, addr, val,
				   mask == 0xFFFFU ? 0xFFFFU : (u16)~mask);
}

/* A keyed wait for the event's low byte: room is judged at the position before the key moves it. */
static s32 cq_ms_add_wait(struct cq_iface *ifc, u16 seq, u32 event)
{
	struct cq_script_slot *s = cq_get_script(ifc);
	u16 bits;

	if (!s || !seq)
		return -1;

	event &= 0xFFU;
	bits = cq_trig_event_bits(event);
	mutex_lock(&s->lock);
	if (!cq_script_room(s, 1U)) {
		mutex_unlock(&s->lock);
		return -1;
	}
	cq_script_seek_key(s, cq_make_key(CQ_KEY_WAIT, event, seq));
	cq_script_push(s, CQ_OP_WAIT, 0U, 0U, (u16)~bits);
	mutex_unlock(&s->lock);
	cq_script_clear_trigger(s, bits);
	return 0;
}

static s32 cq_ms_poll_bits(struct cq_iface *ifc, u32 addr, u16 val,
			   u16 seq, u16 mask, u8 eq)
{
	struct cq_script_slot *s = cq_get_script(ifc);

	if (!s || !seq)
		return -1;
	return cq_script_put_keyed(s, cq_make_key(eq ? CQ_KEY_POLL_EQ : CQ_KEY_POLL_NEQ,
						  addr, seq),
				   eq ? CQ_OP_POLL_EQ : CQ_OP_POLL_NEQ,
				   addr, val, (u16)~mask);
}

static u32 cq_ms_get_cur_pos(struct cq_iface *ifc)
{
	struct cq_script_slot *s = cq_get_script(ifc);

	return s ? s->cur_pos : (u32)-1;
}

/* Empties the script; a partial update in progress goes on. */
s32 cq_script_abort_buf(struct cq_iface *ifc)
{
	struct cq_script_slot *s = cq_get_script(ifc);

	if (!s)
		return -1;
	mutex_lock(&s->lock);
	cq_map_clear(&s->key_map);
	s->used_cmds = 0;
	s->cur_pos = 0;
	mutex_unlock(&s->lock);
	return 0;
}

static s32 cq_ms_seek_pos(struct cq_iface *ifc, u32 target_pos)
{
	struct cq_script_slot *s = cq_get_script(ifc);
	s32 ret = 0;

	if (!s)
		return -1;
	mutex_lock(&s->lock);
	if (target_pos == CQ_SEEK_END)
		s->cur_pos = s->used_cmds << 3;
	else if ((target_pos & 7U) || target_pos >= s->size ||
		 s->size - target_pos <= 16U)
		ret = -1;
	else
		s->cur_pos = target_pos;
	mutex_unlock(&s->lock);
	return ret;
}

static s32 cq_ms_get_used_size(struct cq_iface *ifc)
{
	struct cq_script_slot *s = cq_get_script(ifc);

	return s ? (s32)(s->used_cmds << 3) : -1;
}

/*
 * The engine runs the script's buffer in place of its ring, up to the script's write position, and is left counted
 * as not kicked; a forced-RIU engine gets the buffer and no kick.
 */
static s32 cq_ms_kick_off(struct cq_iface *hw_ifc, struct cq_iface *ms_ifc)
{
	struct cq_engine *eng;
	struct cq_script_slot *s = cq_get_script(ms_ifc);
	s32 ret = 0;

	if (!hw_ifc || hw_ifc->type != CQ_TYPE_HW || !s)
		return -1;
	eng = hw_ifc->ctx;
	if (!eng)
		return -1;

	mutex_lock(&eng->lock);

	eng->buf_miu = s->miu_addr;
	eng->buf_va = s->virt_addr;
	eng->buf_size = s->size;
	eng->start_miu = s->miu_addr;
	eng->end_miu = s->miu_addr + s->size - 16U;
	eng->capacity = s->size >> 3;
	eng->write_miu = s->miu_addr + s->cur_pos;
	eng->fire_miu = eng->start_miu;
	cq_hw_program_ring(eng->bank, eng->start_miu, eng->end_miu, false);

	if (!eng->force_riu)
		ret = cq_ring_fire(eng, 0x44U, false);
	if (ret >= 0)
		eng->kicked = 0;

	mutex_unlock(&eng->lock);
	return ret;
}

static void cq_init_script_iface(struct cq_script_slot *s)
{
	struct cq_iface *ifc = &s->ifc;

	memset(ifc, 0, sizeof(*ifc));
	ifc->script_mask_multi = cq_ms_write_mask_multi;
	ifc->ctx = s;
	ifc->kick_script = cq_ms_kick_off;
	ifc->get_cur_pos = cq_ms_get_cur_pos;
	ifc->script_abort = cq_script_abort_buf;
	ifc->seek_pos = cq_ms_seek_pos;
	ifc->get_used_size = cq_ms_get_used_size;
	ifc->script_wait = cq_ms_add_wait;
	ifc->script_poll = cq_ms_poll_bits;
	ifc->write_seq = cq_ms_write_seq;
	ifc->write_seq_mask = cq_ms_write_seq_mask;
	ifc->type = CQ_TYPE_SCRIPT;
}

/* ---- Exported MemScript APIs (6 symbols) ---- */

struct cq_iface *MHAL_CMDQ_CreateMemoryScriptCmdq(struct cq_script_req *desc)
{
	struct cq_script_slot *slot = NULL;
	void *va = NULL;
	u32 phys = 0, miu = 0;
	u32 i;

	if (!cq_pool_is_ready() || !desc || !desc->size)
		return NULL;

	mutex_lock(&cq_script_lock);
	for (i = 0; i < CQ_SCRIPT_LIMIT; i++) {
		if (!cq_scripts[i].in_use) {
			slot = &cq_scripts[i];
			break;
		}
	}
	if (!slot) {
		mutex_unlock(&cq_script_lock);
		return NULL;
	}

	if (mhal_dmem_alloc(desc->name, desc->size, &va, &phys, &miu) != 0 ||
	    !va) {
		mutex_unlock(&cq_script_lock);
		return NULL;
	}

	memset(va, 0, desc->size);

	if (cq_map_init(&slot->key_map) != 0) {
		mhal_dmem_free(va);
		mutex_unlock(&cq_script_lock);
		return NULL;
	}

	slot->in_use = 1;
	slot->partial_lookup = 0;
	slot->appending = 0;
	slot->partial_seq = 0;
	slot->phys_addr = phys;
	slot->miu_addr = miu;
	slot->virt_addr = va;
	slot->size = desc->size;
	slot->cur_pos = 0;
	slot->used_cmds = 0;
	mutex_init(&slot->lock);
	cq_init_script_iface(slot);

	mutex_unlock(&cq_script_lock);
	return &slot->ifc;
}
EXPORT_SYMBOL(MHAL_CMDQ_CreateMemoryScriptCmdq);

s32 MHAL_CMDQ_DestoryMemoryScriptCmdq(struct cq_iface *ifc)
{
	struct cq_script_slot *s = cq_get_script(ifc);

	if (!s || !s->in_use)
		return -1;

	mutex_lock(&cq_script_lock);
	mutex_destroy(&s->lock);
	cq_map_destroy(&s->key_map);
	if (s->virt_addr)
		mhal_dmem_free(s->virt_addr);
	memset(s, 0, sizeof(*s));
	mutex_unlock(&cq_script_lock);
	return 0;
}
EXPORT_SYMBOL(MHAL_CMDQ_DestoryMemoryScriptCmdq);

s32 MHAL_CMDQ_GetMemCmdqBufAddr(struct cq_iface *ifc, u32 *phys_out)
{
	struct cq_script_slot *s = cq_get_script(ifc);

	if (!s || !phys_out)
		return -1;
	*phys_out = s->phys_addr;
	return 0;
}
EXPORT_SYMBOL(MHAL_CMDQ_GetMemCmdqBufAddr);

s32 MHAL_CMDQ_DupMemScriptInfo(struct cq_iface *dst_ifc,
			       struct cq_iface *src_ifc)
{
	struct cq_script_slot *dst = cq_get_script(dst_ifc);
	struct cq_script_slot *src = cq_get_script(src_ifc);

	if (!dst || !src)
		return -1;

	/* the whole buffer, cut to the smaller; the count stays the source's even when its commands were cut */
	mutex_lock(&dst->lock);
	memcpy(dst->virt_addr, src->virt_addr, min(dst->size, src->size));
	dst->used_cmds = src->used_cmds;
	dst->cur_pos = src->used_cmds << 3;
	mutex_unlock(&dst->lock);
	return 0;
}
EXPORT_SYMBOL(MHAL_CMDQ_DupMemScriptInfo);

s32 MHAL_CMDQ_BeginPartialUpdate(struct cq_iface *ifc, u32 reg_addr,
				 u16 seq, u8 lookup)
{
	struct cq_script_slot *s = cq_get_script(ifc);
	u64 key;
	u32 off = 0;

	if (!s || !seq)
		return -1;

	key = cq_make_key(CQ_KEY_WRITE, reg_addr, seq);
	mutex_lock(&s->lock);
	s->partial_seq = seq;
	s->partial_lookup = lookup ? 1 : 0;
	s->appending = !cq_map_find(&s->key_map, key, &off);
	s->cur_pos = s->appending ? s->used_cmds << 3 : off;
	mutex_unlock(&s->lock);
	return 0;
}
EXPORT_SYMBOL(MHAL_CMDQ_BeginPartialUpdate);

s32 MHAL_CMDQ_EndPartialUpdate(struct cq_iface *ifc)
{
	struct cq_script_slot *s = cq_get_script(ifc);

	if (!s)
		return -1;

	mutex_lock(&s->lock);
	s->partial_lookup = 0;
	s->partial_seq = 0;
	mutex_unlock(&s->lock);
	return 0;
}
EXPORT_SYMBOL(MHAL_CMDQ_EndPartialUpdate);
