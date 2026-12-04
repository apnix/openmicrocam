// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_isp: the calls on a channel and its ports (spec §4.3, §4.4, §4.8–§4.10). They check and store; the frames
 * take what they stored (isp_task.c). A channel holds one mhal instance per sensor of its bind mask.
 */
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/uaccess.h>
#include "isp.h"

extern struct mhal_mem isp_mem;

/* the rotation code mhal takes for a mirror, a flip and a rotation in quarter turns: the eight symmetries of the frame */
u32 rotation_code(struct u_param *p)
{
	static const u8 code[4][4] = {		/* [rot][mirror + 2 flip] */
		{ 0, 4, 5, 2 }, { 1, 6, 7, 3 }, { 2, 5, 4, 0 }, { 3, 7, 6, 1 },
	};

	if (p->rot > 3 || p->mirror > 1 || p->flip > 1)
		return 0;
	return code[p->rot][p->mirror + 2 * p->flip];
}

/* the device the call names is ours and set up */
static bool dev_ok(u32 d)
{
	return !d && dev.created;
}

/* ---- channels ---- */

static void instances_drop(struct isp_chn *c)
{
	u32 i;

	for (i = 0; i < c->insts; i++)
		if (c->inst[i] && MHalVpeDestroyIspInstance(c->inst[i]) != 1)
			pr_err("isp: chn %d instance %d not destroyed\n", c->id, i);
}

int chn_create(u32 d, u32 chn, struct u_attr *a)
{
	struct mhal_id id;
	struct mhal_early early;
	struct ext_conf ext = { 16, 2, 1, 0 };
	struct isp_chn *c;
	u32 i, n;
	int r = 0;

	if (!a)
		return E_NULL;
	if (!dev_ok(d) || chn >= CHNS)
		return E_REFUSED;
	if (dev.chn[chn])
		return 0;
	c = kzalloc(sizeof(*c), GFP_KERNEL);
	if (!c)
		return E_BUF;
	c->id = chn;
	down_write(&chn_locks[chn]);
	for (i = 0, n = 0; i < INSTS; i++)
		n += (a->sensors >> i) & 1;
	if (!a->sensors)
		n = 1;
	pr_info("isp chn%d, multi channel num %d \n", chn, n);
	for (i = 0; i < n; i++) {
		if (chn + i < CHNS && dev.chn[chn + i]) {
			pr_err("isp: chn %d: instance %d is channel %d\n", chn, i, chn + i);
			r = E_PARAM;
			goto fail;
		}
		id = (struct mhal_id){ 0, chn + i };
		if (!MHalVpeCreateIspInstance(&isp_mem, &id, &c->inst[i])) {
			r = E_NOMEM;
			goto fail;
		}
		c->insts = i + 1;
		if (a->iq_size) {
			/* the block holds 0x40 bytes of version data: a longer one is cut there */
			early.rev = a->iq_rev;
			early.size = a->iq_size;
			memcpy(early.data, a->iq, min_t(u32, a->iq_size, sizeof(early.data)));
			if (!MHalVpeIspSnrEarlyInitParam(c->inst[i], &early))
				pr_err("isp: chn %d early init refused\n", chn);
		}
	}
	c->insts = n;
	mi_sys_SetInputPortBufExtConf(dev.sys, chn, 0, 0, &ext);
	c->attr = *a;
	/* a channel that brings its IQ version data starts with no frame dropped; the parameter stays for the next one */
	c->skip_until = (u32)c->frames + (a->iq_size ? 0 : drop_frames);
	atomic_set(&c->in_flight, 0);
	c->src.mod = MOD_NONE;
	c->src_bind.type = BIND_FRAME;
	for (i = 0; i < PORTS; i++) {
		c->ports[i].peer.mod = MOD_NONE;
		c->ports[i].bind.type = i ? BIND_FRAME : 0;
	}
	c->dump_port = DUMP_ALL;
	c->in.fmt = MHAL_FMT_NONE;
	dev.chn[chn] = c;
	dev.chns++;
	up_write(&chn_locks[chn]);
	return 0;
fail:
	instances_drop(c);
	up_write(&chn_locks[chn]);
	kfree(c);
	return r;
}

static bool port_bound(struct isp_port *p)
{
	return p->peer.mod - 1 < MOD_NONE - 1;
}

int chn_destroy(u32 d, u32 chn)
{
	struct isp_chn *c;
	u32 i;
	int r = 0;

	if (!dev_ok(d) || chn >= CHNS)
		return E_REFUSED;
	c = dev.chn[chn];
	if (!c)
		return 0;
	down_write(&chn_locks[chn]);
	/* a bound or started channel is refused and kept as it is: it goes once it is stopped and
	 * unbound */
	for (i = 0; i < PORTS; i++)
		if (port_bound(&c->ports[i])) {
			pr_err("isp: chn %d port %d still bound to %d\n", chn, i, c->ports[i].peer.mod);
			r = E_PARAM;
		}
	if (!r && c->started)
		r = E_PARAM;
	if (r) {
		up_write(&chn_locks[chn]);
		return r;
	}
	for (i = 0; i < c->insts; i++)
		if (MHalVpeDestroyIspInstance(c->inst[i]) != 1) {
			r = 3;
			break;
		}
	if (!r)
		dev.chns--;
	zoom_free(c);
	dev.chn[chn] = NULL;
	up_write(&chn_locks[chn]);
	kfree(c);
	return r;
}

int chn_set_crop(u32 d, u32 chn, struct u_rect *r)
{
	struct isp_chn *c;

	if (!r)
		return E_NULL;
	if (!dev_ok(d) || !(c = chn_of(chn)))
		return E_REFUSED;
	down_write(&chn_locks[chn]);
	if (r->w && r->h) {
		c->user_crop = *r;
		c->user_crop_on = true;
	} else {
		pr_err("isp: chn %d crop %dx%d not taken\n", chn, r->w, r->h);
	}
	up_write(&chn_locks[chn]);
	return 0;
}

int chn_get_crop(u32 d, u32 chn, struct u_rect *r)
{
	struct isp_chn *c;

	if (!r)
		return E_NULL;
	/* a channel not there answers as SetInputPortCrop does */
	if (d || !(c = chn_of(chn)))
		return E_REFUSED;
	down_write(&chn_locks[chn]);
	*r = c->user_crop;
	up_write(&chn_locks[chn]);
	return 0;
}

/* the instances' input given to mhal again at once, with what SetChnParam switches off (spec §4.4 step 3) */
static int inputs_now(struct isp_chn *c, u32 nr3d)
{
	u32 i;

	for (i = 0; i < c->insts; i++) {
		c->in.rot = 0;
		MHalVpeIspRotationConfig(c->inst[i], &c->in.rot);
		c->in.nr3d = nr3d;
		if (MHalVpeIspInputConfig(c->inst[i], &c->in) != 1) {
			pr_err("isp: chn %d input not set\n", c->id);
			return 3;
		}
	}
	return 0;
}

int chn_set_param(u32 d, u32 chn, struct u_param *p)
{
	struct isp_chn *c;
	int r = 0;

	if (!p)
		return E_NULL;
	if (!dev_ok(d) || !(c = chn_of(chn)))
		return E_REFUSED;
	if (p->nr3d >= 8 || p->mirror > 1 || p->flip > 1 || p->rot > 3 || p->hdr > 4)
		return E_PARAM;
	/* the ISP rotates and flips through the 3DNR buffers */
	if ((p->rot || p->flip) && !p->nr3d)
		return E_PARAM;
	down_write(&chn_locks[chn]);
	if (c->started) {
		r = E_REFUSED;
		goto out;
	}
	/* a new orientation: the frame in flight in the old one is dropped */
	if ((c->now.rot != p->rot || c->now.mirror != p->mirror || c->now.flip != p->flip) && c->frames)
		c->skip_until = (u32)c->frames + 1;
	if (((c->in.nr3d && !p->nr3d) || (c->in.rot && !p->mirror && !p->flip && !p->rot)) && c->insts) {
		r = inputs_now(c, p->nr3d);
		if (r)
			goto out;
	}
	c->set = *p;
out:
	up_write(&chn_locks[chn]);
	return r;
}

int chn_get_param(u32 d, u32 chn, struct u_param *p)
{
	struct isp_chn *c;

	if (!p)
		return E_NULL;
	if (d || !(c = chn_of(chn)))
		return E_REFUSED;
	down_write(&chn_locks[chn]);
	*p = c->set;
	up_write(&chn_locks[chn]);
	return 0;
}

/* the input port's sideband word for VIF: whether the ISP takes realtime tasks (spec §4.7) */
static void tell_vif(u32 chn, bool taking)
{
	mi_sys_SetInputPortSidebandMsg(dev.sys, chn, 0, 0, 0x8000000000000000ull | taking);
}

int chn_start(u32 d, u32 chn)
{
	struct isp_chn *c;

	if (!dev_ok(d) || !(c = chn_of(chn)))
		return E_REFUSED;
	down_write(&chn_locks[chn]);
	if (!c->started) {
		c->started = true;
		BUG_ON(mi_sys_EnableInputPort(dev.sys, chn, 0, 0));
		BUG_ON(mi_sys_EnableChannel(dev.sys, chn));
		tell_vif(chn, false);
	}
	up_write(&chn_locks[chn]);
	return 0;
}

int chn_stop(u32 d, u32 chn)
{
	struct isp_chn *c;
	int i;

	if (!dev_ok(d) || !(c = chn_of(chn)))
		return E_REFUSED;
	if (!c->started)
		return 0;
	down_write(&chn_locks[chn]);
	c->started = false;
	tell_vif(chn, false);
	up_write(&chn_locks[chn]);
	if (mi_sys_BlockingDisableInputPort(dev.sys, chn, 0, 0, 1000))
		pr_err("isp: chn %d input not disabled\n", chn);
	BUG_ON(mi_sys_DisableChannel(dev.sys, chn));
	for (i = 0; i < 50 && atomic_read(&c->in_flight); i++)
		msleep(20);
	if (atomic_read(&c->in_flight))
		pr_err("isp: chn %d stopped with %d tasks in flight\n", chn, atomic_read(&c->in_flight));
	return 0;
}

/* ---- output ports ---- */

int port_set(u32 d, u32 chn, u32 port, struct u_out *o)
{
	struct isp_chn *c;
	struct isp_port *p;

	if (!o)
		return E_NULL;
	if (!dev_ok(d) || !(c = chn_of(chn)) || port >= PORTS)
		return E_REFUSED;
	p = &c->ports[port];
	down_write(&chn_locks[chn]);
	p->set.crop.x = (o->crop.x + 1) & ~1;
	p->set.crop.y = (o->crop.y + 1) & ~1;
	p->set.crop.w = o->crop.w & ~1;
	p->set.crop.h = o->crop.h & ~1;
	p->crop_on = p->set.crop.w && p->set.crop.h;
	if (o->fmt == F_YUYV || o->fmt == F_NV12)
		p->set.fmt = o->fmt;
	else
		pr_err("isp: chn %d port %d format %d not taken\n", chn, port, o->fmt);
	up_write(&chn_locks[chn]);
	return 0;
}

int port_get(u32 d, u32 chn, u32 port, struct u_out *o)
{
	struct isp_chn *c;

	if (!o)
		return E_NULL;
	if (!dev_ok(d) || !(c = chn_of(chn)) || port >= PORTS)
		return E_REFUSED;
	down_write(&chn_locks[chn]);
	*o = c->ports[port].set;
	up_write(&chn_locks[chn]);
	return 0;
}

int port_enable(u32 d, u32 chn, u32 port)
{
	struct ext_conf ext = { 16, 2, 1, 0 };
	struct isp_chn *c;
	int r = 0;

	if (!dev_ok(d) || !(c = chn_of(chn)) || port >= PORTS)
		return E_REFUSED;
	down_write(&chn_locks[chn]);
	if (c->ports[port].on)
		goto out;
	/* port 2, the IR picture, comes with port 0 or 1 */
	if (port == 2) {
		if (!c->ports[0].on && !c->ports[1].on) {
			r = E_REFUSED;
			goto out;
		}
		mi_sys_SetOutputPortBufClearConf(dev.sys, chn, 0, 2, 1);
	}
	BUG_ON(mi_sys_EnableOutputPort(dev.sys, chn, 0, port));
	if (port)
		mi_sys_SetOutputPortBufExtConf(dev.sys, chn, 0, port, &ext);
	c->ports[port].on = true;
out:
	up_write(&chn_locks[chn]);
	return r;
}

int port_disable(u32 d, u32 chn, u32 port)
{
	struct isp_chn *c;

	if (!dev_ok(d) || !(c = chn_of(chn)) || port >= PORTS)
		return E_REFUSED;
	if (!c->ports[port].on)
		return 0;
	down_write(&chn_locks[chn]);
	c->ports[port].on = false;
	up_write(&chn_locks[chn]);
	if (mi_sys_BlockingDisableOutputPort(dev.sys, chn, 0, port, 1000))
		pr_err("isp: chn %d port %d not disabled\n", chn, port);
	return 0;
}

/* ---- frames dropped on request (spec §4.9) ---- */

int skip_frames(u32 d, u32 chn, u32 n)
{
	struct isp_chn *c;

	if (d || !(c = chn_of(chn)))
		return E_REFUSED;
	down_write(&chn_locks[chn]);
	c->skip_until = (u32)c->frames + n;
	up_write(&chn_locks[chn]);
	return 0;
}

/* ---- the zoom table (spec §4.8) ---- */

void zoom_free(struct isp_chn *c)
{
	if (c->zoom)
		mi_sys_UnVmap(c->zoom);
	if (c->zoom_pa)
		mem_free(0, c->zoom_pa);
	c->zoom = NULL;
	c->zoom_pa = 0;
	c->zoom_n = 0;
}

static bool zoom_idle(struct isp_chn *c)
{
	return c->zoom_state == ZOOM_IDLE || c->zoom_state == ZOOM_STOPPED;
}

int zoom_load(u32 d, u32 chn, void __user *table, u32 n)
{
	struct isp_chn *c;
	u32 size = n * sizeof(struct zoom_entry), i;
	int r = E_REFUSED;

	if (!table)
		return E_NULL;
	if (!dev_ok(d) || !(c = chn_of(chn)))
		return E_REFUSED;
	down_write(&chn_locks[chn]);
	if (!zoom_idle(c))
		goto out;
	zoom_free(c);
	mem_alloc(0, "ISPZoomTable", size, &c->zoom_pa);
	if (!c->zoom_pa) {
		pr_err("isp: chn %d no memory for %d zoom entries\n", chn, n);
		goto out;
	}
	c->zoom = mi_sys_Vmap(c->zoom_pa, size, 0);
	if (!c->zoom || copy_from_user(c->zoom, table, size)) {
		pr_err("isp: chn %d zoom table not taken\n", chn);
		zoom_free(c);
		goto out;
	}
	c->zoom_n = n;
	c->zoom_cur = 0;
	if (dev.dbg & 0x40)
		for (i = 0; i < n; i++)
			pr_info("isp: zoom %d (%d, %d, %d, %d) sensor %d\n", i, c->zoom[i].x, c->zoom[i].y, c->zoom[i].w,
				c->zoom[i].h, c->zoom[i].sensor);
	r = 0;
out:
	up_write(&chn_locks[chn]);
	return r;
}

int zoom_start(u32 d, u32 chn, struct u_zoom *z)
{
	struct isp_chn *c;
	int r = 0;

	if (!z)
		return E_NULL;
	if (!dev_ok(d) || !(c = chn_of(chn)))
		return E_REFUSED;
	down_write(&chn_locks[chn]);
	if (!zoom_idle(c)) {
		r = E_REFUSED;
	} else if (z->from >= c->zoom_n || z->to >= c->zoom_n) {
		pr_err("isp: chn %d zoom %d..%d outside %d entries\n", chn, z->from, z->to, c->zoom_n);
		r = E_PARAM;
	} else {
		c->zoom_set = *z;
		c->zoom_state = ZOOM_RUN;
		c->zoom_begin = true;
		c->zoom_dir = z->from < z->to ? ZOOM_UP : z->from > z->to ? ZOOM_DOWN : ZOOM_HOLD;
	}
	up_write(&chn_locks[chn]);
	return r;
}

int zoom_stop(u32 d, u32 chn)
{
	struct isp_chn *c;
	int r = 0;

	if (!dev_ok(d) || !(c = chn_of(chn)))
		return E_REFUSED;
	down_write(&chn_locks[chn]);
	if (c->zoom_state == ZOOM_RUN)
		c->zoom_state = ZOOM_STOPPED;
	else
		r = E_REFUSED;
	up_write(&chn_locks[chn]);
	return r;
}

int zoom_get(u32 d, u32 chn, struct u_zoom *z)
{
	struct isp_chn *c;

	if (!z)
		return E_NULL;
	if (!dev_ok(d) || !(c = chn_of(chn)))
		return E_REFUSED;
	down_write(&chn_locks[chn]);
	z->from = c->zoom_set.from;
	z->to = c->zoom_set.to;
	z->rsv = c->zoom_cur;
	up_write(&chn_locks[chn]);
	return 0;
}

/* ---- in-kernel callbacks of the interrupt (spec §4.10) ---- */

int callback_add(u32 d, struct u_callback *cb)
{
	struct callback *e;
	unsigned long f;

	if (!cb)
		return E_NULL;
	if (d)
		return E_REFUSED;
	if (cb->mode || cb->irq > CB_FRAME_DONE)
		return E_PARAM;
	e = kzalloc(sizeof(*e), GFP_KERNEL);
	if (!e)
		return E_PARAM;
	e->cb = *cb;
	spin_lock_irqsave(&dev.cb_lock[cb->irq], f);
	list_add_tail(&e->link, &dev.cb[cb->irq]);
	spin_unlock_irqrestore(&dev.cb_lock[cb->irq], f);
	return 0;
}

int callback_remove(u32 d, struct u_callback *cb)
{
	struct callback *e, *t;
	unsigned long f;

	if (!cb)
		return E_NULL;
	if (d)
		return E_REFUSED;
	if (cb->mode || cb->irq > CB_FRAME_DONE)
		return E_PARAM;
	list_for_each_entry_safe(e, t, &dev.cb[cb->irq], link) {
		if (e->cb.fn != cb->fn)
			continue;
		spin_lock_irqsave(&dev.cb_lock[cb->irq], f);
		list_del(&e->link);
		spin_unlock_irqrestore(&dev.cb_lock[cb->irq], f);
		kfree(e);
	}
	return 0;
}
