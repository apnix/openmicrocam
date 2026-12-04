// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_disp: the frame path (spec §4.5, §4.10, §4.11). mi_sys hands each input buffer of an enabled channel to the
 * device's work thread; a frame is flipped to mhal at most a third of a frame period after a vsync, becomes the port's
 * pending frame, and is on screen once the next vsync (and, with a CMDQ, its fence) passed. One frame on screen and one
 * pending per port; the one on screen is let go when its successor replaces it, or after 3 s without one.
 */
#include <linux/kernel.h>
#include <linux/interrupt.h>
#include <linux/sched.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/string.h>
#include "disp.h"

/* the vendor's clock: wall-clock µs */
u64 now_us(void)
{
	return div_u64(ktime_get_real_ns(), 1000);
}

/* the layer and port a channel of device `dev` feeds (spec §4.9.2) */
static void chn_port(u32 dev, u32 chn, u32 *l, u32 *p)
{
	*l = 0;
	*p = chn < PORTS ? chn : 0;
	if (dev < DEVS && chn <= PORTS)
		*l = dev * 2 + (chn == PORTS);
}

/* ---- vsync ---- */

static void vsync(struct disp_dev *d)
{
	d->vsyncs++;
	if (d->sys)
		mi_sys_NotifyWakeupISREvent(d->sys, 0);
	wake_up(&d->vsync_q);
	d->prev_vsync = d->last_vsync;
	d->last_vsync = now_us();
}

/* the device's vsync, but on an MCU panel, which the LCD interrupt paces; handled always, as the vendor's answers */
irqreturn_t vsync_isr(int irq, void *dev)
{
	struct disp_dev *d = dev;
	struct irq_flag f = { };

	if (!d->ctx)
		return IRQ_HANDLED;
	MHAL_DISP_GetDevIrqFlag(d->ctx, &f);
	if ((f.flag & f.mask) && MHAL_DISP_ClearDevInterrupt(d->ctx, &f) && !(d->intfs & MCU_INTFS))
		vsync(d);
	return IRQ_HANDLED;
}

/* the LCD's frame done: its flag is read and cleared on device 0 only, as the vendor's */
irqreturn_t lcd_isr(int irq, void *dev)
{
	struct disp_dev *d = dev;
	struct irq_flag f = { };

	if (!d->ctx)
		return IRQ_HANDLED;
	if (!d->id) {
		MHAL_DISP_GetLcdIrqFlag(d->ctx, &f);
		if (!(f.flag & f.mask))
			return IRQ_HANDLED;
		if (!MHAL_DISP_ClearLcdInterrupt(d->ctx, &f))
			return IRQ_HANDLED;
	}
	if (d->intfs & MCU_INTFS)
		vsync(d);
	return IRQ_HANDLED;
}

/* two vsyncs of device `dev`, each waited for up to 50 jiffies: the double-buffered registers are latched */
void await_vsyncs(u32 dev)
{
	struct disp_dev *d;
	u32 seen;
	int i;

	if (dev >= DEVS || !devs[dev].ctx)
		return;
	d = &devs[dev];
	seen = d->vsyncs;
	for (i = 0; i < 2; i++) {
		wait_event_timeout(d->vsync_q, d->vsyncs != seen, 50);
		seen = d->vsyncs;
	}
}

/* the register batch kicked by the CPU */
static void flip_now(void *ctx)
{
	struct reg_flip f = { 1, NULL };

	MHAL_DISP_SetRegFlipConfig(ctx, &f);
}

/* port `p` of layer `l` off in hardware, once latched */
int latch_port_off(u32 dev, u32 l, u32 p)
{
	struct disp_dev *d;
	struct port *q;

	if (dev >= DEVS || l >= LAYERS || p >= PORTS || !layers[l].ports[p].inst)
		return E_DISP(0x003);
	d = &devs[dev];
	q = &layers[l].ports[p];
	mutex_lock(&d->lock);
	reg_path(d->ctx, 0);
	if (MHAL_DISP_InputPortEnable(q->inst, 0) != MHAL_OK) {
		reg_path(d->ctx, 1);
		mutex_unlock(&d->lock);
		return E_DISP(0x003);
	}
	flip_now(d->ctx);
	reg_path(d->ctx, 1);
	mutex_unlock(&d->lock);
	if (!(d->intfs & MCU_INTFS))
		await_vsyncs(dev);
	return 0;
}

/* port 0 of layer `l` back to no rotation, once latched */
int latch_rotate_off(u32 dev, u32 l)
{
	struct disp_dev *d;
	u32 none = 0;

	if (dev >= DEVS || l >= LAYERS || !layers[l].ports[0].inst)
		return E_DISP(0x003);
	d = &devs[dev];
	mutex_lock(&d->lock);
	reg_path(d->ctx, 0);
	MHAL_DISP_InputPortRotate(layers[l].ports[0].inst, &none);
	flip_now(d->ctx);
	reg_path(d->ctx, 1);
	mutex_unlock(&d->lock);
	await_vsyncs(dev);
	return 0;
}

/* ---- mi_sys's callbacks (spec §4.10) ---- */

/* no output buffer: DISP has no output port of its own */
int frame_pre(void *cmdq, u32 *task, u8 *meta, void *usr)
{
	meta[4] = 0;
	return 0;
}

static struct port *bound_port(u32 *self, struct disp_dev *d)
{
	u32 l, p;

	chn_port(d->id, self[2], &l, &p);
	return &layers[l].ports[p];
}

int frame_bind(void *mdev, u32 *self, u32 *peer, u32 *attr, void *usr)
{
	if (!usr)
		return BAD;
	bound_port(self, usr)->source = peer;
	return 0;
}

int frame_unbind(void *mdev, u32 *self, u32 *peer, void *usr)
{
	if (!usr)
		return BAD;
	bound_port(self, usr)->source = NULL;
	return 0;
}

/* the batch kicked into the CMDQ, the CMDQ told to wait for the vsync, and started */
static void flip_queued(struct disp_dev *d, struct cmdq *q)
{
	struct reg_flip f = { 1, q };
	struct reg_cfg w = { 0, q };

	MHAL_DISP_SetRegFlipConfig(d->ctx, &f);
	MHAL_DISP_SetRegWaitDoneConfig(d->ctx, &w);
	if (q)
		q->kick(q);
}

/* the frames flipped since the last barrier are outstanding until a vsync after it */
int frame_barrier(void *cmdq, u32 *task, u32 zero, void *usr)
{
	struct disp_dev *d = usr;
	int r = BAD;

	if (!d)
		return BAD;
	mutex_lock(&d->lock);
	if (d->ctx) {
		flip_queued(d, cmdq);
		d->barrier = d->fired;
		d->fired = 0;
		d->barrier_vsync = d->vsyncs;
		r = 0;
	}
	mutex_unlock(&d->lock);
	if (!r && tracing)
		pr_info("microcam_disp: dev %u barrier at vsync %u, %u outstanding\n", d->id, d->vsyncs, d->barrier);
	return r;
}

/* the active size of a frame's source: width made even, then cut to what its stride holds */
static void source_size(struct buf_info *b, u16 *w, u16 *h)
{
	u32 fmt, stride, bpp;
	u16 sw, sh;

	if (b->kind == 2) {
		struct meta_frame *m = b->m.meta;

		fmt = m->fmt;
		sw = m->w;
		sh = m->h;
		stride = m->stride[0];
	} else if (b->kind == 1) {
		fmt = b->f.fmt;
		sw = b->f.w;
		sh = b->f.h;
		stride = b->f.stride[0];
	} else {
		*w = *h = 0;
		return;
	}
	sw = (sw + 1) & ~1;
	bpp = fmt == 0 ? 2 : fmt - 1 < 2 ? 4 : 1;
	if (stride < bpp * sw)
		sw = stride / bpp;
	*w = sw;
	*h = sh;
}

/* the window mhal is given: the whole source when the port has none; cut to the timing when it overflows it, both
 * sides, as the vendor's; a start past the timing wraps the size (spec §4.10.1 step 6) */
static struct win16 window(struct port *q, u16 src_w, u16 src_h)
{
	u16 tw, th;

	if (!q->win.w || !q->win.h)
		return (struct win16){ 0, 0, src_w, src_h };
	timing_size(q->layer->dev_id, &tw, &th);
	if (!tw || !th || ((u32)q->win.x + q->win.w <= tw && (u32)q->win.y + q->win.h <= th))
		return q->win;
	return (struct win16){ q->win.x, q->win.y, tw - q->win.x, th - q->win.y };
}

/* the frame's own crop when it lies inside the frame, intersected with the port's crop when that is on, made even */
static struct win16 crop(struct port *q, struct buf_info *b)
{
	struct win16 c = { }, *own;
	u32 fw = 0, fh = 0, x0 = 0, y0 = 0, x1, y1, ex, ey, x, y;
	bool inside = false;

	if (b->kind == 1 || b->kind == 2) {
		struct meta_frame *m = b->m.meta;

		own = b->kind == 1 ? &b->f.crop : &m->crop;
		fw = b->kind == 1 ? b->f.w : m->w;
		fh = b->kind == 1 ? b->f.h : m->h;
		inside = own->w && own->h && own->w + own->x <= fw && own->h + own->y <= fh;
		if (inside) {
			x0 = (own->x + 1) & 0xfffe;
			y0 = (own->y + 1) & 0xfffe;
			if (!q->crop_on) {
				if (own->w == fw && own->h == fh)
					return (struct win16){ 0, 0, fw, fh };
				return (struct win16){ x0, y0, ((own->w + x0) & 0xfffe) - x0, ((own->h + y0) & 0xfffe) - y0 };
			}
			fw = (own->w + x0) & 0xffff;
			fh = (own->h + y0) & 0xffff;
		}
	}
	if (!q->crop_on)
		return (struct win16){ 0, 0, fw, fh };
	if (!inside)
		x0 = y0 = 0;
	x = max_t(u32, x0, q->crop.x);
	y = max_t(u32, y0, q->crop.y);
	ex = (u32)q->crop.x + q->crop.w;
	ey = (u32)q->crop.y + q->crop.h;
	x1 = min(fw & ~1u, ex);
	y1 = min(fh & ~1u, ey);
	c.x = (x + 1) & 0xfffe;
	c.y = (y + 1) & 0xfffe;
	c.w = (u16)(x1 - c.x) & 0xfffe;
	c.h = (u16)(y1 - c.y) & 0xfffe;
	return c;
}

/* one plane turned 180° by the 2D engine: `fmt` 3 (8 bit) for Y, 8 (16 bit) for UV */
static void turn_plane(u64 from, u64 to, u32 w, u32 h, u32 stride, u32 fmt)
{
	struct gfx_surface s = { from, fmt, w, h, stride }, d = { to, fmt, w, h, stride };
	struct gfx_rect r = { 0, 0, w, h };
	struct gfx_opt o = { .clip = { 0, 0, w, h }, .src_op = 1, .rotate = 2, .src_const = 0xff000000,
			     .dst_const = 0xff000000 };
	u16 tag = 0;

	MI_GFX_BitBlit(0, &s, &r, &d, &r, &o, &tag);
	MI_GFX_WaitAllDone(0, 0, tag);
}

/* 180°: the NV12 frame turned into the half of the port's buffer not shown last; the frame to flip (spec §4.11.2) */
static void turn(struct port *q, u32 l, struct buf_info *b, struct frame_data *f)
{
	struct rotate_buf *rb = &rot_bufs[l][q->id];
	u64 to, uv_to;

	if (q->src_w && q->src_h) {
		u32 size = ((q->src_w + 15) >> 4) * ((q->src_h + 1) >> 1) * 128;

		if (!rb->base) {
			rb->size = size;
		} else if (rb->size != size) {
			mi_sys_MMA_Free(rb->base);
			rb->base = rb->next = 0;
			rb->size = size;
		}
		if (!rb->base && !mi_sys_MMA_Alloc(NULL, "disp_rotate", rb->size, &rb->base))
			rb->next = rb->base;
	}
	if (!rb->next)
		return;		/* no memory: the flip goes out with an empty frame, as the vendor's */
	to = rb->next;
	uv_to = to + (b->f.phy[1] - b->f.phy[0]);
	turn_plane(b->f.phy[0], to, b->f.w, b->f.h, b->f.stride[0], 3);
	turn_plane(b->f.phy[1], uv_to, b->f.w / 2, b->f.h / 2, b->f.stride[0], 8);
	rb->next = rb->next == rb->base ? rb->base + rb->size / 2 : rb->base;
	f->fmt = FMT_NV12;
	f->phy[0] = to;
	f->phy[1] = uv_to;
	f->stride[0] = f->stride[1] = b->f.stride[0];
}

/* what the producer stamped: the tiled frames a rotating layer asked for (sideband type 2, acknowledged) */
static bool tiled(struct buf_info *b)
{
	u32 hi = b->sideband >> 32;

	return hi >> 29 == 2 && (hi & BIT(28));
}

/* CHECK_PTS: the drift between the expected and the frame's time taken again */
static void recentre(struct port *q, u64 expected, u64 pts)
{
	q->behind = expected > pts;
	q->drift = q->behind ? expected - pts : pts - expected;
	q->drifts++;
}

/* 0 the frame flips on time, 3 it is dropped */
static int on_time(struct disp_dev *d, struct port *q, struct buf_info *b)
{
	u64 tol = (u32)(q->layer->tolerance * 1000), a, e, pts = b->pts;

	if (!tol)
		tol = d->period / 2;
	if (!q->last_flip)
		return 0;
	a = d->last_vsync;
	d->sum += (u32)a - (u32)d->prev_vsync;
	if (++d->samples >= 200) {
		u32 avg = d->sum / d->samples;

		if ((avg > d->period ? avg - d->period : d->period - avg) >= d->period / 10)
			pr_info("microcam_disp: vsync every %u us, the timing's period is %u us\n", avg, d->period);
		d->samples = d->sum = 0;
	}
	e = a + d->period;
	e = q->behind ? e - q->drift : e + q->drift;
	if (pts > e + tol) {
		recentre(q, a + d->period, pts);
		return 0;
	}
	if (pts < e - tol) {
		recentre(q, a + d->period, pts);
		return 3;
	}
	if (pts < e && 4 * (e - pts) > d->period)
		return 3;
	return 0;
}

/* 0 flipped (pending until a vsync), 2 not now (mi_sys offers it again), 3 dropped (spec §4.10.1) */
int frame_enqueue(void *cmdq, u32 *task, void *out, void *usr)
{
	struct disp_dev *d = usr;
	struct buf_info *b = (struct buf_info *)task[3];
	struct frame_data f = { };
	struct port_attr pa;
	struct win16 cr;
	struct layer *y;
	struct port *q;
	u32 l, p, mode;
	int r;

	if (!d || !d->created || task[0] > PORTS || !b)
		return 3;
	chn_port(d->id, task[0], &l, &p);
	y = &layers[l];
	q = &y->ports[p];
	if (!q->inst)
		return 3;
	if (q->check_pts) {
		q->pts = b->pts;
		pr_info("microcam_disp: layer %u port %u receive buffer ID %u PTS %llu\n", l, p, ++q->pts_n, q->pts);
	}
	if (b->kind == 1) {
		q->recv_w = b->f.w;
		q->recv_h = b->f.h;
		q->content_w = b->f.crop.w;
		q->content_h = b->f.crop.h;
		q->recv_stride = b->f.stride[0];
		q->recv_fmt = b->f.fmt;
	} else if (b->kind == 2 && b->m.meta) {
		struct meta_frame *m = b->m.meta;

		q->recv_w = m->w;
		q->recv_h = m->h;
		q->content_w = m->crop.w;
		q->content_h = m->crop.h;
		q->recv_stride = m->stride[0];
		q->recv_fmt = m->fmt;
	}
	q->recv_n++;
	if (q->hold || b->kind - 1 > 1 || (b->kind == 1 && b->f.fmt != FMT_NV12) || (b->kind == 2 && !b->m.meta))
		return 3;

	mutex_lock(&y->lock);
	mode = y->rotate;
	mutex_unlock(&y->lock);
	if (mode && q->source && !tiled(b))
		return 3;

	mutex_lock(&q->lock);
	if (!q->enabled) {
		if (tracing)
			pr_info("microcam_disp: dev %u chn %u drops buffer %p: port disabled\n", d->id, task[0], b);
		mutex_unlock(&q->lock);
		return 3;
	}
	if (q->clearing && (q->shown || q->pending)) {
		mutex_unlock(&q->lock);
		return 2;
	}
	q->clearing = false;
	mutex_lock(&d->lock);
	switch (q->status) {
	case 1:
		r = 2;
		goto out;
	case 3:
		q->status = 1;
		q->steps++;
		break;
	case 5:
		if (q->shown) {
			MHAL_DISP_InputPortEnable(q->inst, 1);
			q->status = 0;
		}
		break;
	case 6:
		MHAL_DISP_InputPortEnable(q->inst, 0);
		q->status = 0;
		break;
	}
	r = 3;
	if (q->sync == 1 && on_time(d, q, b))
		goto out;
	r = 2;
	if (d->barrier || !d->ctx)
		goto out;
	if (!(d->intfs & MCU_INTFS) && now_us() - d->last_vsync > d->period / 3)
		goto out;	/* too late in the frame for the registers to latch at the next vsync */
	if (q->pending)
		goto out;

	source_size(b, &pa.src_w, &pa.src_h);
	pa.win = window(q, pa.src_w, pa.src_h);
	cr = crop(q, b);
	if (mode == 2)
		turn(q, l, b, &f);
	else if (b->kind == 1)
		f = (struct frame_data){ b->f.fmt, b->f.compress, b->f.tile, 0, { b->f.phy[0], b->f.phy[1], b->f.phy[2] },
					 { b->f.stride[0], b->f.stride[1], b->f.stride[2] } };
	else
		f = (struct frame_data){ .fmt = ((struct meta_frame *)b->m.meta)->fmt,
					 .phy = { ((struct meta_frame *)b->m.meta)->phy[0],
						  ((struct meta_frame *)b->m.meta)->phy[1] },
					 .stride = { ((struct meta_frame *)b->m.meta)->stride[0],
						     ((struct meta_frame *)b->m.meta)->stride[1] } };
	if (sram_req.need && (mode & ~2u)) {
		u32 m = mode - 1 > 2 ? 0 : mode;

		MHAL_DISP_InputPortRotate(q->inst, &m);
		MHAL_DISP_InputPortSetImiAddr(q->inst, task[0x16]);
	}
	MHAL_DISP_InputPortSetAttr(q->inst, &pa);
	MHAL_DISP_InputPortSetCropAttr(q->inst, &cr);
	if (MHAL_DISP_InputPortFlip(q->inst, &f) != MHAL_OK)
		goto out;	/* offered again; what mhal was given stays */
	if (q->first)
		MHAL_DISP_InputPortEnable(q->inst, 1);
	q->pending = task;
	task[2] = d->vsyncs;
	d->fired++;
	if (tracing)
		pr_info("microcam_disp: dev %u chn %u flips buffer %p\n", d->id, task[0], b);
	q->last_flip = now_us();
	q->enqueued++;
	r = 0;
out:
	mutex_unlock(&d->lock);
	mutex_unlock(&q->lock);
	return r;
}

/* the frames mi_sys still has queued for the channel */
static u32 queued(struct disp_dev *d, u32 chn)
{
	u8 info[0x100] = { };

	mi_sys_GetChnBufInfo(d->sys, chn, 0, info);
	return *(u16 *)(info + 8) + *(u16 *)(info + 0x28) - 1;
}

/* procfs dumpframe: the frame on screen written once to a file */
static void dump_shown(struct port *q, u32 l)
{
	struct buf_info *b = (struct buf_info *)q->shown[3];
	char path[DUMP_PATH];
	u32 stride = 0, h = 0;

	if (!q->dump_next)
		return;
	q->dump_next = false;
	if (b->kind == 1) {
		stride = b->f.stride[0];
		h = b->f.h;
	} else if (b->kind == 2) {
		stride = ((struct meta_frame *)b->m.meta)->stride[0];
		h = ALIGN(((struct meta_frame *)b->m.meta)->h, 64);
	}
	snprintf(path, sizeof(path), DUMP_NAME, q->dump_dir, l, q->id, stride, h);
	dump_frame(b, path);
}

/* the pending frame on screen: the first one marks the boot timeline */
static void now_shown(struct disp_dev *d, struct port *q, u32 chn)
{
	if (q->first) {
		mi_sys_RecodeTimeStamp(0x83d, "DISP_FirstFrameDone");
		q->first = false;
	}
	q->shown = q->pending;
	q->pending = NULL;
	if (d->barrier)
		d->barrier--;
	if (q->refreshed && queued(d, chn))
		q->refreshed = 0;
}

/* 0 still in use, 1 let go, 2 let go while still scanned (no successor for 3 s), 3 dropped (spec §4.10.3) */
int frame_check(void *cmdq, u32 *task, u32 ms, void *usr)
{
	struct disp_dev *d = usr;
	struct cmdq *cq = cmdq;
	struct port *q;
	u32 l, p, chn;

	if (!d)
		return 3;
	chn = task[0];
	chn_port(d->id, chn, &l, &p);
	q = &layers[l].ports[p];
	if (q->shown)
		dump_shown(q, l);
	mutex_lock(&q->lock);
	if (!d->created || !q->enabled || q->clearing) {
		if (task == q->pending) {
			q->pending = NULL;
			if (task == q->shown)
				q->shown = NULL;
			if (d->barrier)
				d->barrier--;
		} else if (task == q->shown) {
			q->shown = NULL;
		}
		q->dropped++;
		mutex_unlock(&q->lock);
		return 3;
	}
	if (!q->pending) {
		if (q->shown && !queued(d, chn) && !q->hold &&
		    (q->refreshed || now_us() - q->last_flip >= 3000001)) {
			q->shown = NULL;
			q->refreshed++;
			mutex_unlock(&q->lock);
			return 2;
		}
	} else if (!cq) {
		if (d->vsyncs > q->pending[2])
			now_shown(d, q, chn);
	} else if (d->barrier_vsync < d->vsyncs) {
		u16 fence = 0;
		u8 busy;

		cq->read_dummy(cq, &fence);
		if ((u16)(fence - (u16)q->pending[0x13]) < 0x8000)
			now_shown(d, q, chn);
		else
			cq->check_busy(cq, &busy);	/* diagnostics only */
	}
	if (task != q->shown && task != q->pending) {
		q->fps_count++;
		if (time_after(jiffies, q->fps_since + HZ)) {
			q->fps = q->fps_count;
			q->fps_count = 0;
			q->fps_since = jiffies;
		}
		q->released++;
		mutex_unlock(&q->lock);
		return 1;
	}
	mutex_unlock(&q->lock);
	return 0;
}

/* a frame written to `path` as it lies in memory, plane after plane: NV12 or YUYV only */
void dump_frame(struct buf_info *b, const char *path)
{
	struct file *f;
	loff_t pos = 0;
	u64 phy[2] = { };
	u32 size[2] = { }, fmt = 0;
	void *va;
	int i;

	scoped_with_init_fs()
		f = filp_open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
	if (IS_ERR(f))
		return;
	if (b->kind == 1) {
		fmt = b->f.fmt;
		phy[0] = b->f.phy[0];
		size[0] = b->f.size;
	} else if (b->kind == 2) {
		struct meta_frame *m = b->m.meta;

		/* differs: a META frame's own format and each plane at its own address and length; the vendor's takes
		 * the format from the FRAME fields, maps the planes' summed length from Y and writes the buffer size
		 * field, which a META buffer does not fill */
		fmt = m->fmt;
		phy[0] = m->phy[0];
		phy[1] = m->phy[1];
		size[0] = m->size[0];
		size[1] = m->size[1];
	}
	for (i = 0; (fmt == 0 || fmt == FMT_NV12) && i < 2; i++) {
		if (!size[i] || !(va = mi_sys_Vmap(phy[i], size[i], 0)))
			continue;
		kernel_write(f, va, size[i], &pos);
		mi_sys_UnVmap(va);
	}
	/* differs: the file is always closed; the vendor's leaves it open on a short write or another format */
	filp_close(f, NULL);
}
