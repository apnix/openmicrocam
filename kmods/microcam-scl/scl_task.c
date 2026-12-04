// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_scl: the frames — mi_sys's callbacks for a device's tasks (spec §6.5, §6.6; engine §4, §7), the binds
 * (spec §1.5, §6.4), and the interrupt (spec §6.5).
 *
 * A task is one input frame and up to one buffer per output port. Pre-process works out the input's area and every
 * port's crop and size, and asks mi_sys for the buffers; enqueue programs the frame into the task's CMDQ (each port's
 * crop, format, size, mirror and the buffers' addresses through mhal, then mhal's Process); barrier adds the wait for
 * the scaler's end; mi_sys then follows the CMDQ tag, and the checks answer when the task is done.
 */
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/math64.h>
#include <linux/interrupt.h>
#include "scl.h"


/* the channel a callback names, when its device and it exist */
static struct scl_chn *task_chn(struct scl_dev *d, u32 *task)
{
	return d && d->id < DEVS && task[T_CHN] < CHNS ? d->chns[task[T_CHN]] : NULL;
}

/* an area kept inside a size: a side with nothing takes the whole, a side that spills over starts at 0 and takes the
 * whole; true when it had to change */
static bool fit(struct u_rect *r, u16 w, u16 h)
{
	bool changed = false;

	if (!r->w || !r->h) {
		*r = (struct u_rect){ 0, 0, w, h };
		return false;
	}
	if (r->x + r->w > w) {
		r->x = 0;
		r->w = w;
		changed = true;
	}
	if (r->y + r->h > h) {
		r->y = 0;
		r->h = h;
		changed = true;
	}
	return changed;
}

static bool reads_420(u32 fmt)		/* the formats whose chroma has its own plane */
{
	return (fmt >= F_SP422 && fmt <= 0xd) || fmt == F_P422;
}

static bool in_format_ok(u32 fmt, u32 type)
{
	if (fmt >= 0x13)
		return false;
	if (IN_FORMATS & BIT(fmt))
		return true;
	return type != T_ROTATE && (fmt == F_NV21 || fmt == F_YVYU || fmt == F_VYUY);
}

/* a bind mi_sys names, or when it names none SCL knows, the one the buffer's layout stands for; 0 when neither */
static u32 bind_of(u32 bind, u32 layout)
{
	if (bind == BIND_FRAME || bind == BIND_REALTIME || bind == BIND_AUTOSYNC || bind == BIND_RING)
		return bind;
	return layout == LAYOUT_NORMAL ? BIND_FRAME : layout == LAYOUT_RING ? BIND_RING :
	       layout == LAYOUT_REALTIME ? BIND_REALTIME : 0;
}

static bool jpeg_consumer(const struct chnport5 *peer)
{
	return peer->mod == MOD_VENC && peer->dev == VENC_JPEG_DEV;
}

/* the DMA mode a buffer is written or read in: a realtime bind through the SRAM the task got (a kind SCL does not
 * know leaves it a frame), a ring through the ring, or for the JPEG encoder its SRAM */
static u32 dma_mode(u32 bind, u32 sram_kind, const struct chnport5 *peer)
{
	switch (bind) {
	case BIND_REALTIME:
		return sram_kind == 0 ? WM_IMI : sram_kind == 1 ? WM_REMI : WM_FRAME;
	case BIND_AUTOSYNC:
		return WM_RING;
	case BIND_RING:
		return jpeg_consumer(peer) ? WM_REMI : WM_RING;
	}
	return WM_FRAME;
}

/* ---- pre-process: the input's area, each port's crop and size, the buffers asked for ---- */

/* the area a frame read takes: whole DMA words wide, an even number of lines, `off` / `size` the asked area in it */
static void read_window(struct scl_chn *c, u16 in_w, u16 in_h, struct u_rect *off)
{
	struct u_rect *ask = &c->user_crop, win = *ask;
	struct scl_port *p;
	int a = stride_align(c->in_fmt), i;

	win.x &= -a;
	win.y &= ~1;
	win.w = a * ((ask->w - 1 + ask->x + a - win.x) / a);
	win.h = (ask->h + 1 - win.y + ask->y) & ~1;
	if (fit(&win, in_w, in_h))
		pr_err("scl: chn %d read window outside the frame\n", c->id);
	off->x = (ask->x - win.x) & ~1;
	off->y = (ask->y - win.y) & ~1;
	off->w = (ask->w + 1) & ~1;
	off->h = (ask->h + 1) & ~1;
	c->crop = win;
	if (c->in_layout != LAYOUT_NORMAL)
		return;
	/* the scaler reads past the area it scales up: a frame read ends `read_more` pixels after it at least */
	for (i = 0, p = c->ports; i < PORTS; i++, p++)
		if (p->on && (off->w < p->set.size.w || off->h < p->set.size.h) &&
		    (int)c->crop.w - (off->x + off->w) < read_more)
			c->crop.w = a * ((((off->w + off->x + read_more) & 0xffff) - 1 + a) / a);
}

static void port_crop(struct scl_chn *c, struct scl_port *p, struct u_rect *off)
{
	struct u_rect *r = &p->now.crop;

	p->now = p->set;
	if (p->own_crop) {
		r->x = (r->x + c->user_crop.x - c->crop.x) & ~1;
		r->y = (r->y + c->user_crop.y - c->crop.y) & ~1;
		r->w = (r->w + 1) & ~1;
		r->h = (r->h + 1) & ~1;
	} else if (c->type == T_FRAME || c->type == T_FRAME2) {
		*r = *off;
	} else {
		r->x = c->zoom.x & ~1;
		r->y = c->zoom.y & ~1;
		r->w = (c->zoom.w + 1) & ~1;
		r->h = (c->zoom.h + 1) & ~1;
	}
	if (fit(r, c->crop.w, c->crop.h))
		pr_err("scl: chn %d port %d crop outside the input\n", c->id, (int)(p - c->ports));
}

/* the consumer's wishes, from its sideband message (engine §5.3) */
static void port_sideband(struct scl_dev *d, struct scl_chn *c, struct scl_port *p, u32 i)
{
	struct ext_conf ext = { 1, 1, 1, 0 };
	u64 msg = 0;
	u32 lo, type, aw, ah;

	mi_sys_GetOutputPortSidebandMsg(d->sys, c->id, 0, i, &msg);
	lo = (u32)msg;
	type = msg >> 61;
	if (c->dbg & DBG_SIDEBAND)
		pr_info("Dev %d PassPortId %d sidebandmsg %llx, type %x\n", d->id, i, msg, type);
	if (type == 3) {
		/* PREFER_ALIGN: the output size rounded up to the consumer's alignment, and its buffers so aligned */
		if (p->now.fmt == F_NV12)
			aw = (lo >> 8) & 0xff, ah = lo & 0xff;
		else if (p->now.fmt == F_YUYV)
			aw = lo >> 24, ah = (lo >> 16) & 0xff;
		else
			aw = ah = 0;
		if (aw || ah) {
			aw = aw ? aw : 1;
			ah = ah ? ah : 1;
			if (p->now.size.w % aw || p->now.size.h % ah) {
				p->now.size.w = DIV_ROUND_UP(p->now.size.w, aw) * aw;
				p->now.size.h = DIV_ROUND_UP(p->now.size.h, ah) * ah;
			}
			ext.stride_align = aw;
			ext.luma_align = ah;
		}
		mi_sys_SetOutputPortBufExtConf(d->sys, c->id, 0, i, &ext);
	} else if (type == 2 && p->peer.mod == MOD_DISP && p->now.fmt == F_NV12) {
		/* a rotating display: tiled frames, only from HW scaler 5 */
		if (p->hw_bit == 0x20 && c->type != T_ROTATE) {
			ext = (struct ext_conf){ 0x80, 0x40, 0x40, 0 };
			mi_sys_SetOutputPortBufExtConf(d->sys, c->id, 0, i, &ext);
			p->tiled = true;
			return;
		}
		pr_err("chn%d port %d, scl %d, source %d not support tile mode, cannot use disp rot\n", c->id, i,
		       p->hw_bit, c->type);
	}
	p->tiled = false;
}

/* a rotated frame's output takes the input's area turned, and its format */
static bool rotation_fits(struct scl_chn *c, struct scl_port *p)
{
	u16 w = (c->crop.w + 1) & ~1, h = (c->crop.h + 1) & ~1, t;
	bool ok = true;

	if (p->hw_bit != 0x20)
		pr_err("scl: rotation on scaler %x\n", p->hw_bit);
	if (c->rot == 1 || c->rot == 3)
		t = w, w = h, h = t;
	if (p->now.size.w != w || p->now.size.h != h) {
		pr_err("scl: rotation output %dx%d, port %dx%d\n", w, h, p->now.size.w, p->now.size.h);
		ok = false;
	}
	if ((p->now.crop.w && c->crop.w != p->now.crop.w) || (p->now.crop.h && c->crop.h != p->now.crop.h))
		ok = false;
	if (p->now.fmt != c->in_fmt) {
		pr_err("scl: rotation format %d to %d\n", c->in_fmt, p->now.fmt);
		ok = false;
	}
	return ok;
}

static int pre(void *cmdq, u32 *task, u8 *block, void *usr)
{
	struct scl_dev *d = usr;
	struct pre_meta *meta = (struct pre_meta *)block;
	struct scl_chn *c;
	struct scl_port *p;
	struct buf_info *b;
	struct u_rect bcrop, off = { };
	u16 w, h;
	u32 align = 0, i;
	bool any = false;
	int r = 2;

	BUG_ON(!meta || !task);
	if (!d)
		return E_NULL;
	c = task_chn(d, task);
	if (!c)
		return 2;
	down_read(&c->lock);
	c->t_pre = now_us();
	c->n_pre++;
	b = (struct buf_info *)task[T_IN_BUF];
	if (b->kind != BUF_FRAME)
		goto end;
	c->in_stride = b->stride[0];
	c->in_fmt = b->fmt;
	c->in_compress = b->compress;
	c->in_layout = b->layout;
	bcrop = (struct u_rect){ b->crop_x, b->crop_y, b->crop_w, b->crop_h };
	w = b->w;
	h = b->h;
	if (reads_frames(c->type)) {
		/* a read frame's width: what its line holds, in whole DMA words */
		w = line_pixels(c->in_stride, c->in_fmt) & -stride_align(c->in_fmt);
		align = c->in_fmt == F_P422 || c->in_fmt == F_P420 ? 0x20 : 0x10;
	}
	if (task[T_VALID] != 1 || !task[T_IN_BUF] || !c->started || c->clear_q)
		goto end;
	if (atomic_read(&c->in_flight) > d->depth) {
		r = 1;
		goto end;
	}
	if (align && c->in_stride % align) {
		struct ext_conf ext = { align, 2, 1, 0 };

		mi_sys_SetInputPortBufExtConf(d->sys, c->id, 0, 0, &ext);
		goto end;
	}
	if (!in_format_ok(c->in_fmt, c->type)) {
		pr_err("scl: chn %d input format %d\n", c->id, c->in_fmt);
		goto end;
	}
	/* the ISP's zoom window and the format it now sends, once (engine §5.1, type 1) */
	if (b->side_hi >> 29 == 1) {
		c->zoom.x = b->side_lo & 0x1fff;
		c->zoom.y = (b->side_lo >> 13) & 0xfff;
		c->zoom.w = ((b->side_lo >> 25) | (b->side_hi << 7)) & 0x1fff;
		c->zoom.h = (b->side_hi >> 6) & 0xfff;
		c->in_fmt = (b->side_hi >> 18) & 0xff;
		if (reads_frames(c->type)) {
			c->user_crop_on = true;
			c->user_crop = c->zoom;
		}
		b->side_lo = (b->side_hi >> 28) & 1;
		b->side_hi = 0;
	}
	/* the input's area */
	if (!c->user_crop_on) {
		if (reads_frames(c->type)) {
			c->user_crop = bcrop;
		} else {
			c->user_crop.x = 0;
			c->user_crop.w = w;
			c->user_crop.h = h;
		}
	} else if (fit(&c->user_crop, w, h)) {
		pr_err("scl: chn %d input crop outside the frame\n", c->id);
	}
	c->crop = c->user_crop;
	if (c->type == T_FRAME || c->type == T_FRAME2)
		read_window(c, w, h, &off);
	for (i = 0, p = c->ports; i < PORTS; i++, p++)
		if (p->on)
			port_crop(c, p, &off);
	for (i = 0, p = c->ports; i < PORTS; i++, p++)
		if (p->on)
			port_sideband(d, c, p, i);
	/* the buffers */
	for (i = 0, p = c->ports; i < PORTS; i++, p++) {
		if (!p->on)
			continue;
		if (p->bind.type == BIND_REALTIME && jpeg_consumer(&p->peer)) {
			u32 need = reads_420(p->now.fmt) ? p->now.size.w * 0x60 >> 1 : (p->now.size.w & 0x7fff) << 5;

			if (d->sram[p->hw] < need)
				d->sram[p->hw] = need;
		}
		if (c->type == T_ROTATE && !rotation_fits(c, p))
			goto end;
		meta->conf[i].kind = BUF_FRAME;
		meta->conf[i].pts = b->pts;
		meta->conf[i].scan = 0;
		meta->conf[i].fmt = p->now.fmt;
		meta->conf[i].w = p->now.size.w;
		meta->conf[i].h = p->now.size.h;
		meta->want[i] = 1;
		meta->same[i] = 0;
		any = true;
	}
	if (any)
		r = 0;
	else if (c->dbg & DBG_FLOW)
		pr_info("scl: chn %d no port wants a buffer\n", c->id);
end:
	c->t_pre_end = now_us();
	if (r == 0) {
		/* clearbuf: the input frame zeroed before the scaler reads it */
		if (c->src_bind.type == BIND_FRAME && c->clear_in && b->kind == BUF_FRAME) {
			void *va = mi_sys_Vmap(b->pa[0], b->size, 0);

			if (va) {
				memset(va, 0, b->size);
				mi_sys_UnVmap(va);
			}
		}
	} else if (r == 2) {
		c->n_drop++;
	}
	up_read(&c->lock);
	return r;
}

static int meta(void *cmdq, u32 *in, u32 *out, void *usr)
{
	struct scl_dev *d = usr;
	struct scl_chn *c = task_chn(d, in);
	struct buf_info *b, *src;
	struct scl_port *p;
	u32 i;

	if (!c)
		return 2;
	down_read(&c->lock);
	src = (struct buf_info *)in[T_IN_BUF];
	for (i = 0, p = c->ports; i < PORTS; i++, p++) {
		b = (struct buf_info *)out[T_OUT_BUF(i)];
		if (!b)
			continue;
		b->isp_kind = 1;
		b->gradient = p->gradient;
		if (p->tiled) {
			b->side_lo = 0;
			b->side_hi = 0x50000000;	/* type 2, ACKED */
		}
		if (src->drop == 1)
			b->drop = 1;
		if (b->layout == LAYOUT_REALTIME)
			b->ring_h = b->fmt == F_NV12 || b->fmt == 0xd || b->fmt == F_SP422 || b->fmt == F_NV21 ||
				    b->fmt == F_P422 ? 0x20 : 0x10;
	}
	up_read(&c->lock);
	return 0;
}

/* ---- enqueue: the frame into the task's CMDQ ---- */

static const u32 rgn_idx[10] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 5 };

/* the input of a frame read: its planes at the read window's corner, or a realtime ring's height */
static int program_input(struct scl_chn *c, struct buf_info *in)
{
	struct mhal_frame *f = &c->frame[MPORT_IN];
	u32 fmt = in->fmt, bind = c->src_bind.type, x = c->crop.x, y = c->crop.y, a, n;
	u32 oy = 0, oc = 0, ov = 0, w = in->w;

	if (!reads_420(fmt))
		w <<= 1;
	if (bind != BIND_FRAME) {
		a = fmt == F_P422 || fmt == F_P420 ? 0x20 : 0x10;
		n = (w - 1 + a) / a;
		if (bind != BIND_REALTIME) {
			pr_err("scl: chn %d type %d input bound %d\n", c->id, c->type, bind);
			return E_PARAM;
		}
		f->ring_h = in->size / (a * n);
	} else if (fmt == F_NV12 || fmt == F_NV21) {
		oy = in->stride[0] * y + x;
		oc = in->stride[1] * (y / 2) + x;
	} else if (fmt == F_SP422) {
		oy = oc = in->stride[0] * y + x;
	} else if (fmt == F_YUYV || fmt == F_UYVY || fmt == F_YVYU || fmt == F_VYUY) {
		oy = in->stride[0] * y + x * 2;
	} else if (fmt == F_ARGB || fmt == F_ABGR || fmt == F_BGRA) {
		oy = in->stride[0] * y + x * 4;
	} else if (fmt == F_P422) {
		oy = in->stride[0] * y + x;
		oc = in->stride[1] * y + x / 2;
		ov = in->stride[2] * y + x / 2;
	} else if (fmt == F_P420) {
		oy = in->stride[0] * y + x;
		oc = in->stride[1] * (y / 2) + x / 2;
		ov = in->stride[2] * (y / 2) + x / 2;
	}
	f->pa[0] = in->pa[0] + oy;
	f->pa[1] = in->pa[1] + oc;
	f->pa[2] = in->pa[2] + ov;
	memcpy(f->stride, in->stride, sizeof(f->stride));
	f->on = 1;
	return 0;
}

/* a port's buffer into the frame: plain addresses, or for a realtime JPEG consumer the slice of the task's SRAM */
static int program_buffer(struct scl_chn *c, struct scl_port *p, struct buf_info *b, u32 *out, u32 *sram_used)
{
	struct mhal_frame *f = &c->frame[p->mport];
	u16 slot = chip < 3 ? (b->seq & 3) + 1 : 1 << (b->seq % 3);

	memcpy(f->stride, b->stride, sizeof(f->stride));
	f->slot = slot;
	f->on = 1;
	if (p->bind.type == BIND_REALTIME) {
		f->pa[2] = 0;
		if (out[T_OUT_SRAM_KIND] > 1) {
			pr_err("scl: port %d SRAM kind %d\n", (int)(p - c->ports), out[T_OUT_SRAM_KIND]);
			f->on = 0;
			return E_PARAM;
		}
		if (chip == 5) {
			f->pa[0] = *(u64 *)&out[T_OUT_SRAM] + *sram_used;
			f->pa[1] = f->pa[0] + f->stride[0] * 0x20;
			*sram_used += reads_420(b->fmt) ? f->stride[0] * 0x60 >> 1 : f->stride[0] * 0x10;
		} else {
			f->pa[0] = f->pa[1] = 0;
		}
		f->ring_h = reads_420(b->fmt) ? 0x20 : 0x10;
		return 0;
	}
	memcpy(f->pa, b->pa, sizeof(f->pa));
	if (p->dma.mode == WM_REMI)
		f->start_line = 0;
	f->ring_h = b->h;
	f->start_line = b->ring_start;
	/* the handshake ring: its starts (+0x40) and ends (+0x28) */
	f->ring_start[0] = b->pa[0];
	f->ring_end[0] = b->pa[0] + (u64)b->stride[0] * b->h;
	f->ring_start[1] = reads_420(b->fmt) ? b->pa[1] : b->pa[0] + (u64)b->stride[0] * b->ring_start;
	f->ring_end[1] = reads_420(b->fmt) ? f->ring_start[1] + ((u64)b->stride[0] * b->h >> 1) :
			 b->pa[0] + (u64)b->stride[0] * b->h;
	return 0;
}

/* one port of a frame: what changed goes to mhal, then the buffer, then the port's OSD */
static int program_port(struct scl_dev *d, struct scl_chn *c, struct scl_port *p, u32 i, u32 *out, u32 *sram_used)
{
	struct buf_info *b = (struct buf_info *)out[T_OUT_BUF(i)];
	struct rgn_cmd rc = { MOD_SCL, d->id, out[T_CHN], i, 1, 1, 2 };
	u32 mode, low, h, fmt, bind;
	u16 w;
	int r;

	c->programmed = true;
	w = p->now.size.w;
	h = p->bind.type == BIND_RING ? b->ring_h : p->now.size.h;
	/* a port asked for line-count matches writes in low-latency mode, which only a frame bind may */
	low = out[T_OUT_LOW(p->id)];
	bind = bind_of(p->bind.type, b->layout);
	mode = low ? WM_LOW : dma_mode(bind, out[T_OUT_SRAM_KIND], &p->peer);
	if (!bind || (low && bind != BIND_FRAME))
		pr_err("scl: chn %d port %d write mode, bind %d, match line %d\n", out[T_CHN], p->id, p->bind.type, low);
	if (p->dma.fmt != b->fmt || p->dma.mode != mode || p->dma.match_line != low) {
		if (h < low) {
			pr_err("scl: port %d match line %d past its height %d\n", p->id, low, h);
			return E_PARAM;
		}
		fmt = p->tiled && b->fmt == F_NV12 ? F_NV12_TILE : b->fmt;
		p->dma = (struct mhal_dma){ p->mport, fmt, b->compress, mode, low };
		if (!MHalVpeSclDmaPortConfig(c->inst, &p->dma))
			pr_err("scl: chn %d port %d DMA config\n", c->id, p->mport);
	}
	if (p->size.w != w || p->size.h != h) {
		p->size.port = p->mport;
		p->size.w = w;
		p->size.h = h;
		if (!MHalVpeSclPortSizeConfig(c->inst, &p->size))
			return E_PARAM;
	}
	if (p->mport != MPORT_ROT_OUT &&
	    (p->crop.x != p->now.crop.x || p->crop.y != p->now.crop.y || p->crop.w != p->now.crop.w ||
	     p->crop.h != p->now.crop.h || !p->crop.on)) {
		p->crop.port = p->mport;
		p->crop.on = 1;
		p->crop.x = p->now.crop.x;
		p->crop.y = p->now.crop.y;
		p->crop.w = p->now.crop.w;
		p->crop.h = p->now.crop.h;
		if (!MHalVpeSclPreCropConfig(c->inst, &p->crop))
			return E_PARAM;
	}
	if (p->flip.mirror != p->now.mirror || p->flip.flip != p->now.flip) {
		p->flip = (struct mhal_flip){ p->mport, p->now.mirror, p->now.flip };
		if (!MHalVpeSclPortMirrorFlipConfig(c->inst, &p->flip))
			return E_PARAM;
	}
	if (p->crop.on == 1)
		p->scaled_w = p->crop.w, p->scaled_h = p->crop.h;
	else
		p->scaled_w = c->in_size.w, p->scaled_h = c->in_size.h;
	rc.w = p->size.w;
	rc.h = p->size.h;
	rc.idx = p->mport < 10 ? rgn_idx[p->mport] : 9;
	r = program_buffer(c, p, b, out, sram_used);
	if (r)
		return r;
	memcpy(p->stride, c->frame[p->mport].stride, sizeof(p->stride));
	if (mi_rgn_Process(&rc, d->cmdq_now)) {
		pr_err("scl: chn %d port %d mi_rgn_Process failed\n", c->id, i);
		return E_PARAM;
	}
	return 0;
}

/* a port's buffers in an MIU write window while the scaler writes them (protectport) */
static void protect(struct scl_port *p, struct buf_info *b, u8 on)
{
	u32 cpu = (u32)mi_sys_Miu2Cpu_BusAddr(b->pa[0]);

	mi_sys_SetMiuProtect(0, 3, p->clients, (cpu + 0x1fff) & ~0x1fffu, (cpu + b->size) & ~0x1fffu, on);
}

struct sw_msg { void *cmdq; u32 type; u16 count, rsv; u16 *value, *mask; };
int MHalVpeSclSendSwMessage(void *inst, struct sw_msg *m);

static int program(struct scl_dev *d, struct scl_chn *c, struct buf_info *in, u32 *out)
{
	struct scl_port *p;
	struct buf_info *b;
	u32 i, sram_used = 0;
	u64 t;
	int r;

	memset(c->frame, 0, sizeof(*c->frame) * MHAL_PORTS);
	if (reads_frames(c->type)) {
		r = program_input(c, in);
		if (r)
			return r;
	}
	for (i = 0, p = c->ports; i < PORTS; i++, p++) {
		if ((p->mport & 0xff) >= MPORT_NONE)
			continue;
		b = (struct buf_info *)out[T_OUT_BUF(i)];
		if (!b || TB(out, T_OUT_SKIP + i)) {
			c->frame[p->mport].on = 0;
			if (!p->on && p->crop.on == 1) {
				p->crop.on = 0;
				if (!MHalVpeSclPreCropConfig(c->inst, &p->crop))
					return 3;
			}
		} else {
			r = program_port(d, c, p, i, out, &sram_used);
			if (r)
				return r;
		}
		if (p->protect && b)
			protect(p, b, 1);
	}
	if (d->autosync_seq != ~0u) {
		u16 seq = d->autosync_seq, mask = 0xffff;
		struct sw_msg m = { d->cmdq_now, 0, 1, 0, &seq, &mask };

		MHalVpeSclSendSwMessage(c->inst, &m);
	}
	if (!c->programmed)
		return 0;
	t = now_us();
	r = MHalVpeSclProcess(c->inst, d->cmdq_now, c->frame);
	t = now_us() - t;
	if (t > c->process_max)
		c->process_max = t;
	if (r != 1 || (c->dbg & DBG_BUF)) {
		if (r != 1)
			pr_err("scl: dev %d chn %d MHalVpeSclProcess failed\n", c->dev, c->id);
		for (i = 0; i < MHAL_PORTS; i++) {
			struct mhal_frame *f = &c->frame[i];

			pr_info("scl: port %d pa %llx %llx %llx stride %d %d %d on %d slot %d h %d start %d\n", i,
				f->pa[0], f->pa[1], f->pa[2], f->stride[0], f->stride[1], f->stride[2], f->on, f->slot,
				f->ring_h, f->start_line);
		}
	}
	if (r == 1)
		return 0;
	/* nothing was written: the task is dropped, its buffers out of the write window again */
	for (i = 0, p = c->ports; i < PORTS; i++, p++) {
		b = (struct buf_info *)out[T_OUT_BUF(i)];
		if ((p->mport & 0xff) < MPORT_NONE && p->protect && b)
			protect(p, b, 0);
	}
	return 3;
}

#define ENQUEUE_MSG(on)	((u64)0x80000000 << 32 | (on))

/* the input side of a frame: its DMA, size and rotation told to mhal when they changed, and a realtime input from JPD
 * placed in the task's SRAM; false when the frame cannot be read */
static bool input_settle(struct scl_chn *c, u32 *in, struct buf_info *src)
{
	u32 bind = bind_of(c->src_bind.type, src->layout), mode = dma_mode(bind, in[T_IN_SRAM_KIND], &c->src);

	if (!bind) {
		pr_err("scl: chn %d input bind %d, layout %d\n", c->id, c->src_bind.type, src->layout);
		return false;
	}
	if (c->type != T_ISP && (c->in_dma.fmt != c->in_fmt || c->in_dma.mode != mode)) {
		c->in_dma = (struct mhal_dma){ .port = MPORT_IN, .fmt = c->in_fmt, .mode = mode };
		MHalVpeSclDmaPortConfig(c->inst, &c->in_dma);
	}
	if (c->in_size.w != c->crop.w || c->in_size.h != c->crop.h) {
		c->in_size = (struct mhal_size){ .port = MPORT_IN, .w = c->crop.w, .h = c->crop.h };
		MHalVpeSclPortSizeConfig(c->inst, &c->in_size);
	}
	if (c->type == T_ROTATE && c->rot_cfg.rot != c->rot) {
		c->rot_cfg.rot = c->rot;
		if (!MHalVpeSclRotationConfig(c->inst, &c->rot_cfg))
			return false;
	}
	if (c->src_bind.type == BIND_REALTIME && in[T_IN_SRAM_SIZE] && src->kind == BUF_FRAME) {
		/* JPD wrote the frame into the task's SRAM: its luma, then a chroma plane after two thirds of it */
		u64 sram = *(u64 *)&in[T_IN_SRAM];

		src->size = in[T_IN_SRAM_SIZE];
		src->pa[0] = sram;
		src->pa[1] = reads_420(src->fmt) ? sram + src->size * 2 / 3 : 0;
	}
	return true;
}

/* the output buffers of a frame: counted, a port mi_sys bound without naming how taking its buffer's layout, a buffer
 * whose size the port no longer has left unwritten; false when no port got one */
static bool outputs_take(struct scl_dev *d, struct scl_chn *c, u32 *out)
{
	struct scl_port *p;
	struct buf_info *b;
	bool any = false;
	u32 i;

	for (i = 0, p = c->ports; i < PORTS; i++, p++) {
		b = (struct buf_info *)out[T_OUT_BUF(i)];
		if (!b) {
			if (p->on)
				p->missed++;
			continue;
		}
		p->got++;
		any = true;
		if (!p->bind.type) {
			p->bind.type = bind_of(0, b->layout);
			if (!p->bind.type)
				pr_err("scl: buffer layout %d unknown\n", b->layout);
		}
		if (b->w != p->now.size.w || (b->h != p->now.size.h && b->ring_h != p->now.size.h)) {
			pr_err("scl: dev %d chn %d port %d buffer %dx%d, port %dx%d\n", d->id, c->id, i, b->w, b->h,
			       p->now.size.w, p->now.size.h);
			TB(out, T_OUT_SKIP + i) = 1;
		}
	}
	return any;
}

/* a frame into the task's CMDQ; false when it is dropped */
static bool frame_in(struct scl_dev *d, struct scl_chn *c, void *cmdq, u32 *in, u32 *out)
{
	struct buf_info *src = (struct buf_info *)in[T_IN_BUF];

	/* without a CMDQ the checks count the done interrupts from here */
	if (!cmdq)
		out[T_COUNT] = irqs[c->type].done;
	d->cmdq_now = cmdq;
	if (!input_settle(c, in, src))
		return false;
	if (!outputs_take(d, c, out)) {
		if (c->dbg & DBG_CHECK)
			pr_info("scl: chn %d no buffer\n", c->id);
		return false;
	}
	if (program(d, c, src, out)) {
		pr_err("scl: dev %d chn %d frame not programmed\n", d->id, c->id);
		return false;
	}
	if (c->type == T_VIF)
		mi_sys_SetInputPortSidebandMsg(d->sys, c->id, 0, 0, ENQUEUE_MSG(1));
	return true;
}

/* the one port of the device bound HW_AUTOSYNC: the sequence of its latest buffer goes into the next frame's CMDQ */
static void autosync_note(struct scl_dev *d, u32 *out, struct scl_chn *c)
{
	struct buf_info *b;
	u32 i;

	for (i = 0; i < PORTS; i++) {
		b = (struct buf_info *)out[T_OUT_BUF(i)];
		if (!b || TB(out, T_OUT_SKIP + i) || c->ports[i].bind.type != BIND_AUTOSYNC)
			continue;
		if (d->autosync_port < 7 && d->autosync_port != i) {
			pr_err("scl: HW_AUTOSYNC on port %d and %d\n", d->autosync_port, i);
			continue;
		}
		d->autosync_port = i;
		d->autosync_seq = b->seq;
	}
}

static int enqueue(void *cmdq, u32 *in, u32 *out, void *usr)
{
	struct scl_dev *d = usr;
	struct scl_chn *c = task_chn(d, in);
	bool taken = false;

	BUG_ON(!in);
	if (!c)
		return 3;
	down_read(&c->lock);
	c->t_enq = now_us();
	c->n_enq++;
	if (!c->src_bind.type)
		c->src_bind.type = BIND_FRAME;
	if (in[T_VALID] == 1 && in[T_IN_BUF]) {
		if (out)
			taken = frame_in(d, c, cmdq, in, out);
		else
			c->n_enq_no_out++;
	}
	c->t_enq_end = now_us();
	if (taken) {
		atomic_inc(&c->in_flight);
		autosync_note(d, out, c);
	} else {
		c->n_drop++;
	}
	up_read(&c->lock);
	return taken ? 0 : 3;
}

static int in_barrier(void *cmdq, u32 *task, u32 zero, void *usr)
{
	struct scl_dev *d = usr;
	struct scl_chn *c = task_chn(d, task);
	int r = 3;

	if (!c)
		return 3;
	down_read(&c->lock);
	c->t_barrier = now_us();
	c->n_barrier++;
	if (c->programmed) {
		if (MHalVpeSclSetWaitDone(c->inst, cmdq, 1)) {
			c->t_barrier_end = now_us();
			if (c->dbg & DBG_TIME)
				pr_info("scl: chn %d barrier %llu us after enqueue\n", c->id,
					c->t_barrier_end - c->t_enq_end);
			r = 0;
		}
	} else {
		pr_err("scl: chn %d barrier without a frame\n", c->id);
	}
	up_read(&c->lock);
	return r;
}

/* ---- the checks: done by the CMDQ tag, or without a CMDQ by the interrupt's count ---- */

static bool tag_passed(void *cmdq, u16 tag)
{
	struct cmdq *q = cmdq;
	u16 hw = 0;

	q->read_tag(q, &hw);
	return (u16)(hw - tag) < 0x8000;
}

static int in_check(void *cmdq, u32 *task, u32 ms, void *usr)
{
	struct scl_dev *d = usr;
	struct scl_chn *c;
	int r;

	BUG_ON(!task);
	c = task_chn(d, task);
	if (!c)
		return 3;
	down_read(&c->lock);
	c->n_in_check++;
	if (!cmdq)
		r = task[T_COUNT] < irqs[c->type].done;
	else
		r = tag_passed(cmdq, (u16)task[T_IN_TAG]);
	up_read(&c->lock);
	return r;
}

/* dumptaskfile: the input frame into a file */
static void dump_input(struct scl_dev *d, struct scl_chn *c, u32 *task)
{
	struct buf_info *b = (struct buf_info *)task[T_IN_BUF];
	char name[0x80];
	u32 n, j;

	if (!b) {
		pr_err("scl: chn %d dump without input\n", c->id);
		goto out;
	}
	if (b->kind == BUF_FRAME) {
		n = 1;
	} else if (b->kind == 3) {
		n = *(u8 *)((u8 *)b + 0x20);	/* a multi-plane buffer: its planes, 0x38 bytes apart */
	} else {
		pr_err("scl: dump of buffer kind %d\n", b->kind);
		goto out;
	}
	for (j = 0; j < n && j < 4; j++) {
		u8 *base = (u8 *)b + 0x38 * j;
		u32 stride = b->kind == BUF_FRAME ? b->stride[0] : *(u16 *)((u8 *)b + 0x58);
		u32 fmt = b->kind == BUF_FRAME ? b->fmt : b->compress;
		u32 size = b->kind == BUF_FRAME ? b->size : *(u32 *)((u8 *)b + 0x5c);

		snprintf(name, sizeof(name), "%s/scl_chn%dinport%dPlane%d_%dx%d_pixel%d_fence%d_%llu.yuv", c->dump_path,
			 c->id, 0, j, stride, b->h, fmt, (u16)task[T_IN_TAG], now_us());
		dump_task_buf(c, *(u64 *)(base + 0x48), size, name);
	}
out:
	c->dump_left--;
}

static int in_dequeue(void *cmdq, u32 *task, void *usr)
{
	struct scl_dev *d = usr;
	struct scl_chn *c;

	BUG_ON(!task);
	c = task_chn(d, task);
	if (!c)
		return 3;
	down_read(&c->lock);
	c->t_deq = now_us();
	if (c->src_bind.type == BIND_FRAME && c->dump_left)
		dump_input(d, c, task);
	if (c->dbg & DBG_TIME)
		pr_info("scl: dev %d chn %d input done\n", d->id, c->id);
	up_read(&c->lock);
	return 1;
}

/* dumptaskfile: the output buffers into files */
static void dump_outputs(struct scl_chn *c, u32 *task)
{
	struct scl_port *p;
	struct buf_info *b;
	char name[0x80];
	bool any = false;
	u32 i, lines;

	for (i = 0, p = c->ports; i < PORTS; i++, p++) {
		b = (struct buf_info *)task[T_OUT_BUF(i)];
		if (!b || !b->pa[0])
			continue;
		if (b->layout == LAYOUT_NORMAL)
			lines = b->h;
		else if (b->layout == LAYOUT_RING && *(u64 *)&task[T_OUT_SRAM] == ~0ull)
			lines = b->ring_h;
		else
			continue;
		if ((c->dump_changed_only && p->dumped_w == b->w && p->dumped_h == lines) ||
		    (c->dump_port != i && c->dump_port != 0x7fffffff))
			continue;
		p->dumped_w = b->w;
		p->dumped_h = lines;
		snprintf(name, sizeof(name), "%s/scl_chn%doutport%d_%dx%d_pixel%d_fence%d_%llu.yuv", c->dump_path,
			 c->id, i, b->stride[0], lines, b->fmt, (u16)task[T_OUT_TAG], now_us());
		dump_task_buf(c, b->pa[0], b->size, name);
		any = true;
	}
	if (any)
		c->dump_left--;
	if (!c->dump_left) {
		c->dump_changed_only = false;
		c->dump_port = 0x7fffffff;
	}
}

static int out_check(void *cmdq, u32 *task, u32 ms, void *usr)
{
	struct scl_dev *d = usr;
	struct scl_chn *c;
	struct scl_irq *q;
	struct scl_port *p;
	struct buf_info *b;
	bool partial = false, broken = false;
	u16 tag;
	u32 i;
	int r;

	BUG_ON(!task);
	c = task_chn(d, task);
	if (!c)
		return 3;
	down_read(&c->lock);
	c->n_out_check++;
	q = &irqs[c->type];
	/* a port whose line-count match came: its buffer is partly written, and goes on now */
	for (i = 0; i < PORTS; i++) {
		if (!(q->last & IRQ_PORT(i)))
			continue;
		b = (struct buf_info *)task[T_OUT_BUF(i)];
		memset(c->frame, 0, sizeof(*c->frame) * MHAL_PORTS);
		MHalVpeSclGetActiveBuf(c->frame);
		if (b && c->frame[i].pa[0] == b->pa[0]) {
			TB(task, T_OUT_PART + i) = 1;
			b->pts = q->pts;
			partial = true;
		}
	}
	if (partial) {
		r = 4;
		goto out;
	}
	/* a frame whose start and end the interrupt saw together is dropped */
	tag = (u16)task[T_OUT_TAG];
	if (!d->cmdq_now) {
		broken = (q->last & IRQ_TAG) || q->last == (IRQ_VSYNC | IRQ_DONE);
	} else {
		for (i = 0; i < ARRAY_SIZE(d->tags); i++) {
			if (!d->tags[i].on)
				continue;
			if (d->tags[i].tag == tag || (u16)(d->tags[i].tag + 1) == tag) {
				d->tags[i].on = false;
				broken = true;
			} else if (d->tags[i].tag < tag) {
				pr_err("scl: tag %d left behind\n", d->tags[i].tag);
				d->tags[i].on = false;
				d->tags[i].tag = 0;
			}
		}
	}
	for (i = 0; i < PORTS; i++) {
		b = (struct buf_info *)task[T_OUT_BUF(i)];
		if (b && b->drop == 1)
			broken = true;
	}
	if (!c->started)
		broken = true;
	if (!cmdq) {
		if (task[T_COUNT] >= q->done && !broken)
			goto not_yet;
	} else if (!tag_passed(cmdq, tag)) {
		goto not_yet;
	}
	if (broken) {
		pr_err("scl: dev %d chn %d frame dropped, irq %x tag %d\n", d->id, c->id, q->last, tag);
		c->n_drop++;
		r = 3;
		goto out;
	}
	if (c->dump_left)
		dump_outputs(c, task);
	/* a buffer the port no longer matches is not delivered */
	for (i = 0, p = c->ports; i < PORTS; i++, p++) {
		b = (struct buf_info *)task[T_OUT_BUF(i)];
		if (b && b->layout == LAYOUT_NORMAL &&
		    (!p->on || p->set.size.w != b->w || p->set.size.h != b->h || p->set.fmt != b->fmt)) {
			pr_err("scl: dev %d chn %d port %d buffer %dx%d %d, port on %d %dx%d %d\n", d->id, c->id, i,
			       b->w, b->h, b->fmt, p->on, p->set.size.w, p->set.size.h, p->set.fmt);
			TB(task, T_OUT_SKIP + i) = 1;
		}
	}
	r = 1;
	goto out;
not_yet:
	if (ms > 3000)
		pr_err("scl: dev %d chn %d task %d ms\n", d->id, c->id, ms);
	r = 0;
out:
	/* mi_vdec's channel: its callback hears of every answer */
	b = (struct buf_info *)task[T_OUT_BUF(0)];
	if (c->vdec_done && d->id == ROT_DEV && c->id == ROT_CHN_VDEC && b && b->kind == BUF_FRAME) {
		struct u_direct v = { .fmt = b->fmt, .w = b->w, .h = b->h, .size = b->size };

		v.pa[0] = b->pa[0];
		v.pa[1] = b->pa[1];
		c->vdec_done(&v, r);
	}
	up_read(&c->lock);
	return r;
}

/* the frames per second of a port, over one-second windows */
static void rate_step(struct scl_chn *c, struct scl_port *p)
{
	struct fps *f = &p->rate;
	u64 now = now_us(), span, x;

	if (++p->done == 1)
		mi_sys_RecodeTimeStamp(__LINE__, "scl_FirstFrameDone");
	f->n++;
	f->last = now;
	span = now - f->since;
	if ((u32)span <= 1000000)
		return;
	f->since = now;
	x = div64_u64((u64)f->n * 1000000 * 100, span);
	f->whole = (u8)div64_u64(x, 100);
	f->hundredths = (u8)(x - f->whole * 100);
	f->n = 0;
	if (f->whole * 1000 + f->hundredths < p->fps_min * 1000 + p->fps_min_hundredths)
		pr_err("scl: chn %d port %d at %d.%02d fps\n", c->id, (int)(p - c->ports), f->whole, f->hundredths);
}

/* pattern: the port's buffer overwritten with the pattern picture */
static void pattern_over(struct scl_port *p, struct buf_info *b)
{
	u32 line, lines, y;

	if (b->size == p->pattern_size) {
		mi_sys_MemcpyPa(b->pa[0], p->pattern_pa, b->size);
		return;
	}
	line = min_t(u32, p->pattern_stride, b->stride[0]);
	lines = min_t(u32, p->pattern_h, b->h);
	pr_info("copy stride %d, height %d \n", line, lines);
	for (y = 0; y < lines; y++)
		mi_sys_MemcpyPa(b->pa[0] + b->stride[0] * y, p->pattern_pa + p->pattern_stride * y, line);
	if (b->fmt == F_NV12)
		for (y = 0; y < lines / 2; y++)
			mi_sys_MemcpyPa(b->pa[1] + b->stride[0] * y,
					p->pattern_pa + p->pattern_w * p->pattern_h + p->pattern_stride * y, line);
}

/* a written buffer handed on: its OSD told done, its QP gradient and time filled in, the pattern over it when one is
 * set, and the port's MIU window taken off */
static void port_done(struct scl_dev *d, struct scl_chn *c, struct scl_port *p, u32 i, struct buf_info *b)
{
	struct chnport cp = { MOD_SCL, d->id, c->id, i };
	u32 qp = 0, lines, area;
	u64 gap;

	if (mi_rgn_NotifyFrameDone(&cp))
		pr_err("scl: mi_rgn_NotifyFrameDone failed\n");
	/* the gradient: the QP histogram per pixel of the area the scaler read */
	MHalVpeSclGetQpHistogram(c->inst, p->mport, &qp);
	lines = min_t(u32, p->size.h, p->scaled_h);
	area = p->scaled_w * p->scaled_h + (lines - 1) * p->size.w;
	if (area) {
		p->gradient = p->hist;
		p->hist = (u32)div_u64((u64)qp << 10, area);
	} else {
		pr_err("scl: port %d histogram over no area\n", p->mport);
	}
	b->isp_kind = 1;
	b->gradient = p->hist;
	if (b->pts == ~0ull) {
		b->pts = irqs[c->type].pts;
		gap = b->pts - p->last_pts;
		if (gap < p->pts_min || (p->pts_max && gap > p->pts_max))
			pr_err("scl: dev %d chn %d port %d pts gap %llu\n", d->id, c->id, i, gap);
		p->last_pts = b->pts;
	}
	if (p->pattern_pa)
		pattern_over(p, b);
	if (c->dbg & DBG_BUF)
		pr_info("scl: port %d out %llx %llx %llx\n", i, b->pa[0], b->pa[1], b->pa[2]);
	if (p->protect)
		protect(p, b, 0);
	p->protect = p->protect_next;
}

static int out_dequeue(void *cmdq, u32 *task, void *usr)
{
	struct scl_dev *d = usr;
	struct scl_chn *c;
	struct buf_info *b;
	u32 i;
	int r = 3;

	BUG_ON(!task);
	c = task_chn(d, task);
	if (!c)
		return 3;
	down_read(&c->lock);
	if (atomic_read(&c->in_flight)) {
		c->n_deq++;
		c->t_deq = now_us();
		for (i = 0; i < PORTS; i++) {
			b = (struct buf_info *)task[T_OUT_BUF(i)];
			if (!b)
				continue;
			rate_step(c, &c->ports[i]);
			if (!TB(task, T_OUT_SKIP + i))
				port_done(d, c, &c->ports[i], i, b);
		}
		if (atomic_dec_return(&c->in_flight) == 0)
			c->n_idle++;
		if (c->dbg & DBG_CHECK)
			pr_info("scl: chn %d done, irq pts %llu\n", c->id, irqs[c->type].pts);
		r = 1;
	} else {
		pr_err("scl: dev %d chn %d output without a task in flight\n", d->id, c->id);
	}
	c->t_deq_end = now_us();
	up_read(&c->lock);
	return r;
}

/* ---- binds ---- */

static int in_caps(void *mdev, u32 *self, u32 *peer, u32 *caps, void *usr)
{
	struct scl_chn *c;

	BUG_ON(!caps);
	c = self[1] < DEVS && devs[self[1]].created ? chn_of(self[1], self[2]) : NULL;
	if (!c) {
		pr_err("scl: bind into dev %d chn %d, not there\n", self[1], self[2]);
		return E_DEV;
	}
	if (c->type == T_ROTATE)
		caps[3] = BIND_FRAME;
	else if (c->type == T_FRAME || c->type == T_FRAME2)
		caps[3] = BIND_FRAME | BIND_REALTIME;
	else if (c->type == T_ISP || c->type == T_VIF)
		caps[3] = BIND_REALTIME;
	return 0;
}

static int out_caps(void *mdev, u32 *self, u32 *peer, u32 *caps, void *usr)
{
	BUG_ON(!caps);
	caps[3] = BIND_FRAME | BIND_REALTIME | BIND_AUTOSYNC | BIND_RING;
	return 0;
}

static struct scl_chn *bound_chn(u32 *self)
{
	return self[1] < DEVS && devs[self[1]].created ? chn_of(self[1], self[2]) : NULL;
}

static int bind_in(void *mdev, u32 *self, u32 *peer, u32 *attr, void *usr)
{
	struct scl_chn *c = bound_chn(self);
	struct bind_attr *a = (struct bind_attr *)attr;

	if (!c || self[4]) {
		pr_err("scl: bind into dev %d chn %d port %d, not there\n", self[1], self[2], self[4]);
		return 0;
	}
	if (a->type == BIND_REALTIME) {
		if (c->type == T_FRAME || c->type == T_FRAME2) {
			if (peer[0] != MOD_JPD)
				return E_PARAM;
			devs[self[1]].sram_keep = true;
			devs[self[1]].jpd_binds++;
		} else if (c->type == T_ISP) {
			if (peer[0] != MOD_ISP && peer[4])
				return E_PARAM;
		} else if (c->type == T_VIF && peer[0] != 6) {
			return E_PARAM;
		}
	} else if (a->type == BIND_FRAME && c->type != T_FRAME && c->type != T_FRAME2 && c->type != T_ROTATE) {
		return E_PARAM;
	}
	memcpy(&c->src, peer, sizeof(c->src));
	c->src_bind = *a;
	return 0;
}

static int unbind_in(void *mdev, u32 *self, u32 *peer, void *usr)
{
	struct scl_chn *c = bound_chn(self);
	struct scl_dev *d;

	if (!c || self[4]) {
		pr_err("scl: unbind of dev %d chn %d port %d, not there\n", self[1], self[2], self[4]);
		return 0;
	}
	d = &devs[self[1]];
	d->depth = 4;
	if (peer[0] == MOD_JPD && (!d->jpd_binds || !--d->jpd_binds))
		d->sram_keep = false;
	memset(&c->src, 0, sizeof(c->src));
	memset(&c->src_bind, 0, sizeof(c->src_bind));
	return 0;
}

static int bind_out(void *mdev, u32 *self, u32 *peer, u32 *attr, void *usr)
{
	struct scl_chn *c = bound_chn(self);
	struct bind_attr *a = (struct bind_attr *)attr;
	struct scl_port *p;

	if (!c || self[4] >= PORTS) {
		pr_err("scl: bind from dev %d chn %d port %d, not there\n", self[1], self[2], self[4]);
		return 0;
	}
	p = &c->ports[self[4]];
	memcpy(&p->peer, peer, sizeof(p->peer));
	p->bind = *a;
	if (a->type == BIND_REALTIME && peer[0] == MOD_VENC) {
		if (p->hw >= PORTS)
			pr_err("scl: dev %d chn %d port %d, scaler %d\n", self[1], self[2], self[4], p->hw);
		else if (peer[1] == VENC_JPEG_DEV)
			devs[self[1]].depth = 1;
	}
	return 0;
}

static int unbind_out(void *mdev, u32 *self, u32 *peer, void *usr)
{
	struct scl_chn *c = bound_chn(self);
	struct scl_port *p;
	struct scl_dev *d;

	if (!c || self[4] >= PORTS) {
		pr_err("scl: unbind of dev %d chn %d port %d, not there\n", self[1], self[2], self[4]);
		return 0;
	}
	d = &devs[self[1]];
	p = &c->ports[self[4]];
	if (p->bind.type == BIND_REALTIME && p->peer.mod == MOD_VENC && p->on && p->peer.dev == VENC_JPEG_DEV) {
		memset(&p->peer, 0, sizeof(p->peer));
		memset(&p->bind, 0, sizeof(p->bind));
		d->sram[p->hw] = 0;
		sram_settle(self[1], self[4]);
	}
	d->depth = 4;
	memset(&p->peer, 0, sizeof(p->peer));
	memset(&p->bind, 0, sizeof(p->bind));
	return 0;
}

/* ---- the rest of the table ---- */

static int own_thread(void *mdev, void *graph, void *usr)
{
	return 1;
}

static u8 reject_cmdq(void *pass, u32 id, u32 *size, void *usr)
{
	struct scl_dev *d = usr;

	if (!d->cmdq)
		return 1;
	*size = cmdq_size;
	return 0;
}

static int in_ports(void *mdev, u32 pass, void *usr)
{
	return 1;
}

static int out_ports(void *mdev, u32 pass, void *usr)
{
	return PORTS;
}

/* after a CMDQ reset: each instance type the device has, reset once */
int reset_pass(void *mdev, u32 pass, void *usr)
{
	struct scl_dev *d = usr;
	struct scl_chn *c;
	u32 i, done = 0;

	if (!use_hw_reset)
		return 0;
	for (i = 0; i < CHNS; i++) {
		c = d->chns[i];
		if (!c || !c->inst || done & BIT(c->type))
			continue;
		pr_info("scl: dev %d reset, type %d\n", d->id, c->type);
		MHalVpeSclReset(c->inst);
		done |= BIT(c->type);
	}
	return 0;
}

const struct pass scl_pass = {
	.in_pre = pre,
	.in_meta = meta,
	.in_enqueue = enqueue,
	.in_barrier = in_barrier,
	.in_check = in_check,
	.in_dequeue = in_dequeue,
	.out_check = out_check,
	.out_dequeue = out_dequeue,
	.own_thread = own_thread,
	.reject_cmdq = reject_cmdq,
	.in_caps = in_caps,
	.out_caps = out_caps,
	.bind_in = bind_in,
	.unbind_in_after = unbind_in,
	.bind_out = bind_out,
	.unbind_out_after = unbind_out,
	.in_ports = in_ports,
	.out_ports = out_ports,
	.reset = reset_pass,
};

/* ---- the interrupt (spec §6.5) ---- */

/* a frame's end with the CMDQ running: the tag the CMDQ stands at, kept in a free slot for the output check */
static void tag_keep(struct scl_dev *d)
{
	struct cmdq *q = d->cmdq_now;
	u32 i;

	for (i = 0; q && i < ARRAY_SIZE(d->tags); i++) {
		if (d->tags[i].on)
			continue;
		d->tags[i].tag = 0;
		q->read_tag(q, &d->tags[i].tag);
		d->tags[i].on = true;
		return;
	}
}

/* a frame's events: the counts the checks and the view read, the frame's time, and mi_sys woken for the checks */
irqreturn_t scl_isr(int irq, void *data)
{
	struct scl_irq *q = data;
	struct scl_dev *d;
	bool wake = false;
	u32 st, i;

	st = MHalVpeSclCheckIrq(&q->q);
	q->last = st;
	if (!st || q->dev >= DEVS)
		return IRQ_HANDLED;
	d = &devs[q->dev];
	MHalVpeSclClearIrq(q->q.mode);
	if ((st & IRQ_VSYNC) && ++q->vsync == 1)
		mi_sys_RecodeTimeStamp(__LINE__, "E_MHAL_SCL_IRQ_VSYNC");
	if ((st & IRQ_TAG) || st == (IRQ_VSYNC | IRQ_DONE)) {
		tag_keep(d);
		q->tags++;
	}
	if (st & (IRQ_DONE | IRQ_TAG)) {
		q->done++;
		wake = true;
		if (d->dbg & DBG_CHECK)
			pr_info("scl: irq done %d, %x\n", q->done, st);
	}
	for (i = 0; i < PORTS; i++) {
		if (st & IRQ_PORT(i)) {
			q->port_ev[i]++;
			wake = true;
		}
	}
	if (wake) {
		mi_sys_GetCurPts(&q->pts);
		mi_sys_NotifyWakeupISREvent(d->sys, 0);
	}
	return IRQ_HANDLED;
}
