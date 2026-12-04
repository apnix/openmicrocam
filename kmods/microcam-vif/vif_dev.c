// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_vif: the groups, devices and output ports the ioctls set up and take down (spec §3.5–§3.7, §3.12, §3.14),
 * the status reads, and the in-kernel callback lists.
 */
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/delay.h>
#include <linux/string.h>
#include "vif.h"

static bool yuv(u32 pixel)
{
	return pixel == 0 || (pixel >= 0xe && pixel <= 0x10);
}

static bool pixel_ok(u32 pixel)
{
	return yuv(pixel) || (pixel >= 0x14 && pixel < 0x50);
}

static struct vif_dev *stitched(u32 u, u32 dev)
{
	return &groups[u].devs[dev & 3];
}

/* everything of a device but its callback lists and timer, as a group is made or taken down */
static void dev_clear(struct vif_dev *d)
{
	timer_delete_sync(&d->timer);
	memset((u8 *)d + DEV_CLEARED, 0, sizeof(*d) - DEV_CLEARED);
	init_rwsem(&d->lock);
}

/* ---- groups (spec §3.5 step 1, §3.6, §3.7) ---- */

static struct dev_info info_of(u32 dev)
{
	struct dev_info i = {
		.mod = MOD_VIF, .dev = dev, .out_ports = PORTS, .chns = 1, .passes = 1,
		.priority = thread_priority,
	};

	i.pass[0] = vif_pass;
	return i;
}

static u8 pipe_param(u32 dev)
{
	return want_pipe[dev] < PIPES ? want_pipe[dev] : NONE;
}

int group_create(u32 g, struct u_group *a)
{
	struct vif_group *gr;
	struct dev_info info;
	u32 i, u;

	if (!a)
		return E_NULL;
	if (g >= GROUPS)
		return E_PARAM;
	if (!a->stitch)
		a->stitch = BIT(g);
	gr = &groups[g];
	if (gr->created)
		return 0;
	if (a->intf > 4 || a->work > 2 || a->clk_edge > 2 || a->hdr > 4)
		return E_BARE;
	for (i = 0; i < GROUP_DEVS; i++) {
		struct vif_dev *d = &gr->devs[i];

		dev_clear(d);
		d->pipe = NONE;
		d->want_pipe = pipe_param(g * GROUP_DEVS + i);
		d->ports[0].depth = d->ports[1].depth = 1;
		info = info_of(g * GROUP_DEVS + i);
		d->sys = mi_sys_RegisterDev(&info, d, &vif_dumps, vif_dir);
		if (!d->sys) {
			pr_err("vif: dev %d not registered\n", i);
			return E_BARE;
		}
		proc_register(d->sys);
		d->keep_timer = !support_irq;
	}
	/* each group the mask stitches in: set up in mhal, its first device ready for a pipe */
	for (u = 0; u < GROUPS; u++) {
		struct mhal_group c = {
			.intf = a->intf, .work = a->work, .hdr = a->hdr, .clk_edge = a->clk_edge,
			.mclk = a->mclk, .scan = a->scan,
		};

		if (!(a->stitch & BIT(u)))
			continue;
		MHal_VIF_GroupSetConfig(u, &c, &vif_mem);
		MHal_VIF_GroupEnable(u);
		groups[u].devs[0].pipe = NONE;
		groups[u].devs[0].want_pipe = pipe_param(g * GROUP_DEVS);
		gr->planes++;
	}
	gr->id = g;
	gr->created = true;
	gr->live = true;
	gr->attr = *a;
	return 0;
}

int group_create_ext(u32 g, struct u_group *a, struct pad_mux *m)
{
	struct pad_mux c;

	if (g >= GROUPS)
		return E_PARAM;
	if (!m)
		return E_NULL;
	c = *m;
	MHal_VIF_SetVIFDev2SensorPadMux(g, &c);
	return group_create(g, a);
}

/* refused while a device of the group is on; the answer is mi_sys's for its last device */
int group_destroy(u32 g)
{
	struct vif_group *gr;
	u32 i, u;
	int r = 0;

	if (g >= GROUPS)
		return E_PARAM;
	gr = &groups[g];
	if (!gr->created)
		return 0;
	for (i = 0; i < GROUP_DEVS; i++)
		if (gr->devs[i].on)
			return E_DEV_ON;
	if (gr->live)
		for_each_stitched(gr, u) {
			MHal_VIF_GroupReset(u, 0);
			MHal_VIF_GroupDisable(u);
		}
	for (i = 0; i < GROUP_DEVS; i++) {
		struct vif_dev *d = &gr->devs[i];

		if (d->pipe < PIPES) {
			pipes[d->pipe].owner = NONE;
			pipes[d->pipe].claimed = false;
		}
		r = mi_sys_UnRegisterDev(d->sys);
		if (r)
			pr_err("vif: dev %d unregister %d\n", i, r);
		dev_clear(d);
	}
	gr->id = NONE;
	gr->created = false;
	gr->live = false;
	memset(&gr->attr, 0, sizeof(gr->attr));
	gr->planes = 0;
	return r;
}

int group_get(u32 g, struct u_group *a)
{
	if (g >= GROUPS)
		return E_PARAM;
	if (!a)
		return E_NULL;
	*a = groups[g].attr;
	return 0;
}

/* ---- devices (spec §3.5 steps 2, 3; §3.14) ---- */

int dev_set(u32 dev, struct u_dev *a)
{
	struct vif_group *g;
	struct vif_dev *d;
	u32 fmt = 0x37, precision = 5, u;
	int r = E_NOT_SUPPORT;

	if (!a)
		return E_NULL;
	if (dev >= DEVS)
		return E_DEVID;
	g = group_of(dev);
	d = dev_of(dev);
	down_write(&d->lock);
	if (!g->created || d->on)
		r = E_DEV_ON;
	else if (a->field > 3 || a->halve > 1 || !pixel_ok(a->pixel) || !a->rect.w || !a->rect.h)
		r = E_NOT_SUPPORT;
	else if (((a->halve & 1) || a->field == 3) && !yuv(a->pixel))
		r = E_NOT_SUPPORT;
	else if (!pixel_to_mhal(a->pixel, &fmt, &precision)) {
		/* every stitched group's device of the same place takes the attributes */
		for_each_stitched(g, u) {
			struct vif_dev *du = stitched(u, dev);
			struct mhal_dev c = {
				.x = a->rect.x, .y = a->rect.y, .w = a->rect.w,
				.h = a->field == 3 ? a->rect.h >> 1 : a->rect.h,
				.fmt = fmt, .precision = precision,
				.interlaced = a->field == 1 || a->field == 2,
			};

			du->attr = *a;
			MHal_VIF_DevSetConfig(u * GROUP_DEVS + (dev & 3), &c);
			du->cfg = c;
			du->id = dev;
		}
		r = 0;
	}
	up_write(&d->lock);
	return r;
}

int dev_get(u32 dev, struct u_dev *a)
{
	struct vif_dev *d;

	if (dev >= DEVS)
		return E_DEVID;
	if (!a)
		return E_NULL;
	d = dev_of(dev);
	down_write(&d->lock);
	*a = d->attr;
	up_write(&d->lock);
	return 0;
}

/* a device of a group never made has no mi_sys device: refused */
int dev_enable(u32 dev)
{
	struct vif_group *g;
	struct vif_dev *d;
	u32 u;
	int r = 0;

	if (dev >= DEVS)
		return E_DEVID;
	g = group_of(dev);
	d = dev_of(dev);
	if (!g->created)
		return E_DEV_OFF;
	down_write(&d->lock);
	for_each_stitched(g, u) {
		struct vif_dev *du = stitched(u, dev);
		u32 devu = u * GROUP_DEVS + (dev & 3);

		if (du->on)
			continue;
		if (!du->attr.rect.w || !du->attr.rect.h) {
			r = E_NOT_CONFIG;
			goto out;
		}
		if (MHal_VIF_DevEnable(devu)) {
			r = E_BARE;
			goto out;
		}
		/* each stitched group's frame start counted on its own device */
		MHal_VIF_RegisterEventCallback(devu, EV_START, on_start, 0, du);
		MHal_VIF_RegisterEventCallback(devu, EV_END, on_end, 0, du);
		MHal_VIF_RegisterEventCallback(devu, EV_LINE, on_line, 0, du);
		MHal_VIF_RegisterEventCallback(devu, EV_FIFO, on_fifo_full, 0, du);
		du->master = dev;
		du->on = true;
	}
	BUG_ON(mi_sys_EnableChannel(d->sys, 0));
out:
	up_write(&d->lock);
	return r;
}

#define WAIT_ROUNDS	50	/* of 20 ms: how long a port going off waits for its frames */

/*
 * Until a port, already off in mhal, has no task in flight: a frame start made up each round moves mi_sys on, as long
 * as the device is on. Frames that have not come in a second no longer come: each task left is answered dropped at its
 * next check, its buffer back to mi_sys unwritten; after another second the port is left with what is still counted.
 */
static void wait_port(struct vif_dev *du, u32 port)
{
	struct vif_port *p = &du->ports[port];
	u32 rounds;

	for (rounds = 0; atomic_read(&p->in_flight); rounds++) {
		if (rounds == WAIT_ROUNDS) {
			pr_err("vif: dev %d port %d drops its %d tasks\n", du->id, port, atomic_read(&p->in_flight));
			p->drop = true;
		} else if (rounds == 2 * WAIT_ROUNDS) {
			pr_err("vif: dev %d port %d left with %d tasks\n", du->id, port, atomic_read(&p->in_flight));
			break;
		}
		if (du->on)
			frame_start(du);
		msleep(20);
	}
	p->drop = false;
}

/* a port's mhal configuration switched off, if it was on */
static void port_unconfig(u32 pipe, u32 port)
{
	struct mhal_port *c = &pipes[pipe].ports[port];

	if (c->on != 1)
		return;
	c->on = 0;
	BUG_ON(MHal_VIF_PortSetConfig(pipe, port, c));
}

int dev_disable(u32 dev)
{
	struct vif_group *g;
	struct vif_dev *d;
	u32 u, p;
	int r = 0;

	if (dev >= DEVS)
		return E_DEVID;
	g = group_of(dev);
	d = dev_of(dev);
	if (!g->created)
		return E_DEV_OFF;
	/* the ports first, if any is on */
	if (d->ports[0].on || d->ports[1].on) {
		down_write(&d->lock);
		for_each_stitched(g, u) {
			struct vif_dev *du = stitched(u, dev);

			if (MHal_VIF_InputMask(du->id, 1))
				pr_err("vif: dev %d not masked\n", du->id);
			for (p = 0; p < PORTS; p++) {
				if (!du->ports[p].on)
					continue;
				du->ports[p].on = false;
				if (du->pipe < PIPES)
					port_unconfig(du->pipe, p);
				else
					pr_err("vif: dev %d has no pipe\n", dev);
			}
		}
		up_write(&d->lock);
		for_each_stitched(g, u) {
			struct vif_dev *du = stitched(u, dev);

			for (p = 0; p < PORTS; p++) {
				wait_port(du, p);
				du->ports[p].fps = du->ports[p].fps_hundredths = 0;
				du->ports[p].ready = 0;
				du->ports[p].seen = 0;
				BUG_ON(mi_sys_DisableOutputPort(d->sys, 0, 0, p));
			}
		}
	}
	down_write(&d->lock);
	for_each_stitched(g, u) {
		struct vif_dev *du = stitched(u, dev);
		u32 devu = u * GROUP_DEVS + (dev & 3), pipe = du->pipe;

		if (!du->on)
			continue;
		if (MHal_VIF_InputMask(devu, 1))
			pr_err("vif: dev %d not masked\n", devu);
		if (pipe < PIPES && pipes[pipe].cfg.on == 1) {
			pipes[pipe].cfg.halve = 0;
			pipes[pipe].cfg.on = 0;
			BUG_ON(MHal_VIF_PipeSetConfig(devu, pipe, &pipes[pipe].cfg));
			pipes[pipe].owner = NONE;
			pipes[pipe].claimed = false;
			du->pipe = NONE;
			/* an HDR group's second pipe, which the first's claim took along */
			if (g->attr.hdr) {
				if (pipe == PIPES - 1) {
					pr_err("vif: dev %d HDR on the last pipe\n", devu);
				} else if (pipes[pipe + 1].owner == devu) {
					pipes[pipe + 1].owner = NONE;
					pipes[pipe + 1].claimed = false;
					pipes[pipe + 1].ports[0].on = 0;
					pipes[pipe + 1].cfg.on = 0;
				}
			}
		}
		if (MHal_VIF_DevDisable(devu)) {
			r = E_BARE;
			goto out;
		}
		du->on = false;
	}
	BUG_ON(mi_sys_DisableChannel(d->sys, 0));
out:
	up_write(&d->lock);
	return r;
}

/* ---- output ports (spec §3.5 steps 4, 5; §3.14) ---- */

int port_set(u32 dev, u32 port, struct u_port *a)
{
	struct vif_group *g;
	struct vif_dev *d;
	struct u_port x;
	u32 fmt = 0x37, precision = 5, w, h, u;
	int r = E_NOT_SUPPORT;

	if (!a)
		return E_NULL;
	if (dev >= DEVS)
		return E_CHNID;
	if (port >= PORTS)
		return E_PORTID;
	g = group_of(dev);
	d = dev_of(dev);
	down_write(&d->lock);
	if (!d->on) {
		r = E_DEV_OFF;
		goto out;
	}
	if (d->ports[port].on) {
		r = E_PORT_ON;
		goto out;
	}
	x = *a;
	if (x.rate >= 5 || !pixel_ok(x.pixel))
		goto out;
	w = d->attr.halve == 1 ? d->attr.rect.w >> 1 : d->attr.rect.w;
	h = d->attr.rect.h;
	if (x.cap.w < 2 || x.cap.h < 2)
		goto out;
	if (d->attr.field == 3) {
		if (port != 0)
			goto out;
		x.pixel = d->attr.pixel;	/* a both-field input's port 0 takes the input's format */
	}
	if (port == 0) {
		/* the whole picture as it comes in: neither cropped nor scaled */
		if (x.cap.h != h || x.dest.h != h || x.cap.w != w || x.dest.w != w ||
		    pixel_to_mhal(x.pixel, &fmt, &precision))
			goto out;
	} else {
		/* a window inside the picture, made smaller at most; 12-bit Bayer of the four plain orders only */
		if (x.cap.x + x.cap.w > w || x.cap.y + x.cap.h > h || x.dest.w > x.cap.w || x.dest.h > x.cap.h)
			goto out;
		if (pixel_to_mhal(x.pixel, &fmt, &precision) || fmt - 0x2a >= 4 || precision != 2) {
			pr_err("vif: dev %d port 1 takes 12-bit Bayer only\n", dev);
			goto out;
		}
	}
	for_each_stitched(g, u) {
		struct vif_port *pu = &stitched(u, dev)->ports[port];

		pu->set = x;
		pu->id = port;
		pu->mhal_fmt = fmt;
		pu->precision = precision;
	}
	r = 0;
out:
	up_write(&d->lock);
	return r;
}

/* what SetOutputPortAttr set */
int port_get(u32 dev, u32 port, struct u_port *a)
{
	struct vif_dev *d;

	if (dev >= DEVS)
		return E_CHNID;
	if (port >= PORTS)
		return E_PORTID;
	if (!a)
		return E_NULL;
	d = dev_of(dev);
	down_write(&d->lock);
	*a = d->ports[port].set;
	up_write(&d->lock);
	return 0;
}

int port_enable(u32 dev, u32 port)
{
	struct ext_conf ext = { 16, 2, 1, 0 };
	struct vif_group *g;
	struct vif_dev *d;
	u32 u;
	int r = 0;

	if (dev >= DEVS)
		return E_CHNID;
	if (port >= PORTS)
		return E_PORTID;
	g = group_of(dev);
	d = dev_of(dev);
	down_write(&d->lock);
	if (!g->created || !d->on) {
		r = E_DEV_OFF;
		goto out;
	}
	if (d->ports[port].on)
		goto out;
	if (!d->ports[port].set.dest.w || !d->ports[port].set.dest.h) {
		r = E_NOT_CONFIG;
		goto out;
	}
	if (port == 1) {
		if (d->attr.field == 3) {
			r = 0x80;	/* the bare port number of the error, not an MI code */
			goto out;
		}
		if (chip == 5 && chip_rev == 0)
			port1_errata = true;
	}
	BUG_ON(mi_sys_EnableOutputPort(d->sys, 0, 0, port));
	mi_sys_SetOutputPortBufExtConf(d->sys, 0, 0, port, &ext);
	for_each_stitched(g, u) {
		struct vif_port *pu = &stitched(u, dev)->ports[port];

		atomic_set(&pu->in_flight, 0);
		pu->on = true;
	}
	if (d->on)
		frame_start(d);		/* a frame start made up: mi_sys polls the new port at once */
out:
	up_write(&d->lock);
	return r;
}

int port_disable(u32 dev, u32 port)
{
	struct vif_group *g;
	struct vif_dev *d;
	u32 u;

	if (dev >= DEVS)
		return E_DEVID;
	if (port >= PORTS)
		return E_PORTID;
	g = group_of(dev);
	d = dev_of(dev);
	down_write(&d->lock);
	for_each_stitched(g, u) {
		struct vif_dev *du = stitched(u, dev);
		u32 pipe = du->pipe;

		if (!du->ports[port].on)
			continue;
		du->ports[port].on = false;
		if (pipe >= PIPES) {
			pr_err("vif: dev %d has no pipe\n", dev);
			continue;
		}
		if (pipes[pipe].ports[port].on != 1)
			continue;
		if (MHal_VIF_InputMask(du->id, 1))
			pr_err("vif: dev %d not masked\n", du->id);
		/* let through again later only if the device keeps a port */
		du->masked = du->ports[0].on || du->ports[1].on;
		pipes[pipe].ports[port].on = 0;
		BUG_ON(MHal_VIF_PortSetConfig(pipe, port, &pipes[pipe].ports[port]));
	}
	up_write(&d->lock);
	for_each_stitched(g, u) {
		struct vif_dev *du = stitched(u, dev);

		wait_port(du, port);
		du->ports[port].fps = du->ports[port].fps_hundredths = 0;
		du->ports[port].ready = 0;
		du->ports[port].seen = 0;
	}
	BUG_ON(mi_sys_DisableOutputPort(d->sys, 0, 0, port));
	return 0;
}

/* ---- status (spec §3.3, §3.7) ---- */

/* an off device or port is answered 0 with nothing filled */
int dev_query(u32 dev, u32 port, struct u_stat *s)
{
	struct port_stat st;
	struct vif_dev *d;
	struct vif_port *p;

	if (dev >= DEVS)
		return E_DEVID;
	if (port >= PORTS)
		return E_PORTID;
	if (!s)
		return E_NULL;
	d = dev_of(dev);
	p = &d->ports[port];
	if (!d->on || !p->on)
		return 0;
	memset(&st, 0, sizeof(st));
	down_write(&d->lock);
	s->on = p->on;
	s->h = p->set.dest.h;
	s->w = p->set.dest.w;
	s->fps = p->fps;
	s->starts = d->starts;
	if (d->pipe < PIPES) {
		if (!MHal_VIF_PortStatQuery(d->pipe, port, &st)) {
			s->lost = st.dropped;
			s->vb_fail = st.vb_fail;
		} else {
			s->lost = s->vb_fail = 0;
			pr_err("vif: dev %d port %d status not read\n", dev, port);
		}
	}
	up_write(&d->lock);
	return 0;
}

/* the device's group and sensor plane; «on» as well when any HDR group reads the same sensor pad */
int dev_status(u32 dev, struct u_status *s)
{
	struct pad_mux m = { 0 };
	u32 g, k;

	if (dev >= DEVS)
		return E_DEVID;
	if (!s)
		return E_NULL;
	g = dev >> 2;
	memset(s, 0, sizeof(*s));
	MHal_VIF_GetVIFDev2SensorPadMux(g, &m);
	s->group = g;
	s->plane = m.plane[dev & 3];
	s->pad = m.pad;
	s->created = groups[g].created;
	if (dev_of(dev)->on) {
		s->on = 1;
		return 0;
	}
	for (k = 0; k < DEVS; k++) {
		MHal_VIF_GetVIFDev2SensorPadMux(k >> 2, &m);
		if (s->pad == m.pad && groups[k >> 2].attr.hdr) {
			s->on = 1;
			break;
		}
	}
	return 0;
}

/* ---- callbacks of in-kernel users, run from mhal's interrupts (spec §3.12) ---- */

static bool list_of(struct vif_dev *d, u32 irq, struct list_head **head, spinlock_t **lock)
{
	switch (irq) {
	case 0: *head = &d->on_start; *lock = &d->start_lock; return true;
	case 1: *head = &d->on_end; *lock = &d->end_lock; return true;
	case 2: *head = &d->on_line; *lock = &d->line_lock; return true;
	}
	return false;
}

int callback_add(u32 dev, struct u_callback *c)
{
	struct u_callback *n;
	struct list_head *head;
	spinlock_t *lock;
	unsigned long flags;

	if (!c)
		return E_NULL;
	if (dev >= DEVS)
		return E_DEVID;
	n = kmemdup(c, sizeof(*c), GFP_KERNEL);
	if (!n)
		return E_BARE;
	if (n->mode || !list_of(dev_of(dev), n->irq, &head, &lock)) {
		pr_err("vif: callback mode %d type %d not taken\n", n->mode, n->irq);
		kfree(n);
		return E_PARAM;
	}
	spin_lock_irqsave(lock, flags);
	list_add_tail(&n->link, head);
	spin_unlock_irqrestore(lock, flags);
	return 0;
}

/* every callback of the named list with the same function goes */
int callback_remove(u32 dev, struct u_callback *c)
{
	struct u_callback *n, *next;
	struct list_head *head;
	spinlock_t *lock;
	unsigned long flags;

	if (!c)
		return E_NULL;
	if (dev >= DEVS)
		return E_DEVID;
	if (c->mode || !list_of(dev_of(dev), c->irq, &head, &lock)) {
		pr_err("vif: callback mode %d type %d not taken\n", c->mode, c->irq);
		return E_PARAM;
	}
	spin_lock_irqsave(lock, flags);
	list_for_each_entry_safe(n, next, head, link)
		if (n->fn == c->fn) {
			list_del(&n->link);
			kfree(n);
		}
	spin_unlock_irqrestore(lock, flags);
	return 0;
}
