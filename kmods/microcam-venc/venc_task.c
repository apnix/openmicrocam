// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_venc: the encode cycle. mi_sys's work thread hands each input frame through the callbacks of the device's
 * pass — pre-process, enqueue, barrier, check, dequeue (spec §7, §11); the engine's events commit the encoded pieces
 * into the channel's ring from the interrupt (spec §7.5); oversized frames and the frame-lost strategy (spec §8);
 * the codec's hang recovery and the reset handshake with the decoder (spec §10).
 */
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/delay.h>
#include <linux/kmod.h>
#include <linux/sched.h>
#include <linux/interrupt.h>
#include "venc.h"

#define ALIGN_TO(x, a)	(((x) + (a) - 1) & -(a))	/* the vendor's: 0 for an alignment of 0 */

void win_add(struct win *w, u32 v)
{
	w->sum -= w->v[w->idx];
	w->v[w->idx] = v;
	w->sum += v;
	if (++w->idx >= WIN_LEN)
		w->idx = 0;
	if (w->count < WIN_LEN)
		w->count++;
	w->mean = w->sum / w->count;
}

/* ---- the task slots (spec §7.1) ---- */

static void task_timer(struct timer_list *tl)
{
	struct venc_task *t = timer_container_of(t, tl, timer);

	wake_worker(t->chn->dev);
}

int tasks_init(struct venc_chn *c)
{
	int i;

	c->tasks = kcalloc(c->n_tasks, sizeof(*c->tasks), GFP_KERNEL);
	if (!c->tasks)
		return -ENOMEM;
	for (i = 0; i < c->n_tasks; i++) {
		c->tasks[i].chn = c;
		timer_setup(&c->tasks[i].timer, task_timer, 0);
	}
	return 0;
}

void tasks_free(struct venc_chn *c)
{
	int i;

	if (!c->tasks)
		return;
	for (i = 0; i < c->n_tasks; i++)
		timer_delete_sync(&c->tasks[i].timer);
	kfree(c->tasks);
	c->tasks = NULL;
}

/* the slot let go, its windows kept */
static void task_put(struct venc_task *t)
{
	unsigned long fl;

	timer_delete(&t->timer);
	spin_lock_irqsave(&irq, fl);
	list_del_init(&t->chn_link);
	list_del_init(&t->dev_link);
	t->used = false;
	t->status = 0;
	t->committed = 0;
	memset(&t->rec, 0, sizeof(t->rec));
	t->pool = NULL;
	t->in_y = 0;
	t->in_size = 0;
	spin_unlock_irqrestore(&irq, fl);
}

/* the minimum record size of the ring: a typical frame of the kind due, in one region (spec §7.7) */
static int update_min(struct venc_chn *c, struct venc_task *t, bool i_frame)
{
	u32 n = i_frame ? t->isize.mean : t->psize.mean;

	if (!n)
		n = c->min_rec;
	c->min_rec_now = n;
	if (mi_sys_RingPool_SetRecordMinAllocSize(c->pool, n))
		return E_FAILED;
	if (!c->recompute_min || !c->pool || c->by_frame)
		return 0;
	if (c->restart) {
		/* a picture in pieces: the size shared out among its rows of pieces */
		u32 mb = c->attr.w[A_TYPE] == H265 ? 32 : 16;
		u32 rows = (*c->pic_h + mb - 1) / mb;

		n = n / ((rows + c->restart - 1) / c->restart);
		c->min_rec_now = n;
	}
	if (mi_sys_RingPool_SetRecordMinAllocSize(c->pool, n))
		return E_FAILED;
	c->recompute_min = 0;
	return 0;
}

static void map_release(struct venc_chn *c)
{
	int i;

	for (i = 0; i < 2; i++)
		if (c->map[i].applied && atomic_read(&c->map[i].busy) > 0) {
			atomic_dec(&c->map[i].busy);
			c->re_map = false;
			wake_up(&c->map_q);
		}
}

/* ---- pre-process (spec §7.2) ---- */

static int update_resolution(struct venc_chn *c, struct buf_info *b)
{
	struct venc_dev *d = c->dev;
	u32 w = b->crop_w && b->crop_h ? b->crop_w : b->w;
	u32 h = b->crop_w && b->crop_h ? b->crop_h : b->h;
	u32 cw, ch, aw, ah, ow, oh;
	bool eq;

	if (b->layout == LAYOUT_RING)
		h = b->ring_h;
	c->g_w = b->w;
	c->g_h = b->h;
	c->g_stride = b->stride[0];
	c->g_cw = b->crop_w;
	c->g_ch = b->crop_h;
	c->g_total = b->ring_h;
	c->g_ysize = b->phy[1] - b->phy[0];
	c->g_bufsize = b->size;
	if (get_res(&c->attr, &cw, &ch)) {
		pr_err("microcam_venc: the input's size not had\n");
		return 2;
	}
	if (w == cw && h == ch)
		return 0;
	aw = b->fmt == FMT_YUYV ? c->align >> 24 : (c->align >> 8) & 0xff;
	ah = b->fmt == FMT_YUYV ? (c->align >> 16) & 0xff : c->align & 0xff;
	eq = w == ALIGN_TO(cw, aw) || h == ALIGN_TO(ch, ah);
	if (b->layout != LAYOUT_RING && eq)
		return 0;
	if (b->layout == LAYOUT_RING && !eq) {
		pr_err("microcam_venc: a ring input keeps its size\n");
		return 2;
	}
	ow = *c->pic_w;
	oh = *c->pic_h;
	*c->pic_w = w;
	*c->pic_h = h;
	if (validate_res(&c->attr, d)) {
		*c->pic_w = ow;
		*c->pic_h = oh;
		return 2;
	}
	if (c->roi_used) {
		pr_warn("microcam_venc: dev %u chn %u: size now %u x %u, the regions of interest dropped\n", d->id, c->id, w, h);
		reset_roi(c);
	}
	c->reconfig = c->re_veattr = true;
	return 0;
}

static int pre_check(struct venc_chn *c, void *cmdq, u32 *task, u8 *meta)
{
	struct venc_dev *d = c->dev;
	struct buf_info *b = (struct buf_info *)task[3];
	int r;

	WARN_ON_ONCE(d->reject_cmdq != !cmdq);
	d->cmdq = cmdq;
	if (c->bind != BIND_REALTIME) {
		u32 *al = d->align[c->type], stride = b->stride[0], h, a = 0, need;

		if (b->layout == LAYOUT_RING)
			stride = ALIGN_TO(b->w, al[8]) * (b->fmt == FMT_YUYV ? 2 : 1);
		h = b->crop_w && b->crop_h ? b->crop_h : b->h;
		if (b->layout == LAYOUT_RING)
			h = c->ring_h;
		if (c->bind == BIND_FRAME)
			a = al[11];
		else if (c->bind == BIND_RING)
			a = b->fmt == FMT_YUYV ? al[14] : al[20];
		need = stride * ALIGN_TO(h, a);
		if ((u32)(b->phy[1] - b->phy[0]) < need) {
			pr_warn("microcam_venc: input buffer of %u bytes too small\n", (u32)(b->phy[1] - b->phy[0]));
			return 2;
		}
	}
	if (c->type == ENG_JPE) {
		if (b->layout == LAYOUT_NORMAL)
			d->sram_flags = 0;
		else if (b->layout == LAYOUT_REALTIME)
			d->sram_flags = 0x100;
		d->sram_preempt = 0;
	}
	if (b->drop) {
		if (c->drop_after_bind > 0)
			c->drop_after_bind--;
		return 2;
	}
	if (c->drop_in)
		return 2;
	/* busy; without a CMDQ the JPEG engine takes a frame only when no channel of the device has one in flight */
	if (atomic_read(&c->in_flight) == c->n_tasks || atomic_read(&d->in_flight) == d->tasks_max ||
	    d->hw_timeout || d->reset_pending || d->peer_reset || d->peer_busy || d->post_retry || d->pre_reset ||
	    d->reset_idle || (c->type == ENG_JPE && atomic_read(&d->in_flight) && !d->cmdq)) {
		if (b->layout == LAYOUT_REALTIME)
			return 2;
		c->n_in_block++;
		return 1;
	}
	if (b->kind != BUF_FRAME) {
		pr_err("microcam_venc: input buffer kind not taken\n");
		return 2;
	}
	if (b->fmt != FMT_YUYV && b->fmt != FMT_NV12 && b->fmt != FMT_NV21) {
		pr_err("microcam_venc: input pixel format not taken\n");
		return 2;
	}
	if (b->fmt != FMT_NV12 && d->id < 2) {
		pr_err("microcam_venc: this pixel format goes to JPEG only\n");
		return 2;
	}
	r = update_resolution(c, b);
	if (r)
		return r;
	if (c->bind == BIND_RING && c->drop_after_bind > 0) {
		c->drop_after_bind--;
		return 2;
	}
	task[1] = 1;
	meta[4] = 0;
	return 0;
}

static int on_pre(void *cmdq, u32 *task, u8 *meta, void *usr)
{
	struct venc_dev *d = usr;
	struct venc_chn *c = task[0] < CHNS ? d->chns[task[0]] : NULL;
	int r;

	if (!c || !c->created)
		return 2;
	if (!c->started) {
		c->n_in_drop++;
		return 2;
	}
	mutex_lock(&d->lock);
	r = pre_check(c, cmdq, task, meta);
	if (r == 2)
		c->n_in_drop++;
	mutex_unlock(&d->lock);
	return r;
}

/* ---- enqueue (spec §7.3, §7.4) ---- */

/* the settings the ioctls left pending, in the vendor's order; nonzero stops the frame */
static int apply_pending(struct venc_chn *c)
{
	struct vword w = { { 0xc, 1 }, 0 };
	u32 t = c->attr.w[A_TYPE];
	int i, r;

	if ((t == H264 || t == H265) && c->user_len) {
		u32 p[4] = { 0x10, 1, (u32)c->user_data, c->user_len };

		c->user_len = 0;
		if (mhal_set(c, t == H264 ? 0x8000000e : 0x8001000c, p))
			return E_FAILED;
	}
	if ((t == H264 || t == H265) && c->tamper_len) {
		u32 p[4] = { 0x10, 1, (u32)c->tamper, 0x2c };

		c->tamper_len = 0;
		if (mhal_set(c, t == H264 ? 0x8000000e : 0x8001000c, p))
			return E_FAILED;
	}
	if (c->reconfig) {
		if (c->started) {
			if (mhal_set(c, PAR_STREAM_OFF, &w))
				return E_FAILED;
			c->streaming = false;
		}
		if (c->re_veattr) {
			if (config_veattr(c))
				return E_FAILED;
			c->re_veattr = false;
		}
		if (c->re_ref) {
			u32 p[6] = { 0x18, 1, c->ref.base, c->ref.enhance, c->ref.pred, 0 };

			if (t != H264 && t != H265)
				return E_SUPPORT;
			if (mhal_set(c, t == H264 ? 0x80000002 : 0x80010002, p))
				return E_FAILED;
			if (set_max_res(c))
				return E_PARAM;
			free_chn_memory(c);
			if (alloc_buf(c)) {
				free_chn_memory(c);
				return E_NOMEM;
			}
			r = config_instance(c);
			c->unconfigured = false;
			if (r)
				return E_PARAM;
			c->re_ref = false;
		}
		if (c->re_crop) {
			static const u32 ids[3] = { 0x80000001, 0x80010001, 0x80020002 };
			u32 p[7] = { 0x1c, 1, (u8)c->crop.on, c->crop.x, c->crop.y, c->crop.w, c->crop.h };

			if (mhal_set(c, ids[c->type], p))
				return E_FAILED;
			c->re_crop = false;
		}
		if (c->re_vui && send_vui(c))
			pr_err("microcam_venc: dev %u chn %u: VUI refused by the encoder\n", c->dev->id, c->id);
		if (c->started) {
			if (mhal_set(c, PAR_STREAM_ON, c->stream_on))
				return E_FAILED;
			c->streaming = true;
			for (i = 0; i < ROIS; i++)
				if (send_roi(c, i))
					return E_FAILED;
		}
		c->reconfig = false;
	}
	if (c->idr_pending) {
		w.v = c->idr_enable;
		if (mhal_set(c, PAR_IDR_ENABLE, &w))
			return E_FAILED;
		c->idr_pending = false;
	}
	if (c->re_rc) {
		if (apply_rc(c))
			return E_FAILED;
		c->re_rc = false;
	}
	if (c->re_rcparam) {
		if (send_rc_param(c))
			return E_FAILED;
		c->re_rcparam = false;
	}
	if (c->re_jpeg) {
		if (send_jpeg(c))
			return E_FAILED;
		c->re_jpeg = false;
	}
	if (c->re_map) {
		u32 p[8] = { 0x20, 1 };

		for (i = 0; i < 2; i++)
			if (c->map[i].applied) {
				*(u64 *)(p + 2) = c->map[i].pa;
				atomic_inc(&c->map[i].busy);
			}
		if (mhal_set(c, PAR_CUST_MAP, p))
			return E_FAILED;
		c->re_map = false;
		wake_up(&c->map_q);
	}
	return 0;
}

static void fill_desc(struct venc_chn *c, struct venc_task *t, struct buf_info *b, u32 *task, void *cmdq,
		      struct enc_desc *e)
{
	struct venc_dev *d = c->dev;

	memset(e, 0, sizeof(*e));
	e->h.size = sizeof(*e);
	e->h.version = 6;
	e->cmdq = cmdq;
	e->slot = 1 << (b->seq % 3);
	e->lines = c->lines;
	e->y = b->phy[0];
	e->y_size = b->phy[1] - b->phy[0];
	e->y_stride = b->stride[0];
	e->c = b->phy[1];
	e->c_stride = b->stride[1];
	e->v = b->phy[2];
	e->v_stride = b->stride[2];
	e->out = t->rec.pa;
	e->out_va = t->rec.va;
	e->out_len = t->rec.len;
	e->flush = mi_sys_VFlushInvCache;
	e->gradient = b->isp_kind == 1 ? b->gradient : 0x40000;
	if (c->bind == BIND_AUTOSYNC) {
		e->seq = b->seq;
	} else if (d->sram_flags & 0xff) {
		e->imi = 1;
		e->sram = *(u64 *)(task + 0x16);
		e->sram_size = task[0x18];
		e->sram_flag = 0x100;
	}
	if (b->layout == LAYOUT_RING) {
		u32 rows = b->h;

		e->lines = c->lines;
		e->ring_h = b->h;
		e->mode = 2;
		if (c->input_mode == 1) {
			e->c_size = e->y_size / 2;
			e->ring_start = 0;
		} else {
			e->ring_start = b->ring_start;
		}
		e->y_end = e->y - 1 + (u64)b->stride[0] * rows;
		e->c_end = e->c - 1 + (u64)b->stride[0] * rows / 2;
	} else if (b->layout == LAYOUT_REALTIME) {
		u32 a = d->align[c->type][8], sram = task[0x18];

		e->y_stride = ALIGN_TO(b->w, a) * (b->fmt == FMT_YUYV ? 2 : 1);
		e->c_stride = 0;
		e->v_stride = 0;
		e->mode = 3;
		e->imi = 1;
		e->y = *(u64 *)(task + 0x16);
		e->sram_size = sram;
		if (b->fmt != FMT_YUYV) {
			e->y_size = sram * 2 / 3;
			e->c = e->y + e->y_size;
			e->c_size = sram / 3;
		} else {
			e->y_size = sram;
			e->c = 0;
			e->c_size = 0;
		}
	}
}

static int on_enqueue(void *cmdq, u32 *task, void *out, void *usr)
{
	struct venc_dev *d = usr;
	struct venc_chn *c;
	struct venc_task *t = NULL;
	struct buf_info *b;
	struct enc_desc e;
	unsigned long fl;
	int i, r = 3;

	BUG_ON(!task || task[0] >= CHNS);
	c = d->chns[task[0]];
	if (!c || !c->created)
		return 3;
	mutex_lock(&d->lock);
	if (!c->started || !c->bound)
		goto drop;
	b = (struct buf_info *)task[3];
	if (!b) {
		pr_err("microcam_venc: dev %u chn %u: frame without a buffer dropped\n", d->id, c->id);
		goto drop;
	}
	WARN_ON_ONCE(b->kind != BUF_FRAME);
	if (d->reset_pending || d->peer_reset || d->peer_busy || d->post_retry || d->pre_reset || d->reset_idle)
		goto drop;
	if (c->bind == BIND_REALTIME) {
		u32 stride = ALIGN_TO(b->w, d->align[c->type][8]), avail, rows;

		if (b->fmt == FMT_YUYV) {
			stride *= 2;
			avail = task[0x18];
			rows = ALIGN_TO(16, d->align[c->type][23] & 0xff);
		} else if (b->w <= *(u32 *)(d->caps[c->type] + 0xc)) {
			avail = task[0x18] * 2 / 3;
			rows = ALIGN_TO(32, d->align[c->type][17] & 0xff);
		} else {
			pr_warn("microcam_venc: dev %u chn %u: picture too wide for SRAM rows\n", d->id, c->id);
			goto drop;
		}
		if (rows * stride > avail) {
			pr_warn("microcam_venc: dev %u chn %u: SRAM of %u bytes too small for the rows\n", d->id, c->id, avail);
			goto drop;
		}
	}
	mi_sys_Ringpool_GetRecordUnreadNum(c->pool, c->id, 0, &c->unread);
	if (c->unread)
		update_poll(c);
	mi_sys_Ringpool_GetRecordTotalNum(c->pool, c->id, 0, &c->closed);
	if (c->closed >= c->max_streams)
		goto drop;
	for (i = 0; i < c->n_tasks; i++)
		if (!c->tasks[i].used)
			break;
	if (i == c->n_tasks)
		goto drop;
	t = &c->tasks[i];
	t->used = true;
	INIT_LIST_HEAD(&t->chn_link);
	INIT_LIST_HEAD(&t->dev_link);
	t->pool = c->pool;
	if (c->gop_pos > 1) {
		bool idr = (c->idr_pending && c->idr_enable) || c->force_idr || c->reconfig;

		if (!(c->gop ? c->gop_pos % c->gop : 1) || idr || c->type == ENG_JPE) {
			update_min(c, t, true);
			if (idr)
				c->gop_pos = 0;
		} else {
			update_min(c, t, false);
		}
	}
	if (mi_sys_RingPool_EnsureTailSpaceTimeout(t->pool, 0, &t->rec, NULL, 1))
		goto drop;
	fill_desc(c, t, b, task, cmdq, &e);
	t->in_y = e.y;
	t->in_size = b->size;
	c->g_slot = e.slot;
	c->g_start = e.ring_start;
	c->g_gradient = e.gradient;
	e.force_idr = c->force_idr;
	c->force_idr = false;
	c->drop_out = false;
	if (c->fmt != b->fmt) {
		if (d->id < 2)
			pr_err("microcam_venc: dev %u chn %u: pixel format %u not encodable\n", d->id, c->id, b->fmt);
		c->fmt = b->fmt;
		c->reconfig = c->re_veattr = true;
	}
	if (c->dump_in_n > 0) {
		dump_input(c, b, c->dump_in_path);
		c->dump_in_n--;
	}
	r = apply_pending(c);
	if (r == E_NOMEM) {
		/* the private buffers could not be had again: the channel goes (spec §7.3 step 8) */
		mutex_unlock(&d->lock);
		task_put(t);
		chn_destroy(d->id, c->id);
		return 3;
	}
	if (r)
		goto drop;
	t->rec.pts = b->pts;
	t->rec.seq = c->seq;
	t->rec.eos = b->eos;
	t->status = T_ENCODING;
	t->start = ktime_get();
	spin_lock_irqsave(&irq, fl);
	list_add_tail(&t->chn_link, &c->flight);
	list_add_tail(&t->dev_link, &d->flight);
	spin_unlock_irqrestore(&irq, fl);
	mod_timer(&t->timer, jiffies + msecs_to_jiffies(TASK_TIMER));
	if (!c->streaming)
		goto drop;
	r = mhal[c->type]->encode(c->inst, &e);
	if (!r) {
		atomic_inc(&c->in_flight);
		atomic_inc(&d->in_flight);
		c->n_in++;
		mutex_unlock(&d->lock);
		return 0;
	}
	if (r == 0x12) {
		/* mhal's queue is full: mi_sys hands the same input again */
		task_put(t);
		mutex_unlock(&d->lock);
		return 2;
	}
drop:
	if (t && t->used)
		task_put(t);
	map_release(c);
	if (c->drop_records && c->pool) {
		struct rec x;

		while (!mi_sys_RingPool_GetHeadRecordTimeout(c->pool, c->id, &x, 1, 0))
			mi_sys_RingPool_ReleaseHeadRecord(c->pool, c->id, 0);
	}
	c->n_in_drop++;
	mutex_unlock(&d->lock);
	return 3;
}

static int on_barrier(void *cmdq, u32 *task, u32 zero, void *usr)
{
	struct venc_dev *d = usr;
	struct venc_chn *c = task && task[0] < CHNS ? d->chns[task[0]] : NULL;

	if (c && c->created && c->started && mhal[c->type]->barrier_frame)
		mhal[c->type]->barrier_frame(c->inst);
	return 0;
}

/* ---- the events of the H.26x engines, in the interrupt (spec §7.5) ---- */

/* the channel and in-flight task the event names: its instance, else its input and output addresses; under `irq` */
static struct venc_task *task_of_event(struct venc_dev *d, u32 *ev, struct venc_chn **pc)
{
	u64 in = *(u64 *)(ev + 2), outp = *(u64 *)(ev + 4);
	struct venc_task *t;
	struct venc_chn *c = chn_of_inst(d, (void *)ev[10]);
	int i;

	for (i = 0; !c && i < CHNS; i++) {
		struct venc_chn *x = d->chns[i];

		if (!x || !x->created)
			continue;
		list_for_each_entry(t, &x->flight, chn_link)
			if (t->in_y == in && t->rec.pa == outp)
				c = x;
	}
	*pc = c;
	if (!c)
		return NULL;
	list_for_each_entry(t, &c->flight, chn_link)
		if (t->in_y == in && t->rec.pa == outp)
			return t;
	return NULL;
}

static void codec_piece(struct venc_dev *d, u32 *ev, u32 eng)
{
	struct venc_chn *c;
	struct venc_task *t = task_of_event(d, ev, &c);
	u32 n = ev[6], len, save;
	struct { u64 pa; u32 len, rsv; } more;

	if (!t) {
		WARN_ONCE(1, "venc: dev%u event %u for no task\n", d->id, ev[0]);
		return;
	}
	save = t->rec.len;
	mod_timer(&t->timer, jiffies + msecs_to_jiffies(TASK_TIMER));
	if ((ev[0] & ~2) != 1)
		return;
	len = t->rec.len;
	if (c->dump_out_n > 0 && t->status != T_NO_SPACE)
		dump_out_pieces(c, false, t->rec.va, t->rec.len);
	if (ev[0] == 1) {
		if (n < len) {
			WARN_ONCE(!n, "venc: dev%u chn%u frame done of 0 bytes\n", d->id, c->id);
			c->isr_full[1]++;
			d->isr[4]++;
			len = n;
			t->rec.len = n;
		} else {
			WARN_ONCE(len < n, "venc: dev%u chn%u %u bytes in a region of %u\n", d->id, c->id, n, len);
			c->isr_full[0]++;
		}
	} else {
		WARN_ONCE(len < n, "venc: dev%u chn%u %u bytes in a region of %u\n", d->id, c->id, n, len);
		c->isr_ring++;
		if (!n)
			goto add_out;
		len = n;
		t->rec.len = n;
	}
	t->committed += len;
	if (t->status != T_NO_SPACE) {
		*(u64 *)&t->rec.eos = 0;
		if (ev[0] == 1)
			t->status = T_FRAME_SEEN;
		t->rec.flags |= c->attr.w[A_TYPE] << 1;
		WARN_ON(mi_sys_RingPool_AppendTailContentTailRecord(c->pool, c->id, 1, 0, &t->rec));
		if (ev[0] == 3)
			update_poll(c);
		if (mi_sys_RingPool_EnsureTailSpaceInISR(c->pool, &t->rec, &t->rec, 1)) {
			t->status = T_NO_SPACE;
			if (ev[0] == 1)
				mi_sys_RingPool_DumpRecordInfo(c->pool);
		}
		if (t->status != T_NO_SPACE)
			goto add_out;
	}
	t->rec.len = save;
add_out:
	more.pa = t->rec.pa;
	more.len = t->rec.len;
	more.rsv = 0;
	mhal[eng]->add_out(d->hdev[eng], &more);
}

void venc_event(void *hdev, u32 *ev)
{
	struct venc_dev *d = &devs[0];
	struct venc_chn *c;
	struct venc_task *t;
	unsigned long fl;

	spin_lock_irqsave(&irq, fl);
	d->isr[0]++;
	switch (ev[0]) {
	case 0:
		d->isr[1]++;
		break;
	case 1:
		codec_piece(d, ev, ENG_MFE);
		d->isr[2]++;
		break;
	case 3:
		codec_piece(d, ev, ENG_MFE);
		d->isr[3]++;
		break;
	case 4:
		d->isr[5]++;
		break;
	case 7:
		/* mhal's super-frame logic encodes the picture again: its committed pieces go */
		t = task_of_event(d, ev, &c);
		if (c && !list_empty(&c->flight)) {
			t = list_first_entry(&c->flight, struct venc_task, chn_link);
			mod_timer(&t->timer, jiffies + msecs_to_jiffies(TASK_TIMER));
			if (t->status == T_FAILED || t->status == T_FRAME_SEEN)
				WARN_ON(mi_sys_RingPool_CancelUnFinishedTailRecord(t->pool, &t->rec, 1, 0));
			t->status = T_ENCODING;
			t->committed = 0;
			c->isr_reenc++;
		}
		d->isr[6]++;
		break;
	case 8:
		d->isr[7]++;
		break;
	default:
		d->isr[8]++;
	}
	spin_unlock_irqrestore(&irq, fl);
	wake_worker(d);
	mi_sys_GetCurPts(&d->last_pts);
}

/* ---- the JPEG engine's interrupt: its status taken through mhal (spec §7.5) ---- */

irqreturn_t jpeg_isr(int line, void *id)
{
	struct venc_dev *d = container_of((u32 *)id, struct venc_dev, eng[ENG_JPE]);
	u32 st[12] = { 0 }, ev[12] = { 0 };
	unsigned long fl;
	int r;

	spin_lock_irqsave(&irq, fl);
	d->isr[0]++;
	r = mhal[ENG_JPE]->eng_status(d->hdev[ENG_JPE], st);
	if (r == E_FAILED) {
		mhal[ENG_JPE]->isr(d->hdev[ENG_JPE]);
	} else {
		switch (st[0]) {
		case 0:
			d->isr[1]++;
			break;
		case 1:
		case 3:
			/* a full output window or a restart chunk: the same piece handling, the window given back to JPE */
			ev[0] = st[0];
			memcpy(ev + 2, st + 2, 5 * 4);
			ev[10] = st[7];
			codec_piece(d, ev, ENG_JPE);
			d->isr[st[0] == 1 ? 2 : 3]++;
			break;
		case 4:
			d->isr[5]++;
			break;
		case 7:
			WARN_ONCE(1, "venc: dev%u re-encode in jpeg mode\n", d->id);
			break;
		case 8:
			d->isr[7]++;
			break;
		default:
			d->isr[8]++;
		}
	}
	spin_unlock_irqrestore(&irq, fl);
	wake_worker(d);
	mi_sys_GetCurPts(&d->last_pts);
	return IRQ_HANDLED;
}

/* ---- the codec reset requested by the codec or the decoder (spec §10.3) ---- */

void venc_reset_cb(void *hdev, u32 *ev)
{
	struct venc_dev *d = &devs[0];
	struct venc_chn *c;
	unsigned long fl;

	switch (ev[2]) {
	case 0:
	case 1:
		d->peer_reset = ev[2];
		break;
	case 2:
		spin_lock_irqsave(&irq, fl);
		c = chn_of_inst(d, (void *)ev[3]);
		d->peer_reset = true;
		if (c)
			c->task_timeout = true;
		spin_unlock_irqrestore(&irq, fl);
		break;
	case 3:
		mutex_lock(&d->lock);
		if (!atomic_read(&d->in_flight)) {
			ev[2] = 4;
			d->reset_idle = true;
		} else {
			d->reset_pending = d->pre_reset = true;
		}
		mutex_unlock(&d->lock);
		break;
	case 4:
		mutex_lock(&d->lock);
		d->peer_busy = false;
		if (d->reset_idle)
			stream_off_all(d);
		mutex_unlock(&d->lock);
		break;
	case 5:
		mutex_lock(&d->lock);
		stream_on_all(d);
		if (d->reset_pending) {
			d->reset_pending = false;
			d->post_retry = false;
			wake_up_all(&d->reset_q);
		} else {
			d->reset_idle = false;
		}
		mutex_unlock(&d->lock);
		break;
	default:
		pr_info("microcam_venc: reset: step %u\n", ev[2]);
	}
	wake_worker(d);
}

/* ---- check (spec §10.1) ---- */

/* the hang hook: a user's script, the work thread waiting for it */
static void run_hook(struct venc_dev *d)
{
	char *argv[] = { "/bin/sh", "-c", d->sh_path, NULL };
	char *envp[] = { "HOME=/", "PATH=/sbin:/usr/sbin:/bin:/usr/bin", "LD_LIBRARY_PATH=/lib", NULL };

	call_usermodehelper(argv[0], argv, envp, UMH_WAIT_PROC);
}

static bool force_reset_due(struct venc_chn *c, struct venc_task *t)
{
	struct venc_dev *d = c->dev;

	return c->force_reset && !list_empty(&d->flight) &&
	       list_first_entry(&d->flight, struct venc_task, dev_link) == t &&
	       !(c->force_count % (c->force_period ? c->force_period : 30));
}

static int on_check(void *cmdq, u32 *task, u32 ms, void *usr)
{
	struct venc_dev *d = usr;
	struct venc_chn *c = task && task[0] < CHNS ? d->chns[task[0]] : NULL;
	struct venc_task *t;
	u32 base, smooth, limit, frames, st = 0, el;
	int r = 0;

	if (!c || !c->created)
		return 3;
	mutex_lock(&d->lock);
	if (list_empty(&c->flight))
		goto failed_noflight;
	t = list_first_entry(&c->flight, struct venc_task, chn_link);
	if (!c->started)
		goto failed;
	if (d->pre_reset) {
		pr_warn("microcam_venc: reset: engines stopping\n");
		mutex_unlock(&d->lock);
		pre_reset(d);
		mutex_lock(&d->lock);
	}
	if (d->peer_busy) {
		mod_timer(&t->timer, jiffies + msecs_to_jiffies(10));
		goto out;
	}
	if (d->reset_pending)
		goto failed;
	base = d->id < 2 ? 1000 : 100;
	smooth = t->etime.mean ? t->etime.mean * 2 : base;
	el = ktime_ms_delta(ktime_get(), t->start);
	if (ms < el)
		el = ms;
	if (mhal[c->type]->inst_status(c->inst, &st)) {
		pr_err("microcam_venc: dev %u chn %u: encoder state not read\n", d->id, c->id);
		goto failed;
	}
	switch (st) {
	case 0:
		goto running;
	case 1:
		limit = max(base, smooth);
		frames = c->fps_num ? c->fps_den * 8000 / c->fps_num : base;
		if (frames < base)
			frames = base;
		if (el < limit && el < frames && !force_reset_due(c, t))
			goto running;
		if (c->force_reset)
			c->force_count++;
		if (d->id < 2) {
			if (mi_timeout_reset && !d->reset_pending) {
				mutex_unlock(&d->lock);
				pre_reset(d);
				mutex_lock(&d->lock);
				d->reset_pending = true;
				if (!d->peer_busy)
					goto hook;
			}
			goto running;
		}
		if (jpeg_timeout_reset)
			mhal[c->type]->cancel(c->inst);
		goto running;
	case 2:
		if (t->status == T_NO_SPACE)
			goto cancel;
		if (c->force_reset)
			c->force_count++;
		t->status = T_DONE;
		r = 1;
		goto out;
	case 3:
		if (d->id >= 2) {
			if (jpeg_timeout_reset)
				mhal[c->type]->cancel(c->inst);
			goto running;
		}
		goto hook;
	case 4:
		mhal[c->type]->cancel(c->inst);
		t->status = T_FAILED;
		goto cancel;
	default:
		pr_err("microcam_venc: dev %u chn %u: encoder state %u\n", d->id, c->id, st);
		goto failed;
	}
hook:
	if (d->en_recover && d->run_sh) {
		mutex_unlock(&d->lock);
		run_hook(d);
		mutex_lock(&d->lock);
	}
	t->status = T_HUNG;
	r = 3;
	goto out;
running:
	mod_timer(&t->timer, jiffies + msecs_to_jiffies(10));
	r = 0;
	goto out;
failed:
	t->status = T_FAILED;
cancel:
	WARN_ON(mi_sys_RingPool_CancelUnFinishedTailRecord(t->pool, &t->rec, 0, 0));
	dump_out_pieces(c, false, NULL, 0);
failed_noflight:
	r = 3;
out:
	mutex_unlock(&d->lock);
	return r;
}

/* ---- dequeue (spec §7.6, §8, §9, §10.2) ---- */

/* the frame given up: the next one starts with an IDR, its pieces go, the codec is reset when it was the last in flight */
static void give_up(struct venc_dev *d, struct venc_chn *c, struct venc_task *t)
{
	struct vword w = { { 0xc, 1 }, 0 };
	int r;

	mod_timer(&t->timer, jiffies + msecs_to_jiffies(TASK_TIMER));
	WARN_ON(mi_sys_RingPool_CancelUnFinishedTailRecord(t->pool, &t->rec, 0, 0));
	if (atomic_read(&d->in_flight) != 1 || !(d->hw_timeout || d->reset_pending || c->task_timeout))
		return;
	/* the last task of the device in flight: the reset handshake (spec §10.2) */
	if (d->pre_reset) {
		mutex_unlock(&d->lock);
		pre_reset(d);
		mutex_lock(&d->lock);
		if (d->peer_busy)
			return;
	}
	if (!c->task_timeout && d->reset_pending)
		stream_off_all(d);
	mutex_unlock(&d->lock);
	r = dev_set(d, c->type, DEV_POST_RESET, &w);
	mutex_lock(&d->lock);
	if (!r && !c->task_timeout && d->reset_pending) {
		if (w.v == 1) {
			stream_on_all(d);
			d->reset_pending = false;
			pr_info("microcam_venc: reset: done\n");
		} else if (w.v == 2) {
			d->post_retry = true;
		} else {
			pr_err("microcam_venc: reset: failed\n");
		}
		wake_up_all(&d->reset_q);
	}
	d->hw_timeout = false;
	c->task_timeout = false;
	d->recovered = true;
}

/* SetParam FRAME_CFG: the QP step and the super-frame thresholds' 90 % */
static void frame_cfg(struct venc_chn *c, u8 step, bool thresholds)
{
	u32 p[5] = { 0x14, 1, step, 0, 0 };

	if (thresholds) {
		p[3] = c->sf.i * 9 / 10;
		p[4] = c->sf.p * 9 / 10;
	}
	if (mhal_set(c, PAR_FRAME_CFG, p))
		pr_err("microcam_venc: dev %u chn %u: frame settings refused by the encoder\n", c->dev->id, c->id);
}

/* an oversized frame (spec §8.2): 2 re-encode, 3 discard */
static int oversized(struct venc_chn *c, bool jpeg)
{
	u32 m = c->sf.mode, n = c->fl.over;

	if (use_ring_ref) {
		if (n < discard_max_cnt)
			c->fl.over = ++n;
		frame_cfg(c, 0, true);
		c->force_idr = true;
		return 3;
	}
	if (!jpeg) {
		c->force_idr = true;
		if (m == 1) {
			if (n < discard_max_cnt)
				c->fl.over = n + 1;
			frame_cfg(c, 0, false);
		}
		return 3;
	}
	if ((n == reencode_max_cnt && n == discard_max_cnt) ||
	    (n == reencode_max_cnt && m == 2) || (n == discard_max_cnt && m != 2)) {
		c->fl.over = n - 1;
		c->force_idr = true;
		return 3;
	}
	c->fl.over = n + 1;
	frame_cfg(c, (m == 2 ? reencode_dqp : discard_dqp) * (n + 1), true);
	return m == 2 ? 2 : 3;
}

/* the frame-lost strategy (spec §8.3): true when this P frame trips it */
static bool frame_lost(struct venc_chn *c, u32 size, bool i_frame)
{
	u32 win = frm_lost_win > 0 ? frm_lost_win : 1;

	if (!c->fl.open || c->attr.w[A_TYPE] == JPEG)
		return false;
	if (c->fl.skip >= 0) {
		c->fl.skip--;
	} else if (!i_frame) {
		u32 mean = (c->fl.sum + size - c->fl.slot[c->fl.idx]) / win;

		if (mean > c->fl.t) {
			c->fl.skip = c->fl.gaps - 1;
			c->fl.sum -= c->fl.slot[c->fl.idx];
			c->fl.slot[c->fl.idx] = 0;
			if (++c->fl.idx >= win)
				c->fl.idx = 0;
			c->fl.n++;
			return true;
		}
	}
	if (i_frame) {
		u32 a = c->fl.s ? c->fl.s : c->fl.s_last;
		u64 R;

		if (c->fl.s)
			c->fl.s_last = c->fl.s;
		if (a)
			R = div_u64((u64)(a / (c->fl.n + 1)) * c->fps_num, c->fps_den ? c->fps_den : 1);
		else
			R = c->bitrate ? c->bitrate / 8 : c->fl.thr / 16;
		if (!R)
			R = 1;
		c->fl.i_fig = div64_u64((u64)(c->fl.thr >> 3) * size, R);
		if (a && c->fl.n)
			c->fl.t = div64_u64(div64_u64(div_u64((u64)(c->fl.thr >> 3) * c->fl.s * 12, 10), R), c->fl.n);
		return false;
	}
	c->fl.sum = c->fl.sum + size - c->fl.slot[c->fl.idx];
	c->fl.slot[c->fl.idx] = size;
	if (++c->fl.idx >= win)
		c->fl.idx = 0;
	c->fl.s += size;
	c->fl.n++;
	return false;
}

/* ---- anti-tamper (spec §9) ---- */

static u32 cfd_offset(u8 *p, u32 n)
{
	u32 i, end = n > 4 ? min(n - 4, 300u) : 0;

	for (i = 0; i < end; i++)
		if (!p[i] && !p[i + 1] && !p[i + 2] && p[i + 3] == 1) {
			u8 h = p[i + 4];
			u32 t = (h & 0x7e) >> 1;

			if ((h & 0x1b) == 1 || t == 1 || t == 2 || t == 19)
				return i;
		}
	return E_UNEXIST;
}

static void tamper_bytes(u32 len, u8 *o)
{
	static u16 slot, count;
	u32 mask = 0x45c409, x;
	u16 now = div_u64(ktime_get_real_seconds(), 900);

	memset(o, 0, 0x2c);
	x = len < 0x1000000 ? len ^ mask : 0xffffff;
	o[1] = x >> 16;
	o[2] = x >> 8;
	o[3] = x;
	if (now != slot) {
		slot = now;
		count = 0;
	}
	o[4] = now >> 8;
	o[5] = now;
	o[6] = count >> 8;
	o[7] = count;
	count++;
	memset(o + 0x26, 0xff, 5);
	o[0x2b] = 's';
}

static int on_dequeue(void *cmdq, u32 *task, void *usr)
{
	struct venc_dev *d = usr;
	struct venc_chn *c;
	struct venc_task *t;
	struct buf_info *b;
	struct enc_done res;
	u32 bytes, ref, rest;
	int result = 3, r, i;
	bool fail, i_frame;
	unsigned long fl;
	struct venc_task *x;

	BUG_ON(!task || task[0] > 0x20);
	c = d->chns[task[0]];
	if (!c || !c->created || list_empty(&c->flight))
		return 3;
	mutex_lock(&d->lock);
	t = list_first_entry(&c->flight, struct venc_task, chn_link);
	b = (struct buf_info *)task[3];
	fail = t->status == T_HUNG || d->hw_timeout || c->task_timeout || d->reset_pending || d->pre_reset;
	/* a codec reset under way: the pre-reset took the VPU down, so the frame goes without asking mhal for it */
	if (d->id < 2 && d->reset_pending)
		goto give_up;
	/* the timers of the tasks behind this one start again */
	spin_lock_irqsave(&irq, fl);
	i = 0;
	list_for_each_entry(x, &d->flight, dev_link) {
		if (x == t)
			i = 1;
		else if (i)
			mod_timer(&x->timer, jiffies + msecs_to_jiffies(TASK_TIMER));
	}
	spin_unlock_irqrestore(&irq, fl);
	memset(&res, 0, sizeof(res));
	r = mhal[c->type]->done(c->inst, &res);
	c->last_intra = res.intra;
	c->last_merge = res.merge;
	c->last_skip = res.skip;
	if (t->status == T_NO_SPACE) {
		u32 p[5] = { 0x14, 1, 0, 0, 0 };

		mhal_get(c, PAR_FRAME_CFG, p);
		p[2] = (u8)(discard_dqp * c->sf_step);
		mhal_set(c, PAR_FRAME_CFG, p);
		c->sf_step = min(c->sf_step + 1, 6u);
		fail = true;
	}
	if (fail || r || res.status == DONE_NOTHING || res.status == DONE_OVERFLOW ||
	    t->status == T_FAILED || t->status == T_HUNG) {
		pr_info("microcam_venc: dev %u chn %u: state %u, done %x, answer %x, engine late %u, task late %u\n", d->id, c->id,
			t->status, res.status, r, d->hw_timeout, c->task_timeout);
		if (d->id < 2)
			c->force_idr = true;
		goto give_up;
	}
	if (c->drop_out) {
		c->drop_out = false;
		if (c->bind != BIND_FRAME)
			goto give_up;
		goto reencode;
	}
	bytes = res.bytes;
	ref = res.ref;
	i_frame = !ref;
	if (i_frame)
		win_add(&t->isize, bytes);
	else
		win_add(&t->psize, bytes);
	c->gop_pos++;
	/* the super-frame test */
	if (c->sf.mode && !(c->rc_priority == 1 && c->kbps1 * 1000 < c->bitrate) &&
	    ((c->attr.w[A_TYPE] == JPEG || i_frame) ? c->sf.i && bytes * 8 >= c->sf.i : c->sf.p && bytes * 8 >= c->sf.p)) {
		result = oversized(c, c->attr.w[A_TYPE] == JPEG);
		if (result == 2)
			goto reencode;
		goto give_up;
	}
	if (frame_lost(c, bytes, i_frame)) {
		result = oversized(c, false);
		if (result == 2)
			goto reencode;
		goto give_up;
	}
	c->fl.over = 0;
	if (use_anti_tamper && !t->committed && c->attr.w[A_TYPE] != JPEG) {
		u32 off;

		if (!c->tamper)
			c->tamper = kmalloc(0x2c, GFP_KERNEL);
		off = c->tamper ? cfd_offset(t->rec.va, bytes) : E_UNEXIST;
		if (off != (u32)E_UNEXIST) {
			tamper_bytes(bytes - off, c->tamper);
			c->tamper_len = 0x2c;
		}
	}
	/* the frame's last record: what the events did not commit, closed */
	rest = bytes > t->committed ? bytes - t->committed : 0;
	if (rest > t->rec.len)
		pr_err("microcam_venc: dev %u chn %u: frame of %u bytes, %u committed, region of %u\n", d->id, c->id, bytes,
		       t->committed, t->rec.len);
	t->rec.flags |= ref << 4 | c->attr.w[A_TYPE] << 1 | 1;
	t->rec.len = rest;
	t->rec.pts = b && b->pts != (u64)-1 ? b->pts : d->last_pts;
	t->rec.seq = c->seq;
	t->rec.eos = b ? b->eos : 0;
	t->rec.qp = res.qp;
	t->rec.poc = res.poc;
	t->rec.chn = c->id;
	t->rec.in[0] = task[0x1a];
	t->rec.in[1] = task[0x1b];
	t->rec.in[2] = task[0x1c];
	if (c->dump_out_n > 0) {
		dump_out_pieces(c, true, t->rec.va, rest);
		c->dump_out_n--;
	}
	BUG_ON(mi_sys_RingPool_AppendTailContentTailRecord(t->pool, c->id, 0, 1, &t->rec));
	update_poll(c);
	t->committed = 0;
	c->seq++;
	c->total_bytes += bytes;
	if (c->drop_records)
		while (!mi_sys_RingPool_GetHeadRecordTimeout(c->pool, c->id, &t->rec, 1, 0))
			mi_sys_RingPool_ReleaseHeadRecord(c->pool, c->id, 0);
	if (++c->n_out == 1)
		mi_sys_RecodeTimeStamp(__LINE__, "VENC_FirstFrameDone");
	c->done_count++;
	if (c->dump_big_n > 0 && b &&
	    ((bytes >= c->last_size * 2 && ref) || (c->dump_big_bytes && bytes >= c->dump_big_bytes))) {
		dump_input(c, b, c->dump_big_path);
		c->dump_big_n--;
	}
	c->last_size = bytes;
	meter_frame(c, bytes);
	result = 1;
	goto done;
reencode:
	WARN_ON(mi_sys_RingPool_CancelUnFinishedTailRecord(t->pool, &t->rec, 0, 0));
	c->n_reenc++;
	result = 2;
	goto done;
give_up:
	give_up(d, c, t);
	result = 3;
	c->n_out_drop++;
done:
	c->sf_step = 0;
	atomic_dec(&c->in_flight);
	atomic_dec(&d->in_flight);
	{
		s64 ms = ktime_ms_delta(ktime_get(), t->start);

		if (ms > 0)
			win_add(&t->etime, ms);
		meter_dev(d, ktime_sub(ktime_get(), t->start), ktime_set(0, 0));
	}
	task_put(t);
	map_release(c);
	mutex_unlock(&d->lock);
	return result;
}

static int out_nothing(void *cmdq, u32 *task, u32 ms, void *usr)
{
	return 0;
}

static int out_nothing2(void *cmdq, u32 *task, void *usr)
{
	return 0;
}

/* ---- binding (spec §11) ---- */

static struct venc_chn *port_chn(u32 *port)
{
	struct venc_chn *c;

	if (port[2] >= CHNS || port[1] >= DEVS)
		return NULL;
	c = devs[port[1]].chns[port[2]];
	return c && c->created ? c : NULL;
}

static int in_caps(void *mdev, u32 *self, u32 *peer, u32 *caps, void *usr)
{
	struct venc_chn *c;

	caps[3] = BIND_FRAME;
	c = port_chn(self);
	if (!c) {
		pr_warn("microcam_venc: dev %u chn %u: no such channel\n", self[1], self[2]);
		return E_UNEXIST;
	}
	if (peer[0] != MOD_SCL)
		return 0;
	if (c->dev->caps[c->type][8])
		caps[3] |= BIND_RING | BIND_AUTOSYNC;
	if (c->dev->caps[c->type][0xa])
		caps[3] |= BIND_REALTIME;
	return 0;
}

static int out_caps(void *mdev, u32 *self, u32 *peer, u32 *caps, void *usr)
{
	caps[3] = BIND_FRAME;
	return 0;
}

static int bind_in(void *mdev, u32 *self, u32 *peer, u32 *attr, void *usr)
{
	struct venc_chn *c = port_chn(self);
	struct venc_dev *d;
	u32 *al;

	if (!c) {
		pr_warn("microcam_venc: dev %u chn %u: no such channel\n", self[1], self[2]);
		return E_UNEXIST;
	}
	d = c->dev;
	mutex_lock(&d->lock);
	if (peer[0] == MOD_SCL)
		c->lines = peer[4];
	c->bind = attr[3];
	if (c->bind == BIND_REALTIME)
		atomic_inc(&d->realtime_binds);
	if (c->bind == BIND_RING) {
		c->ring_h = attr[4];
		if (ring_check(c, "bind"))
			goto refuse;
	}
	if (c->started && c->input_mode - 1 < 2) {
		pr_err("microcam_venc: dev %u chn %u: bound after its start\n", d->id, c->id);
		goto refuse;
	}
	al = d->align[c->type];
	if (peer[0] == MOD_SCL)
		c->align = (al[22] & 0xff) << 24 | (al[23] & 0xff) << 16 | (al[16] & 0xff) << 8 | (al[17] & 0xff);
	set_ext_conf(c);
	c->drop_after_bind = 0;
	c->bound = true;
	mutex_unlock(&d->lock);
	return 0;
refuse:
	mutex_unlock(&d->lock);
	return 0x1f;
}

static int unbind_in(void *mdev, u32 *self, u32 *peer, void *usr)
{
	struct venc_chn *c;

	if (self[2] >= CHNS)
		return E_CHNID;
	c = port_chn(self);
	if (!c)
		return 0;
	mutex_lock(&c->dev->lock);
	c->bound = false;
	if (c->bind == BIND_REALTIME)
		atomic_dec(&c->dev->realtime_binds);
	mutex_unlock(&c->dev->lock);
	return 0;
}

static int bind_out(void *mdev, u32 *self, u32 *peer, u32 *attr, void *usr)
{
	return 0;
}

static int own_thread(void *mdev, void *graph, void *usr)
{
	struct venc_dev *d = usr;

	*(u32 *)graph = 0;
	return d->id < 2 || !atomic_read(&d->realtime_binds);
}

/* the CMDQ: only a JPEG device with a REALTIME bind takes one on this chip */
static u8 reject_cmdq(void *pass, u32 id, u32 *size, void *usr)
{
	struct venc_dev *d = usr;
	struct vword w = { { 0xc, 1 }, 0 };

	if (!atomic_read(&d->realtime_binds) || d->id < 2) {
		d->reject_cmdq = 1;
		return 1;
	}
	if (dev_get(d, ENG_JPE, DEV_CMDQ, &w)) {
		pr_err("microcam_venc: command queue's size not had\n");
		return 1;
	}
	d->cmdq_size = w.v * d->tasks_max;
	*size = d->cmdq_size;
	d->reject_cmdq = 0;
	return 0;
}

/* the input's frame rate changed: a stable change of twice or half goes to mhal (spec §11) */
static int frc_changed(void *mdev, u32 *port, u32 *frc, void *usr)
{
	struct venc_chn *c = port_chn(port);
	u32 now, cur, v;

	if (port[2] >= CHNS)
		return 0x1f;
	if (!c)
		return 0;
	mutex_lock(&c->dev->lock);
	if (c->dump_in_n < 1 && c->dump_out_n < 1 && c->dump_big_n < 1 && c->dump_map_n < 1) {
		if (!frc[1]) {
			c->frc[2] = 0;
		} else {
			now = (frc[0] + frc[1] / 2) / frc[1];
			cur = c->fps_den ? (c->fps_num + c->fps_den / 2) / c->fps_den : 0;
			v = now < 2 ? cur : now;
			if (v < 2) {
				c->frc[2] = 0;
			} else {
				c->frc[2] = c->frc[1] && frc[0] / frc[1] == c->frc[0] / c->frc[1] ? c->frc[2] + 1 : 0;
				c->frc[0] = frc[0];
				c->frc[1] = frc[1];
				if (now * 2 <= cur || cur * 2 <= now || (now != cur && c->frc[2] > 4)) {
					struct vword w = { { 0xc, 1 }, now };

					pr_info("microcam_venc: dev %u chn %u: input rate %u/%u now %u/%u\n", c->dev->id,
						c->id, c->fps_num, c->fps_den, frc[0], frc[1]);
					mhal_set(c, PAR_FRC, &w);
				}
			}
		}
	}
	mutex_unlock(&c->dev->lock);
	return 0;
}

int on_config_sram(void *mdev, u32 dev, u8 *need, u32 *size, u8 *keep)
{
	*need = devs[dev].sram_flags & 0xff;
	*size = devs[dev].sram_size;
	*keep = devs[dev].sram_flags >> 8;
	return 0;
}

u8 on_preempt_sram(void *mdev, u32 dev)
{
	return devs[dev].sram_preempt;
}

struct pass venc_pass = {
	.in_pre = on_pre,
	.in_enqueue = on_enqueue,
	.in_barrier = on_barrier,
	.in_check = on_check,
	.in_dequeue = on_dequeue,
	.out_check = out_nothing,
	.out_dequeue = out_nothing2,
	.own_thread = own_thread,
	.reject_cmdq = reject_cmdq,
	.in_caps = in_caps,
	.out_caps = out_caps,
	.bind_in = bind_in,
	.unbind_in_after = unbind_in,
	.bind_out = bind_out,
	.unbind_out = bind_out,
	.frc_changed = frc_changed,
};
