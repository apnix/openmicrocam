// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_vdisp: the frames (spec §4, §5.1, §5.2).
 *
 * An output frame is asked of mi_sys while fewer than `vdisp_bufq_depth` are open. Each normal channel's producer
 * allocates through our allocator: what it gets is its rectangle inside the oldest open frame it has not yet written,
 * so it writes the output in place. A frame is finished when every enabled normal channel has released its place in
 * it, or, past its deadline, when nothing is still being written into it (also a frame nothing was allocated into);
 * then the channels that gave nothing are copied from the previous frame, the overlay channels' newest buffers are
 * copied on top, and what nobody covered is painted with the background colour. Copies and fills are mi_sys's BDMA calls.
 */
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/hash.h>
#include <linux/mm.h>
#include "vdisp.h"

#define TOLERANCE	500000		/* µs a producer's frame may be off the output frame's time */
#define EARLY_MAX	31		/* refusals in a row before a producer's time is taken as the new base */
#define WAIT_US		10000		/* a late frame waits for its channels while its deadline is this far */

static void *allocator_ops[5], *place_ops[8];

static u32 bit(u32 chn)
{
	return 1u << chn;
}

/* the part of a rectangle inside the frame */
static u32 inside(u32 at, u32 len, u32 size)
{
	return at >= size ? 0 : at + len <= size ? len : size - at;
}

/* a pixel's byte offset in plane p of a YUYV or NV12 frame */
static u32 offset(u32 fmt, u32 p, u32 stride, u32 x, u32 y)
{
	if (fmt == F_YUYV)
		return y * stride + 2 * x;
	return (p ? y / 2 : y) * stride + x;
}

/* ---- places: the hash by plane-0 address, for an input task to find its place ---- */

static struct vplace *place_find(struct vdisp_dev *d, u64 pa)
{
	struct vplace *v;

	hlist_for_each_entry(v, &d->places[hash_64(pa, 6)], hash)
		if (v->head.info.frame.pa[0] == pa)
			return v;
	return NULL;
}

/*
 * A channel is done with its place in f (spec §4.4): `drew` when its picture came as an input task, so it stays in
 * the frame; a place released without one (the producer dropped it) is filled from the previous frame instead.
 */
static void frame_fill(struct vdisp_dev *d, struct vframe *f, u32 chn, struct rect *r, bool drew)
{
	f->filled |= bit(chn);
	if (drew && !(f->drawn & bit(chn))) {
		f->drawn |= bit(chn);
		f->rects[chn] = *r;
	}
	if ((f->filled & d->enabled_mask) == d->enabled_mask)
		f->flags |= F_COMPLETE;
}

/* the frame after f that still takes allocations; NULL: none yet */
static struct vframe *next_open(struct vdisp_dev *d, struct vframe *f)
{
	list_for_each_entry_continue(f, &d->frames, node)
		if (!(f->flags & F_SKIP))
			return f;
	return NULL;
}

static struct vframe *first_open(struct vdisp_dev *d)
{
	struct vframe *f;

	list_for_each_entry(f, &d->frames, node)
		if (!(f->flags & F_SKIP))
			return f;
	return NULL;
}

/* every channel aiming at f aims at the next frame instead */
static void move_on(struct vdisp_dev *d, struct vframe *f)
{
	u32 c;

	for (c = 0; c < NORMAL; c++)
		if (d->chn[c].target == f)
			d->chn[c].target = next_open(d, f);
}

/* ---- the allocation callbacks (spec §5.2) ---- */

static void place_release(void *p)
{
	struct vplace *v = p;
	struct vdisp_dev *d = v->d;
	unsigned long fl;

	spin_lock_irqsave(&d->q, fl);
	hlist_del(&v->hash);
	v->f->inflight--;
	frame_fill(d, v->f, v->chn, &v->r, false);
	spin_unlock_irqrestore(&d->q, fl);
	if (v->kva)
		mi_sys_UnVmap(v->kva);
	kfree(v);
}

/* the whole frame mapped; the answer is plane 0 of the place */
static void *place_vmap(void *p)
{
	struct vplace *v = p;

	if (v->head.info.kind != BUF_FRAME)
		return NULL;
	if (!v->kva)
		v->kva = mi_sys_Vmap(v->f->pa[0], v->f->size, 1);
	return v->kva ? (u8 *)v->kva + (v->head.info.frame.pa[0] - v->f->pa[0]) : NULL;
}

static void place_vunmap(void *p)
{
	struct vplace *v = p;

	if (v->kva)
		mi_sys_UnVmap(v->kva);
	v->kva = NULL;
}

/* the whole frame into the calling process, from its page */
static void *map_user(u64 pa, u32 len)
{
	void *va = NULL;

	if (mi_sys_Mmap(pa & ~0xfffull, PAGE_ALIGN(len + (pa & 0xfff)), &va, 1) || !va)
		return NULL;
	return (u8 *)va + (pa & 0xfff);
}

static void *place_map(void *p)
{
	struct vplace *v = p;

	if (!v->uva) {
		v->map_len = v->f->size;
		v->uva = map_user(v->f->pa[0], v->map_len);
	}
	return v->uva ? (u8 *)v->uva + (v->head.info.frame.pa[0] - v->f->pa[0]) : NULL;
}

static void place_unmap(void *p)
{
	struct vplace *v = p;

	if (v->uva)
		mi_sys_Munmap((void *)((uintptr_t)v->uva & ~0xfffu), PAGE_ALIGN(v->map_len + (v->f->pa[0] & 0xfff)));
	v->uva = NULL;
}

/* may the producer's frame of time pts go into frame f? (spec §5.1 sba_alloc) */
static bool in_time(struct vchn *c, struct vframe *f, u64 pts)
{
	s64 t;

	if (!c->pts_set) {
		c->pts_off = (s64)(f->pts - pts);
		c->pts_set = true;
		return true;
	}
	t = (s64)pts + c->pts_off;
	if (t > (s64)f->pts + TOLERANCE) {
		c->pts_off = (s64)(f->pts - pts);
	} else if (t + TOLERANCE < (s64)f->pts) {
		if ((s64)f->pts - t < 1000000 && c->early < EARLY_MAX) {
			c->early++;
			return false;
		}
		c->pts_off = (s64)(f->pts - pts);
	}
	c->early = 0;
	return true;
}

static void *place_alloc(void *allocator, const char *owner, struct buf_conf *conf, struct ext_conf *e)
{
	struct valloc *al = allocator;
	struct vdisp_dev *d = al->d;
	struct vchn *c = &d->chn[al->chn];
	struct vplace *v;
	struct vframe *f;
	struct frame_data *fd;
	unsigned long fl;
	u32 p, w, h;

	if (conf->kind != BUF_FRAME)
		return NULL;
	v = kzalloc(sizeof(*v), GFP_ATOMIC);
	if (!v)
		return NULL;
	spin_lock_irqsave(&d->q, fl);
	f = c->target;
	if (!d->accepting || !c->place || !c->place_on || !f || (!(c->a.free_run & 1) && !in_time(c, f, conf->pts))) {
		spin_unlock_irqrestore(&d->q, fl);
		kfree(v);
		return NULL;
	}
	generic_allocation_init(v, place_ops);
	v->d = d;
	v->f = f;
	v->chn = al->chn;
	v->r = (struct rect){ c->a.x, c->a.y, c->a.w, c->a.h };
	f->taken |= bit(al->chn);
	f->inflight++;
	f->flags &= ~F_FRESH;
	c->target = next_open(d, f);
	c->allocs++;
	w = inside(v->r.x, v->r.w, f->w);
	h = inside(v->r.y, v->r.h, f->h);
	v->head.info.pts = conf->pts;
	v->head.info.kind = BUF_FRAME;
	fd = &v->head.info.frame;
	fd->fmt = f->fmt;
	fd->layout = 2;
	fd->w = w;
	fd->h = h;
	fd->size = f->fmt == F_YUYV ? w * 2 * h : w * h * 3 / 2;
	for (p = 0; p < f->planes; p++) {
		fd->stride[p] = f->stride[p];
		fd->pa[p] = f->pa[p] + offset(f->fmt, p, f->stride[p], v->r.x, v->r.y);
	}
	hlist_add_head(&v->hash, &d->places[hash_64(fd->pa[0], 6)]);
	spin_unlock_irqrestore(&d->q, fl);
	return v;
}

static int allocator_suit(void *a, struct buf_conf *c)
{
	return 0x7fffffff;
}

static void allocator_release(void *a)
{
	struct valloc *al = a;

	atomic_dec(&al->d->allocators);
	kfree(al);
}

struct valloc *valloc_new(struct vdisp_dev *d, u32 chn)
{
	struct valloc *a = kzalloc(sizeof(*a), GFP_KERNEL);

	if (!a)
		return NULL;
	generic_allocator_init(a, allocator_ops);
	a->d = d;
	a->chn = chn;
	atomic_inc(&d->allocators);
	return a;
}

/* an allocator mi_sys never took (it holds no reference of ours: a new one has none) */
void valloc_put(struct valloc *a)
{
	if (a)
		allocator_release(a);
}

/* ---- the channels' places (spec §5.1) ---- */

/* the frame a channel's next allocation goes into, or the id the next queued frame will get */
static u32 next_frame_id(struct vdisp_dev *d, struct vchn *c)
{
	return c->target ? c->target->id : d->next_id;
}

/* a normal channel's rectangle (re)registered: it keeps its target and time base */
void place_set(struct vdisp_dev *d, u32 chn)
{
	struct vchn *c = &d->chn[chn];
	unsigned long fl;

	spin_lock_irqsave(&d->q, fl);
	if (!c->place) {
		c->place = true;
		c->target = first_open(d);
		c->pts_set = false;
		c->early = 0;
	}
	c->first_id = next_frame_id(d, c);
	spin_unlock_irqrestore(&d->q, fl);
}

void place_enable(struct vdisp_dev *d, u32 chn, bool on)
{
	unsigned long fl;

	spin_lock_irqsave(&d->q, fl);
	d->chn[chn].place_on = on;
	spin_unlock_irqrestore(&d->q, fl);
}

void frames_accept(struct vdisp_dev *d, bool on)
{
	unsigned long fl;

	spin_lock_irqsave(&d->q, fl);
	d->accepting = on;
	spin_unlock_irqrestore(&d->q, fl);
}

/* something is still being written into a queued frame */
bool frames_busy(struct vdisp_dev *d)
{
	struct vframe *f;
	unsigned long fl;
	bool busy = false;

	spin_lock_irqsave(&d->q, fl);
	list_for_each_entry(f, &d->frames, node)
		busy |= f->inflight != 0;
	spin_unlock_irqrestore(&d->q, fl);
	return busy;
}

/* the device closes: its frames go (nothing is written into them any more) */
void frames_drop(struct vdisp_dev *d)
{
	struct vframe *f, *t;
	unsigned long fl;
	u32 c;

	spin_lock_irqsave(&d->q, fl);
	list_for_each_entry_safe(f, t, &d->frames, node) {
		list_del(&f->node);
		kfree(f);
	}
	d->nframes = 0;
	for (c = 0; c < NORMAL; c++) {
		d->chn[c].target = NULL;
		d->chn[c].place = false;
	}
	spin_unlock_irqrestore(&d->q, fl);
	kfree(d->prev);
	d->prev = NULL;
}

void overlays_drop(struct vdisp_dev *d, u32 chn)
{
	struct overlay_buf *o, *t;
	unsigned long fl;
	LIST_HEAD(gone);

	spin_lock_irqsave(&d->q, fl);
	list_splice_init(&d->chn[chn].overlays, &gone);
	spin_unlock_irqrestore(&d->q, fl);
	list_for_each_entry_safe(o, t, &gone, node)
		kfree(o);
}

/*
 * A producer whose rows start on a coarser step than the channel's x or width writes beside its place: said when the
 * rectangle or the producer changes, nothing refused (spec §3.2).
 */
void check_alignment(struct vdisp_dev *d, u32 chn)
{
	struct u_chn *a = &d->chn[chn].a;
	struct ext_conf e = { };
	u32 step;

	if (chn >= NORMAL || !d->out_set || mi_sys_GetInputPortBufExtConf(d->sys, chn, 0, 0, &e))
		return;
	step = d->out.fmt == F_YUYV ? e.stride_align / 2 : e.stride_align;	/* in pixels */
	if (step > 1 && (a->x % step || a->w % step))
		pr_warn("vdisp: channel %u at x %u, width %u: its producer aligns rows to %u pixels\n", chn, a->x, a->w,
			step);
}

/* ---- composition ---- */

/* one byte-copy of a rows × bytes block per plane; dst and src are plane-0/1 addresses and strides */
static void blit(u32 planes, const u64 *dst, const u32 *dst_stride, const u64 *src, const u32 *src_stride,
		 const u32 *bytes, const u32 *rows)
{
	struct frame_data df, sf;
	struct rect16 r;
	u32 p;

	for (p = 0; p < planes; p++) {
		if (!bytes[p] || !rows[p])
			continue;
		memset(&df, 0, sizeof(df));
		memset(&sf, 0, sizeof(sf));
		df.fmt = sf.fmt = 9;		/* I8: one byte a pixel */
		df.w = sf.w = bytes[p];
		df.h = sf.h = rows[p];
		df.pa[0] = dst[p];
		df.stride[0] = dst_stride[p];
		sf.pa[0] = src[p];
		sf.stride[0] = src_stride[p];
		r = (struct rect16){ 0, 0, bytes[p], rows[p] };
		mi_sys_BufBlitPa(&df, &r, &sf, &r);
	}
}

/* a w × h block at (x, y) of src to (x, y) of dst, two frames of one format */
static void copy_from(struct vframe *dst, struct vframe *src, struct rect *r)
{
	u64 da[2], sa[2];
	u32 bytes[2], rows[2], p, w = inside(r->x, r->w, dst->w), h = inside(r->y, r->h, dst->h);

	for (p = 0; p < dst->planes; p++) {
		da[p] = dst->pa[p] + offset(dst->fmt, p, dst->stride[p], r->x, r->y);
		sa[p] = src->pa[p] + offset(src->fmt, p, src->stride[p], r->x, r->y);
		bytes[p] = dst->fmt == F_YUYV ? 2 * w : w;
		rows[p] = p ? h / 2 : h;
	}
	blit(dst->planes, da, dst->stride, sa, src->stride, bytes, rows);
}

/* an overlay buffer from its top left to (x, y) of the frame, the smaller of the two sizes */
static void copy_overlay(struct vframe *dst, struct buf_info *b, struct rect *r)
{
	struct frame_data *s = &b->frame;
	u32 planes = s->fmt == F_YUYV ? 1 : 2, w, h, p, bytes[2], rows[2];
	u64 da[2];

	if (s->fmt != dst->fmt)
		return;
	w = inside(r->x, min_t(u32, s->w, r->w), dst->w);
	h = inside(r->y, min_t(u32, s->h, r->h), dst->h);
	for (p = 0; p < planes; p++) {
		da[p] = dst->pa[p] + offset(dst->fmt, p, dst->stride[p], r->x, r->y);
		bytes[p] = dst->fmt == F_YUYV ? 2 * w : w;
		rows[p] = p ? h / 2 : h;
	}
	blit(planes, da, dst->stride, s->pa, s->stride, bytes, rows);
}

static int cmp_u32(const void *a, const void *b)
{
	u32 x = *(const u32 *)a, y = *(const u32 *)b;

	return x < y ? -1 : x > y;
}

/* paint the frame's area outside every rectangle of `in` with the background colour, band by band */
static void fill_uncovered(struct vdisp_dev *d, struct vframe *f, struct rect *in, u32 n)
{
	u32 ys[2 * CHNS + 2], xs[2 * CHNS], ny = 0, i, j, k;
	struct frame_data fd = { };
	struct rect16 r;

	fd.fmt = f->fmt;
	fd.w = f->w;
	fd.h = f->h;
	for (i = 0; i < f->planes; i++) {
		fd.pa[i] = f->pa[i];
		fd.stride[i] = f->stride[i];
	}
	if (!n) {
		r = (struct rect16){ 0, 0, f->w, f->h };
		mi_sys_BufFillPa(&fd, d->out.bg, &r);
		return;
	}
	ys[ny++] = 0;
	ys[ny++] = f->h;
	for (i = 0; i < n; i++) {
		ys[ny++] = min(in[i].y, f->h);
		ys[ny++] = min(in[i].y + in[i].h, f->h);
	}
	sort(ys, ny, sizeof(u32), cmp_u32, NULL);
	for (i = 0; i + 1 < ny; i++) {
		u32 y0 = ys[i], y1 = ys[i + 1], x = 0, nx = 0;

		if (y0 == y1)
			continue;
		/* the spans covering the whole band, as start/end pairs sorted by start */
		for (j = 0; j < n; j++)
			if (in[j].y <= y0 && in[j].y + in[j].h >= y1 && in[j].w)
				xs[nx++] = j;
		for (j = 1; j < nx; j++)
			for (k = j; k > 0 && in[xs[k]].x < in[xs[k - 1]].x; k--)
				swap(xs[k], xs[k - 1]);
		for (j = 0; j <= nx; j++) {
			u32 start = j < nx ? min(in[xs[j]].x, f->w) : f->w;

			if (start > x) {
				r = (struct rect16){ x, y0, start - x, y1 - y0 };
				mi_sys_BufFillPa(&fd, d->out.bg, &r);
			}
			if (j < nx)
				x = max(x, min(in[xs[j]].x + in[xs[j]].w, f->w));
		}
	}
}

/* the head frame is done: copies, overlays, fill (spec §4.4 «Finishing a frame») */
static void compose(struct vdisp_dev *d, struct vframe *f)
{
	struct rect covered[CHNS];
	struct overlay_buf *o, *pick;
	struct vframe *prev = d->prev;
	unsigned long fl;
	u32 c, n = 0;

	for (c = 0; c < NORMAL; c++) {
		struct vchn *ch = &d->chn[c];
		struct rect r = { ch->a.x, ch->a.y, ch->a.w, ch->a.h };

		if (!(d->enabled_mask & bit(c)))
			continue;
		if (f->drawn & bit(c)) {
			covered[n++] = f->rects[c];
			if (ch->dump_file)
				dump_in_frame(d, c, f->fmt, f->pa, f->stride, &f->rects[c]);
			continue;
		}
		if (ch->first_id && ch->first_id >= f->id)
			continue;	/* its rectangle changed after this frame was queued */
		ch->first_id = 0;
		if (prev && prev->fmt == f->fmt) {
			copy_from(f, prev, &r);
			covered[n++] = r;
		}
	}
	for (c = NORMAL; c < CHNS; c++) {
		struct vchn *ch = &d->chn[c];
		struct rect r = { ch->a.x, ch->a.y, ch->a.w, ch->a.h };

		if (!ch->overlay_on)
			continue;
		pick = NULL;
		spin_lock_irqsave(&d->q, fl);
		list_for_each_entry(o, &ch->overlays, node)
			if (!o->copied) {
				pick = o;
				break;
			}
		spin_unlock_irqrestore(&d->q, fl);
		if (pick) {
			copy_overlay(f, pick->b, &r);
			if (ch->dump_file) {
				struct frame_data *s = &pick->b->frame;
				struct rect whole = { 0, 0, s->w, s->h };

				dump_in_frame(d, c, s->fmt, s->pa, s->stride, &whole);
			}
			spin_lock_irqsave(&d->q, fl);
			pick->copied = true;
			spin_unlock_irqrestore(&d->q, fl);
			mi_sys_NotifyWakeupISREvent(d->sys, 0);
		} else if (prev && prev->fmt == f->fmt) {
			copy_from(f, prev, &r);
		}
		covered[n++] = r;
	}
	fill_uncovered(d, f, covered, n);
	d->sent++;
	if (d->dump_file)
		dump_out_frame(d, f);
	kfree(d->prev);
	d->prev = f;
}

/* ---- the pass callbacks (spec §4.1) ---- */

static u32 task_chn(u32 *task)
{
	return task[0];
}

static struct buf_info *in_buf(u32 *task)
{
	return (struct buf_info *)task[3];
}

static struct buf_info *out_buf(u32 *task)
{
	return (struct buf_info *)task[0x34 / 4];
}

static int on_pre(void *cmdq, u32 *task, u8 *meta, void *usr)
{
	struct vdisp_dev *d = usr;

	if (d->nframes < bufq_depth)
		mi_sys_NotifyWakeupISREvent(d->sys, 0);
	return 0;
}

static int in_enqueue(void *cmdq, u32 *task, u32 *out, void *usr)
{
	struct vdisp_dev *d = usr;
	u32 chn = task_chn(task);
	struct buf_info *b = in_buf(task);
	struct vchn *c;
	struct vplace *v;
	struct overlay_buf *o;
	unsigned long fl;
	bool done;

	if (chn >= CHNS || !b)
		return 3;
	c = &d->chn[chn];
	if (chn >= NORMAL) {
		if (!c->overlay_on)
			return 3;
		o = kzalloc(sizeof(*o), GFP_KERNEL);
		if (!o)
			return 3;
		o->b = b;
		spin_lock_irqsave(&d->q, fl);
		list_add_tail(&o->node, &c->overlays);
		spin_unlock_irqrestore(&d->q, fl);
		return 0;
	}
	if (c->state != CHN_ON)
		return 3;
	spin_lock_irqsave(&d->q, fl);
	v = place_find(d, b->frame.pa[0]);
	if (!v) {
		spin_unlock_irqrestore(&d->q, fl);
		pr_warn("vdisp: device %u channel %u: a picture at %llx in no place of ours\n", d->id, chn,
			b->frame.pa[0]);
		return 3;
	}
	frame_fill(d, v->f, chn, &v->r, true);
	done = v->f->flags & F_COMPLETE;
	c->recv++;
	spin_unlock_irqrestore(&d->q, fl);
	if (done)
		mi_sys_NotifyWakeupISREvent(d->sys, 0);
	return 1;
}

static int zero(void)
{
	return 0;
}

static int in_check(void *cmdq, u32 *task, u32 ms, void *usr)
{
	struct vdisp_dev *d = usr;
	u32 chn = task_chn(task);
	struct overlay_buf *o, *found = NULL;
	unsigned long fl;

	if (chn < NORMAL || chn >= CHNS)
		return 1;
	spin_lock_irqsave(&d->q, fl);
	list_for_each_entry(o, &d->chn[chn].overlays, node)
		if (o->b == in_buf(task)) {
			if (o->copied) {
				list_del(&o->node);
				found = o;
				d->chn[chn].recv++;
			}
			break;
		}
	spin_unlock_irqrestore(&d->q, fl);
	kfree(found);
	return found ? 1 : 0;
}

static int in_dequeue(void *cmdq, u32 *task, void *usr)
{
	return 1;
}

/* the ASYNC thread asks whether to get an output frame (spec §4.2) */
static int out_poll(void *cmdq, u32 *cfg, u32 one, void *usr)
{
	struct vdisp_dev *d = usr;
	struct buf_conf *conf = (struct buf_conf *)((u8 *)cfg + 0x18);

	if (d->state == DEV_CLOSING)
		return 1;
	mutex_lock(&d->lock);
	if (d->state != DEV_STARTED || d->nframes >= bufq_depth) {
		mutex_unlock(&d->lock);
		return 1;
	}
	((u8 *)cfg)[4] = 1;
	conf->kind = BUF_FRAME;
	conf->w = d->out.w;
	conf->h = d->out.h;
	conf->scan = 0;
	conf->fmt = d->out.fmt;
	mutex_unlock(&d->lock);
	return 0;
}

static int out_enqueue(void *cmdq, u32 *task, void *usr)
{
	struct vdisp_dev *d = usr;
	struct buf_info *b = out_buf(task);
	struct frame_data *s;
	struct vframe *f;
	unsigned long fl;
	u32 c, p;

	if (d->state == DEV_CLOSING)
		return 3;
	if (!b || b->kind != BUF_FRAME)
		return 2;
	s = &b->frame;
	if ((s->fmt != F_YUYV && s->fmt != F_NV12) || s->tile || s->compress || s->scan || s->field)
		return 3;
	f = kzalloc(sizeof(*f), GFP_KERNEL);
	if (!f)
		return 2;
	f->fmt = s->fmt;
	f->w = s->w;
	f->h = s->h;
	f->planes = s->fmt == F_YUYV ? 1 : 2;
	f->size = s->size;
	for (p = 0; p < f->planes; p++) {
		f->pa[p] = s->pa[p];
		f->stride[p] = s->stride[p];
	}
	mutex_lock(&d->lock);
	f->pts = d->next_pts;
	d->next_pts += d->interval_us;
	spin_lock_irqsave(&d->q, fl);
	f->flags = F_FRESH;
	f->id = d->next_id++;
	list_add_tail(&f->node, &d->frames);
	d->nframes++;
	for (c = 0; c < NORMAL; c++)
		if (d->chn[c].place && !d->chn[c].target)
			d->chn[c].target = f;
	spin_unlock_irqrestore(&d->q, fl);
	mutex_unlock(&d->lock);
	return 0;
}

static struct vframe *head(struct vdisp_dev *d)
{
	return list_first_entry_or_null(&d->frames, struct vframe, node);
}

/* is the head frame finished? (spec §4.3) */
static int out_check(void *cmdq, u32 *task, u32 ms, void *usr)
{
	struct vdisp_dev *d = usr;
	struct buf_info *b = out_buf(task);
	struct vframe *f;
	unsigned long fl;
	u64 now;
	int r = 0;

	if (d->state == DEV_CLOSING)
		return 3;
	mutex_lock(&d->lock);
	spin_lock_irqsave(&d->q, fl);
	f = head(d);
	if (!f || !b || f->pa[0] != b->frame.pa[0])
		goto out;
	if (f->flags & F_FRESH) {
		/* nothing was allocated into it (no normal channel, or its producer stopped): finished at its deadline */
		if (now_us() < d->deadline_us)
			goto out;
		f->flags = (f->flags & ~F_FRESH) | F_COMPLETE | F_SKIP;
		move_on(d, f);
	} else if ((f->filled & d->enabled_mask) != d->enabled_mask) {
		now = now_us();
		if (d->deadline_us > now + WAIT_US)
			goto out;
		if (f->inflight)
			goto out;
		f->flags |= F_COMPLETE | F_SKIP;	/* the late channels write into the next frame */
		move_on(d, f);
	}
	if (!f->inflight) {
		d->deadline_us = now_us() + d->interval_us;
		r = 1;
	}
out:
	spin_unlock_irqrestore(&d->q, fl);
	mutex_unlock(&d->lock);
	if (r)
		mi_sys_NotifyWakeupISREvent(d->sys, 0);
	return r;
}

static int out_dequeue(void *cmdq, u32 *task, void *usr)
{
	struct vdisp_dev *d = usr;
	struct vframe *f;
	unsigned long fl;

	mutex_lock(&d->lock);
	spin_lock_irqsave(&d->q, fl);
	f = head(d);
	if (f && f->inflight)
		f = NULL;
	if (f) {
		move_on(d, f);		/* while f still has its place in the queue: the next frame is found from it */
		list_del(&f->node);
		d->nframes--;
	}
	spin_unlock_irqrestore(&d->q, fl);
	if (!f) {
		mutex_unlock(&d->lock);
		pr_warn("vdisp: device %u: no finished frame to send\n", d->id);
		return 3;
	}
	if (d->state == DEV_CLOSING) {
		mutex_unlock(&d->lock);
		kfree(f);
		return 3;
	}
	compose(d, f);
	mutex_unlock(&d->lock);
	return 1;
}

static int own_thread(void *mdev, void *graph, void *usr)
{
	return 1;
}

static int caps(void *mdev, struct port5 *self, struct port5 *peer, struct bind_caps *c, void *usr)
{
	c->types = BIND_FRAME;
	return 0;
}

static bool our_port(struct port5 *p)
{
	return p->mod == MOD_VDISP && p->dev < DEVS && p->chn < CHNS && p->port == 0;
}

/* a producer bound to a channel: a normal channel's producer allocates through us (spec §4.6) */
static int bind_in(void *mdev, struct port5 *self, struct port5 *peer, u32 *attr, void *usr)
{
	struct vdisp_dev *d;
	struct vchn *c;
	struct valloc *a;

	if (!our_port(self) || !inited)
		return -1;
	d = &devs[self->dev];
	if (d->state == DEV_CLOSED)
		return -1;
	c = &d->chn[self->chn];
	if (c->bound)
		return -1;
	if (self->chn < NORMAL) {
		a = valloc_new(d, self->chn);
		if (!a)
			return -1;
		if (mi_sys_SetPeerOutputPortCusAllocator(d->sys, self->chn, 0, 0, a)) {
			valloc_put(a);
			return -1;
		}
	}
	c->peer = (struct chnport){ peer->mod, peer->dev, peer->chn, peer->port };
	c->bound = true;
	check_alignment(d, self->chn);
	if (self->chn < NORMAL && c->state == CHN_ON)
		place_enable(d, self->chn, true);
	return 0;
}

static int unbind_in(void *mdev, struct port5 *self, struct port5 *peer, void *usr)
{
	struct vdisp_dev *d;
	struct vchn *c;

	if (!our_port(self))
		return -1;
	d = &devs[self->dev];
	c = &d->chn[self->chn];
	if (!c->bound)
		return -1;
	if (self->chn < NORMAL && mi_sys_SetPeerOutputPortCusAllocator(d->sys, self->chn, 0, 0, NULL)) {
		pr_err("vdisp: channel %u: its producer's allocator could not be taken back\n", self->chn);
		return -1;
	}
	memset(&c->peer, 0, sizeof(c->peer));
	c->bound = false;
	return 0;
}

/* the output may be bound or unbound only while the device is open and not started */
static int bind_out(void *mdev, struct port5 *self, struct port5 *peer, u32 *attr, void *usr)
{
	struct vdisp_dev *d;

	if (!our_port(self))
		return -1;
	d = &devs[self->dev];
	if (d->state == DEV_CLOSED || d->state == DEV_STARTED)
		return -1;
	d->out_bound = true;
	return 0;
}

static int unbind_out(void *mdev, struct port5 *self, struct port5 *peer, void *usr)
{
	struct vdisp_dev *d;

	if (!our_port(self))
		return -1;
	d = &devs[self->dev];
	if (d->state == DEV_CLOSED || d->state == DEV_STARTED)
		return -1;
	d->out_bound = false;
	return 0;
}

static int released(void *mdev, struct chnport *cp, void *buf)
{
	return 0;
}

const struct pass vdisp_pass = {
	.in_pre = on_pre,
	.in_enqueue = in_enqueue,
	.in_barrier = (void *)zero,
	.out_meta = (void *)zero,
	.out_enqueue = out_enqueue,
	.out_barrier = (void *)zero,
	.in_check = in_check,
	.in_dequeue = in_dequeue,
	.out_check = out_check,
	.out_dequeue = out_dequeue,
	.out_poll = out_poll,
	.own_thread = own_thread,
	.in_caps = caps,
	.out_caps = caps,
	.bind_in_after = bind_in,
	.unbind_in = unbind_in,
	.bind_out_after = bind_out,
	.unbind_out = unbind_out,
	.released = released,
};

void vdisp_frame_init(void)
{
	allocator_ops[0] = generic_allocator_on_ref;
	allocator_ops[1] = generic_allocator_on_unref;
	allocator_ops[2] = allocator_release;
	allocator_ops[3] = place_alloc;
	allocator_ops[4] = allocator_suit;
	place_ops[0] = generic_allocation_on_ref;
	place_ops[1] = generic_allocation_on_unref;
	place_ops[2] = place_release;
	place_ops[3] = place_map;
	place_ops[4] = place_unmap;
	place_ops[5] = place_vmap;
	place_ops[6] = place_vunmap;
}
