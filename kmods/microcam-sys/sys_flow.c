// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_sys: buffers between ports (engine §4) — buffer references, a producer's output buffer for one task, the
 * finished buffer handed to its consumers and the user FIFO, the consumers' input queues, and the buffer handles a
 * process holds through /dev/mi_sys.
 *
 * A buffer reference is one holder's hold on an allocation: the task that writes it, each consumer's queue, the
 * user FIFO, a handle. The allocation lives while one reference does; when the last goes, the producer's module is
 * told (pass slot 0x68) and the port's count of live buffers falls, which is what its queue depth caps.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/sched.h>
#include <linux/idr.h>
#include <linux/kthread.h>
#include <linux/delay.h>
#include <linux/jiffies.h>
#include "sys.h"

static struct kmem_cache *ref_cache;

/* ======================================================================================================== */
/* references                                                                                                */
/* ======================================================================================================== */

struct bufref *ref_new(struct sys_allocation *a, struct buf_info *info, ref_release_fn rel, void *owner, u32 chn)
{
	struct bufref *r = kmem_cache_zalloc(ref_cache, GFP_KERNEL);

	if (!r)
		return NULL;
	r->a = a;
	r->release = rel;
	r->owner = owner;
	r->chn = chn;
	INIT_LIST_HEAD(&r->node);
	INIT_LIST_HEAD(&r->port_node);
	r->peer_seq = ~0u;
	if (a) {
		a->ops.on_ref(a);
		r->info = a->info;
	} else if (info) {
		r->info = *info;
	}
	return r;
}

struct bufref *ref_dup(struct bufref *from, ref_release_fn rel, void *owner, u32 chn)
{
	struct bufref *r = ref_new(from->a, NULL, rel, owner, chn);

	if (!r)
		return NULL;
	r->info = from->info;
	r->conf_flags = from->conf_flags;
	r->peer_seq = from->peer_seq;
	return r;
}

void ref_put(struct bufref *r)
{
	if (!r)
		return;
	if (r->release)
		r->release(r, r->owner);
	if (r->a)
		r->a->ops.on_unref(r->a);
	kmem_cache_free(ref_cache, r);
}

/* a REALTIME consumer gets a descriptor only: the two blocks hand the picture over by themselves */
struct bufref *realtime_ref(struct buf_conf *c, ref_release_fn rel, void *owner, u32 chn, struct ext_conf *e)
{
	struct buf_info b = { };
	int i;

	b.kind = c->kind;
	b.pts = c->target_pts;
	b.frame.fmt = c->frame.fmt;
	b.frame.compress = c->frame.compress;
	b.frame.scan = c->frame.scan;
	b.frame.layout = LAYOUT_REALTIME;
	b.frame.w = c->frame.w;
	b.frame.h = c->frame.h;
	b.frame.crop_w = c->frame.w;
	b.frame.crop_h = c->frame.h;
	for (i = 0; i < 3; i++) {
		b.frame.va[i] = REALTIME_MAGIC;
		b.frame.pa[i] = REALTIME_MAGIC;
		b.frame.stride[i] = REALTIME_MAGIC;
	}
	return ref_new(NULL, &b, rel, owner, chn);
}

/* ======================================================================================================== */
/* the producer side (engine §4.3, §4.5)                                                                     */
/* ======================================================================================================== */

/* a reference of the producer's task goes */
void out_ref_released(struct bufref *r, void *owner)
{
	struct sys_out *o = owner;

	if (atomic_dec_return(&o->in_tasks) == 0)
		wake_up(&o->clear_wq);
}

/* a reference a user (or a kernel caller) took from the FIFO goes */
static void user_ref_released(struct bufref *r, void *owner)
{
	struct sys_out *o = owner;

	BUG_ON(atomic_dec_return(&o->user_held) < 0);
}

/* the allocation's own release, wrapped while it belongs to a port: the module and the quota learn it went */
static void port_allocation_released(void *p)
{
	struct sys_allocation *a = p;
	struct sys_out *o = a->port;
	struct sys_pass *dp = o->cp->dp;
	struct sys_dev *d = o->cp->chn->dev;
	void (*own)(void *) = a->own_release;
	bool at_quota;

	BUG_ON(!own);
	a->ops.on_release = own;
	a->own_release = NULL;
	a->port = NULL;
	if (dp->ops.released) {
		struct chnport cp = { d->mod, d->id, o->cp->chn->id, o->id };

		if (a->info.kind == BUF_META && a->ops.vmap_kern)
			a->ops.vmap_kern(a, &a->info);
		dp->ops.released(d, &cp, &a->info);
	}
	at_quota = atomic_read(&o->alive) >= o->quota;
	atomic_dec(&o->alive);
	if (at_quota) {
		wake_up(&dp->in_wq);
		wake_up(&dp->out_wq);
	}
	own(a);
}

static void wrap_allocation(struct sys_allocation *a, struct sys_out *o)
{
	a->own_release = a->ops.on_release;
	a->port = o;
	a->ops.on_release = port_allocation_released;
	atomic_inc(&o->alive);
}

/* the user FIFO wants this frame: room left between the user depth and what users hold */
static bool user_wants(struct sys_out *o)
{
	s32 room = (s32)o->user_depth - atomic_read(&o->user_held);

	if (room < 1)
		return false;
	return !o->block || (s32)o->fifo_cnt < room;
}

#define SIDE_ACKED	(1ull << 60)

/*
 * One output buffer of the port for a task, or NULL: over its quota, nobody wants the frame (`blocked`: a rate
 * control's no), or no memory (engine §4.3).
 */
struct bufref *out_get_buf(struct sys_out *o, struct buf_conf *c, bool *blocked)
{
	struct sys_chn *chn = o->cp->chn;
	struct sys_dev *d = chn->dev;
	struct sys_pass *dp = o->cp->dp;
	struct ext_conf ext = o->ext;
	struct sys_allocator *al = NULL;
	struct sys_allocation *a = NULL;
	struct sys_in *in;
	struct bufref *r;
	bool realtime = false, autosync = false, accepted = false, conflict = false, wanted;
	u64 side = 0;
	const char *name = o->name;

	*blocked = false;
	o->alloc_reqs++;
	list_for_each_entry(in, &o->inputs, bind_node) {
		if (in->bind_type == BIND_REALTIME || in->bind_type == BIND_RING)
			realtime = true;
		if (in->bind_type == BIND_AUTOSYNC)
			autosync = true;
	}
	BUG_ON(!o->quota);
	if (!realtime && atomic_read(&o->alive) >= o->quota) {
		if (frc_debug_wants(d, chn->id, o->cp->pass, o->id, 1))
			log_wrn("%s: Total Used Buffer >= Quota (%u)\n", o->name, o->quota);
		else
			log_info("%s: output buffer quota (%u) reached\n", o->name, o->quota);
		return NULL;
	}
	wanted = user_wants(o);
	frc_count_out(o, 0);
	if (list_empty(&o->inputs)) {
		if (!wanted) {
			*blocked = dp->nin != 0;
			return NULL;
		}
	} else {
		list_for_each_entry(in, &o->inputs, bind_node) {
			if (frc_accept_alloc(in, o)) {
				accepted = true;
				if (in->sideband && !conflict) {
					if (!side) {
						side = in->sideband;
					} else if (side != in->sideband) {
						side = 0;
						conflict = true;
					}
				}
			}
			if (c->kind == BUF_FRAME || c->kind == BUF_MULTIPLANE) {
				ext_merge(&ext, &in->ext);
				if (in->ext.flag)
					ext.flag |= EXT_CONSUMER;
				o->clear |= in->clear;
			}
		}
		if (!accepted && !realtime && !wanted) {
			list_for_each_entry(in, &o->inputs, bind_node) {
				frc_step_dispatch(in);
				frc_step_alloc(in);
			}
			*blocked = true;
			return NULL;
		}
		list_for_each_entry(in, &o->inputs, bind_node)
			frc_step_alloc(in);
	}
	if (o->clear)
		ext.flag |= EXT_CLEAR;
	BUG_ON(side & SIDE_ACKED);
	if (c->kind == BUF_FRAME) {
		list_for_each_entry(in, &o->inputs, bind_node) {
			if (in->bind_type == BIND_REALTIME) {
				r = realtime_ref(c, out_ref_released, o, chn->id, &ext);
				if (!r)
					return NULL;
				goto made;
			}
			if (in->bind_type == BIND_RING) {
				if (!in->ring)
					return NULL;
				a = in->ring->ops->alloc(in->ring, "HWRingBuf", c, &ext);
				if (!a)
					return NULL;
				goto wrap;
			}
		}
	} else if (c->kind == BUF_META) {
		al = meta_allocator();
		a = al ? al->ops->alloc(al, "sys-meta", c, &ext) : NULL;
		if (!a) {
			log_wrn("%s: no meta buffer\n", o->name);
			return NULL;
		}
		goto wrap;
	}
	/* the port's private pool, else the allocator a caller set, else the channel's heap */
	al = o->priv_alloc ? o->priv_alloc : o->user_alloc;
	if (al) {
		al->tag_lo = (u32)(uintptr_t)d << 16 | chn->id << 9 | 0x8000;
		al->tag_hi = 0x4D4E0000 | (u32)(uintptr_t)d >> 16;
		a = al->ops->alloc(al, name, c, &ext);
		if (!a)
			return NULL;
	} else {
		al = default_allocator(chn);
		if (al) {
			al->tag_lo = (u32)(uintptr_t)d << 16 | chn->id << 9 | 0x8000;
			al->tag_hi = 0x4D4E0000 | (u32)(uintptr_t)d >> 16;
			a = al->ops->alloc(al, name, c, &ext);
		}
		if (!a) {
			pr_err("%s: no memory for an output buffer (mod %u dev %u chn %u port %u)\n", o->name, d->mod,
			       d->id, chn->id, o->id);
			return NULL;
		}
	}
wrap:
	r = ref_new(a, NULL, out_ref_released, o, chn->id);
	if (!r) {
		a->ops.on_ref(a);
		a->ops.on_unref(a);
		return NULL;
	}
	wrap_allocation(a, o);
	if (c->flags & MAP_VA)
		buf_map_kernel(a, &r->info);
made:
	o->alloc_ok++;
	frc_count_out(o, 1);
	r->info.side_lo = (u32)side;
	r->info.side_hi = (u32)(side >> 32);
	r->conf_flags = c->flags;
	if (autosync && dp->autosync_seq) {
		r->info.seq = dp->autosync_seq[o->id];
		if (++dp->autosync_seq[o->id] == ~0u)
			dp->autosync_seq[o->id] = 0;
	} else {
		r->info.seq = o->seq;
		o->seq = o->seq == 0xfffffffe ? 0 : o->seq + 1;
	}
	return r;
}

/* a buffer the module sent back unshown (output task "rewind"): released; RAW / FBC / realtime count off at once */
void out_rewind(struct bufref *r, bool direct)
{
	struct sys_out *o = r->owner;
	struct sys_allocation *a = r->a;

	if (a && !direct && (r->info.kind == BUF_RAW || r->info.kind == BUF_FBC ||
			     (r->info.kind == BUF_FRAME && r->info.frame.layout != LAYOUT_NORMAL)) &&
	    a->ops.on_release == port_allocation_released) {
		a->ops.on_release = a->own_release;
		a->own_release = NULL;
		a->port = NULL;
		atomic_dec(&o->alive);
	}
	ref_put(r);
	o->dropped++;
}

/* ---- the user FIFO and the back-reference queue ---- */

static void put_all(struct list_head *gone)
{
	struct bufref *r, *n;

	list_for_each_entry_safe(r, n, gone, node) {
		list_del_init(&r->node);
		ref_put(r);
	}
}

/* the user FIFO emptied; the back-reference queue keeps the module's last frames (engine §4.5) */
static void flush_user_fifo(struct sys_out *o)
{
	LIST_HEAD(gone);

	down(&o->lock);
	list_splice_init(&o->fifo, &gone);
	o->fifo_cnt = 0;
	up(&o->lock);
	put_all(&gone);
}

void fifo_add(struct sys_out *o, struct bufref *r)
{
	struct bufref *f;
	s32 room;

	down(&o->lock);
	room = (s32)o->user_depth - atomic_read(&o->user_held);
	if (!out_enabled(o) || room <= 0) {
		up(&o->lock);
		flush_user_fifo(o);
		return;
	}
	f = ref_dup(r, NULL, o, r->chn);
	if (f) {
		list_add_tail(&f->node, &o->fifo);
		o->fifo_cnt++;
		o->fifo_in++;
	}
	while ((s32)o->fifo_cnt > room) {
		struct bufref *old = list_first_entry(&o->fifo, struct bufref, node);

		list_del_init(&old->node);
		o->fifo_cnt--;
		o->fifo_dropped++;
		up(&o->lock);
		ref_put(old);
		down(&o->lock);
	}
	up(&o->lock);
	if (o->poll)
		poll_wake(o->poll);
	dump_wake();
}

/* the port going away: both queues emptied */
void flush_fifo(struct sys_out *o)
{
	LIST_HEAD(gone);

	down(&o->lock);
	list_splice_init(&o->fifo, &gone);
	o->fifo_cnt = 0;
	list_splice_init(&o->bkref, &gone);
	o->bkref_cnt = 0;
	up(&o->lock);
	put_all(&gone);
}

static void bkref_add(struct sys_out *o, struct bufref *r)
{
	struct bufref *k;

	if (!o->bkref_depth)
		return;
	k = ref_dup(r, NULL, o, r->chn);
	if (!k)
		return;
	down(&o->lock);
	list_add_tail(&k->node, &o->bkref);
	o->bkref_cnt++;
	while (o->bkref_cnt > o->bkref_depth) {
		struct bufref *old = list_first_entry(&o->bkref, struct bufref, node);

		list_del_init(&old->node);
		o->bkref_cnt--;
		up(&o->lock);
		ref_put(old);
		down(&o->lock);
	}
	up(&o->lock);
}

/* ---- handing a finished buffer to the consumers, by bind type (engine §4.6) ---- */

static bool skip_port(struct sys_otask *t, u32 p)
{
	return !t->info.buf[p] || t->info.no_buf[p];
}

static struct bufref *ref_of(struct buf_info *b)
{
	return container_of(b, struct bufref, info);
}

/* one consumer gets the producer's finished buffer, if its rate control takes it */
static void offer(struct sys_rt *rt, struct sys_otask *t, struct sys_out *o, struct sys_in *in, struct bufref *r)
{
	if (!in->bound)
		return;
	frc_count_in(in, 1);
	if (!frc_accept_dispatch(in)) {
		frc_step_dispatch(in);
		return;
	}
	frc_step_dispatch(in);
	enqueue_to_input(rt, r, in, o, false);
}

/* what waits at an input port for a task goes: the buffers just come, the queued ones, the ones rewound */
static void drop_waiting(struct sys_in *p)
{
	struct sys_pass *dp = p->cp->dp;
	LIST_HEAD(gone);
	struct bufref *r, *n;

	mutex_lock(&dp->q_lock);
	list_for_each_entry_safe(r, n, &dp->pulses, node)
		if (r->owner == p)
			list_move_tail(&r->node, &gone);
	list_for_each_entry_safe(r, n, &p->queued, port_node) {
		list_del_init(&r->port_node);
		list_move_tail(&r->node, &gone);
	}
	list_for_each_entry_safe(r, n, &p->lazy, port_node) {
		list_del_init(&r->port_node);
		list_move_tail(&r->node, &gone);
	}
	mutex_unlock(&dp->q_lock);
	list_for_each_entry_safe(r, n, &gone, node) {
		list_del_init(&r->node);
		p->dropped++;
		ref_put(r);
	}
}

/* consumers bound REALTIME get the (descriptor) buffer before the producer's task goes to the hardware */
void kick_realtime(struct sys_rt *rt, struct sys_otask *t)
{
	u32 p;

	for (p = 0; p < t->info.nports; p++) {
		struct sys_out *o = &t->cp->out[p];
		struct sys_in *in;

		if (skip_port(t, p))
			continue;
		list_for_each_entry(in, &o->inputs, bind_node) {
			if (in->bind_type != BIND_REALTIME)
				continue;
			/* the two blocks hand each frame over by themselves: a descriptor the consumer has not taken when
			 * the next frame's comes is of a frame that went by */
			drop_waiting(in);
			enqueue_to_input(rt, ref_of(t->info.buf[p]), in, o, false);
			if (in->infer == 2)
				kick_sync_consumer(rt, in->cp->dp, in->cp->chn->id);
			else if (in->infer == 1)
				apply_pulses(in->cp->dp);
		}
	}
}

/* consumers bound neither FRAME_BASE nor REALTIME (HW_RING, HW_AUTOSYNC) get it as soon as the task runs */
void kick_lowlat(struct sys_rt *rt, struct sys_otask *t)
{
	u32 p;

	if (!t)
		return;
	for (p = 0; p < t->info.nports; p++) {
		struct sys_out *o = &t->cp->out[p];
		struct sys_in *in;

		if (skip_port(t, p))
			continue;
		list_for_each_entry(in, &o->inputs, bind_node) {
			if (in->bind_type == BIND_FRAME || in->bind_type == BIND_REALTIME)
				continue;
			offer(rt, t, o, in, ref_of(t->info.buf[p]));
			if (in->infer >= 2)
				kick_sync_consumer(rt, in->cp->dp, in->cp->chn->id);
		}
	}
}

/* FRAME_BASE consumers get it when the producer's task has finished */
void dispatch_frame_base(struct sys_rt *rt, struct sys_otask *t)
{
	u32 p;

	for (p = 0; p < t->info.nports; p++) {
		struct sys_out *o = &t->cp->out[p];
		struct sys_in *in;

		if (skip_port(t, p))
			continue;
		list_for_each_entry(in, &o->inputs, bind_node) {
			if (in->bind_type == BIND_FRAME) {
				offer(rt, t, o, in, ref_of(t->info.buf[p]));
				if (in->infer == 2)
					kick_sync_consumer(rt, in->cp->dp, in->cp->chn->id);
			} else if (in->bind_type == BIND_RING || in->bind_type == BIND_AUTOSYNC) {
				/* the early copies still waiting at a ring consumer are the stale ones */
				frc_step_dispatch(in);
			}
		}
	}
}

/* the output task is done: consumers first, then the user FIFO, the back-reference queue, the counters */
void finish_out_task(struct sys_rt *rt, struct sys_otask *t)
{
	u32 p;

	if (!t->direct_only)
		dispatch_frame_base(rt, t);
	for (p = 0; p < t->cp->nout && p < MAX_OUT; p++) {
		struct sys_out *o = &t->cp->out[p];
		struct bufref *r;
		struct buf_info *b = t->info.buf[p];

		if (!b)
			continue;
		r = ref_of(b);
		if (t->info.rewind[p]) {
			out_rewind(r, t->direct_only);
			continue;
		}
		if (r->a && r->a->ops.hook)
			r->a->ops.hook(r->a);
		if (r->a && r->a->ops.on_release != NULL) {
			if (b->kind == BUF_RAW && b->raw.va && b->raw.content)
				mem_flush((void *)(uintptr_t)b->raw.va, b->raw.content);
			else if (b->kind != BUF_META && b->kind != BUF_RAW && b->frame.va[0] && b->frame.va[0] != REALTIME_MAGIC)
				mem_flush((void *)(uintptr_t)b->frame.va[0], b->frame.size);
		}
		/* a sideband message nobody acknowledged does not travel */
		if (!(b->side_hi & 0x10000000))
			b->side_lo = b->side_hi = 0;
		if (!t->direct_only) {
			if (!o->lowlat || (t->info.lowlat_due & (1u << p)))
				fifo_add(o, r);
			bkref_add(o, r);
		}
		o->finished++;
		ref_put(r);
	}
	if (t->direct)
		direct_buf_done(t->direct);
	list_del(&t->round_node);
	kfree(t);
}

/* the task never ran: its buffers go back unshown */
void drop_out_task(struct sys_rt *rt, struct sys_otask *t)
{
	u32 p;

	for (p = 0; p < t->cp->nout && p < MAX_OUT; p++)
		if (t->info.buf[p])
			out_rewind(ref_of(t->info.buf[p]), t->direct_only);
	if (t->direct)
		direct_buf_done(t->direct);
	list_del(&t->round_node);
	kfree(t);
}

/* a partly written frame of a low-latency port goes to the user FIFO at once (CheckOutputTaskStatus 4) */
void deliver_lowlat(struct sys_otask *t)
{
	u32 p;

	for (p = 0; p < t->info.nports; p++) {
		struct sys_out *o = &t->cp->out[p];

		if (!o->lowlat || !(t->info.lowlat_due & (1u << p)) || !t->info.buf[p])
			continue;
		fifo_add(o, ref_of(t->info.buf[p]));
		t->info.lowlat_due &= ~(1u << p);
	}
}

/* ======================================================================================================== */
/* the consumer side: input queues (engine §4.5, §6.3)                                                       */
/* ======================================================================================================== */

static void bound_ref_released(struct bufref *r, void *owner)
{
	struct sys_in *p = owner;

	atomic_dec(&p->bound_queued);
	wake_up(&p->slot_wq);
}

static void inject_ref_released(struct bufref *r, void *owner)
{
	struct sys_in *p = owner;

	atomic_dec(&p->user_queued);
	wake_up(&p->slot_wq);
}

/* a buffer joins a consumer's queues; its time is when it came */
int enqueue_to_input(struct sys_rt *rt, struct bufref *r, struct sys_in *p, struct sys_out *from, bool inject)
{
	struct sys_pass *dp = p->cp->dp;
	struct bufref *q, *src = r;

	if (!in_enabled(p))
		return 0;
	down(&p->lock);
	if (p->keep_last) {
		if (!p->last) {
			p->last = ref_dup(r, bound_ref_released, p, p->cp->chn->id);
			if (p->last)
				atomic_inc(&p->bound_queued);
		} else {
			src = p->last;
		}
	} else if (p->last) {
		ref_put(p->last);
		p->last = NULL;
	}
	if (sram_change && p->bind_type == BIND_FRAME && from &&
	    atomic_read(&p->bound_queued) + 1 >= atomic_read(&from->alive)) {
		up(&p->lock);
		return 0;
	}
	q = ref_dup(src, inject ? inject_ref_released : bound_ref_released, p, p->cp->chn->id);
	if (!q) {
		up(&p->lock);
		return E_NOMEM;
	}
	if (inject) {
		q->peer_seq = ~0u;
		atomic_inc(&p->user_queued);
	} else {
		q->peer_seq = dp->root ? ~0u : (rt ? (u32)(uintptr_t)rt->owner : 0);
		atomic_inc(&p->bound_queued);
	}
	up(&p->lock);
	q->queued = sys_mono_ns();
	q->owner = p;
	mutex_lock(&dp->q_lock);
	list_add_tail(&q->node, &dp->pulses);
	dp->pulse = true;
	mutex_unlock(&dp->q_lock);
	if (dp->root || p->bind_type == BIND_FRAME || inject)
		apply_pulses(dp);
	atomic_inc(&dp->wake);
	wake_up(&dp->in_wq);
	return 0;
}

/* insert by time into the working queue and into its port's own list, oldest first */
static void place(struct sys_pass *dp, struct bufref *r, bool lazy)
{
	struct sys_in *p = r->owner;
	struct list_head *q = lazy ? &dp->lazy : &dp->working, *pq = lazy ? &p->lazy : &p->queued, *at;
	struct bufref *x;

	at = q;
	list_for_each_entry(x, q, node)
		if (x->queued > r->queued) {
			at = &x->node;
			break;
		}
	list_add_tail(&r->node, at);
	at = pq;
	list_for_each_entry(x, pq, port_node) {
		BUG_ON(x->chn != r->chn);
		if (x->queued > r->queued) {
			at = &x->port_node;
			break;
		}
	}
	list_add_tail(&r->port_node, at);
	r->lazy = lazy;
}

/* the new buffers become workable */
void apply_pulses(struct sys_pass *dp)
{
	struct bufref *r, *n;
	LIST_HEAD(copies);

	mutex_lock(&dp->q_lock);
	list_for_each_entry_safe(r, n, &dp->pulses, node) {
		struct sys_in *p = r->owner;

		list_del_init(&r->node);
		if (!in_enabled(p)) {
			mutex_unlock(&dp->q_lock);
			ref_put(r);
			mutex_lock(&dp->q_lock);
			continue;
		}
		place(dp, r, false);
		if (r->release == inject_ref_released)
			p->inject_q_cnt++;
		else
			p->bind_q_cnt++;
		/* a dump_buffer job of the port gets a copy of what came in */
		if (unlikely(r->release == inject_ref_released ? p->dump_inject : p->dump_bind)) {
			struct bufref *c = ref_dup(r, NULL, p, r->chn);

			if (c)
				list_add_tail(&c->node, &copies);
		}
	}
	dp->pulse = false;
	dp->applied++;
	mutex_unlock(&dp->q_lock);
	list_for_each_entry_safe(r, n, &copies, node) {
		list_del_init(&r->node);
		dump_offer(r->owner, r);
	}
}

/* only the newest set counts: what was waiting and was not taken goes (the run in a producer's thread) */
void apply_pulses_latest(struct sys_pass *dp)
{
	LIST_HEAD(old);
	struct bufref *r, *n;
	bool fresh;

	mutex_lock(&dp->q_lock);
	fresh = !list_empty(&dp->pulses);
	if (fresh) {
		list_for_each_entry_safe(r, n, &dp->working, node) {
			list_del_init(&r->node);
			list_del_init(&r->port_node);
			list_add_tail(&r->node, &old);
		}
	}
	mutex_unlock(&dp->q_lock);
	list_for_each_entry_safe(r, n, &old, node) {
		list_del_init(&r->node);
		ref_put(r);
	}
	apply_pulses(dp);
}

void in_finish_buf(struct bufref *r)
{
	struct sys_in *p = r->owner;

	if (p && !r->direct)
		p->finished++;
	ref_put(r);
}

void in_rewind_buf(struct bufref *r, bool lazy)
{
	struct sys_in *p = r->owner;
	struct sys_pass *dp = p->cp->dp;

	if (!in_enabled(p)) {
		ref_put(r);
		return;
	}
	p->rewound++;
	mutex_lock(&dp->q_lock);
	place(dp, r, lazy);
	mutex_unlock(&dp->q_lock);
}

/* every buffer queued at one input port goes */
void drain_inputs(struct sys_in *p)
{
	drop_waiting(p);
	down(&p->lock);
	if (p->last) {
		ref_put(p->last);
		p->last = NULL;
	}
	up(&p->lock);
}

void port_drop_all(struct sys_cpass *cp)
{
	u32 k;

	for (k = 0; k < cp->nin; k++) {
		drain_inputs(&cp->in[k]);
		allocator_unref(cp->in[k].user_alloc);
		cp->in[k].user_alloc = NULL;
		allocator_unref(cp->in[k].ring);
		cp->in[k].ring = NULL;
	}
	for (k = 0; k < cp->nout; k++) {
		flush_fifo(&cp->out[k]);
		allocator_unref(cp->out[k].user_alloc);
		cp->out[k].user_alloc = NULL;
	}
}

/* the oldest queued buffer of each input port of a channel, due by `now`, taken into a task */
int take_inputs(struct sys_task *t, struct sys_cpass *cp, bool lazy, u64 now)
{
	struct sys_pass *dp = cp->dp;
	u32 k, n = 0;

	mutex_lock(&dp->q_lock);
	for (k = 0; k < cp->nin; k++) {
		struct sys_in *p = &cp->in[k];
		struct list_head *pq = lazy ? &p->lazy : &p->queued;
		struct bufref *r;

		if (list_empty(pq))
			continue;
		r = list_first_entry(pq, struct bufref, port_node);
		if (r->queued > now)
			continue;
		list_del_init(&r->port_node);
		list_del_init(&r->node);
		if (r->release == inject_ref_released && p->inject_q_cnt)
			p->inject_q_cnt--;
		else if (p->bind_q_cnt)
			p->bind_q_cnt--;
		t->ref[k] = r;
		t->info.buf[k] = &r->info;
		if (r->direct)
			t->direct = r->direct;
		t->info.nbufs = k + 1;
		if (r->info.pts < t->min_pts)
			t->min_pts = r->info.pts;
		if (!n++)
			t->first_queued = r->queued;
	}
	mutex_unlock(&dp->q_lock);
	return n;
}

/* ======================================================================================================== */
/* buffer handles of a process (ifaces §2.4, §3.2)                                                           */
/* ======================================================================================================== */

enum { H_IN = 0, H_OUT = 1, H_MAP = 2, H_MMA = 3, H_PRIV = 4 };
#define H_IN_FIRST	0x40
#define H_OUT_FIRST	0x2000
#define H_END		0x4000

struct picture;

struct handle {
	struct list_head node;
	u32 kind;
	struct bufref *r;
	struct chnport cp;
	u32 flags;
	pid_t tgid;
	u64 addr;
	s32 id;
	bool mapped;
	struct sys_in *in;
	struct sys_out *out;
	struct picture *pic;
	void *dev;
};

static DEFINE_IDR(handles);
static DEFINE_MUTEX(handles_lock);
static LIST_HEAD(records);		/* every record: the handles and the allocations a process holds */

static struct handle *handle_new(u32 kind, pid_t tgid)
{
	struct handle *h = kzalloc(sizeof(*h), GFP_KERNEL);
	int id = 0;

	if (!h)
		return NULL;
	h->kind = kind;
	h->tgid = tgid;
	mutex_lock(&handles_lock);
	if (kind == H_IN || kind == H_OUT || kind == H_MAP) {
		id = idr_alloc(&handles, h, kind == H_OUT ? H_OUT_FIRST : H_IN_FIRST,
			       kind == H_OUT ? H_END : H_OUT_FIRST, GFP_KERNEL);
		if (id < 0) {
			mutex_unlock(&handles_lock);
			kfree(h);
			return NULL;
		}
	}
	h->id = id;
	list_add_tail(&h->node, &records);
	mutex_unlock(&handles_lock);
	return h;
}

static struct handle *handle_get(s32 id, u32 kind_mask)
{
	struct handle *h;

	mutex_lock(&handles_lock);
	h = idr_find(&handles, id);
	if (h && !(kind_mask & (1u << h->kind)))
		h = NULL;
	mutex_unlock(&handles_lock);
	return h;
}

static void handle_free(struct handle *h)
{
	mutex_lock(&handles_lock);
	if (h->kind == H_IN || h->kind == H_OUT || h->kind == H_MAP)
		idr_remove(&handles, h->id);
	list_del(&h->node);
	mutex_unlock(&handles_lock);
	kfree(h);
}

int mma_record_user(u64 pa, pid_t tgid, u32 kind)
{
	struct handle *h = handle_new(kind, tgid);

	if (!h)
		return E_NOMEM;
	h->addr = pa;
	return 0;
}

static void mma_record_drop(u64 pa)
{
	struct handle *h, *n;

	mutex_lock(&handles_lock);
	list_for_each_entry_safe(h, n, &records, node)
		if ((h->kind == H_MMA || h->kind == H_PRIV) && h->addr == pa) {
			list_del(&h->node);
			kfree(h);
			break;
		}
	mutex_unlock(&handles_lock);
}

int user_mma_free(u64 pa)
{
	int r = mma_free(pa);

	if (!r)
		mma_record_drop(pa);
	return r;
}

/* map a buffer into the caller (flags bit 31), unless the caller is a kernel thread */
static int map_for_caller(struct bufref *r, u32 flags, bool *mapped)
{
	*mapped = false;
	if (!(flags & MAP_VA) || !r->a)
		return 0;
	if (current->mm) {
		if (buf_map_user(r->a, &r->info))
			return E_FAILED;
		*mapped = true;
		return 0;
	}
	return buf_map_kernel(r->a, &r->info) ? E_FAILED : 0;
}

/* ioctl 0x13: the oldest buffer of the port's user FIFO */
int user_out_get(struct chnport *cp, struct buf_info *info, s32 *handle, u32 flags, pid_t tgid)
{
	struct sys_out *o = out_by_chnport(cp);
	struct bufref *f, *r;
	struct handle *h;
	bool mapped;

	*handle = -1;
	if (!o)
		return E_PARAM;
	down(&o->lock);
	if (list_empty(&o->fifo)) {
		up(&o->lock);
		if (!o->user_depth)
			graph_dirty();
		return E_NOBUF;
	}
	f = list_first_entry(&o->fifo, struct bufref, node);
	list_del_init(&f->node);
	o->fifo_cnt--;
	atomic_inc(&o->user_held);
	up(&o->lock);
	r = ref_dup(f, user_ref_released, o, f->chn);
	ref_put(f);
	if (!r) {
		atomic_dec(&o->user_held);
		return E_NOMEM;
	}
	h = handle_new(H_OUT, tgid);
	if (!h) {
		ref_put(r);
		return E_NOMEM;
	}
	if (map_for_caller(r, flags, &mapped)) {
		handle_free(h);
		ref_put(r);
		return E_FAILED;
	}
	h->r = r;
	h->cp = *cp;
	h->flags = flags;
	h->mapped = mapped;
	h->out = o;
	*info = r->info;
	*handle = h->id;
	return 0;
}

int out_kernel_get(struct chnport *cp, struct buf_info *info, s32 *handle, u32 flags)
{
	return user_out_get(cp, info, handle, flags, current->mm ? current->tgid : -1);
}

static void handle_release(struct handle *h)
{
	if (h->mapped && h->r && h->r->a)
		buf_unmap_user(h->r->a);
	ref_put(h->r);
	handle_free(h);
}

int user_out_put(s32 id)
{
	struct handle *h = handle_get(id, 1u << H_OUT);

	if (!h)
		return E_PARAM;
	handle_release(h);
	return 0;
}

#define USER_SLOTS	4

/* ioctl 0x11: an empty buffer user space fills and then puts into an input port */
int user_in_get(struct chnport *cp, struct buf_conf *c, struct buf_info *info, s32 *handle, s32 ms, u32 flags,
		pid_t tgid)
{
	struct sys_in *p = in_by_chnport(cp);
	struct sys_allocator *al;
	struct sys_allocation *a;
	struct bufref *r;
	struct handle *h;
	long left = ms < 0 ? 2 : msecs_to_jiffies(ms);
	bool mapped;

	*handle = -1;
	if (!p || !in_enabled(p))
		return E_NOBUF;
	while (atomic_read(&p->user_held) + atomic_read(&p->user_queued) >= USER_SLOTS) {
		left = wait_event_timeout(p->slot_wq,
					  atomic_read(&p->user_held) + atomic_read(&p->user_queued) < USER_SLOTS, left);
		if (!left)
			return E_NOBUF;
	}
	al = p->user_alloc ? p->user_alloc : default_allocator(p->cp->chn);
	if (!al)
		return E_NOBUF;
	a = al->ops->alloc(al, p->name, c, &p->ext);
	if (!a)
		return E_NOBUF;
	r = ref_new(a, NULL, NULL, p, p->cp->chn->id);
	if (!r) {
		a->ops.on_ref(a);
		a->ops.on_unref(a);
		return E_NOBUF;
	}
	h = handle_new(H_IN, tgid);
	if (!h || map_for_caller(r, flags, &mapped)) {
		if (h)
			handle_free(h);
		ref_put(r);
		return E_NOBUF;
	}
	atomic_inc(&p->user_held);
	h->r = r;
	h->cp = *cp;
	h->in = p;
	h->flags = flags;
	h->mapped = mapped;
	*info = r->info;
	*handle = h->id;
	if (!p->bound)
		graph_dirty();
	return 0;
}

/* the filled buffer goes into the port, or is dropped (ioctl 0x12) */
int user_in_put(s32 id, struct buf_info *b, bool drop)
{
	struct handle *h = handle_get(id, 1u << H_IN);
	struct bufref *r;
	struct sys_in *p;
	u32 i;

	if (!h)
		return E_PARAM;
	r = h->r;
	p = h->in;
	h->r = NULL;
	if (h->mapped && r->a)
		buf_unmap_user(r->a);
	atomic_dec(&p->user_held);
	wake_up(&p->slot_wq);
	handle_free(h);
	if (drop) {
		if (r->a && r->a->ops.vunmap_kern)
			r->a->ops.vunmap_kern(r->a);
		ref_put(r);
		return 0;
	}
	r->info.pts = b->pts;
	r->info.eos = b->eos;
	switch (r->info.kind) {
	case BUF_RAW:
		if (b->raw.content > r->info.raw.size) {
			ref_put(r);
			return E_PARAM;
		}
		r->info.raw.content = b->raw.content;
		break;
	case BUF_FRAME:
		r->info.side_lo = b->side_lo;
		r->info.side_hi = b->side_hi;
		r->info.frame.tile = b->frame.tile;
		r->info.frame.compress = b->frame.compress;
		r->info.frame.field = b->frame.field;
		r->info.frame.crop_x = b->frame.crop_x;
		r->info.frame.crop_y = b->frame.crop_y;
		r->info.frame.crop_w = b->frame.crop_w;
		r->info.frame.crop_h = b->frame.crop_h;
		break;
	case BUF_MULTIPLANE:
		for (i = 0; i < 4; i++) {
			r->info.planes.p[i].frame_id = b->planes.p[i].frame_id;
		}
		break;
	}
	r->info.seq = ~0u;
	if (r->a && r->a->ops.vunmap_kern)
		r->a->ops.vunmap_kern(r->a);
	enqueue_to_input(NULL, r, p, NULL, true);
	ref_put(r);
	return 0;
}

/* an output buffer the user holds goes straight into an input port (ioctl 0x1b) */
int user_inject(s32 id, struct chnport *dst)
{
	struct handle *h = handle_get(id, 1u << H_OUT);
	struct sys_in *p = in_by_chnport(dst);
	int r;

	if (!h)
		return E_PARAM;
	if (!p)
		return E_PARAM;
	if (h->mapped && h->r->a)
		buf_unmap_user(h->r->a);
	h->mapped = false;
	r = enqueue_to_input(NULL, h->r, p, NULL, true) ? E_NOMEM : 0;
	handle_release(h);
	return r;
}

int user_dup(s32 id, s32 *dup)
{
	struct handle *h = handle_get(id, 1u << H_IN | 1u << H_OUT), *n;
	bool mapped;

	*dup = -1;
	if (!h)
		return E_PARAM;
	n = handle_new(h->kind, h->tgid);
	if (!n)
		return E_NOMEM;
	n->r = ref_dup(h->r, h->r->release, h->r->owner, h->r->chn);
	if (!n->r) {
		handle_free(n);
		return E_NOMEM;
	}
	if (h->mapped)
		map_for_caller(n->r, MAP_VA, &mapped);
	n->mapped = h->mapped;
	n->cp = h->cp;
	n->in = h->in;
	n->out = h->out;
	n->flags = h->flags;
	if (h->kind == H_OUT)
		atomic_inc(&h->out->user_held);
	else
		atomic_inc(&h->in->user_held);
	*dup = n->id;
	return 0;
}

/* mi_shadow's mapping of a buffer into the current process without a buffer handle: the token is a record */
int map_buf_multi(void *dev, struct buf_info *b, s32 *token, u32 a4, u8 flush)
{
	struct bufref *r = container_of(b, struct bufref, info);
	struct handle *h;

	if (!b || !r->a)
		return E_NOBUF;
	h = handle_new(H_MAP, current->tgid);
	if (!h)
		return E_NOMEM;
	if (buf_map_user(r->a, b)) {
		handle_free(h);
		return E_FAILED;
	}
	if (flush && b->kind == BUF_FRAME && b->frame.va[0])
		mem_flush((void *)(uintptr_t)b->frame.va[0], b->frame.size);
	h->r = r;
	h->dev = dev;
	*token = h->id;
	return 0;
}

struct buf_info *unmap_buf_multi(void *dev, s32 token, u32 a4)
{
	struct handle *h = handle_get(token, 1u << H_MAP);
	struct buf_info *b;

	BUG_ON(!h || h->dev != dev);
	b = &h->r->info;
	buf_unmap_user(h->r->a);
	handle_free(h);
	return b;
}

/* ---- user pictures: one filled buffer injected again and again at a rate (ioctls 0x29–0x2b) ---- */

struct picture {
	struct task_struct *thread;
	u32 fps;
	wait_queue_head_t wq;
	atomic_t tick, enabled;
	u32 timer;
	struct handle *h;
	struct sys_in *in;
};

static void picture_tick(void *arg)
{
	struct picture *pic = arg;

	atomic_set(&pic->tick, 1);
	wake_up(&pic->wq);
}

static int picture_worker(void *arg)
{
	struct picture *pic = arg;

	while (!kthread_should_stop()) {
		wait_event_timeout(pic->wq, atomic_read(&pic->tick) || kthread_should_stop(), HZ);
		if (!atomic_xchg(&pic->tick, 0) || !atomic_read(&pic->enabled))
			continue;
		pic->h->r->info.seq = ~0u;
		enqueue_to_input(NULL, pic->h->r, pic->in, NULL, true);
	}
	return 0;
}

int user_picture_set(s32 id, struct buf_info *b, u32 fps)
{
	struct handle *h = handle_get(id, 1u << H_IN);
	struct picture *pic;

	if (!h || fps < 1 || fps > 1000)
		return E_PARAM;
	if (h->pic || h->in->picture_mode)
		return E_BUSY;
	pic = kzalloc(sizeof(*pic), GFP_KERNEL);
	if (!pic)
		return E_NOMEM;
	pic->fps = fps;
	pic->h = h;
	pic->in = h->in;
	init_waitqueue_head(&pic->wq);
	h->r->info.pts = b->pts;
	pic->thread = kthread_run(picture_worker, pic, "mi_sys_userpic");
	if (IS_ERR(pic->thread)) {
		kfree(pic);
		return E_FAILED;
	}
	h->pic = pic;
	return 0;
}

int user_picture_enable(s32 id)
{
	struct handle *h = handle_get(id, 1u << H_IN);
	struct picture *pic = h ? h->pic : NULL;

	if (!pic)
		return E_PARAM;
	if (pic->in->bound)
		return E_FAILED;
	if (hwtimer_register(sys_self, picture_tick, pic, 1000 / pic->fps, &pic->timer))
		return E_FAILED;
	pic->in->picture_mode = true;
	atomic_set(&pic->enabled, 1);
	hwtimer_enable(sys_self, pic->timer);
	return 0;
}

int user_picture_disable(s32 id)
{
	struct handle *h = handle_get(id, 1u << H_IN);
	struct picture *pic = h ? h->pic : NULL;

	if (!pic)
		return E_PARAM;
	pic->in->picture_mode = false;
	atomic_set(&pic->enabled, 0);
	kthread_stop(pic->thread);
	hwtimer_disable(sys_self, pic->timer);
	hwtimer_unregister(sys_self, pic->timer);
	h->pic = NULL;
	kfree(pic);
	return user_in_put(id, &h->r->info, true);
}

/* a process closed /dev/mi_sys: everything recorded for it goes (ifaces §2.4) */
void handles_free_process(pid_t tgid)
{
	struct handle *h, *n;
	LIST_HEAD(mine);

	mutex_lock(&handles_lock);
	list_for_each_entry_safe(h, n, &records, node)
		if (h->tgid == tgid)
			list_move_tail(&h->node, &mine);
	mutex_unlock(&handles_lock);
	list_for_each_entry_safe(h, n, &mine, node) {
		mutex_lock(&handles_lock);
		list_add_tail(&h->node, &records);
		mutex_unlock(&handles_lock);
		switch (h->kind) {
		case H_IN:
			if (h->pic) {
				user_picture_disable(h->id);
				break;
			}
			user_in_put(h->id, &h->r->info, true);
			break;
		case H_OUT:
			handle_release(h);
			break;
		case H_MAP:
			buf_unmap_user(h->r->a);
			handle_free(h);
			break;
		case H_MMA:
		case H_PRIV: {
			u64 pa = h->addr;

			handle_free(h);
			mma_free(pa);
			break;
		}
		}
	}
}

int handles_init(void)
{
	ref_cache = kmem_cache_create("mi_sys_bufref", sizeof(struct bufref), 0, 0, NULL);
	return ref_cache ? 0 : E_NOMEM;
}

void handles_exit(void)
{
	idr_destroy(&handles);
	kmem_cache_destroy(ref_cache);
}
