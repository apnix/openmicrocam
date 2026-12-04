// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_ldc: frames — mi_sys's pass callbacks and the engine run block by block (spec §6). A frame takes the
 * table set whose input size it has, gets an output buffer of the table's screen size, and every block of every view
 * goes to mhal: the input picture, the block's record and table addresses, where its output lands, its fence, the
 * trigger — into the task's CMDQ, or straight to the registers with each block waited for when CMDQBUFFSIZE is 0.
 */
#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/wait.h>
#include <linux/vmalloc.h>
#include "ldc.h"

static struct ldc_chn *task_chn(u32 *task)
{
	return task ? chn_of(task[T_CHN]) : NULL;
}

/* the set a frame of this PTS uses: the latest stamped at or before it, the newer on a tie (spec §5.4) */
static struct slot *slot_for(struct ldc_chn *c, u64 pts)
{
	struct slot *a = &c->slot[0], *b = &c->slot[1], *s = NULL;

	if (a->state && a->pts <= pts)
		s = a;
	if (b->state && b->pts <= pts && (!s || b->pts > s->pts || (b->pts == s->pts && b->state >= s->state)))
		s = b;
	return s;
}

/* a two-sensor stitch set (modes 12 and 14): its overlap is mixed after the engine (blend.c) */
static bool stitch(const u8 *t)
{
	return t && (*(u16 *)t == 12 || *(u16 *)t == 14);
}

/* whether a set's view 0 reads frames of this size; a stitch set also takes any height its own does not divide
 * evenly, as the stock module tests it (spec §5.4) */
static bool fits(const u8 *t, u16 w, u16 h)
{
	u16 th = t ? *(u16 *)(t + 0x3a) : 0;

	return t && *(u16 *)(t + 0x38) == w && (th == h || (stitch(t) && h && th % h));
}

/* a stitch set taken for the first time: the weights of its overlap (view 2's output size) made again */
static void weights_for(struct ldc_chn *c, struct slot *s)
{
	const u8 *o = s->view[2].va;
	u16 w, h;

	if (s->pts || !o || !stitch(s->view[0].va))
		return;
	w = *(u16 *)(o + 0x40);
	h = *(u16 *)(o + 0x42);
	vfree(c->weights);
	c->weights = vzalloc(blend_weights_size(w, h));
	if (c->weights && !blend_weights(c->weights, w, h)) {
		vfree(c->weights);
		c->weights = NULL;
	}
	if (!c->weights)
		pr_err("ldc: channel %u: no overlap weights for %ux%u\n", c->id, w, h);
	c->weights_w = w;
	c->weights_h = h;
}

/* the set a frame of this size takes: of the sets whose view 0 reads it, the one in the higher state, A on a tie;
 * stamped with the frame's PTS and held once more (spec §5.4) */
static struct slot *slot_take(struct ldc_chn *c, u16 w, u16 h, u64 pts)
{
	struct slot *a = &c->slot[0], *b = &c->slot[1], *s;
	u8 *t;

	mutex_lock(&c->slot_lock);
	if (!a->state || !fits(a->view[0].va, w, h))
		a = NULL;
	if (!b->state || !fits(b->view[0].va, w, h))
		b = NULL;
	s = a && (!b || b->state <= a->state) ? a : b;
	if (s) {
		weights_for(c, s);
		s->pts = pts;
		s->refs++;
		t = s->view[0].va;
		c->out_w = *(u16 *)(t + 0x48);
		c->out_h = *(u16 *)(t + 0x4a);
	}
	mutex_unlock(&c->slot_lock);
	return s;
}

/* a finished frame lets a set go, chosen by the slots' states, not by the set the frame took (spec §5.4): a newest
 * set (2) with no used one beside it is held once less and becomes the used set (1); with a used set beside it, the
 * used one is held once less while it is held at all, else the newest, and the used set is released once nothing
 * holds it and the frame is not older than it */
static void slot_put(struct ldc_chn *c, u64 pts)
{
	struct slot *a = &c->slot[0], *b = &c->slot[1], *work = NULL, *old = NULL;
	bool used = false;

	mutex_lock(&c->slot_lock);
	if (a->state == 1 && b->state == 2) {
		old = a;
		work = b;
	} else if (a->state == 2 && b->state == 1) {
		old = b;
		work = a;
	} else if (b->state == 2) {
		work = b;
		used = true;
	} else if (a->state == 2) {
		work = a;
		used = true;
	} else if (b->state == 1) {
		work = b;
	} else if (a->state == 1) {
		work = a;
	}
	if (old && old->refs)
		old->refs--;
	else if (work && work->refs)
		work->refs--;
	if (used)
		work->state = 1;
	if (old && !old->refs && pts >= old->pts)
		slot_release(c, old);
	mutex_unlock(&c->slot_lock);
}

static int pre(void *cmdq, u32 *task, u8 *block, void *usr)
{
	struct pre_meta *meta = (struct pre_meta *)block;
	struct ldc_chn *c = task_chn(task);
	struct buf_info *b;
	struct slot *slot;
	u32 v, n;
	int r = 2;

	if (!c || !meta)
		return 2;
	down_read(&c->lock);
	b = (struct buf_info *)task[T_IN_BUF];
	if (!b || b->kind != BUF_FRAME || task[T_VALID] != 1 || c->status != 1 || c->attr.mode == MODE_LUT)
		goto out;
	slot = slot_take(c, b->w, b->h, b->pts);
	if (!slot)
		goto out;
	if (!cmdq) {			/* programmed directly: the frame's blocks, every view's (spec §2.3) */
		mutex_lock(&c->slot_lock);
		for (v = 0, n = 0; v < VIEWS; v++)
			if (slot->view[v].va)
				n += *(u32 *)((u8 *)slot->view[v].va + 0x24);
		dev0.frame_blocks = n;
		mutex_unlock(&c->slot_lock);
	}
	if (!c->out_fmt)
		c->out_fmt = F_NV12;	/* an output port nobody set takes NV12 at the first frame (spec §5.4) */
	meta->conf[0].kind = BUF_FRAME;
	meta->conf[0].pts = b->pts;
	meta->conf[0].w = c->out_w;
	meta->conf[0].h = c->out_h;
	meta->conf[0].fmt = c->out_fmt;
	meta->want[0] = 1;
	meta->same[0] = 0;
	r = 0;
out:
	up_read(&c->lock);
	return r;
}

static int meta(void *cmdq, u32 *in, u32 *out, void *usr)
{
	return 0;
}

/* a view's view header and a block record, as the tables lay them out (spec §6.1) */
#define V16(t, o)	(*(u16 *)((u8 *)(t) + (o)))

/* where the block's output goes: its place in the output, turned with a flipped table (spec §6.4) */
static void wdma_of(const struct ldc_chn *c, const u8 *t, const u8 *blk, const struct buf_info *out,
		    struct mhal_wdma *w)
{
	u32 stride = V16(t, 0x48), flip = *(u32 *)(t + 0x30), x = V16(blk, 0x10), y = V16(blk, 0x12), yy, py, pc;
	bool turned = c->attr.mode == MODE_LDC || c->attr.mode == MODE_DIS;

	/* the table's flip: 1 mirrored, 2 upside down, 3 both */
	memset(w, 0, sizeof(*w));
	w->kind = 2;
	if (turned && (flip == 1 || flip == 3)) {
		x = (V16(t, 0x40) - 1) + V16(t, 0x3c) * 2 - x;
		w->mirror = 1;
	}
	if (turned && (flip == 2 || flip == 3)) {
		w->flip = 1;
		yy = V16(t, 0x3e) * 2 - y + V16(t, 0x42);
		py = stride * (yy - 1) + x;
		pc = stride * (yy / 2 - 1) + x;
	} else {
		py = stride * y + x;
		pc = x + (stride * y) / 2;
	}
	w->y = out->pa[0] + py;
	w->uv = out->pa[1] + pc;
	w->stride = w->stride2 = stride;
	w->w = V16(blk, 0x14);
	w->h = V16(blk, 0x16);
}

/* one block to the engine; without a CMDQ its end is waited for (half a second at most) */
static int block_run(struct ldc_chn *c, void *cmdq, const struct mem *tab, u32 b, const struct buf_info *in,
		     const struct buf_info *out)
{
	const u8 *t = tab->va, *blk = t + TABLE_HEAD + b * TABLE_BLOCK;
	struct mhal_frame f;
	struct mhal_block k;
	struct mhal_wdma w;
	u32 oy = 0, ouv = 0, wi = V16(t, 0x38);
	u64 a = tab->pa + b * TABLE_BLOCK;
	int r;

	if (in->fmt != F_NV12 || out->fmt != F_NV12)
		return E_PARAM;
	if (c->attr.mode == MODE_LDC || c->attr.mode == MODE_DIS) {
		oy = wi * V16(t, 0x36) + V16(t, 0x34);
		ouv = wi * (V16(t, 0x36) >> 1) + V16(t, 0x34);
	}
	memset(&f, 0, sizeof(f));
	f.op_mode = *(u32 *)(t + 0x2c);
	f.kind = 2;
	f.y = in->pa[0] + oy;
	f.uv = in->pa[1] + ouv;
	f.stride = f.stride2 = wi;
	f.runs = *(u32 *)(t + 0x24);
	f.fence = (u32)c->tasks;
	f.first = b == 0;
	memset(&k, 0, sizeof(k));
	memcpy(k.rec, blk, 0x1d);
	if (c->attr.mode != MODE_DIS || !c->eis_hard) {
		k.cfg = a + TABLE_HEAD + 0x20;
		k.delta = a + TABLE_HEAD + 0xc0;
		k.mask = a + TABLE_HEAD + 0x15c0;
	}
	wdma_of(c, t, blk, out, &w);
	MHAL_LDC_SetFrmAttr(c->inst, &f, cmdq);
	MHAL_LDC_SetBlkAttr(c->inst, &k, cmdq);
	MHAL_LDC_SetWDmaAttr(c->inst, &w, cmdq);
	MHAL_LDC_SetBlkFence(c->inst, b);
	r = MHAL_LDC_Trigger(c->inst, cmdq);
	if (r || cmdq)
		return r;
	if (!wait_event_timeout(dev0.wait, dev0.frame_done, 50)) {
		pr_err("ldc: channel %u: the engine did not finish the frame in time\n", c->id);
		r = -4;
	}
	dev0.frame_done = false;
	return r;
}

static bool ignored(u64 mask, u32 v)
{
	return (mask >> 63) && ((mask >> 56) & 0x7f) == v / 56 && (mask & (1ull << (v % 56)));
}

/* every block of every view of the frame's set (spec §6.3) */
static int process(struct ldc_chn *c, void *cmdq, struct buf_info *in, struct buf_info *out)
{
	struct slot *s;
	const u8 *t;
	u32 v, b, n;
	int r = 0;

	mutex_lock(&c->slot_lock);
	s = slot_for(c, in->pts);
	if (!s) {
		mutex_unlock(&c->slot_lock);
		pr_err("ldc: channel %u: no table set for the frame of time %llu\n", c->id, in->pts);
		return E_FAILED;
	}
	t = s->view[0].va;
	if (!t || V16(t, 0x48) != out->w || V16(t, 0x4a) != out->h) {
		mutex_unlock(&c->slot_lock);
		return E_BUSY;
	}
	for (v = 0; v < VIEWS && !r; v++) {
		t = s->view[v].va;
		if (!t || ignored(c->ignore_view, v) || ignored(c->ignore_blk, v))
			continue;
		n = *(u32 *)(t + 0x24);
		for (b = 0; b < n && !r; b++)
			r = block_run(c, cmdq, &s->view[v], b, in, out);
	}
	mutex_unlock(&c->slot_lock);
	return r;
}

static int enqueue(void *cmdq, u32 *in, u32 *out, void *usr)
{
	struct ldc_chn *c = task_chn(in);
	struct buf_info *ib, *ob, replay;
	int r;

	if (!c)
		return 3;
	down_read(&c->lock);
	ib = (struct buf_info *)in[T_IN_BUF];
	ob = out ? (struct buf_info *)out[T_OUT_BUF(0)] : NULL;
	if (c->status != 1 || !ib || ib->kind != BUF_FRAME || !ob) {
		up_read(&c->lock);
		return 3;
	}
	c->in_w = ib->w;
	c->in_h = ib->h;
	c->in_stride = ib->stride[0];
	if (c->loop > 0 && c->loop_seen < c->loop) {
		if (!c->loop_frame.pa) {
			r = mem_alloc(c, "ldc-loopbuf", ib->size, &c->loop_frame);
			if (r || mi_sys_MemcpyPa(c->loop_frame.pa, ib->pa[0], ib->size)) {
				mem_free(c, &c->loop_frame);
				up_read(&c->lock);
				return 3;
			}
		}
		replay = *ib;
		replay.pa[0] = c->loop_frame.pa;
		replay.pa[1] = c->loop_frame.pa + ib->stride[0] * ib->h;
		replay.pa[2] = 0;
		ib = &replay;
		c->loop_seen++;
	}
	c->tasks++;
	dev0.cmdq = cmdq;
	c->got++;
	c->t_frame = now_us();
	r = process(c, cmdq, ib, ob);
	if (r) {
		pr_err("ldc: channel %u: frame dropped (%#x)\n", c->id, r);
		c->failed++;
		slot_put(c, ib->pts);
		up_read(&c->lock);
		return 3;
	}
	atomic_inc(&c->in_flight);
	up_read(&c->lock);
	return 0;
}

static int no_barrier(void *cmdq, u32 *task, u32 zero, void *usr)
{
	return 0;
}

/* done when the CMDQ has run past the task's tag; without a CMDQ the blocks were waited for at enqueue */
static int done(void *cmdq, u16 tag)
{
	struct cmdq *q = cmdq;
	u16 hw = 0;

	if (!q)
		return 1;
	q->read_tag(q, &hw);
	return (u16)(hw - tag) < 0x8000;
}

static int in_check(void *cmdq, u32 *task, u32 ms, void *usr)
{
	return done(cmdq, (u16)task[T_IN_TAG]);
}

static int in_dequeue(void *cmdq, u32 *task, void *usr)
{
	return 1;
}

static int out_check(void *cmdq, u32 *task, u32 ms, void *usr)
{
	return done(cmdq, (u16)task[T_OUT_TAG]);
}


/* a finished frame of a stitch set: view 2's overlap mixed into the last columns of view 0, the content window cut
 * to views 0 and 1 (spec §6.5). The stock module reads views 1 and 2 without looking whether the set has them; ours
 * leaves such a frame, and an overlap outside the frame, as the engine wrote it. */
static void blend(struct ldc_chn *c, struct buf_info *b)
{
	const u8 *t0, *t1, *t2;
	u32 stride, from, to, w, h;
	struct slot *s;
	u8 *va;

	mutex_lock(&c->slot_lock);
	s = slot_for(c, b->pts);
	t0 = s ? s->view[0].va : NULL;
	if (!stitch(t0))
		goto out;
	if (b->fmt != F_NV12) {
		pr_err("ldc: channel %u: overlap mixing takes NV12 only, not format %u\n", c->id, b->fmt);
		goto out;
	}
	t1 = s->view[1].va;
	t2 = s->view[2].va;
	if (!t1 || !t2)
		goto out;
	stride = V16(t0, 0x48);
	from = V16(t2, 0x3c);
	w = V16(t2, 0x40);
	h = V16(t2, 0x42);
	to = V16(t1, 0x3c) - w;
	va = c->weights && w == c->weights_w && h == c->weights_h && V16(t1, 0x3c) >= w &&
	     from + w <= stride && V16(t1, 0x3c) <= stride && h <= b->h && (u64)stride * b->h <= b->size &&
	     (u64)b->stride[0] * b->h + (u64)stride * (h / 2) <= b->size ? mi_sys_Vmap(b->pa[0], b->size, 1) : NULL;
	if (va) {
		blend_frame(va, va + b->stride[0] * b->h, stride, from, to, w, h, c->weights);
		mi_sys_VFlushInvCache(va, b->size);
		mi_sys_UnVmap(va);
	}
	b->crop_x = b->crop_y = 0;
	b->crop_w = V16(t0, 0x40) + V16(t1, 0x40);
	b->crop_h = V16(t1, 0x42);
out:
	mutex_unlock(&c->slot_lock);
}

static int out_dequeue(void *cmdq, u32 *task, void *usr)
{
	struct ldc_chn *c = task_chn(task);
	struct buf_info *b;

	if (!c)
		return 3;
	b = (struct buf_info *)task[T_OUT_BUF(0)];
	if (b) {
		c->done++;
		if (c->dump_left)
			dump_output(c, b);
		blend(c, b);
		slot_put(c, b->pts);
	}
	if (atomic_read(&c->in_flight))
		atomic_dec(&c->in_flight);
	c->t_frame = now_us() - c->t_frame;
	return 1;
}

static int caps(void *mdev, u32 *self, u32 *peer, u32 *caps, void *usr)
{
	caps[3] = 1;
	return 0;
}

static int bind_note(void *mdev, u32 *self, u32 *peer, u32 *attr, void *usr)
{
	return 0;
}

static int unbind_note(void *mdev, u32 *self, u32 *peer, void *usr)
{
	return 0;
}

static int own_thread(void *mdev, void *graph, void *usr)
{
	return 1;
}

static u8 reject_cmdq(void *pass, u32 id, u32 *size, void *usr)
{
	if (!cmdq_size)
		return 1;
	*size = cmdq_size;
	return 0;
}

static int one_port(void *mdev, u32 pass, void *usr)
{
	return 1;
}

const struct pass ldc_pass = {
	.in_pre = pre,
	.in_meta = meta,
	.in_enqueue = enqueue,
	.in_barrier = no_barrier,
	.in_check = in_check,
	.in_dequeue = in_dequeue,
	.out_check = out_check,
	.out_dequeue = out_dequeue,
	.own_thread = own_thread,
	.reject_cmdq = reject_cmdq,
	.in_caps = caps,
	.out_caps = caps,
	.bind_in = bind_note,
	.unbind_in_after = unbind_note,
	.bind_out = bind_note,
	.unbind_out_after = unbind_note,
	.in_ports = one_port,
	.out_ports = one_port,
	.tasks = 0,
};
