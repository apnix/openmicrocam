// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_isp: the frames — mi_sys's callbacks for the device's tasks (spec §4.7–§4.9, §4.11; engine §4, §7), the
 * binds (spec §1.5, §4.4) and the interrupt (spec §4.5).
 *
 * A task is one input frame and up to one buffer per output port. Pre-process works out the input's area and each
 * port's crop, and asks mi_sys for the buffers; enqueue gives each mhal instance the input when it changed and then the
 * frame's buffers (Process). In realtime the ISP programs itself from its own interrupts, so a task carries nothing
 * into the CMDQ: mi_sys follows the CMDQ tag, and the interrupt notes which tags ended a frame for the checks.
 */
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/math64.h>
#include <linux/interrupt.h>
#include <linux/wait.h>
#include <linux/bitops.h>
#include "isp.h"

/* the picture a task brings, the same whatever buffer it comes in: where it lies, its area and kind, its sideband */
struct input {
	u64 pa[3];
	u32 stride[3];
	struct u_rect crop;	/* x, y and the size of the picture in it */
	u32 fmt, compress, layout;
	u32 side_lo, side_hi;
	u64 pts;
};

static struct isp_chn *task_chn(void *usr, u32 *task)
{
	return usr && task[T_CHN] < CHNS ? dev.chn[task[T_CHN]] : NULL;
}

/* the VIF channel + 1 a realtime input names in its sideband */
static u32 wdma_of(u32 side_hi)
{
	return ((side_hi >> 24) & 0xf) + 1;
}

/* a plain frame: an HDR frame written into DRAM holds both exposures, one above the other */
static void frame_input(struct buf_info *b, bool hdr, struct input *in)
{
	memcpy(in->pa, b->pa, sizeof(in->pa));
	memcpy(in->stride, b->stride, sizeof(in->stride));
	in->crop = (struct u_rect){ b->crop_x, b->crop_y, b->crop_w, b->crop_h };
	if (hdr && b->layout == LAYOUT_NORMAL)
		in->crop.h >>= 1;
	in->layout = b->layout;
	in->fmt = b->fmt;
	in->compress = b->compress;
	in->side_lo = b->side_lo;
	in->side_hi = b->side_hi & ~0x10000000;
}

/* a stitched frame, by its first part: the parts lie in DRAM */
static void part_input(struct buf_part *p, bool hdr, struct input *in)
{
	in->pa[0] = p->pa[0];
	in->pa[1] = p->pa[1];
	in->stride[0] = p->stride;
	in->stride[1] = p->stride1;
	in->crop = (struct u_rect){ 0, 0, p->w, hdr ? p->h >> 1 : p->h };
	in->layout = LAYOUT_NORMAL;
	in->fmt = p->fmt;
	in->compress = p->compress;
	in->side_lo = p->side_lo;
	in->side_hi = p->side_hi;
}

/* the task's input; 3 when it is no frame, or brings other than one part for each of the channel's instances */
static int read_input(struct isp_chn *c, u32 *task, struct input *in)
{
	struct buf_info *b = (struct buf_info *)task[T_IN_BUF];
	u32 parts = b->kind == BUF_PARTS ? PARTS_COUNT(b) : 1;

	if (b->kind != BUF_FRAME && b->kind != BUF_PARTS) {
		pr_err("isp: chn %d input kind %d\n", c->id, b->kind);
		return 3;
	}
	if (parts != c->insts) {
		pr_err("isp: chn %d: %d parts for %d instances\n", c->id, parts, c->insts);
		return 3;
	}
	memset(in, 0, sizeof(*in));
	in->pts = b->pts;
	if (b->kind == BUF_PARTS)
		part_input(PART(b, 0), c->now.hdr, in);
	else
		frame_input(b, c->now.hdr, in);
	return 0;
}

/* an area kept inside a size: a side with nothing takes the whole, a side that spills over starts at 0 and takes the
 * whole */
static void fit(struct u_rect *r, u16 w, u16 h)
{
	if (!r->w || !r->h) {
		*r = (struct u_rect){ 0, 0, w, h };
		return;
	}
	if (r->x + r->w > w) {
		pr_err("isp: crop %d+%d wider than %d\n", r->x, r->w, w);
		r->x = 0;
		r->w = w;
	}
	if (r->y + r->h > h) {
		pr_err("isp: crop %d+%d higher than %d\n", r->y, r->h, h);
		r->y = 0;
		r->h = h;
	}
}

static u32 even(u32 v) { return v & ~1u; }
static u32 even_up(u32 v) { return (v + 1) & ~1u; }

/* ---- pre-process: the input's area, each port's crop, the buffers asked for ---- */

/* the window of the zoom table's entry for this frame, and the next entry (spec §4.8); a sensor change on the way
 * stops the channel until the output that switches it (§4.11) */
static void zoom_step(struct isp_chn *c, u32 *task)
{
	struct zoom_entry *z = c->zoom;
	u32 pad = c->attr.sensors & 0x7f ? __ffs(c->attr.sensors & 0x7f) + 1 : 8;
	u32 cur = c->zoom_cur, prev, next, sid = 0;

	if (c->zoom_begin) {
		prev = c->zoom_set.from;
		MHal_SNR_GetSwitchSensorId(pad, &sid);
		if (z[prev].sensor != sid) {
			c->started = false;
			c->zoom_state = ZOOM_SWITCH;
		}
		c->zoom_begin = false;
	} else {
		prev = c->zoom_next;
	}
	next = prev;
	if (c->zoom_state != ZOOM_SWITCH) {
		if (c->zoom_dir == ZOOM_UP && max(cur, prev) < c->zoom_set.to)
			next = prev + 1;
		else if (c->zoom_dir == ZOOM_DOWN && min(cur, prev) > c->zoom_set.to)
			next = prev - 1;
		else if (c->zoom_dir == ZOOM_HOLD)
			next = c->zoom_set.from;
		cur = prev;
		if (prev < c->zoom_n) {
			c->window = (struct u_rect){ z[prev].x, z[prev].y, z[prev].w, z[prev].h };
			c->started = true;
			if (z[next].sensor != z[prev].sensor)
				c->zoom_state = ZOOM_SWITCH;
		} else {
			pr_err("isp: chn %d zoom entry %d of %d\n", c->id, prev, c->zoom_n);
		}
	}
	if (c->zoom_state == ZOOM_SWITCH) {
		c->switch_at = (u16)task[T_IN_TAG];
		c->started = false;
	}
	c->zoom_next = next;
	c->zoom_cur = cur;
}

static void port_conf(struct buf_conf *b, u8 *want, u8 *same, struct isp_port *p, u64 pts, u16 h)
{
	b->kind = BUF_FRAME;
	b->pts = pts;
	b->scan = 0;
	b->fmt = p->set.fmt;
	b->w = p->set.crop.w;
	b->h = h;
	*same = 0;
	*want = 1;
}

static int pre(void *cmdq, u32 *task, u8 *block, void *usr)
{
	struct pre_meta *m = (struct pre_meta *)block;
	struct isp_chn *c;
	struct isp_port *p;
	struct input in;
	u32 w, h, i, code;
	bool changed = false, any = false;
	int r = 2;

	BUG_ON(!block || !task);
	if (!usr)
		return E_NULL;
	if (task[T_CHN] >= CHNS)
		return 2;
	down_read(&chn_locks[task[T_CHN]]);
	c = task_chn(usr, task);
	if (!c)
		goto out;
	c->n_pre++;
	if (task[T_VALID] != 1 || !task[T_IN_BUF] || !c->started) {
		if (c->dbg & DBG_FLOW)
			pr_info("isp: chn %d task without a frame\n", c->id);
		goto drop;
	}
	if (c->clear_q)
		goto drop;
	if (atomic_read(&c->in_flight) > dev.depth) {
		r = 1;
		goto out;
	}
	c->now = c->set;
	if (read_input(c, task, &in))
		goto drop;
	if (in.fmt && in.fmt != F_UYVY && !is_bayer(in.fmt))
		pr_err("isp: chn %d input format %d\n", c->id, in.fmt);
	if (in.layout == LAYOUT_NORMAL) {
		in.crop.x = even_up(in.crop.x);
		in.crop.y = even_up(in.crop.y);
		in.crop.w = even(in.crop.w);
		in.crop.h = even(in.crop.h);
	}
	/* a YUV input is neither flipped nor rotated */
	if ((c->now.flip || c->now.rot) && !is_bayer(in.fmt))
		goto drop;
	if (c->user_crop_on && in.layout == LAYOUT_NORMAL) {
		c->crop = (struct u_rect){ even_up(c->user_crop.x), even_up(c->user_crop.y), even(c->user_crop.w),
					   even(c->user_crop.h) };
		fit(&c->crop, in.crop.w, in.crop.h);
	} else {
		c->crop = in.crop;
	}
	/* the 3DNR engine cannot take a width whose last byte is 0xf8..0xff */
	if (c->now.nr3d && (c->crop.w & 0xf8) == 0xf8) {
		if (c->dbg & DBG_FLOW)
			pr_info("isp: chn %d width %d for 3DNR\n", c->id, c->crop.w);
		c->crop.w = (c->crop.w & ~7) - 2;
	}
	w = c->crop.w;
	h = c->crop.h;
	if (c->now.rot == 1 || c->now.rot == 3)
		swap(w, h);
	c->user_crop = c->crop;
	for (i = 0, p = c->ports; i < PORTS; i++, p++) {
		if (!p->on)
			continue;
		if (i == 0) {
			p->set.crop = (struct u_rect){ 0, 0, w, h };
			p->set.fmt = F_YUYV;
			port_conf(&m->conf[i], &m->want[i], &m->same[i], p, in.pts, h);
		} else if (i == 1) {
			if (!p->crop_on || !p->set.crop.w || !p->set.crop.h)
				p->set.crop = (struct u_rect){ 0, 0, even(w), h };
			fit(&p->set.crop, w, h);
			port_conf(&m->conf[i], &m->want[i], &m->same[i], p, in.pts, c->insts * p->set.crop.h);
		} else {
			p->set.crop = (struct u_rect){ 0, 0, w / 2, h / 2 };
			p->set.fmt = F_NV12;
			port_conf(&m->conf[i], &m->want[i], &m->same[i], p, in.pts, c->insts * (h / 2));
		}
		any = true;
	}
	code = rotation_code(&c->now);
	if (c->crop.w != c->in.w || c->crop.h != c->in.h)
		changed = true;
	if (c->in_fmt != in.fmt) {
		changed = true;
		c->in_fmt = in.fmt;
	}
	if (code != c->in.rot || c->now.hdr != c->in.hdr || c->now.nr3d != c->in.nr3d ||
	    changed || wdma_of(in.side_hi) != c->in.wdma || (in.compress == COMPRESS_FBC) != c->in.fbc) {
		/* the input changes only between frames */
		if (atomic_read(&c->in_flight)) {
			if (c->dbg & DBG_FLOW)
				pr_info("isp: chn %d input changes with tasks in flight\n", c->id);
			goto drop;
		}
		c->reconfig = true;
	}
	if (!any)
		goto drop;
	r = 0;
	if (c->src_bind.type == BIND_FRAME && c->fill_in) {
		struct buf_info *b = (struct buf_info *)task[T_IN_BUF];
		void *va = mi_sys_Vmap(b->pa[0], b->size / 2, 0);

		if (va) {
			memset(va, 0xaa, b->size / 2);
			mi_sys_UnVmap(va);
		}
	}
	if (c->zoom && c->zoom_n && c->zoom_state == ZOOM_RUN)
		zoom_step(c, task);
	goto out;
drop:
	c->n_drop++;
out:
	up_read(&chn_locks[task[T_CHN]]);
	return r;
}

/* each output buffer: dropped while the frame number is below the skip mark, and the zoom window in its sideband */
static int meta(void *cmdq, u32 *in, u32 *out, void *usr)
{
	static const u32 layouts[PORTS] = { LAYOUT_REALTIME, LAYOUT_NORMAL, LAYOUT_NORMAL };
	struct isp_chn *c;
	struct buf_info *b;
	u32 i;
	int r = 2;

	if (!usr || in[T_CHN] >= CHNS)
		return 2;
	down_read(&chn_locks[in[T_CHN]]);
	c = task_chn(usr, in);
	if (!c)
		goto out;
	for (i = 0; i < PORTS; i++) {
		b = (struct buf_info *)out[T_OUT_BUF(i)];
		if (b && b->layout != layouts[i]) {
			pr_err("isp: chn %d port %d buffer layout %d\n", c->id, i, b->layout);
			c->n_drop++;
			goto out;
		}
	}
	for (i = 0; i < PORTS; i++) {
		b = (struct buf_info *)out[T_OUT_BUF(i)];
		if (!b)
			continue;
		b->drop = c->frames < c->skip_until;
		if (c->zoom && c->zoom_n && c->zoom_state == ZOOM_RUN) {
			b->side_lo = (c->window.y & 0xfff) << 13 | (c->window.x & 0x1fff) | (u32)c->window.w << 25;
			b->side_hi = (b->fmt & 0xff) << 18 | (c->window.w & 0x1fff) >> 7 | (c->window.h & 0xfff) << 6 |
				     0x30000000;
		}
	}
	r = 0;
out:
	up_read(&chn_locks[in[T_CHN]]);
	return r;
}

/* ---- enqueue: the input to mhal when it changed, then the frame's buffers ---- */

/* an MI pixel format as mhal's code and precision; false for one the ISP cannot read */
static bool mhal_format(u32 fmt, u32 *code, u32 *bits)
{
	if (fmt == F_YUYV || fmt == F_NV12 || fmt == F_UYVY || fmt == F_YVYU || fmt == F_VYUY) {
		*code = fmt;
		*bits = 4;
		return true;
	}
	if (fmt >= F_BAYER) {
		*code = MHAL_BAYER + (fmt - F_BAYER) % BAYER_ORDERS;
		*bits = (fmt - F_BAYER) / BAYER_ORDERS;
		if (*bits <= 4)
			return true;
		*bits = MHAL_BITS_BAD;
		return false;
	}
	*code = MHAL_FMT_NONE;
	*bits = MHAL_BITS_BAD;
	return false;
}

static int configure(struct isp_chn *c, u32 i, struct input *in, u32 *task, bool not_scl, u32 *next_sensor)
{
	struct buf_info *b = (struct buf_info *)task[T_IN_BUF];
	u32 wdma = c->src.mod == MOD_VIF ? wdma_of(in->side_hi) : 0;
	unsigned long mask = c->attr.sensors & 0xff, s;

	c->in.rot = rotation_code(&c->now);
	MHalVpeIspRotationConfig(c->inst[i], &c->in.rot);
	c->in.fbc = in->compress == COMPRESS_FBC;
	if (b->kind == BUF_PARTS)
		wdma = c->src.mod == MOD_VIF ? wdma_of(PART(b, i)->side_hi) : 0;
	if (!mhal_format(in->fmt, &c->in.fmt, &c->in.bits))
		pr_err("isp: chn %d input format %d not supported\n", c->id, in->fmt);
	c->in.w = c->crop.w;
	c->in.h = c->crop.h;
	c->in.wdma = wdma;
	c->in.not_scl = not_scl;
	c->in.hdr = c->now.hdr;
	c->in.nr3d = c->now.nr3d;
	c->in.rsv = 0;
	if (c->insts > 1 && !c->in.pass)
		c->in.pass = ++dev.passes;
	c->in.field = c->attr.last;
	if (dev.passes > 4)
		return 3;
	/* the instance's sensor: the next one of the mask */
	if (*next_sensor < 8) {
		s = find_next_bit(&mask, 8, *next_sensor);
		c->in.sensor = s < 8 ? s + 1 : 0;
		*next_sensor = s < 8 ? s + 1 : 8;
	}
	if (c->src_bind.type == BIND_FRAME) {
		if (c->in_fmt == F_YUYV || c->in_fmt == F_NV12 || c->in_fmt == F_UYVY || c->in_fmt == F_YVYU ||
		    c->in_fmt == F_VYUY)
			c->in.input = IN_YUV;
		else if (c->in_fmt > F_BAYER && c->in_fmt < F_BAYER_END - 1)
			c->in.input = IN_BAYER;
		else
			pr_err("isp: chn %d frame input format %d\n", c->id, c->in_fmt);
	} else if (c->src_bind.type == BIND_REALTIME) {
		c->in.input = IN_REALTIME;
	} else {
		pr_err("isp: chn %d input bind %d\n", c->id, c->src_bind.type);
	}
	if (MHalVpeIspInputConfig(c->inst[i], &c->in) != 1) {
		pr_err("isp: chn %d instance %d input refused\n", c->id, i);
		return 3;
	}
	c->in.wdma = wdma_of(in->side_hi);
	return 0;
}

/* the part of port 1's buffer instance `i` writes: each instance a band of the picture */
static void port1_dma(struct mhal_dma *m, struct isp_chn *c, struct buf_info *b, u32 i, u64 side)
{
	struct isp_port *p = &c->ports[1];
	u32 pitch = b->stride[0] & 0xffff, h = b->h / c->insts, y = 0, uv = 0;

	switch (b->fmt) {
	case F_NV12:
		y = i * pitch * h;
		uv = i * pitch * (h / 2);
		break;
	case F_SP422:
		y = uv = i * pitch * h;
		break;
	case F_YUYV:
		y = i * pitch * h;
		break;
	}
	m->on = 1;
	m->fmt = p->set.fmt;
	m->crop_on = 1;
	m->x = p->set.crop.x;
	m->y = p->set.crop.y;
	m->w = p->set.crop.w;
	m->h = p->set.crop.h;
	memcpy(m->pitch, b->stride, sizeof(m->pitch));
	m->pa[0] = b->pa[0] + y;
	m->pa[1] = b->pa[1] + uv;
	m->pa[2] = b->pa[2];
	m->meta = side;
	p->stride = b->stride[0];
}

static void port2_dma(struct mhal_dma *m, struct isp_chn *c, struct buf_info *b)
{
	m->on = 1;
	memcpy(m->pitch, b->stride, sizeof(m->pitch));
	memcpy(m->pa, b->pa, sizeof(m->pa));
	c->ports[2].stride = b->stride[0];
}

static int process(void *cmdq, struct isp_chn *c, struct input *in, u32 *task, u32 *out)
{
	struct buf_info *b = (struct buf_info *)task[T_IN_BUF], *ob;
	struct mhal_desc desc;
	struct cmdq *q = cmdq;
	u64 pts, side, t0;
	u32 i, k;

	for (i = 0; i < c->insts; i++) {
		if (i == PARTS_MAX)
			return 3;
		t0 = now_us();
		memset(&desc, 0, sizeof(desc));
		side = (u64)in->side_hi << 32 | in->side_lo;
		if (b->kind == BUF_PARTS)
			side = (u64)PART(b, i)->side_hi << 32 | PART(b, i)->side_lo;
		pts = 0;
		for (k = 0; k < out[T_VALID]; k++) {
			ob = (struct buf_info *)out[T_OUT_BUF(k)];
			if (ob) {
				pts = ob->pts == ~0ull ? dev.pts : ob->pts;
				break;
			}
		}
		if (c->dbg & DBG_TIME)
			pr_info("isp: chn %d pts %llu\n", c->id, pts);
		MHalVpeIspNextFramePTS(c->inst[i], cmdq, &pts);
		if (b->kind == BUF_PARTS) {
			desc.pa[0] = PART(b, i)->pa[0];
			desc.pa[1] = PART(b, i)->pa[1];
		} else {
			memcpy(desc.pa, in->pa, sizeof(desc.pa));
		}
		memcpy(desc.pitch, in->stride, sizeof(desc.pitch));
		desc.meta = side;
		if (out[T_OUT_BUF(1)])
			port1_dma(&desc.dma[0], c, (struct buf_info *)out[T_OUT_BUF(1)], i, side);
		if (out[T_OUT_BUF(2)])
			port2_dma(&desc.dma[1], c, (struct buf_info *)out[T_OUT_BUF(2)]);
		if (q && q->room(q, 0) < CMDQ_ROOM)
			return 3;
		if (MHalVpeIspProcess(c->inst[i], cmdq, &desc) != 1)
			return 3;
		c->process_max = max(c->process_max, now_us() - t0);
	}
	return 0;
}

/* protectport: an MIU write window over a port's buffer from its frame's enqueue to the frame's
 * end, only the named clients let write; one window at a time, in the block the vendor's module took for its windows.
 * The MIU driver takes physical ranges only: a buffer in mi_sys's MMU heap gets no window, and each refusal is logged */
#define GUARD_BLOCK	3

static void port_window(struct isp_chn *c, u32 port, struct buf_info *b, bool on)
{
	struct isp_port *p = &c->ports[port];
	char clients[sizeof(p->clients)];
	u32 start = (u32)mi_sys_Miu2Cpu_BusAddr(b->pa[0]);
	int r;

	if (!on && p->guarded != start)
		return;
	strscpy(clients, p->clients, sizeof(clients));	/* mi_sys cuts up the list it reads */
	r = mi_sys_SetMiuProtect(0, GUARD_BLOCK, clients, start, start + b->size, on);
	if (r)
		pr_err("isp: chn %d port %d window %x %s: %d\n", c->id, port, start, on ? "not set" : "not cleared", r);
	p->guarded = on && !r ? start : 0;
}

static int enqueue(void *cmdq, u32 *task, u32 *out, void *usr)
{
	struct buf_info *b;
	struct isp_chn *c;
	struct input in;
	bool not_scl, not_scl_new, has01;
	u32 i, sensor = 0;
	int r = 3;

	BUG_ON(!task);
	if (!usr || task[T_CHN] >= CHNS)
		return 3;
	down_read(&chn_locks[task[T_CHN]]);
	c = task_chn(usr, task);
	if (!c)
		goto out;
	c->n_enq++;
	if (!c->src_bind.type)
		c->src_bind.type = BIND_FRAME;
	if (task[T_VALID] != 1 || !task[T_IN_BUF]) {
		pr_err("isp: chn %d enqueue without a frame\n", c->id);
		goto drop;
	}
	if (!out) {
		c->n_enq_no_out++;
		goto drop;
	}
	if (read_input(c, task, &in)) {
		r = 2;
		goto out;
	}
	if (!cmdq)
		out[T_COUNT] = dev.dones;
	dev.cmdq_now = cmdq;
	not_scl = c->ports[0].peer.mod != MOD_SCL;
	not_scl_new = c->not_scl != not_scl;
	/* a changed input goes to every instance of the channel */
	for (i = 0; i < c->insts; i++) {
		if (c->reconfig && configure(c, i, &in, task, not_scl, &sensor))
			goto drop;
		if (not_scl_new && MHalVpeIspConfigAckTie1(c->inst[i], not_scl) != 1)
			goto drop;
	}
	c->reconfig = false;
	c->not_scl = not_scl;
	has01 = false;
	for (i = 0; i < PORTS; i++) {
		if (out[T_OUT_BUF(i)]) {
			c->ports[i].got++;
			has01 |= i < 2;
		} else if (c->ports[i].on) {
			c->ports[i].missed++;
		}
	}
	/* port 2 only comes with port 0 or 1 */
	if (!has01 && (c->ports[2].on || !out[T_OUT_BUF(2)])) {
		if (c->dbg & DBG_FLOW)
			pr_info("isp: chn %d enqueue without a buffer to write\n", c->id);
		goto drop;
	}
	if (c->insts && process(cmdq, c, &in, task, out))
		goto drop;
	for (i = 1; i < PORTS; i++)
		if (c->ports[i].protect && out[T_OUT_BUF(i)])
			port_window(c, i, (struct buf_info *)out[T_OUT_BUF(i)], true);
	b = (struct buf_info *)task[T_IN_BUF];
	if (b->kind == BUF_FRAME && b->layout == LAYOUT_REALTIME)
		mi_sys_SetInputPortSidebandMsg(dev.sys, task[T_CHN], 0, 0, 0x8000000000000001ull);
	atomic_inc(&c->in_flight);
	r = 0;
	goto out;
drop:
	c->n_drop++;
out:
	up_read(&chn_locks[task[T_CHN]]);
	return r;
}

/* without a CMDQ the worker waits here for the frame's end */
static int in_barrier(void *cmdq, u32 *task, u32 zero, void *usr)
{
	struct isp_chn *c;
	u32 count;

	if (!usr || task[T_CHN] >= CHNS)
		return 3;
	down_read(&chn_locks[task[T_CHN]]);
	c = task_chn(usr, task);
	if (!c) {
		up_read(&chn_locks[task[T_CHN]]);
		return 3;
	}
	c->n_barrier++;
	count = task[T_COUNT];
	if (!cmdq && count == dev.dones &&
	    !wait_event_timeout(dev.done, count != dev.dones, 200) && (c->dbg & DBG_CHECK))
		pr_info("isp: chn %d no frame end\n", c->id);
	up_read(&chn_locks[task[T_CHN]]);
	return 0;
}

static bool tag_passed(void *cmdq, u16 tag)
{
	struct cmdq *q = cmdq;
	u16 hw = 0;

	q->read_tag(q, &hw);
	return (u16)(hw - tag) < 0x8000;
}

static int in_check(void *cmdq, u32 *task, u32 ms, void *usr)
{
	struct isp_chn *c;
	int r = 3;

	BUG_ON(!task);
	if (!usr || task[T_CHN] >= CHNS)
		return 3;
	down_read(&chn_locks[task[T_CHN]]);
	c = task_chn(usr, task);
	if (c) {
		c->n_in_check++;
		if (!cmdq)
			r = task[T_COUNT] < dev.dones;
		else
			r = tag_passed(cmdq, (u16)task[T_IN_TAG]);
		if (c->send_one && r)
			r = 2;
	}
	up_read(&chn_locks[task[T_CHN]]);
	return r;
}

static void dump_buffers(struct isp_chn *c, u32 *out)
{
	struct buf_info *b;
	struct isp_port *p;
	char name[0x80];
	bool dumped = false;
	u32 i;

	for (i = 0, p = c->ports; i < PORTS; i++, p++) {
		b = (struct buf_info *)out[T_OUT_BUF(i)];
		if (!b || !b->pa[0] || b->layout != LAYOUT_NORMAL)
			continue;
		if (c->dump_changed_only && p->dumped_w == b->w && p->dumped_h == b->h)
			continue;
		if (c->dump_port != i && c->dump_port != DUMP_ALL)
			continue;
		p->dumped_w = b->w;
		p->dumped_h = b->h;
		snprintf(name, sizeof(name), "%s/isp_outport%d_%dx%d_pixel%d_fence%d_%llu.yuv", c->dump_path, i,
			 b->stride[0], b->h, b->fmt, (u16)out[T_OUT_TAG], now_us());
		dump_task_buf(b->pa[0], b->size, name);
		dumped = true;
	}
	if (dumped && --c->dump_left == 0) {
		c->dump_changed_only = false;
		c->dump_port = DUMP_ALL;
	}
}

/* the zoom table's sensor change, at the output of the frame it waited for (spec §4.11) */
static void switch_sensor(struct isp_chn *c)
{
	u32 m = c->attr.sensors, pad = m & 1 ? 1 : m & 2 ? 2 : m & 4 ? 3 : 4;

	if (c->src.mod == MOD_VIF) {
		MHal_VIF_InputMask(c->src.dev, 1);
		MHal_SNR_SwitchSensor(pad, c->zoom[c->zoom_next].sensor);
		MHal_VIF_InputMask(c->src.dev, 0);
	} else {
		pr_err("isp: chn %d sensor switch without VIF\n", c->id);
	}
	c->zoom_state = ZOOM_RUN;
	c->started = true;
}

/* a buffer the frame wrote in another shape than its port has now is not delivered */
static void shapes(struct isp_chn *c, u32 *out)
{
	struct buf_info *b;
	struct isp_port *p;
	u32 i, h;

	for (i = 0, p = c->ports; i < PORTS; i++, p++) {
		b = (struct buf_info *)out[T_OUT_BUF(i)];
		if (!b || b->layout != LAYOUT_NORMAL)
			continue;
		h = i == 1 ? c->insts * p->set.crop.h : p->set.crop.h;
		if (!p->on || b->w != p->set.crop.w || b->h != h || b->fmt != p->set.fmt) {
			pr_err("isp: chn %d port %d buffer %dx%d %d, port %dx%d %d\n", c->id, i, b->w, b->h, b->fmt,
			       p->set.crop.w, h, p->set.fmt);
			TB(out, T_OUT_SKIP + i) = 1;
		}
	}
}

/* the frame of an output task ended with a tag the interrupt read: it was cut short */
static bool tag_seen(u16 tag)
{
	bool seen = false;
	u32 i;

	for (i = 0; i < TAG_SLOTS; i++) {
		if (!dev.tag[i].on)
			continue;
		if (tag == dev.tag[i].tag || tag == (u16)(dev.tag[i].tag + 1)) {
			dev.tag[i].on = false;
			seen = true;
		} else if (dev.tag[i].tag < tag) {
			pr_err("isp: stale tag %d before %d\n", dev.tag[i].tag, tag);
			dev.tag[i].on = false;
			dev.tag[i].tag = 0;
		}
	}
	return seen;
}

static int out_check(void *cmdq, u32 *out, u32 ms, void *usr)
{
	struct isp_chn *c;
	bool cut, ended;
	u32 i;
	int r = 3;

	BUG_ON(!out);
	if (!usr || out[T_CHN] >= CHNS)
		return 3;
	down_read(&chn_locks[out[T_CHN]]);
	c = task_chn(usr, out);
	if (!c)
		goto out;
	c->n_out_check++;
	cut = cmdq ? tag_seen((u16)out[T_OUT_TAG]) : (dev.last & IRQ_TAG) != 0;
	if (c->frames < c->skip_until || !c->started)
		cut = true;
	ended = cmdq ? tag_passed(cmdq, (u16)out[T_OUT_TAG]) : out[T_COUNT] < dev.dones;
	if (!ended) {
		r = 0;
		goto out;
	}
	for (i = 1; i < PORTS; i++)
		if (out[T_OUT_BUF(i)])
			port_window(c, i, (struct buf_info *)out[T_OUT_BUF(i)], false);
	if (cut) {
		c->n_drop++;
		if (c->dbg & DBG_CHECK)
			pr_info("isp: chn %d output %d dropped\n", c->id, (u16)out[T_OUT_TAG]);
		r = 3;
	} else {
		if (c->dump_left)
			dump_buffers(c, out);
		if (c->zoom_state == ZOOM_SWITCH && c->switch_at <= (u16)out[T_OUT_TAG])
			switch_sensor(c);
		shapes(c, out);
		r = 1;
	}
	c->frames++;
out:
	up_read(&chn_locks[out[T_CHN]]);
	return r;
}

static void dump_input(struct isp_chn *c, u32 *task)
{
	struct buf_info *b = (struct buf_info *)task[T_IN_BUF];
	char name[0x80];
	u32 n, i;

	if (!b)
		goto done;
	n = b->kind == BUF_FRAME ? 1 : b->kind == BUF_PARTS ? PARTS_COUNT(b) : 0;
	for (i = 0; i < n && i < PARTS_MAX; i++) {
		u64 pa = b->kind == BUF_FRAME ? b->pa[0] : PART(b, i)->pa[0];
		u32 size = b->kind == BUF_FRAME ? b->size : PART(b, i)->size;
		u32 stride = b->kind == BUF_FRAME ? b->stride[0] : PART(b, i)->stride;
		u32 fmt = b->kind == BUF_FRAME ? b->fmt : PART(b, i)->fmt;
		u16 h = b->kind == BUF_FRAME ? b->h : PART(b, i)->h;

		snprintf(name, sizeof(name), "%s/isp_inport%dPlane%d_%dx%d_pixel%d_fence%d_%llu.yuv", c->dump_path, 0,
			 i, stride, h, fmt, (u16)task[T_IN_TAG], now_us());
		dump_task_buf(pa, size, name);
	}
done:
	c->dump_left--;
}

static int in_dequeue(void *cmdq, u32 *task, void *usr)
{
	struct isp_chn *c;

	BUG_ON(!task);
	if (!usr || task[T_CHN] >= CHNS)
		return 3;
	down_read(&chn_locks[task[T_CHN]]);
	c = task_chn(usr, task);
	if (c && c->src_bind.type == BIND_FRAME && c->dump_left)
		dump_input(c, task);
	up_read(&chn_locks[task[T_CHN]]);
	return c ? 1 : 3;
}

static void rate_step(struct isp_chn *c, struct isp_port *p)
{
	struct fps *f = &p->rate;
	u64 now = now_us(), span, x;

	if (++p->frames == 1)
		mi_sys_RecodeTimeStamp(__LINE__, "Isp_FirstFrameDone");
	f->n++;
	f->last = now;
	span = now - f->since;
	if (span <= 1000000)
		return;
	f->since = now;
	x = div64_u64((u64)f->n * 1000000 * 100, span);
	f->whole = (u8)div64_u64(x, 100);
	f->hundredths = (u8)(x - f->whole * 100);
	f->n = 0;
	if (f->whole * 1000 + f->hundredths < p->fps_min * 1000 + p->fps_min_hundredths)
		pr_err("isp: chn %d port %d at %d.%02d fps\n", c->id, (int)(p - c->ports), f->whole, f->hundredths);
}

static int out_dequeue(void *cmdq, u32 *out, void *usr)
{
	struct isp_chn *c;
	struct isp_port *p;
	struct buf_info *b;
	u64 gap;
	u32 i;
	int r = 3;

	BUG_ON(!out);
	if (!usr || out[T_CHN] >= CHNS)
		return 3;
	down_read(&chn_locks[out[T_CHN]]);
	c = task_chn(usr, out);
	if (!c)
		goto out;
	if (!atomic_read(&c->in_flight)) {
		pr_err("isp: chn %d output without a task in flight\n", c->id);
		goto out;
	}
	c->n_deq++;
	for (i = 0, p = c->ports; i < PORTS; i++, p++)
		if (out[T_OUT_BUF(i)])
			rate_step(c, p);
	if (atomic_dec_return(&c->in_flight) == 0)
		c->n_idle++;
	for (i = 0, p = c->ports; i < PORTS; i++, p++) {
		b = (struct buf_info *)out[T_OUT_BUF(i)];
		if (!b || b->pts != ~0ull)
			continue;
		b->pts = dev.pts;
		gap = b->pts - p->last_pts;
		if ((p->pts_max && gap > p->pts_max) || gap < p->pts_min)
			pr_err("isp: chn %d port %d pts gap %llu\n", c->id, i, gap);
		p->last_pts = b->pts;
	}
	r = 1;
out:
	up_read(&chn_locks[out[T_CHN]]);
	return r;
}

/* ---- the CMDQ, the binds and the pass ---- */

static u8 reject_cmdq(void *pass, u32 id, u32 *size, void *usr)
{
	*size = max_chns * 0x154c0 + 0x16400;
	return 0;
}

static int in_caps(void *mdev, u32 *self, u32 *peer, u32 *caps, void *usr)
{
	BUG_ON(!caps);
	caps[3] = peer[0] == MOD_VIF && peer[4] == 0 ? BIND_FRAME | BIND_REALTIME : BIND_FRAME;
	return 0;
}

static int out_caps(void *mdev, u32 *self, u32 *peer, u32 *caps, void *usr)
{
	BUG_ON(!caps);
	caps[3] = self[4] == 0 ? BIND_REALTIME : BIND_FRAME;
	return 0;
}

/* the channel and port a bind names on our side, when they exist */
static struct isp_chn *bound_chn(u32 *self)
{
	return !self[1] && dev.created ? chn_of(self[2]) : NULL;
}

static int bind_in(void *mdev, u32 *self, u32 *peer, u32 *attr, void *usr)
{
	struct isp_chn *c = bound_chn(self);

	if (!c || self[4]) {
		pr_err("isp: bind in to chn %d port %d\n", self[2], self[4]);
		return 0;
	}
	/* realtime only from VIF, one at a time */
	if (attr[3] == BIND_REALTIME) {
		if (peer[0] != MOD_VIF || dev.realtime)
			return E_PARAM;
		dev.realtime = true;
	}
	memcpy(&c->src, peer, sizeof(c->src));
	memcpy(&c->src_bind, attr, sizeof(c->src_bind));
	return 0;
}

static int unbind_in(void *mdev, u32 *self, u32 *peer, void *usr)
{
	struct isp_chn *c = bound_chn(self);

	if (!c || self[4])
		return 0;
	dev.realtime = false;
	memset(&c->src, 0, sizeof(c->src));
	memset(&c->src_bind, 0, sizeof(c->src_bind));
	return 0;
}

static int bind_out(void *mdev, u32 *self, u32 *peer, u32 *attr, void *usr)
{
	struct isp_chn *c = bound_chn(self);

	if ((attr[3] == BIND_REALTIME && (self[4] || peer[0] != MOD_SCL)) ||
	    (attr[3] != BIND_REALTIME && attr[3] != BIND_FRAME))
		pr_err("isp: port %d bound to %d as %d\n", self[4], peer[0], attr[3]);
	if (!c || self[4] >= PORTS)
		return 0;
	memcpy(&c->ports[self[4]].peer, peer, sizeof(struct chnport5));
	memcpy(&c->ports[self[4]].bind, attr, sizeof(struct bind_attr));
	return 0;
}

static int unbind_out(void *mdev, u32 *self, u32 *peer, void *usr)
{
	struct isp_chn *c = bound_chn(self);

	if (!c || self[4] >= PORTS)
		return 0;
	memset(&c->ports[self[4]].peer, 0, sizeof(struct chnport5));
	memset(&c->ports[self[4]].bind, 0, sizeof(struct bind_attr));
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

/* a reset of the pass, when use_hw_reset asks for it: each channel's input is closed, on every instance, and given
 * again */
static int reset_pass(void *mdev, u32 pass, void *usr)
{
	struct isp_chn *c;
	u32 n, i;

	if (!use_hw_reset)
		return 0;
	for (n = 0; n < CHNS; n++) {
		c = dev.chn[n];
		if (!c)
			continue;
		for (i = 0; i < c->insts; i++)
			MHalVpeIspInputClose(c->inst[i]);
		c->in.w = c->in.h = 0;
	}
	return 0;
}

const struct pass isp_pass = {
	.in_pre = pre,
	.in_meta = meta,
	.in_enqueue = enqueue,
	.in_barrier = in_barrier,
	.in_check = in_check,
	.in_dequeue = in_dequeue,
	.out_check = out_check,
	.out_dequeue = out_dequeue,
	.reject_cmdq = reject_cmdq,
	.in_caps = in_caps,
	.out_caps = out_caps,
	.bind_in = bind_in,
	.unbind_in_after = unbind_in,
	.bind_out = bind_out,
	.unbind_out_after = unbind_out,
	.in_ports = in_ports,
	.out_ports = out_ports,
	.tasks = 0x80,
	.reset = reset_pass,
};

/* ---- the interrupt (spec §4.5): mhal's whole ISP interrupt decode runs in CheckIrq ---- */

static void callbacks_run(u32 kind)
{
	struct callback *e;

	spin_lock(&dev.cb_lock[kind]);
	list_for_each_entry(e, &dev.cb[kind], link) {
		if (dev.dbg & DBG_FENCE)
			pr_info("isp: callback %p (%x, %x)\n", e->cb.fn, e->cb.a, e->cb.b);
		e->cb.fn(e->cb.a, e->cb.b);
	}
	spin_unlock(&dev.cb_lock[kind]);
}

irqreturn_t isp_isr(int irq, void *data)
{
	struct cmdq *q;
	u32 st, i;
	u16 tag = 0;

	st = MHalVpeIspCheckIrq(0, 1);
	if (!st)
		return IRQ_HANDLED;
	MHalVpeIspClearIrq(0, 1);
	if (st & IRQ_START) {
		dev.starts++;
		callbacks_run(CB_FRAME_START);
	}
	if (st & IRQ_TAG) {
		q = dev.cmdq_now;
		if (q) {
			for (i = 0; i < TAG_SLOTS && dev.tag[i].on; i++)
				;
			if (i < TAG_SLOTS) {
				q->read_tag(q, &tag);
				dev.tag[i].on = true;
				dev.tag[i].tag = tag;
			}
		}
		dev.tags++;
	}
	if (st & (IRQ_IDLE | IRQ_TAG)) {
		dev.last = st;
		dev.dones++;
		callbacks_run(CB_FRAME_DONE);
		if (dev.dbg & DBG_CHECK)
			pr_info("isp: irq done %d, %x\n", dev.dones, st);
		mi_sys_GetCurPts(&dev.pts);
		if (!dev.cmdq_now)
			wake_up(&dev.done);
		mi_sys_NotifyWakeupISREvent(dev.sys, 0);
	}
	return IRQ_HANDLED;
}
