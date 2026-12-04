// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_sys: ring pools (engine §10) — one block of memory cut into 1–4 equal rings; a writer reserves room at a
 * ring's tail, fills it (usually the hardware does), and commits it as a record; readers take the records from the
 * head in the order they were committed and release them. The encoder's bitstream, the decoders' input.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/wait.h>
#include <linux/hardirq.h>
#include "sys.h"

#define RING_MAGIC	0x524E4750	/* 'PGNR' */
#define RINGS		4

struct record {
	struct list_head ring_node;	/* in its ring, in write order */
	struct list_head pool_node;	/* in the pool's published list, in read order */
	u8 closed;			/* the last piece of a unit */
	u8 read;			/* handed to a reader */
	u8 unpublished;
	struct ring_content c;
	u32 chn;
};

struct ring {
	atomic_t users;
	spinlock_t lock;
	struct list_head records;
	u32 end;			/* aligned end of the last committed piece */
	u64 pa;
	u8 *va;
	u8 locked;			/* a writer holds reserved space */
};

struct pool {
	u32 magic;
	u32 nrings;
	s32 owner;			/* the channel; −1: readers never wait */
	u8 closed_only;			/* count closed records only */
	wait_queue_head_t wq;
	struct list_head published;
	spinlock_t lock;
	struct ring_config cfg;
	struct ring ring[RINGS];
	u64 pa;
	void *dev;
	u32 chn;
};

static struct kmem_cache *rec_cache;

static struct pool *pool_of(void *h)
{
	struct pool *p = h;

	BUG_ON(!p || p->magic != RING_MAGIC);
	return p;
}

/* interrupt context or not must be what the caller says */
#define LOCK(l, isr, f) do { BUG_ON(!!(isr) != !!in_interrupt()); if (isr) spin_lock(l); \
			     else spin_lock_irqsave(l, f); } while (0)
#define UNLOCK(l, isr, f) do { if (isr) spin_unlock(l); else spin_unlock_irqrestore(l, f); } while (0)

int mi_sys_RingPool_Create(void *h, u32 chn, u32 unused, const char *owner, struct ring_config *cfg, void **out)
{
	struct pool *p;
	u32 align, i, size;
	u64 pa;
	u8 *va;

	if (!cfg || !out)
		return E_PARAM;
	align = cfg->align ? cfg->align : 0x20;
	if (align & (align - 1) || align >= cfg->size || cfg->min >= cfg->size)
		return E_PARAM;
	p = kzalloc(sizeof(*p), GFP_KERNEL);
	if (!p)
		return E_NOMEM;
	p->cfg = *cfg;
	p->cfg.align = align;
	p->cfg.min = cfg->min ? ALIGN(cfg->min, align) : align;
	size = ALIGN(ALIGN(cfg->size, align), 0x1000);
	p->cfg.size = size;
	p->nrings = cfg->rings;
	BUG_ON(!p->nrings || p->nrings > RINGS);
	if (priv_heap_alloc(h, chn, NULL, owner, size * p->nrings, &pa, true)) {
		kfree(p);
		return E_NOMEM;
	}
	va = mem_vmap(pa, size * p->nrings, false);
	if (!va) {
		priv_heap_free(h, chn, pa);
		kfree(p);
		return E_NOVASPACE;
	}
	p->magic = RING_MAGIC;
	p->owner = chn;
	p->closed_only = cfg->flag;
	p->pa = pa;
	p->dev = h;
	p->chn = chn;
	init_waitqueue_head(&p->wq);
	INIT_LIST_HEAD(&p->published);
	spin_lock_init(&p->lock);
	for (i = 0; i < p->nrings; i++) {
		struct ring *r = &p->ring[i];

		atomic_set(&r->users, 1);
		spin_lock_init(&r->lock);
		INIT_LIST_HEAD(&r->records);
		r->pa = pa + (u64)i * size;
		r->va = va + i * size;
	}
	*out = p;
	return 0;
}
EXPORT_SYMBOL(mi_sys_RingPool_Create);

int mi_sys_RingPool_Destroy(void *h, u32 chn, void *handle)
{
	struct pool *p = pool_of(handle);
	struct record *rec, *n;
	u32 i, left = 0;

	for (i = 0; i < p->nrings; i++)
		left += atomic_dec_return(&p->ring[i].users);
	if (left)
		return 0;
	for (i = 0; i < p->nrings; i++)
		list_for_each_entry_safe(rec, n, &p->ring[i].records, ring_node) {
			list_del(&rec->ring_node);
			if (!rec->unpublished)
				list_del(&rec->pool_node);
			kmem_cache_free(rec_cache, rec);
		}
	mem_vunmap(p->ring[0].va);
	priv_heap_free(h, chn, p->pa);
	p->magic = 0;
	kfree(p);
	return 0;
}
EXPORT_SYMBOL(mi_sys_RingPool_Destroy);

/* the free region of ring `r` for a new piece (engine §10.3) */
static int ring_room(struct pool *p, struct ring *r, bool reset_empty, struct ring_content *out)
{
	u32 S = p->cfg.size, M = p->cfg.min, beg, end, start, len;
	struct record *first, *last;

	if (list_empty(&r->records)) {
		if (reset_empty || S - r->end < M) {
			start = 0;
			len = S;
		} else {
			start = r->end;
			len = S - r->end;
		}
	} else {
		first = list_first_entry(&r->records, struct record, ring_node);
		last = list_last_entry(&r->records, struct record, ring_node);
		beg = first->c.pa - r->pa;
		end = ALIGN((u32)(last->c.pa - r->pa) + last->c.len, p->cfg.align);
		if (beg < end) {
			u32 tail = S > end ? S - end : 0, head = beg;

			if (tail * 4 < head) {
				if (head >= M)
					start = 0, len = head;
				else if (tail >= M)
					start = end, len = tail;
				else
					return E_NOMEM;
			} else {
				if (tail >= M)
					start = end, len = tail;
				else if (head >= M)
					start = 0, len = head;
				else
					return E_NOMEM;
			}
		} else if (beg - end >= M) {
			start = end;
			len = beg - end;
		} else {
			return E_NOMEM;
		}
	}
	out->pa = r->pa + start;
	out->va = r->va + start;
	out->len = len;
	return 0;
}

static int try_reserve(struct pool *p, struct ring_content *out, struct ring_content *hint, bool reset_empty)
{
	struct ring *r = NULL;
	u32 i;
	int e;

	if (hint) {
		for (i = 0; i < p->nrings; i++)
			if (hint->pa >= p->ring[i].pa && hint->pa < p->ring[i].pa + p->cfg.size)
				r = &p->ring[i];
	} else {
		for (i = 0; i < p->nrings && !r; i++)
			if (!p->ring[i].locked)
				r = &p->ring[i];
	}
	if (!r)
		return E_FAILED;
	spin_lock(&r->lock);
	e = ring_room(p, r, reset_empty, out);
	if (!e)
		r->locked = 1;
	spin_unlock(&r->lock);
	return e;
}

int mi_sys_RingPool_EnsureTailSpaceTimeout(void *h, s32 ms, struct ring_content *out, struct ring_content *hint,
					   u8 reset_empty)
{
	struct pool *p = pool_of(h);
	unsigned long f;
	long left = ms < 0 ? MAX_SCHEDULE_TIMEOUT : msecs_to_jiffies(ms);
	int e;

	for (;;) {
		spin_lock_irqsave(&p->lock, f);
		e = try_reserve(p, out, hint, reset_empty);
		spin_unlock_irqrestore(&p->lock, f);
		if (!e || !ms || left <= 0)
			return e;
		left = wait_event_timeout(p->wq, 0, min_t(long, left, 1)) ? left : left - 1;
	}
}
EXPORT_SYMBOL(mi_sys_RingPool_EnsureTailSpaceTimeout);

int mi_sys_RingPool_EnsureTailSpaceInISR(void *h, struct ring_content *out, struct ring_content *hint, u8 reset_empty)
{
	struct pool *p = pool_of(h);
	int e;

	BUG_ON(!in_interrupt());
	spin_lock(&p->lock);
	e = try_reserve(p, out, hint, reset_empty);
	spin_unlock(&p->lock);
	return e;
}
EXPORT_SYMBOL(mi_sys_RingPool_EnsureTailSpaceInISR);

static struct ring *ring_holding(struct pool *p, u64 pa)
{
	u32 i;

	for (i = 0; i < p->nrings; i++)
		if (pa >= p->ring[i].pa && pa < p->ring[i].pa + p->cfg.size)
			return &p->ring[i];
	return NULL;
}

/* commit a piece; records of a ring are published (become readable) unless another ring's unit is unfinished */
int mi_sys_RingPool_AppendTailContentTailRecord(void *h, u32 chn, u8 isr, u8 close, struct ring_content *c)
{
	struct pool *p = pool_of(h);
	struct ring *r = ring_holding(p, c->pa);
	struct record *rec, *n, *newest;
	unsigned long f = 0;

	BUG_ON(!r);
	if (!c->len) {
		LOCK(&p->lock, isr, f);
		spin_lock(&r->lock);
		r->locked = !close;
		if (close && !list_empty(&r->records))
			list_last_entry(&r->records, struct record, ring_node)->closed = 1;
		spin_unlock(&r->lock);
		UNLOCK(&p->lock, isr, f);
		if (close)
			wake_up(&p->wq);
		return 0;
	}
	BUG_ON(c->pa + c->len > r->pa + p->cfg.size);
	rec = isr ? kmem_cache_zalloc(rec_cache, GFP_ATOMIC) : kmem_cache_zalloc(rec_cache, GFP_KERNEL);
	if (!rec)
		return E_NOMEM;
	rec->c = *c;
	rec->chn = chn;
	rec->closed = close;
	rec->unpublished = 1;
	INIT_LIST_HEAD(&rec->pool_node);
	LOCK(&p->lock, isr, f);
	spin_lock(&r->lock);
	list_add_tail(&rec->ring_node, &r->records);
	r->locked = !close;
	r->end = ALIGN((u32)(c->pa - r->pa) + c->len, p->cfg.align);
	spin_unlock(&r->lock);
	newest = list_empty(&p->published) ? NULL : list_last_entry(&p->published, struct record, pool_node);
	if (!newest || newest->closed || ring_holding(p, newest->c.pa) == r)
		list_for_each_entry_safe(rec, n, &r->records, ring_node)
			if (rec->unpublished) {
				rec->unpublished = 0;
				list_add_tail(&rec->pool_node, &p->published);
			}
	UNLOCK(&p->lock, isr, f);
	if (close)
		wake_up(&p->wq);
	return 0;
}
EXPORT_SYMBOL(mi_sys_RingPool_AppendTailContentTailRecord);

static struct record *head_of(struct pool *p, u32 chn, bool unread_only)
{
	struct record *rec;

	list_for_each_entry(rec, &p->published, pool_node)
		if (rec->chn == chn && (!unread_only || !rec->read))
			return rec;
	return NULL;
}

static int get_head(struct pool *p, u32 chn, struct ring_content *out, bool mark, s32 ms, bool unread_only)
{
	long left = ms < 0 ? MAX_SCHEDULE_TIMEOUT : msecs_to_jiffies(ms);
	struct record *rec;
	unsigned long f;

	for (;;) {
		spin_lock_irqsave(&p->lock, f);
		rec = head_of(p, chn, unread_only);
		if (rec) {
			*out = rec->c;
			if (mark)
				rec->read = 1;
		}
		spin_unlock_irqrestore(&p->lock, f);
		if (rec)
			return 0;
		if (!ms || p->owner == -1 || left <= 0)
			return E_FAILED;
		left = wait_event_timeout(p->wq, head_of(p, chn, true) != NULL, left);
		if (!left && !head_of(p, chn, true))
			return E_FAILED;
	}
}

int mi_sys_RingPool_GetHeadRecordTimeout(void *h, u32 chn, struct ring_content *out, u8 mark, s32 ms)
{
	return get_head(pool_of(h), chn, out, mark, ms, true);
}
EXPORT_SYMBOL(mi_sys_RingPool_GetHeadRecordTimeout);

int mi_sys_Ringpool_GetHeadRecordInISR(void *h, u32 chn, struct ring_content *out, u8 mark)
{
	struct pool *p = pool_of(h);
	struct record *rec;

	spin_lock(&p->lock);
	rec = head_of(p, chn, true);
	if (rec) {
		*out = rec->c;
		if (mark)
			rec->read = 1;
	}
	spin_unlock(&p->lock);
	return rec ? 0 : E_FAILED;
}
EXPORT_SYMBOL(mi_sys_Ringpool_GetHeadRecordInISR);

int mi_sys_RingPool_GetHeadRecordUnrelease(void *h, u32 chn, struct ring_content *out, u32 unused, s32 ms)
{
	struct pool *p = pool_of(h);
	struct record *rec;
	unsigned long f;
	int e;

	spin_lock_irqsave(&p->lock, f);
	rec = head_of(p, chn, false);
	if (rec)
		*out = rec->c;
	spin_unlock_irqrestore(&p->lock, f);
	if (rec)
		return 0;
	e = get_head(p, chn, out, false, ms, true);
	return e;
}
EXPORT_SYMBOL(mi_sys_RingPool_GetHeadRecordUnrelease);

static void free_record(struct pool *p, struct record *rec)
{
	list_del(&rec->ring_node);
	if (!rec->unpublished)
		list_del(&rec->pool_node);
	kmem_cache_free(rec_cache, rec);
}

int mi_sys_RingPool_ReleaseHeadRecord(void *h, u32 chn, u8 isr)
{
	struct pool *p = pool_of(h);
	struct record *rec;
	unsigned long f = 0;

	LOCK(&p->lock, isr, f);
	rec = head_of(p, chn, false);
	if (rec) {
		struct ring *r = ring_holding(p, rec->c.pa);

		spin_lock(&r->lock);
		free_record(p, rec);
		spin_unlock(&r->lock);
	}
	UNLOCK(&p->lock, isr, f);
	if (!rec)
		return E_EMPTY;
	wake_up(&p->wq);
	return 0;
}
EXPORT_SYMBOL(mi_sys_RingPool_ReleaseHeadRecord);

int mi_sys_RingPool_ReleaseTailRecord(void *h, u8 isr)
{
	struct pool *p = pool_of(h);
	struct record *rec = NULL;
	unsigned long f = 0;

	LOCK(&p->lock, isr, f);
	if (!list_empty(&p->published)) {
		struct ring *r;

		rec = list_last_entry(&p->published, struct record, pool_node);
		r = ring_holding(p, rec->c.pa);
		spin_lock(&r->lock);
		r->end = rec->c.pa - r->pa;
		free_record(p, rec);
		spin_unlock(&r->lock);
	}
	UNLOCK(&p->lock, isr, f);
	if (!rec)
		return E_EMPTY;
	wake_up(&p->wq);
	return 0;
}
EXPORT_SYMBOL(mi_sys_RingPool_ReleaseTailRecord);

/* a partly written unit is thrown away (the encoder's) */
int mi_sys_RingPool_CancelUnFinishedTailRecord(void *h, struct ring_content *c, u8 isr, u8 lock)
{
	struct pool *p = pool_of(h);
	struct ring *r = ring_holding(p, c->pa);
	struct record *rec, *n;
	unsigned long f = 0;
	bool dropped = false;

	BUG_ON(!r);
	LOCK(&p->lock, isr, f);
	spin_lock(&r->lock);
	r->locked = lock;
	list_for_each_entry_safe_reverse(rec, n, &r->records, ring_node) {
		if (!rec->unpublished || rec->closed)
			break;
		r->end = rec->c.pa - r->pa;
		free_record(p, rec);
		dropped = true;
	}
	list_for_each_entry_safe_reverse(rec, n, &p->published, pool_node) {
		if (ring_holding(p, rec->c.pa) != r)
			continue;
		if (rec->closed || rec->read)
			break;
		r->end = rec->c.pa - r->pa;
		free_record(p, rec);
		dropped = true;
	}
	spin_unlock(&r->lock);
	UNLOCK(&p->lock, isr, f);
	if (dropped)
		wake_up(&p->wq);
	return 0;
}
EXPORT_SYMBOL(mi_sys_RingPool_CancelUnFinishedTailRecord);

static u32 count(struct pool *p, u32 chn, int what)
{
	struct record *rec;
	u32 n = 0, upto = 0;
	bool closed_seen = false;

	list_for_each_entry(rec, &p->published, pool_node) {
		if (rec->chn != chn)
			continue;
		switch (what) {
		case 0:		/* closed records */
			n += rec->closed;
			break;
		case 1:		/* unread ones */
			if (!rec->read && (!p->closed_only || rec->closed))
				n++;
			break;
		case 2:		/* from the head through the first closed */
			if (!closed_seen) {
				upto++;
				if (rec->closed) {
					closed_seen = true;
					n = upto;
				}
			}
			break;
		}
	}
	if (what == 2 && !closed_seen)
		n = p->closed_only ? 0 : upto;
	return n;
}

static int count_call(void *h, u32 chn, u8 isr, u32 *n, int what)
{
	struct pool *p = pool_of(h);
	unsigned long f = 0;

	LOCK(&p->lock, isr, f);
	*n = count(p, chn, what);
	UNLOCK(&p->lock, isr, f);
	return 0;
}

int mi_sys_Ringpool_GetRecordTotalNum(void *h, u32 chn, u8 isr, u32 *n)
{
	return count_call(h, chn, isr, n, 0);
}
EXPORT_SYMBOL(mi_sys_Ringpool_GetRecordTotalNum);

int mi_sys_Ringpool_GetRecordUnreadNum(void *h, u32 chn, u8 isr, u32 *n)
{
	return count_call(h, chn, isr, n, 1);
}
EXPORT_SYMBOL(mi_sys_Ringpool_GetRecordUnreadNum);

int mi_sys_Ringpool_GetHeadRecordTotalNum(void *h, u32 chn, u8 isr, u32 *n)
{
	return count_call(h, chn, isr, n, 2);
}
EXPORT_SYMBOL(mi_sys_Ringpool_GetHeadRecordTotalNum);

int mi_sys_RingPool_GetRingPoolTotalSpace(void *h, struct ring_content *out)
{
	struct pool *p = pool_of(h);

	memset(out, 0, sizeof(*out));
	out->pa = p->ring[0].pa;
	out->va = p->ring[0].va;
	out->len = p->cfg.size * p->nrings;
	return 0;
}
EXPORT_SYMBOL(mi_sys_RingPool_GetRingPoolTotalSpace);

int mi_sys_RingPool_GetRingPoolConfig(void *h, struct ring_config *cfg)
{
	*cfg = pool_of(h)->cfg;
	return 0;
}
EXPORT_SYMBOL(mi_sys_RingPool_GetRingPoolConfig);

int mi_sys_RingPool_SetRecordMinAllocSize(void *h, u32 size)
{
	struct pool *p = pool_of(h);

	if (!size || size >= p->cfg.size)
		return E_PARAM;
	p->cfg.min = ALIGN(size, p->cfg.align);
	return 0;
}
EXPORT_SYMBOL(mi_sys_RingPool_SetRecordMinAllocSize);

int mi_sys_RingPool_DumpRecordInfo(void *h)
{
	struct pool *p = pool_of(h);
	struct record *rec;
	unsigned long f;
	u32 i, k;

	spin_lock_irqsave(&p->lock, f);
	for (i = 0; i < p->nrings; i++) {
		struct ring *r = &p->ring[i];

		pr_info("ring %u pa 0x%llx va %p size 0x%x min 0x%x align 0x%x locked %u\n", i, r->pa, r->va,
			p->cfg.size, p->cfg.min, p->cfg.align, r->locked);
		k = 0;
		list_for_each_entry(rec, &r->records, ring_node)
			pr_info("  #%u closed %u read %u pa 0x%llx va %p len 0x%x flags 0x%llx pts %llu seq %llu eos %u\n",
				k++, rec->closed, rec->read, rec->c.pa, rec->c.va, rec->c.len,
				rec->c.ext_flags, rec->c.pts, rec->c.seq, rec->c.eos);
	}
	spin_unlock_irqrestore(&p->lock, f);
	return 0;
}
EXPORT_SYMBOL(mi_sys_RingPool_DumpRecordInfo);

int ring_init(void)
{
	rec_cache = kmem_cache_create("mi_sys_ringpool_rec", sizeof(struct record), 0, 0, NULL);
	return rec_cache ? 0 : E_NOMEM;
}

void ring_exit(void)
{
	kmem_cache_destroy(rec_cache);
}
