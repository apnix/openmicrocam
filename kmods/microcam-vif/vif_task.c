// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_vif: the frame cycle — mi_sys's output-task callbacks (spec §3.8), the pipe a device is put on (§3.9),
 * mhal's interrupt callbacks (§3.10), letting a masked input through (§3.11), and the binds (§1.5, §3.5 step 6).
 */
#include <linux/kernel.h>
#include <linux/string.h>
#include "vif.h"

/* ---- frame events from mhal's interrupt (spec §3.10) ---- */

/* run a device's callbacks of in-kernel users */
static void call_list(struct list_head *head, spinlock_t *lock)
{
	struct u_callback *n;
	unsigned long flags;

	spin_lock_irqsave(lock, flags);
	list_for_each_entry(n, head, link)
		n->fn((u64)n->data_hi << 32 | n->data_lo);
	spin_unlock_irqrestore(lock, flags);
}

static void *master_sys(struct vif_dev *d)
{
	return d->master < DEVS ? dev_of(d->master)->sys : NULL;
}

/* a frame started: counted, mi_sys woken, the users told */
void frame_start(struct vif_dev *d)
{
	d->starts++;
	mi_sys_NotifyWakeupISREvent(master_sys(d), 0);
	call_list(&d->on_start, &d->start_lock);
}

void on_start(u32 chn, u32 type, void *elem, void *data)
{
	struct vif_dev *d = data;

	if (type != EV_START)
		pr_err("vif: frame start of type %d\n", type);
	if (d && d->on)
		frame_start(d);
}

/* a frame into DRAM ended */
void on_end(u32 chn, u32 type, void *elem, void *data)
{
	struct vif_dev *d = data;

	if (!d || !d->on)
		return;
	mi_sys_NotifyWakeupISREvent(master_sys(d), 0);
	call_list(&d->on_end, &d->end_lock);
}

void on_line(u32 chn, u32 type, void *elem, void *data)
{
	struct vif_dev *d = data;

	if (!d || !d->on)
		return;
	mi_sys_NotifyWakeupISREvent(d->sys, 0);
	call_list(&d->on_line, &d->line_lock);
}

/* the input FIFO ran over: a DRAM port's device is reset at the next check, when g_buseReset says so */
void on_fifo_full(u32 chn, u32 type, void *elem, void *data)
{
	struct vif_dev *d = data;

	if (!d || !d->on)
		return;
	if (d->ports[0].bind.type != BIND_REALTIME && use_reset) {
		fifo_full++;
		fifo_full_dev = chn;
	}
	mi_sys_NotifyWakeupISREvent(d->sys, 0);
}

/* ---- letting a masked input through (spec §3.11) ---- */

/* every enabled port of every device set up in mhal */
static bool all_ports_set_up(void)
{
	u32 dev, p;

	for (dev = 0; dev < DEVS; dev++) {
		struct vif_dev *d = dev_of(dev);

		for (p = 0; p < PORTS; p++)
			if (d->ports[p].on && (d->pipe >= PIPES || !pipes[d->pipe].ports[p].on))
				return false;
	}
	return true;
}

/*
 * The input of a device we masked, let through: this one alone; with the M6 revision-0 port-1 errata only once every
 * enabled port of every device is set up, and then every masked device at once. -1 when the device is not ours to let
 * through, or mhal refused.
 */
int unmask_input(u32 dev)
{
	u8 masked = 0;
	u32 k;

	if (!dev_of(dev)->masked)
		return -1;
	if (port1_errata) {
		if (!all_ports_set_up())
			return 0;
		for (k = 0; k < DEVS; k++) {
			struct vif_dev *d = dev_of(k);

			if (d->pipe >= PIPES || pipes[d->pipe].cfg.on != 1 || !d->masked)
				continue;
			MHal_VIF_GetInputMask(k, &masked);
			if (masked != 1)
				continue;
			if (MHal_VIF_InputMask(k, 0))
				pr_err("vif: dev %d not let through\n", k);
			else
				d->masked = false;
		}
		return 0;
	}
	MHal_VIF_GetInputMask(dev, &masked);
	if (masked != 1)
		return 0;
	if (MHal_VIF_InputMask(dev, 0)) {
		pr_err("vif: dev %d not let through\n", dev);
		return -1;
	}
	dev_of(dev)->masked = false;
	return 0;
}

/* ---- the binds (spec §1.5, §3.5 step 6) ---- */

static int out_caps(void *mdev, struct chnport5 *self, struct chnport5 *peer, u32 *caps, void *usr)
{
	BUG_ON(!caps);
	caps[3] = BIND_FRAME;
	if (self->port == 0 && (peer->mod == MOD_ISP || peer->mod == MOD_SCL))
		caps[3] = BIND_FRAME | BIND_REALTIME;
	return 0;
}

static int no_input(void *mdev, struct chnport5 *self, struct chnport5 *peer, struct bind_attr *a, void *usr)
{
	return 0;
}

static int no_input_unbind(void *mdev, struct chnport5 *self, struct chnport5 *peer, void *usr)
{
	return 0;
}

/* port 0 bound realtime: no task waits, and the pipe the consumer reads from is the one to take */
static int bind_out(void *mdev, struct chnport5 *self, struct chnport5 *peer, struct bind_attr *a, void *usr)
{
	struct vif_dev *d = dev_of(self->dev);
	struct vif_port *p = &d->ports[self->port & 1];

	if (self->port == 0 && a->type == BIND_REALTIME) {
		p->depth = 0;
		if (peer->mod == MOD_ISP) {
			if (!d->class) {
				d->want_pipe = 0;
				pipes[0].owner = self->dev;
			}
		} else if (peer->mod == MOD_SCL) {
			if (!d->class) {
				d->want_pipe = 2;
				pipes[2].owner = self->dev;
			}
		} else {
			pr_err("vif: realtime to module %d\n", peer->mod);
		}
	}
	p->peer = *peer;
	p->bind = *a;
	return 0;
}

static int unbind_out(void *mdev, struct chnport5 *self, struct chnport5 *peer, void *usr)
{
	struct vif_port *p = &dev_of(self->dev)->ports[self->port & 1];

	p->peer.mod = MOD_NONE;
	p->seen = 0;
	return 0;
}

/* ---- the poll: which ports want a buffer for the next frame, and its shape (spec §3.6, §3.8 step 1) ---- */

static int out_poll(void *mdev, u8 *meta, u32 rsv, void *usr)
{
	struct poll_meta *m = (struct poll_meta *)meta;
	struct vif_dev *d = usr;
	struct vif_group *g;
	bool asked = false;
	u32 p, u;
	int r;

	if (!d || !meta)
		return E_NULL;
	d->n_poll++;
	if (!d->on || m->rsv)
		return POLL_NOTHING;
	g = group_of(d->id);
	down_read(&d->lock);
	for (p = 0; p < PORTS; p++) {
		struct vif_port *port = &d->ports[p];
		struct buf_conf *c = &m->conf[p];
		u32 fmt = 0x37, precision = 5, compress;
		u16 h;

		port->now = port->set;
		pixel_to_mhal(port->now.pixel, &fmt, &precision);
		if (!port->on)
			continue;
		/* one task a sensor frame once the port is going; no more in flight than its depth lets */
		if (atomic_read(&port->in_flight) > port->depth || (d->starts <= d->polled && port->seen)) {
			m->want[p] = 0;
		} else {
			m->want[p] = 1;
			asked = true;
		}
		for_each_stitched(g, u) {
			struct vif_port *pu = &groups[u].devs[d->id & 3].ports[p];

			pu->fbc = port->bind.type != BIND_REALTIME && fbc_mode && (precision == 1 || precision == 2);
			pu->now = port->now;
		}
		compress = port->fbc == 1 ? 4 : 0;
		h = port->now.dest.h + port->extra_lines;
		if (groups[d->id >> 2].attr.hdr && port->bind.type == BIND_FRAME)
			h *= 2;		/* both exposures one above the other */
		c->flags = 0;
		if (groups[d->id >> 2].planes == 1) {
			c->kind = BUF_FRAME;
			c->f.scan = 0;
			c->f.fmt = port->now.pixel;
			c->f.w = port->now.dest.w;
			c->f.compress = compress;
			c->f.h = h;
		} else {
			c->kind = BUF_PLANES;
			c->m.planes = groups[d->id >> 2].planes;
			c->m.rsv1 = 0;
			c->m.fmt = port->now.pixel;
			c->m.w = port->now.dest.w;
			c->m.compress = compress;
			c->m.h = h;
		}
	}
	if (d->polled < d->starts)
		d->polled++;
	if (!asked) {
		d->streak = 0;
		r = POLL_NOTHING;
	} else if (d->streak + 1 > REWIND_MAX) {
		/* mi_sys's ASYNC thread rests a round after a hundred asking ones in a row */
		d->streak = 0;
		pr_err("vif: dev %d rewind over cnt %d\n", d->id, REWIND_MAX);
		r = POLL_NOTHING;
	} else {
		d->streak++;
		r = 0;
	}
	up_read(&d->lock);
	return r;
}

/* ---- the pipe a device is put on (spec §3.9) ---- */

enum { PIPE_FAIL = -1, PIPE_READY = 0, PIPE_SET_UP = 1 };

static void claim(u32 p, u32 devu, struct vif_dev *du)
{
	pipes[p].owner = devu;
	pipes[p].claimed = true;
	du->pipe = p;
}

/* an HDR device's second exposure goes through the next pipe, claimed and marked set up along */
static void claim_pair(u32 p, u32 devu)
{
	pipes[p + 1].claimed = true;
	pipes[p + 1].ports[0].on = 1;
	pipes[p + 1].cfg.on = 1;
	pipes[p + 1].owner = devu;
}

/*
 * No pipe named: the free pipe of the device's class with the lowest rank (pipes 3..7 before 2, 1, 0), its owner none
 * or this device; with HDR the next pipe free too, and a pipe whose next is not passes over that next one as well.
 */
static u32 pipe_search(u32 devu, struct vif_dev *du, bool hdr)
{
	u32 p, best = ~0u, pick = NONE;

	for (p = 0; p < PIPES; p++) {
		struct vif_pipe *c = &pipes[p];

		if (c->claimed || c->class != du->class)
			continue;
		if (hdr && (p == PIPES - 1 || pipes[p + 1].claimed || pipes[p + 1].class != c->class)) {
			p++;
			continue;
		}
		if (c->rank < best && (c->owner == NONE || c->owner == devu)) {
			best = c->rank;
			pick = p;
		}
	}
	return pick;
}

/*
 * A pipe under the device: PIPE_SET_UP when it is to be set up in mhal now, PIPE_READY when the ports can go on (with
 * or without one), PIPE_FAIL when this task cannot be taken.
 */
static int pipe_take(u32 devu, u32 u, struct vif_dev *du)
{
	bool hdr = groups[u].attr.hdr != 0, ready = true;
	u32 p;

	if (du->pipe < PIPES)
		goto have;
	mutex_lock(&pipe_lock);
	p = du->want_pipe;
	if (p == NONE) {
		p = pipe_search(devu, du, hdr);
		if (p == NONE) {
			pr_err("vif: dev %d finds no pipe\n", devu);
			du->pipe = NONE;
			ready = false;
		} else {
			claim(p, devu, du);
			if (hdr)
				claim_pair(p, devu);
		}
	} else if (p >= PIPES) {
		pr_err("vif: dev %d wants pipe %d\n", devu, p);
		ready = false;
	} else if (pipes[p].claimed) {
		pr_err("vif: dev %d wants pipe %d, held by %d\n", devu, p, pipes[p].owner);
		du->pipe = NONE;
		ready = false;
	} else if (!hdr) {
		claim(p, devu, du);
	} else if (p == PIPES - 1 || pipes[p + 1].claimed || pipes[p + 1].class != du->class) {
		pr_err("vif: dev %d HDR without a second pipe after %d\n", devu, p);
		claim(p, devu, du);
		ready = false;
	} else {
		claim(p, devu, du);
		claim_pair(p, devu);
	}
	mutex_unlock(&pipe_lock);
	if (!ready)
		return du->pipe < PIPES && !pipes[du->pipe].cfg.on ? PIPE_SET_UP : PIPE_FAIL;
	if (du->pipe >= PIPES)
		return PIPE_READY;
have:
	return pipes[du->pipe].cfg.on ? PIPE_READY : PIPE_SET_UP;
}

/* ---- the enqueue: a pipe and the ports set up, a DRAM buffer queued to mhal (spec §3.8 step 2) ---- */

struct frame_of {		/* what an output buffer offers the port */
	u16 w, h;
	u32 fmt, size;
	u32 stride[2];
	u64 pa[2];
};

/* the buffer's frame, or the stitched group's plane of it; its height without the port's extra lines */
static void frame_from(struct buf_info *b, u32 plane, s16 cut, struct frame_of *f)
{
	memset(f, 0, sizeof(*f));
	f->fmt = 0x54;
	if (b->kind == BUF_FRAME) {
		f->w = b->f.w;
		f->h = b->f.h + cut;
		f->stride[0] = (u16)b->f.stride[0];
		f->stride[1] = (u16)b->f.stride[1];
		f->pa[0] = b->f.pa[0];
		f->pa[1] = b->f.pa[1];
		f->fmt = b->f.fmt;
		b->f.crop_x = b->f.crop_y = 0;
		b->f.crop_w = f->w;
		b->f.crop_h = f->h;
	} else if (b->kind == BUF_PLANES) {
		struct sub_plane *s = &b->m.p[plane];

		f->w = s->w;
		f->h = b->m.p[0].h + cut;
		f->stride[0] = s->stride[0];
		f->stride[1] = s->stride[1];
		f->pa[0] = s->pa[0];
		f->pa[1] = s->pa[1];
		f->fmt = s->fmt;
	}
	f->size = b->f.size;
}

/* a port's configuration into mhal, its input masked first; false when mhal refused */
static bool port_config(u32 devu, struct vif_dev *du, u32 p)
{
	struct vif_port *port = &du->ports[p];
	struct mhal_port *c = &pipes[du->pipe].ports[p];
	u32 frames = port->bind.type != BIND_REALTIME;
	u8 masked = 0;

	if (c->on) {
		if (frames != c->frames)
			pr_err("vif: dev %d port %d work mode %d, set up as %d\n", devu, p, frames, c->frames);
		return true;
	}
	MHal_VIF_GetInputMask(devu, &masked);
	if (!masked && MHal_VIF_InputMask(devu, 1))
		pr_err("vif: dev %d not masked\n", devu);
	c->frames = frames;
	c->fbc = port->fbc;
	c->on = 1;
	c->fmt = port->mhal_fmt;
	c->x = port->now.cap.x;
	c->y = port->now.cap.y;
	c->w = port->now.cap.w;
	c->h = port->now.cap.h;
	c->out_w = port->now.dest.w;
	c->out_h = port->now.dest.h;
	if (du->attr.field == 3) {
		c->out_h >>= 1;
		c->h >>= 1;
	}
	c->both_fields = du->attr.field == 3;
	if (MHal_VIF_PortSetConfig(du->pipe, p, c)) {
		pr_err("vif: dev %d port %d not set up\n", devu, p);
		port->on = false;
		du->masked = true;
		return false;
	}
	du->masked = true;
	return true;
}

static int out_enqueue(void *cmdq, u32 *task, void *usr)
{
	struct vif_dev *d = usr;
	struct vif_group *g;
	struct buf_info *b0;
	bool has_buf = false, counting = false;
	u8 all_rate = 1;	/* every port without a buffer got none for rate control */
	u32 u, p, sub = 0, groups_done = 0;
	int r = 2;

	if (!d)
		return E_NULL;
	d->n_enq++;
	if (!task)
		return 2;
	d->polled = d->starts;
	down_read(&d->lock);
	if (!d->on)
		goto out;
	g = group_of(d->id);
	b0 = (struct buf_info *)task[T_OUT_BUF(0)];
	/* a realtime frame waits until the ISP takes realtime tasks: it says so on the port's sideband */
	if (d->masked && b0 && b0->kind == BUF_FRAME && b0->f.layout == LAYOUT_REALTIME) {
		u64 msg = 0;

		mi_sys_GetOutputPortSidebandMsg(d->sys, task[T_CHN], 0, 0, &msg);
		if (!isp_ready(msg))
			goto out;
	}
	if (b0) {
		has_buf = true;
	} else if (d->ports[0].on) {
		d->ports[0].no_buf++;
		all_rate = TB(task, T_NO_BUF) & 1;
	}
	if (d->ports[0].bind.type && !d->ports[0].seen)
		d->ports[0].seen = TB(task, T_NO_BUF);
	if (task[T_OUT_BUF(1)]) {
		has_buf = true;
	} else if (d->ports[1].on) {
		d->ports[1].no_buf++;
		all_rate &= TB(task, T_NO_BUF + 1);
	}
	if (d->ports[1].bind.type && !d->ports[1].seen)
		d->ports[1].seen = TB(task, T_NO_BUF + 1);

	for_each_stitched(g, u) {
		u32 devu = u * GROUP_DEVS + (d->id & 3);
		struct vif_dev *du = &groups[u].devs[d->id & 3];
		bool let_through = true;
		int t = pipe_take(devu, u, du);

		if (t == PIPE_FAIL)
			goto fail;
		if (t == PIPE_SET_UP) {
			pipes[du->pipe].cfg.on = 1;
			pipes[du->pipe].cfg.halve = du->attr.halve;
			if (MHal_VIF_PipeSetConfig(devu, du->pipe, &pipes[du->pipe].cfg)) {
				pr_err("vif: dev %d pipe %d not set up\n", devu, du->pipe);
				pipes[du->pipe].owner = NONE;
				pipes[du->pipe].claimed = false;
				pipes[du->pipe].cfg.on = 0;
				du->pipe = NONE;
				goto fail;
			}
		}
		for (p = 0; p < PORTS; p++) {
			struct vif_port *mp = &d->ports[p], *up = &du->ports[p];
			struct buf_info *b = (struct buf_info *)task[T_OUT_BUF(p)];
			u32 bind = mp->bind.type;
			struct frame_of f;

			memset(&f, 0, sizeof(f));
			if (b) {
				bool mine;
				s16 cut = bind == BIND_REALTIME || !groups[u].attr.hdr ? -up->extra_lines : -2 * up->extra_lines;

				frame_from(b, sub, cut, &f);
				/* the buffer must be the port's frame: an HDR frame holds both exposures */
				if (bind == BIND_REALTIME || !g->attr.hdr)
					mine = f.h == up->now.dest.h;
				else
					mine = up->now.dest.h == f.h >> 1;
				mine = mine && up->now.dest.w == f.w && up->now.pixel == f.fmt;
				if (!mine) {
					pr_err("vif: dev %d port %d buffer %dx%d fmt %d, port %dx%d fmt %d\n", d->id, p,
					       f.w, f.h, f.fmt, up->now.dest.w, up->now.dest.h, up->now.pixel);
					goto port_fail;
				}
			}
			if (du->pipe < PIPES && up->on && !port_config(devu, du, p))
				goto port_fail;
			if (bind != BIND_REALTIME && up->on &&
			    (f.pa[0] || (up->peer.mod <= 0x23 && TB(task, T_NO_BUF + p) == 1))) {
				struct ring_elem e = {
					.pa = { f.pa[0], f.pa[1] }, .stride = { f.stride[0], f.stride[1] },
					.x = up->now.cap.x, .y = up->now.cap.y, .w = up->now.cap.w, .h = up->now.cap.h,
					.kind = 3, .field = du->attr.field, .buf = (u32)(uintptr_t)b,
					.fmt = up->mhal_fmt, .precision = up->precision,
				};

				if (!f.pa[0]) {
					up->addr0++;
				} else if (up->erase == 1 && f.size) {
					void *va = mi_sys_Vmap(f.pa[0], f.size, 0);

					if (va) {
						memset(va, 0, f.size);
						mi_sys_UnVmap(va);
					}
				}
				if (MHal_VIF_QueueFrameBuffer(devu, p, &e)) {
					pr_err("vif: dev %d port %d frame not queued\n", devu, p);
					if (p == 0)
						goto fail;
					counting = !has_buf;
					r = 0;
					goto out;
				}
			}
			if (b && d->id == devu)
				atomic_inc(&mp->in_flight);
			/* a port is let through only with two tasks in flight: one being filled, one waiting */
			if (up->on && atomic_read(&up->in_flight) < 2)
				let_through = false;
		}
		if (!du->masked)
			let_through = false;
		if (let_through)
			unmask_input(devu);
		groups_done++;
		if (++sub > 3) {
			pr_err("vif: dev %d more than 4 planes\n", d->id);
			sub = 0;
		}
	}
	if (g->planes != groups_done)
		pr_err("vif: dev %d %d planes, %d groups done\n", d->id, g->planes, groups_done);
	if (has_buf) {
		counting = false;
		r = 0;
	} else {
		r = all_rate == 1 ? 2 : 0;
		counting = all_rate != 1;
	}
	goto out;

port_fail:	/* port 1's buffer goes back unused; a fault on port 0 fails the task */
	if (p == 0)
		goto fail;
	TB(task, T_REWIND + 1) = 1;
	counting = !has_buf;
	r = 0;
	goto out;
fail:
	counting = false;
	r = 2;
out:
	up_read(&d->lock);
	if (counting) {
		if (d->streak + 1 > REWIND_MAX) {
			d->streak = 0;
			pr_err("vif: dev %d rewind over cnt %d\n", d->id, REWIND_MAX);
			return 2;
		}
		d->streak++;
	} else {
		d->streak = 0;
	}
	if (r == 0)
		task[T_SEQ] = ++d->seq;
	return r;
}

/* ---- barrier and dequeue (spec §3.8 step 4) ---- */

static int out_barrier(void *cmdq, u32 *task, void *usr)
{
	struct vif_dev *d = usr;
	int r;

	if (!d)
		return E_NULL;
	d->n_barrier++;
	down_read(&d->lock);
	r = d->on ? 0 : E_NOT_SUPPORT;
	up_read(&d->lock);
	return r;
}

/* 1 when every buffer the task carried was in flight, 3 when one was not */
static int out_dequeue(void *cmdq, u32 *task, void *usr)
{
	struct vif_dev *d = usr;
	int r = 1;
	u32 p;

	d->n_deq++;
	down_read(&d->lock);
	for (p = 0; p < PORTS; p++) {
		if (!task[T_OUT_BUF(p)])
			continue;
		if (atomic_read(&d->ports[p].in_flight) < 1) {
			r = 3;
			break;
		}
		atomic_dec(&d->ports[p].in_flight);
	}
	up_read(&d->lock);
	return r;
}

/* ---- the check: a task done when its frame is (spec §3.8 step 3) ---- */

/* the frame rate over one-second windows, and the warning under fpsth's */
static void count_frame(struct vif_port *port, u32 dev, u32 p)
{
	u64 now, dt, n;
	u32 whole, hundredths;

	if (++port->delivered == 1)
		mi_sys_RecodeTimeStamp(__LINE__, "VIF_FirstFrameDone");
	port->fps_n++;
	now = now_us();
	port->fps_now = now;
	if ((u32)now - (u32)port->fps_since <= 1000000)
		return;
	dt = now - port->fps_since;
	port->fps_since = now;
	n = (u64)(u32)(port->fps_n * 1000000);
	whole = (u8)div64_u64(n, dt);
	hundredths = (u8)div64_u64((n - (u64)whole * dt) * 100, dt);
	port->fps = whole;
	port->fps_hundredths = hundredths;
	port->fps_n = 0;
	if (whole * 1000 + hundredths < port->fps_min * 1000 + port->fps_min_frac)
		pr_err("vif: dev %d port %d fps %d.%02d under %d.%02d\n", dev, p, whole, hundredths, port->fps_min,
		       port->fps_min_frac);
}

/* the FIFO-full recovery: every input masked, the device's FIFO and WDMA reset, the set-up ones let through again */
static void fifo_recover(void)
{
	u32 dev;

	mutex_lock(&pipe_lock);
	if (fifo_full) {
		for (dev = 0; dev < DEVS; dev++)
			if (dev_of(dev)->on)
				MHal_VIF_InputMask(dev, 1);
		MHal_VIF_DevReset(fifo_full_dev, 2);
		for (dev = 0; dev < DEVS; dev++) {
			struct vif_dev *d = dev_of(dev);
			struct vif_pipe *c;
			bool set_up;

			if (d->pipe >= PIPES)
				continue;
			c = &pipes[d->pipe];
			if (d->ports[0].on)
				set_up = c->ports[0].on && (!d->ports[1].on || c->ports[1].on);
			else
				set_up = d->ports[1].on && c->ports[1].on;
			if (set_up && d->on)
				MHal_VIF_InputMask(dev, 0);
		}
		pr_err("vif: FIFO-full recovery of dev %d, %d left\n", fifo_full_dev, fifo_full - 1);
		fifo_full--;
	}
	mutex_unlock(&pipe_lock);
}

static int out_check(void *cmdq, u32 *task, u32 ms, void *usr)
{
	struct vif_dev *d = usr;
	struct vif_group *g = group_of(d->id);
	struct buf_info *b0 = (struct buf_info *)task[T_OUT_BUF(0)], *b1 = (struct buf_info *)task[T_OUT_BUF(1)];
	bool frames = false, failed = false;
	u32 expected = 0, counted = 0, taken = 0, plane = 0, u, p;
	int r = 0;

	d->n_check++;
	down_read(&d->lock);
	if (fifo_full && fifo_full_dev == d->id) {
		fifo_recover();
		goto out;
	}
	/* a port going off whose frames stopped: the task goes back as it is (wait_port) */
	if ((b0 && d->ports[0].drop) || (b1 && d->ports[1].drop)) {
		r = 3;
		d->n_drop++;
		goto out;
	}
	/* how many DRAM frames the task waits for: realtime ones wait for no frame */
	if (b0 && !TB(task, T_REWIND)) {
		if (b0->kind == BUF_PLANES) {
			expected = b0->m.planes;
			frames = true;
		} else if (b0->kind == BUF_FRAME) {
			frames = b0->f.layout == LAYOUT_NORMAL;
			expected = frames;
		}
	}
	if (b1 && !TB(task, T_REWIND + 1)) {
		if (b1->kind == BUF_PLANES) {
			frames = true;
			expected += b1->m.planes;
		} else if (b1->kind == BUF_FRAME && b1->f.layout == LAYOUT_NORMAL) {
			expected++;
			frames = true;
		}
	}
	for_each_stitched(g, u) {
		u32 devu = u * GROUP_DEVS + (d->id & 3);
		struct vif_dev *du = &groups[u].devs[d->id & 3];

		if (du->masked) {
			u64 msg = 0;

			if (!b0 || b0->kind != BUF_FRAME || b0->f.layout != LAYOUT_REALTIME ||
			    (mi_sys_GetOutputPortSidebandMsg(d->sys, task[T_CHN], 0, 0, &msg), isp_ready(msg)))
				unmask_input(devu);
		}
		if (!frames) {
			/* a realtime task: done once a frame started after it */
			r = task[T_SEQ] != d->starts;
			goto out;
		}
		for (p = 0; p < PORTS; p++) {
			struct buf_info *b = p ? b1 : b0;
			u32 n = 0;

			if (!b || (b->kind != BUF_PLANES && b->f.layout != LAYOUT_NORMAL))
				continue;
			if (du->ports[p].on) {
				if (MHal_VIF_QueryFrames(devu, p, &n) || !n) {
					if (p == 0)
						continue;
					break;
				}
				du->ports[p].ready = n;
			} else {
				failed = true;
			}
			counted++;
		}
	}
	if (expected != counted)
		goto short_of;
	for_each_stitched(g, u) {
		u32 devu = u * GROUP_DEVS + (d->id & 3);
		struct vif_dev *du = &groups[u].devs[d->id & 3];

		for (p = 0; p < PORTS; p++) {
			struct vif_port *port = &du->ports[p];
			struct buf_info *b = p ? b1 : b0;
			struct ring_elem e;
			u64 delta;
			int q;

			memset(&e, 0, sizeof(e));
			if (!b || (!port->ready && port->on)) {
				pr_err("vif: task %d port %d no frame ready (%d)\n", task[T_CHN], p, port->ready);
				continue;
			}
			q = MHal_VIF_DequeueFrameBuffer(devu, p, &e);
			if (e.error)
				failed = true;
			if (q) {
				pr_err("vif: dev %d port %d no frame dequeued\n", devu, p);
				continue;
			}
			port->ready--;
			if (b != (struct buf_info *)(uintptr_t)e.buf && port->on) {
				pr_err("vif: dev %d port %d frame of another buffer\n", devu, p);
				continue;
			}
			port->frame_id = (u64)e.id_hi << 32 | e.id_lo;
			b->pts = e.pts;
			/* ptsth's window: only a line in the log */
			delta = b->pts - port->last_pts;
			if ((port->pts_max && delta > port->pts_max) || delta < port->pts_min)
				pr_err("vif: dev %d port %d PTS step %llu outside the window\n", d->id, p, delta);
			port->last_pts = b->pts;
			if (b->kind == BUF_FRAME)
				b->f.field = e.field;
			if (b->kind == BUF_PLANES) {
				b->m.p[plane].id_lo = (u32)port->frame_id;
				b->m.p[plane].id_hi = port->frame_id >> 32;
				plane = (plane + 1) & 0xff;
			} else {
				b->side_lo = (u32)d->ports[p].frame_id;
				b->side_hi = (d->ports[p].frame_id >> 32) | 0x10000000;
			}
			taken++;
		}
	}
	if (counted != taken)
		goto short_of;
	if (!d->on)
		failed = true;
	if (failed) {
		r = 3;
		d->n_drop++;
		goto out;
	}
	for (p = 0; p < PORTS; p++)
		if (task[T_OUT_BUF(p)])
			count_frame(&d->ports[p], d->id, p);
	frame_dump(d, task);
	r = 1;
	goto out;
short_of:
	if (counted <= taken && expected <= counted) {
		pr_err("vif: dev %d %d planes, frames %d of %d, %d taken\n", d->id, g->planes, counted, expected, taken);
		r = 3;
		d->n_drop++;
	} else {
		r = 0;
	}
out:
	up_read(&d->lock);
	return r;
}

/* the source side of the pass table (engine §2.3) */
const struct pass vif_pass = {
	.out_enqueue = out_enqueue,
	.out_barrier = out_barrier,
	.out_check = out_check,
	.out_dequeue = out_dequeue,
	.out_poll = out_poll,
	.out_caps = out_caps,
	.bind_in = no_input,
	.unbind_in_after = no_input_unbind,
	.bind_out = bind_out,
	.unbind_out_after = unbind_out,
};
