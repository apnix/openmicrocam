// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_scl: channels and their ports — the calls of `/dev/mi_scl` that set them up (spec §6.3, §6.4, §6.7, §6.9),
 * and the memory-to-memory scale on device 3 for StretchBuf and mi_vdec (spec §6.8).
 */
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/delay.h>
#include <linux/string.h>
#include "scl.h"


#define E_CHN	E(0x01)		/* DestroyChannel's one answer to a channel that is not there */

/* the channel, when its device is created and it exists */
static struct scl_chn *live(u32 dev, u32 chn)
{
	return dev < DEVS && devs[dev].created ? chn_of(dev, chn) : NULL;
}

/* mhal's instance takes the pipe of the channel's type; the configuration it was given is gone with it */
int attach(struct scl_chn *c, u32 type)
{
	struct mhal_attach a = { 1280, 720, irqs[type].q.pipe, irqs[type].q.sub, irqs[type].q.ports };

	if (!MHalVpeSclInstanceAttach(c->inst, &a))
		return 3;
	c->attached = true;
	return 0;
}

int detach(struct scl_chn *c)
{
	struct scl_port *p;

	if (!c->attached)
		return E_PARAM;
	if (!MHalVpeSclInstanceDetach(c->inst))
		return 3;
	c->attached = false;
	memset(&c->in_size, 0, sizeof(c->in_size));
	memset(&c->in_dma, 0, sizeof(c->in_dma));
	c->in_dma.fmt = 0x37;
	for (p = c->ports; p < c->ports + PORTS; p++) {
		memset(&p->crop, 0, sizeof(p->crop));
		memset(&p->dma, 0, sizeof(p->dma));
		memset(&p->size, 0, sizeof(p->size));
		memset(&p->flip, 0, sizeof(p->flip));
		p->dma.fmt = 0x37;
	}
	return 0;
}

/* port i takes the i-th HW scaler of the device's mask */
static void ports_map(struct scl_chn *c, u32 mask)
{
	u32 i, hw = 0;
	struct scl_port *p;

	for (i = 0; i < PORTS; i++) {
		p = &c->ports[i];
		while (hw < PORTS && !(mask & BIT(hw)))
			hw++;
		if (hw < PORTS) {
			p->hw = hw;
			p->hw_bit = BIT(hw);
			p->mport = hw;
			p->dma.fmt = 0x37;
			hw++;
		} else {
			p->hw = HW_NONE;
			p->hw_bit = 0xffff;
			p->mport = MPORT_NONE;
		}
	}
}

int chn_create(u32 dev, u32 chn)
{
	struct scl_dev *d;
	struct scl_chn *c;
	struct ext_conf ext = { 0x10, 2, 1, 0 };
	int r;

	if (dev >= DEVS || !devs[dev].created || chn >= CHNS || devs[dev].chns[chn])
		return E_REFUSED;
	d = &devs[dev];
	c = kzalloc(sizeof(*c), GFP_KERNEL);
	if (!c)
		return E_NOMEM;
	c->frame = frame_alloc();
	if (!c->frame) {
		kfree(c);
		return E_NOMEM;
	}
	init_rwsem(&c->lock);
	c->dev = dev;
	c->id = chn;
	c->dump_port = 0x7fffffff;
	down_write(&c->lock);
	if (!MHalVpeCreateSclInstance(&c->inst)) {
		up_write(&c->lock);
		frame_free(c->frame);
		kfree(c);
		return 3;
	}
	c->type = dev == ROT_DEV ? T_FRAME2 : __ffs(d->roles);
	c->in_dma.fmt = 0x37;
	atomic_set(&c->in_flight, 0);
	d->chns[chn] = c;
	r = attach(c, c->type);
	if (!r) {
		mi_sys_SetInputPortBufExtConf(d->sys, chn, 0, 0, &ext);
		ports_map(c, d->ports);
	} else {
		r = E_PARAM;
	}
	up_write(&c->lock);
	return r;
}

int chn_destroy(u32 dev, u32 chn)
{
	struct scl_chn *c = live(dev, chn);
	int r;

	if (!c)
		return E_CHN;
	down_write(&c->lock);
	r = detach(c);
	if (r) {
		up_write(&c->lock);
		return E_PARAM;
	}
	if (!MHalVpeDestroySclInstance(c->inst)) {
		up_write(&c->lock);
		return 3;
	}
	devs[dev].chns[chn] = NULL;
	up_write(&c->lock);
	frame_free(c->frame);
	kfree(c);
	return 0;
}

/* rotation: only device 3, only on a stopped channel, its instance switched to type 4 (spec §6.7) */
int chn_set_param(u32 dev, u32 chn, u32 rot)
{
	struct scl_chn *c = live(dev, chn);
	struct scl_port *p0;
	u32 fmt;
	int r = E_REFUSED;

	if (!c)
		return E_REFUSED;
	p0 = &c->ports[0];
	down_write(&c->lock);
	if (c->started)
		goto out;
	if (rot == 0) {
		if (dev == ROT_DEV && c->type != T_FRAME2) {
			detach(c);
			p0->mport = 5;
			c->type = T_FRAME2;
			attach(c, T_FRAME2);
		}
		c->rot = 0;
		r = 0;
		goto out;
	}
	if (rot > 3) {
		pr_info("scl: chn %d rotation %d not supported\n", chn, rot);
		r = E_PARAM;
		goto out;
	}
	fmt = p0->set.fmt;
	if (fmt == F_NV21 || fmt == F_YVYU || fmt == F_VYUY || dev != ROT_DEV)
		goto out;
	if (c->type != T_ROTATE) {
		detach(c);
		p0->mport = MPORT_ROT_OUT;
		c->type = T_ROTATE;
		attach(c, T_ROTATE);
		p0->set.size.w = (p0->set.size.w + 1) & ~1;
		p0->set.size.h = (p0->set.size.h + 1) & ~1;
	}
	c->rot = rot;
	r = 0;
out:
	up_write(&c->lock);
	return r;
}

int chn_get_param(u32 dev, u32 chn, u32 *rot)
{
	struct scl_chn *c = live(dev, chn);

	if (!c)
		return E_REFUSED;
	down_write(&c->lock);
	*rot = c->rot;
	up_write(&c->lock);
	return 0;
}

/* the input's crop: frame inputs only; a zero size takes it off */
int chn_set_crop(u32 dev, u32 chn, struct u_rect *r)
{
	struct scl_chn *c = live(dev, chn);
	int ret = 0;

	if (!c)
		return E_REFUSED;
	down_write(&c->lock);
	if (c->type == T_ISP || c->type == T_VIF) {
		ret = E_REFUSED;
	} else if (!r->w || !r->h) {
		c->user_crop_on = false;
	} else {
		c->user_crop = *r;
		c->user_crop_on = true;
	}
	up_write(&c->lock);
	return ret;
}

int chn_get_crop(u32 dev, u32 chn, struct u_rect *r)
{
	struct scl_chn *c = live(dev, chn);

	if (!c)
		return E_REFUSED;
	down_write(&c->lock);
	*r = c->user_crop.w && c->user_crop.h ? c->user_crop : c->crop;
	up_write(&c->lock);
	return 0;
}

#define ENQUEUE_MSG(on)	((u64)0x80000000 << 32 | (on))	/* the type-4 message SCL leaves on its input (spec §6.5) */

int chn_start(u32 dev, u32 chn)
{
	struct scl_chn *c = live(dev, chn);
	void *sys = devs[dev < DEVS ? dev : 0].sys;

	if (!c)
		return E_REFUSED;
	down_write(&c->lock);
	if (!c->started) {
		c->started = true;
		BUG_ON(mi_sys_EnableInputPort(sys, chn, 0, 0));
		BUG_ON(mi_sys_EnableChannel(sys, chn));
		mi_sys_SetInputPortSidebandMsg(sys, chn, 0, 0, ENQUEUE_MSG(0));
	} else {
		pr_info("scl: dev %d chn %d already started\n", dev, chn);
	}
	up_write(&c->lock);
	return 0;
}

int chn_stop(u32 dev, u32 chn)
{
	struct scl_chn *c = live(dev, chn);
	void *sys = devs[dev < DEVS ? dev : 0].sys;
	int i;

	if (!c)
		return E_REFUSED;
	if (!c->started) {
		pr_info("scl: dev %d chn %d not started\n", dev, chn);
		return 0;
	}
	down_write(&c->lock);
	c->started = false;
	up_write(&c->lock);
	if (mi_sys_BlockingDisableInputPort(sys, chn, 0, 0, 1000))
		pr_err("scl: dev %d chn %d input not disabled\n", dev, chn);
	BUG_ON(mi_sys_DisableChannel(sys, chn));
	mi_sys_SetInputPortSidebandMsg(sys, chn, 0, 0, ENQUEUE_MSG(0));
	/* the tasks in flight end: 50 looks 20 ms apart */
	for (i = 50; atomic_read(&c->in_flight); ) {
		if (!--i) {
			pr_err("scl: dev %d chn %d stopped with %d tasks in flight\n", dev, chn,
			       atomic_read(&c->in_flight));
			break;
		}
		msleep(20);
	}
	return 0;
}

int port_set(u32 dev, u32 chn, u32 port, struct u_out *o)
{
	struct scl_chn *c = live(dev, chn);
	struct scl_port *p;
	int r = 0;

	if (!o)
		return E_NULL;
	if (!c || port >= PORTS)
		return E_REFUSED;
	if (o->fmt >= 0x13 || !(OUT_FORMATS & BIT(o->fmt)) || o->flip > 1 || o->mirror > 1 || !o->size.w || !o->size.h)
		return E_PARAM;
	p = &c->ports[port];
	down_write(&c->lock);
	if (c->type == T_ROTATE && (o->mirror == 1 || o->flip == 1)) {
		r = E_REFUSED;
	} else if (p->hw >= PORTS) {
		r = E_PARAM;
	} else {
		p->set = *o;
		p->own_crop = o->crop.w && o->crop.h;
		p->id = port;
		p->set.size.w = (p->set.size.w + 1) & ~1;
		p->set.size.h = (p->set.size.h + 1) & ~1;
	}
	up_write(&c->lock);
	return r;
}

int port_get(u32 dev, u32 chn, u32 port, struct u_out *o)
{
	struct scl_chn *c = live(dev, chn);

	if (!o)
		return E_NULL;
	if (!c || port >= PORTS)
		return E_REFUSED;
	down_write(&c->lock);
	*o = c->ports[port].set;
	up_write(&c->lock);
	return 0;
}

int port_enable(u32 dev, u32 chn, u32 port)
{
	struct scl_chn *c = live(dev, chn);
	struct scl_port *p;
	struct ext_conf ext = { 0x10, 2, 1, 0 };
	int r = 0;

	if (!c || port >= PORTS)
		return E_REFUSED;
	p = &c->ports[port];
	down_write(&c->lock);
	if (p->mport >= MPORT_NONE) {
		r = E_PORTID;
	} else if (!p->on) {
		BUG_ON(mi_sys_EnableOutputPort(devs[dev].sys, chn, 0, port));
		if (p->set.fmt == F_P422 || p->set.fmt == F_P420)
			ext.stride_align = 0x20;
		mi_sys_SetOutputPortBufExtConf(devs[dev].sys, chn, 0, port, &ext);
		p->id = port;
		p->on = true;
		if (p->hw >= PORTS)
			pr_err("scl: dev %d chn %d port %d has no scaler (%d)\n", dev, chn, port, p->hw);
	}
	up_write(&c->lock);
	return r;
}

/* the SRAM a realtime JPEG consumer of this port needs: 32 bytes a pixel of a line for packed 4:2:2, 48 for the rest */
u32 sram_need(struct scl_port *p, u16 w)
{
	u32 f = p->set.fmt;

	if ((f >= F_SP422 && f <= 0xd) || f == F_P422)
		return w * 0x60 >> 1;
	return (u32)((w << 1) & 0xffff) << 4;
}

/* the device's SRAM for a scaler: the most any channel's port `port` bound realtime still needs */
void sram_settle(u32 dev, u32 port)
{
	struct scl_dev *d = &devs[dev];
	struct scl_chn *c;
	struct scl_port *p;
	u32 i, need;

	for (i = 0; i < CHNS; i++) {
		c = d->chns[i];
		if (!c)
			continue;
		p = &c->ports[port];
		if (!p->on || p->bind.type != BIND_REALTIME)
			continue;
		need = sram_need(p, p->set.size.w);
		if (d->sram[p->hw] < need)
			d->sram[p->hw] = need;
	}
}

int port_disable(u32 dev, u32 chn, u32 port)
{
	struct scl_chn *c = live(dev, chn);
	struct scl_port *p;
	struct scl_dev *d;

	if (!c || port >= PORTS)
		return E_REFUSED;
	p = &c->ports[port];
	d = &devs[dev];
	if (!p->on)
		return 0;
	down_write(&c->lock);
	p->on = false;
	if (p->bind.type == BIND_REALTIME && d->sram[p->hw] == sram_need(p, p->set.size.w)) {
		d->sram[p->hw] = 0;
		sram_settle(dev, port);
	}
	up_write(&c->lock);
	if (mi_sys_BlockingDisableOutputPort(d->sys, chn, 0, port, 1000))
		pr_err("scl: dev %d chn %d port %d not disabled\n", dev, chn, port);
	return 0;
}

/* ---- memory to memory on device 3 (spec §6.8) ---- */

/* mi_sys's direct-buffer task: the input and output buffers as mi_sys's frame records (their layout is mi_sys's; the
 * offsets are those its readers take, engine §2.3) */
#define DIRECT_TASK	0xc78
#define DT_IN		0x30	/* the input's frame record */
#define DT_OUT		0x870	/* the output's */

struct frame_rec {		/* the part of mi_sys's frame record a plain frame fills */
	u16 w, h;
	u32 rsv0, fmt, rsv1;
	u8 rsv2[0x10];
	u64 pa[2];
	u8 rsv3[8];
	u16 stride[2];
	u8 rsv4[4];
	u32 size;
};

static void *direct_task(u32 chn)
{
	u32 *t = kzalloc(DIRECT_TASK, GFP_KERNEL);

	if (!t)
		return NULL;
	t[0] = (u32)(uintptr_t)devs[ROT_DEV].sys;
	t[2] = chn;
	t[3] = 1;
	t[4] = 1;
	((u8 *)t)[0x28] = 1;
	((u8 *)t)[0x868] = 1;
	return t;
}

static void direct_frame(u8 *t, u32 at, u32 kind_at, struct u_direct *b, u16 w)
{
	struct frame_rec *r = (struct frame_rec *)(t + at);

	*(u32 *)(t + kind_at) = BUF_FRAME;
	r->w = w;
	r->h = b->h;
	r->fmt = b->fmt;
	r->pa[0] = b->pa[0];
	r->pa[1] = b->pa[1];
	r->stride[0] = b->stride[0];
	r->stride[1] = b->stride[1];
	r->size = b->size;
}

int stretch(struct u_direct *src, struct u_rect *crop, struct u_direct *dst)
{
	struct scl_chn *c;
	struct u_rect in;
	struct u_out out = { };
	u32 src_align, dst_align, w;
	u8 *t;
	int r = E_PARAM;

	if (!src || !crop || !dst)
		return E_NULL;
	t = direct_task(ROT_CHN_SCALE);
	if (!t)
		return E_NOMEM;
	if (!src->pa[0] || !dst->pa[0] || !src->size || !dst->size || !src->stride[0] || !dst->stride[0])
		goto out;
	if (!devs[ROT_DEV].created) {
		r = E_DEV;
		goto out;
	}
	dst_align = dst->fmt == F_P422 || dst->fmt == F_P420 ? 0x20 : 0x10;
	src_align = src->fmt == F_P422 || src->fmt == F_P420 ? 0x20 : 0x10;
	if (src->w % stride_align(src->fmt))
		goto out;
	if ((dst->w & 1) || (src->h & 1) || (dst->h & 1) || src->stride[0] % src_align || dst->stride[0] % dst_align)
		goto out;
	w = line_pixels(src->stride[0], src->fmt);
	if (!w)
		goto out;
	in = crop->w && crop->h ? *crop : (struct u_rect){ 0, 0, src->w, src->h };
	if (chn_set_crop(ROT_DEV, ROT_CHN_SCALE, &in))
		goto out;
	out.size = (struct u_size){ dst->w, dst->h };
	out.fmt = dst->fmt;
	if (port_set(ROT_DEV, ROT_CHN_SCALE, 0, &out))
		goto out;
	direct_frame(t, DT_IN, 0x18, src, w);
	direct_frame(t, DT_OUT, 0x858, dst, dst->w);
	r = mi_sys_DoDirectBufTask(t, -1);
	c = devs[ROT_DEV].chns[ROT_CHN_SCALE];
	if (c) {
		dst->stride[0] = c->ports[0].stride[0];
		dst->stride[1] = c->ports[0].stride[1];
	}
out:
	kfree(t);
	return r;
}

/* mi_vdec's buffer descriptor: a plain frame (kind 1) or mi_sys's frame record as it is (kind 4) */
#define VB_KIND		0
#define VB_FMT		2
#define VB_W		3
#define VB_H		4
#define VB_PA		6	/* u64 ×2 */
#define VB_STRIDE	10	/* ×2 */
#define VB_SIZE		12
#define VB_REC		2	/* kind 4: the record */
#define VB_REC_FMT	3
#define VB_REC_STRIDE	14

int stretch_vdec(u32 *src, struct u_rect *crop, u32 *dst, int (*done)(void *buf, u32 result))
{
	struct scl_chn *c;
	struct u_rect in;
	struct u_out out = { };
	u32 sstride, sfmt, sw, sh, dfmt, dw, dh, w;
	u8 *t;
	int r = E_REFUSED;

	if (!src || !crop || !dst || !done)
		return E_NULL;
	t = direct_task(ROT_CHN_VDEC);
	if (!t)
		return E_NOMEM;
	if (!devs[ROT_DEV].created) {
		r = E_DEV;
		goto out;
	}
	if (src[VB_KIND] == 1) {
		sstride = src[VB_STRIDE], sfmt = src[VB_FMT], sw = src[VB_W], sh = src[VB_H];
	} else if (src[VB_KIND] == 4) {
		sstride = src[VB_REC_STRIDE], sfmt = src[VB_REC_FMT];
		sw = ((u16 *)src)[0xc], sh = ((u16 *)src)[0xd];
	} else {
		goto out;
	}
	if (dst[VB_KIND] == 1) {
		dfmt = dst[VB_FMT], dw = dst[VB_W], dh = dst[VB_H];
	} else if (dst[VB_KIND] == 4) {
		dfmt = dst[VB_REC_FMT];
		dw = ((u16 *)dst)[0xc], dh = ((u16 *)dst)[0xd];
	} else {
		goto out;
	}
	r = E_PARAM;
	w = line_pixels(sstride, sfmt);
	if (!w)
		goto out;
	in = crop->w && crop->h ? *crop : (struct u_rect){ 0, 0, sw, sh };
	c = devs[ROT_DEV].chns[ROT_CHN_VDEC];
	if (c)
		c->vdec_done = done;
	if (src[VB_KIND] == 4)
		out.crop = in;
	else if (chn_set_crop(ROT_DEV, ROT_CHN_VDEC, &in))
		goto out;
	out.size = (struct u_size){ dw, dh };
	out.fmt = dfmt;
	port_set(ROT_DEV, ROT_CHN_VDEC, 0, &out);
	if (src[VB_KIND] == 1) {
		struct u_direct b = { .fmt = sfmt, .w = sw, .h = sh, .size = src[VB_SIZE] };

		b.pa[0] = *(u64 *)&src[VB_PA];
		b.pa[1] = *(u64 *)&src[VB_PA + 2];
		b.stride[0] = src[VB_STRIDE];
		b.stride[1] = src[VB_STRIDE + 1];
		direct_frame(t, DT_IN, 0x18, &b, w);
	} else {
		*(u32 *)(t + 0x18) = 4;
		memcpy(t + DT_IN, src + VB_REC, 0x60);
	}
	if (dst[VB_KIND] == 1) {
		struct u_direct b = { .fmt = dfmt, .w = dw, .h = dh, .size = dst[VB_SIZE] };

		b.pa[0] = *(u64 *)&dst[VB_PA];
		b.pa[1] = *(u64 *)&dst[VB_PA + 2];
		b.stride[0] = dst[VB_STRIDE];
		b.stride[1] = dst[VB_STRIDE + 1];
		direct_frame(t, DT_OUT, 0x858, &b, dw);
	} else {
		*(u32 *)(t + 0x858) = 4;
		memcpy(t + DT_OUT, dst + VB_REC, 0x60);
	}
	r = mi_sys_DoDirectBufTask(t, 0);
out:
	kfree(t);
	return r;
}
