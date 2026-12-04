// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * What an instance writes into the scaler for a frame: its routing, every port's DMA format and sizes (crop,
 * DDA pre-scaler, HVSP scaler), the buffers, the filter tables the scaling needs, the trigger, and the end.
 * The configuration is built again for every frame into the inquire buffer and goes out with it.
 * Specification: mhal-scl-jpe-cmdq.md §3.3, §3.6–§3.11, §3.14.
 */
#include <linux/delay.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/string.h>
#include <linux/math64.h>

#include "scl_inst.h"

/* The inquire buffer, the lists and the handshake and filter-table records are the block's, and the frames of two
 * instances come from two threads: one of them at a time puts its commands together and sends them. */
static DEFINE_MUTEX(frame_lock);

/* debug flags (sysfs func), as the scaler starts */
u8 scl_func[F_COUNT] = { 1, 1, 1, 0, 0, 1, 1, 2, 1, 2, 1, 0, 0, 0 };

/* Per pipe (§3.10): the CMDQ-idle flag (bit 0), the frame counters at start and done, the trigger and
 * active-port records, the blanking flag (bit 1), the frame count the CPU writes for a realtime pipe, the read
 * DMA's start, the CMDQ-trigger interrupt group and its bit, the trigger-bus event of the done. A register 0 is
 * one the pipe has none of; the special pipes 5 and 6 have no trigger record and the scaler writes it at 0. */
struct pipe_regs {
	u32 idle;
	u32 cnt_start, cnt_done;
	u32 trig, active;
	u32 blank;
	u32 cpu_cnt;
	u32 start;
	u16 group_bit;
	u8 group;
	u8 event;
	u8 cnt_step;
	bool realtime;
};

static const struct pipe_regs pipe_tab[] = {
	[PIPE_ISP]   = { R(HVSP(0), 0x58), R(HVSP(0), 0x5a), R(HVSP(0), 0x5b), R(HVSP(1), 0x59), R(HVSP(1), 0x58),
			 R(HVSP(0), 0x59), R(HVSP(2), 0x58), 0, 0x0100, 0, 35, 1, true },
	[PIPE_RDMA0] = { R(CROP(0), 0x61), R(HVSP(5), 0x58), R(HVSP(5), 0x59), R(HVSP(1), 0x5b), R(HVSP(1), 0x5a),
			 0, 0, R(TOP, 0x10), 0x0400, 2, 37, 1, false },
	[PIPE_VIF]   = { R(HVSP(3), 0x58), R(HVSP(3), 0x5a), R(HVSP(3), 0x5b), R(HVSP(4), 0x59), R(HVSP(4), 0x58),
			 R(HVSP(3), 0x59), R(WDMA(0), 0x40), 0, 0x0200, 1, 36, 1, true },
	[PIPE_RDMA1] = { R(WDMA(4), 0x40), R(HVSP(5), 0x5a), R(HVSP(5), 0x5b), R(HVSP(4), 0x5b), R(HVSP(4), 0x5a),
			 0, 0, R(TOP, 0x13), 0x0800, 3, 38, 1, false },
	[PIPE_ROT]   = { R(WDMA(4), 0x40), R(HVSP(5), 0x5a), R(HVSP(5), 0x5b), R(HVSP(4), 0x5b), R(HVSP(4), 0x5a),
			 0, 0, 0, 0x8000, 3, 38, 1, false },
	[PIPE_SPECIAL5] = { R(HVSP(0), 0x58), 0, 0, 0, 0, 0, 0, 0, 0x0100, 0, 0, 1, false },
	[PIPE_SPECIAL6] = { R(HVSP(0), 0x58), 0, 0, 0, 0, 0, 0, 0, 0x0100, 0, 0, 1, false },
};

/* frames per pipe type: the instances of one pipe count together */
static u32 pipe_frames[ARRAY_SIZE(pipe_tab)];

static const struct pipe_regs *pregs(const struct scl_inst *in)
{
	return &pipe_tab[in->pipe];
}

static bool pipe_rdma(const struct scl_inst *in)
{
	return in->pipe == PIPE_RDMA0 || in->pipe == PIPE_RDMA1;
}

/* ---- pixel formats (§3.7) ---- */

enum { PK_PLANAR, PK_PACKED, PK_RGB, PK_565 };

static int fmt_kind(u8 f)
{
	if (f < 4)
		return PK_PACKED;
	if (f >= 0xa && f <= 0xd)
		return PK_RGB;
	if (f == 0xe)
		return PK_565;
	return PK_PLANAR;
}

static bool fmt_420(u8 f)
{
	return f == 4 || f == 5 || f == 6 || f == 9;
}

static bool fmt_3plane(u8 f)
{
	return f == 8 || f == 9;
}

/* ---- engine locks: a hardware semaphore guards the owner words of the encoders' handshakes (§3.8) ---- */

static bool sema_take(void)
{
	u32 n;

	for (n = 0; n <= 0x10000; n++) {
		riu_w16(R(SEMA, 0x05), 1, 0x0003);
		if (riu_r16(R(SEMA, 0x05)) == 1)
			return true;
	}
	return false;
}

static void sema_give(void)
{
	riu_w16(R(SEMA, 0x05), 0, 0x0003);
}

/* whether the lock lets this owner in: it is free or the owner's own */
static bool lock_admits(int l, u16 owner)
{
	u16 v;

	if (!sema_take())
		return false;
	v = riu_r16(R(WDMA(l), 0x40));
	sema_give();
	return !v || v == (0xbe10 | owner);
}

/* A port takes the lock (writes its owner word) or gives back its own. */
void scl_lock_set(int l, u16 owner, bool take)
{
	u16 v;

	if (!sema_take())
		return;
	v = riu_r16(R(WDMA(l), 0x40));
	if (take && !v)
		riu_w16(R(WDMA(l), 0x40), 0xbe10 | owner, 0xffff);
	else if (!take && v == (0xbe10 | owner))
		riu_w16(R(WDMA(l), 0x40), 0, 0xffff);
	sema_give();
}

/* ---- routing: a pipe takes its ports (§3.3) ---- */

/* The register whose bits mark ports as a pipe's, and those bits for the ports in the mask; 0: the pipe marks
 * none (§3.3). */
static u32 pipe_type_reg(u8 pipe, u16 ports, u16 *bits)
{
	*bits = pipe == PIPE_VIF || pipe == PIPE_RDMA1 ? ports << 8 : ports;
	switch (pipe) {
	case PIPE_ISP:
	case PIPE_VIF:
		return R(TOP, 0x02);
	case PIPE_RDMA0:
	case PIPE_RDMA1:
		return R(TOP, 0x03);
	}
	return 0;
}

static u16 route_of(u8 pipe)
{
	switch (pipe) {
	case PIPE_VIF:   return 1;
	case PIPE_RDMA0: return 2;
	case PIPE_RDMA1:
	case PIPE_ROT:   return 3;
	}
	return 0;
}

/* the instance's output ports, and its input port on a read-DMA pipe */
static u16 inst_ports(const struct scl_inst *in, bool with_input)
{
	u16 ports = 0;
	u32 p;

	for (p = 0; p < SCL_OUT_PORTS; p++)
		if (in->port[p].en)
			ports |= BIT(p);
	if (with_input && in->port[SCL_PORT_IN].en && pipe_rdma(in))
		ports |= BIT(SCL_PORT_IN);
	return ports;
}

/* the pipe takes its ports: marked as its, routed from its source, out of the port-off and crop-bypass state */
static void chan_regs(struct scl_inst *in)
{
	u16 outs = inst_ports(in, false), route = 0, rmask = 0, bits;
	u32 p, type = pipe_type_reg(in->pipe, inst_ports(in, true), &bits);

	if (type && bits)
		reg_w16(type, bits, bits);
	for (p = 0; p < SCL_OUT_PORTS; p++) {
		if (!(outs & BIT(p)))
			continue;
		route |= route_of(in->pipe) << (2 * p);
		rmask |= 3 << (2 * p);
		reg_w16(R(WDMA(p), 0x01), 0x800e, 0x800e);
		reg_w16(R(CROP(p), 0x02), 0, 0x0001);
	}
	if (outs) {
		reg_w16(R(TOP, 0x06), route, rmask);
		reg_w16(R(TOP, 0x07), 0, outs);
	}
	if (in->port[SCL_PORT_IN].en && pipe_rdma(in))
		reg_w16(R(RDMA(in->pipe == PIPE_RDMA1), 0x01), 0x8000, 0x8000);
}

/* ---- sizes: crop, the DDA pre-scaler, the HVSP scaler, the write DMA (§3.6) ---- */

struct axis {
	u16 in, dda, out;
	u32 ratio;		/* HVSP, 1.20 fixed point */
	u32 phase;
	u16 dda_val;		/* 0: DDA off */
	bool lpf;		/* behind a strong pre-scale the HVSP filters 1:1 with the low-pass table */
	bool on;		/* the HVSP works on this axis */
	bool bypass;		/* horizontal: the picture goes past the HVSP */
};

/* What a port's HVSP takes in: its line buffers for a vertical filter, its widest line without one. */
static const u16 vline_max[SCL_OUT_PORTS] = { 4096, 4096, 1920, 1920, 1920, 2048 };
static const u16 line_max[SCL_OUT_PORTS] = { 8192, 8192, 3840, 3840, 3840, 4096 };

/* The DDA takes what the HVSP does not: past 2:1 by default, past 4:1 with the HVSP's own downscale on. */
static u16 dda_target(u16 in, u16 out, bool horiz)
{
	static const u8 steps[] = { 4, 3, 2 };
	u32 i, t;

	if (!scl_func[F_DDAEN])
		return in;
	if (!scl_func[F_HVSPSCDEN])
		return (u32)in * scl_func[horiz ? F_DDAHDIV : F_DDAVDIV] >
		       (u32)out * scl_func[horiz ? F_DDAHMUL : F_DDAVMUL] ? out : in;
	for (i = 0; i < ARRAY_SIZE(steps); i++) {
		t = (u32)out * steps[i] - (steps[i] == 4 ? 16 : 0);
		if (t < in && (!horiz || t <= 1920))
			return t;
	}
	return in;
}

static void axis_ratio(struct axis *a, bool horiz, u32 mode)
{
	if (a->dda != a->in)
		a->dda_val = horiz ? ((u32)a->dda * 4096) / (a->in - 1) + 1 :
				     ((u32)a->dda * 4096 + a->in - 1) / a->in;
	else
		a->dda_val = 0;
	a->ratio = a->out ? (u32)div_u64((u64)a->dda << 20, a->out) : 0;
	a->phase = a->ratio > 0x100000 ? (a->ratio - 0x100000) / 2 : 0;
	a->on = a->ratio != 0x100000 || mode == 2;
}

/* The filter an HVSP ratio needs (§3.14); 4 keeps the loaded one. */
static u8 filter_for(const struct axis *a, u32 mode)
{
	u32 r = a->ratio;

	if (r == 0x100000 || r == 0)
		return a->lpf ? 0x11 : 4;
	if (r > 0x80000 && r < 0xccccc)
		return 0x01;
	if (r < 0x100000 || r <= 0x12d2d2)
		return 4;
	if (r <= 0x1aaaaa)
		return 0x00;
	return 0x10;
}

/* Between 0.8:1 and 1.18:1 no table fits: the HVSP takes its fixed filter. */
static bool fixed_filter(const struct axis *a)
{
	return a->ratio != 0x100000 && a->ratio != 0 && filter_for(a, 0) == 4 && a->ratio >= 0xccccc;
}

/* The widest picture a port writes. */
static const u16 out_max[SCL_OUT_PORTS] = { 4608, 4608, 4096, 4096, 4096, 4096 };

/* A port's picture: even, not empty, not past 8192 lines, not upscaled past the port's widest; not in the
 * 420 tile format, which no size takes. */
int hw_size_check(struct scl_inst *in, u32 p, u16 w, u16 h)
{
	if (p >= SCL_OUT_PORTS)
		return 0;
	if (!w || !h || (w & 1) || (h & 1) || h > 8192)
		return -1;
	if (w > out_max[p] && w > in->src_w)
		return -1;
	return 0;
}

/* The format a port starts with: NV12, or YUYV when the source is wider than the port writes NV12. */
u8 hw_default_format(struct scl_inst *in, u32 p)
{
	return p < SCL_OUT_PORTS && in->max_w > out_max[p] ? 0 : 4;
}

/* A frame is refused when a port's crop is larger than what the pipe feeds in. */
int hw_frame_check(struct scl_inst *in)
{
	u32 p;

	for (p = 0; p < SCL_OUT_PORTS; p++) {
		const struct scl_rect *c = &in->port[p].crop;

		if (in->port[p].en && c->en && (c->w > in->src_w || c->h > in->src_h))
			return -1;
	}
	return 0;
}

static void port_axes(struct scl_inst *in, u32 p, struct scl_rect *c, struct axis *h, struct axis *v)
{
	struct scl_port *pt = &in->port[p];

	*c = pt->crop;
	if (!c->en || !c->w || !c->h) {
		c->x = 0;
		c->y = 0;
		c->w = in->src_w;
		c->h = in->src_h;
	}
	memset(h, 0, sizeof(*h));
	memset(v, 0, sizeof(*v));
	h->in = c->w;
	h->out = pt->w;
	v->in = c->h;
	v->out = pt->h;
	v->dda = dda_target(v->in, v->out, false);
	h->dda = dda_target(h->in, h->out, true);
	if (h->dda > line_max[p])
		h->dda = line_max[p];
	if (v->dda != v->out && h->dda > vline_max[p])
		h->dda = vline_max[p];
	/* a 1:1 line wider than the HVSP takes goes past it */
	h->bypass = h->in == h->out && v->in == v->out && h->in > line_max[p] && pt->size_mode != 2;
	if (h->bypass)
		h->dda = h->in;
	axis_ratio(h, true, pt->size_mode);
	axis_ratio(v, false, pt->size_mode);
	/* vertically after any pre-scale, horizontally past about 3.1:1 (a DDA step of 0x52c or less) */
	v->lpf = v->dda_val != 0;
	h->lpf = h->dda_val && h->dda_val <= 0x52c && h->dda == dda_target(h->in, h->out, true);
	v->on |= v->lpf;
	h->on |= h->lpf;
}

static u8 filter_mode(const struct axis *a, u32 mode)
{
	if (!a->on)
		return 0;
	return (a->ratio > 0x80000 || a->lpf || mode == 2) ? 0x43 : 0x03;
}

static void port_size(struct scl_inst *in, u32 p)
{
	struct scl_port *pt = &in->port[p];
	struct scl_rect c;
	struct axis h, v;

	port_axes(in, p, &c, &h, &v);
	/* the crop window as the caller gave it, the scaler taking it only when it is on */
	if (pt->crop.w && pt->crop.h)
		c = pt->crop;
	reg_w16(R(CROP(p), 0x10), pt->crop.en ? 1 : 0, 0x0001);
	reg_w16(R(CROP(p), 0x11), in->src_w, 0xffff);
	reg_w16(R(CROP(p), 0x12), in->src_h, 0xffff);
	reg_w16(R(CROP(p), 0x13), c.x, 0xffff);
	reg_w16(R(CROP(p), 0x14), c.w, 0xffff);
	reg_w16(R(CROP(p), 0x15), c.y, 0xffff);
	reg_w16(R(CROP(p), 0x16), c.h, 0xffff);

	/* the scaler: its phases and ratios, modes and filters, then the sizes through it and the DDA's */
	reg_w16(R(HVSP(p), 0x01), h.phase & 0xffff, 0xffff);
	reg_w16(R(HVSP(p), 0x02), (h.phase >> 16) & 0xff, 0x00ff);
	reg_w16(R(HVSP(p), 0x03), v.phase & 0xffff, 0xffff);
	reg_w16(R(HVSP(p), 0x04), (v.phase >> 16) & 0xff, 0x00ff);
	reg_w16(R(HVSP(p), 0x07), h.ratio & 0xffff, 0xffff);
	reg_w16(R(HVSP(p), 0x08), (h.bypass ? 0x8000 : 0) | (h.on ? 0x100 : 0) | ((h.ratio >> 16) & 0xff), 0x81ff);
	reg_w16(R(HVSP(p), 0x09), v.ratio & 0xffff, 0xffff);
	reg_w16(R(HVSP(p), 0x0a), (v.on ? 0x100 : 0) | ((v.ratio >> 16) & 0xff), 0x01ff);
	reg_w16(R(HVSP(p), 0x0b), filter_mode(&h, pt->size_mode) | filter_mode(&v, pt->size_mode) << 8 |
		(h.dda > vline_max[p] ? 0x0800 : 0), 0xffff);
	reg_w16(R(HVSP(p), 0x0c), (h.on ? 0x0300 : 0) | (v.on ? 0x0c00 : 0) | (fixed_filter(&h) ? 0x0080 : 0) |
		(fixed_filter(&v) ? 0x8000 : 0), 0xcfc0);
	reg_w16(R(HVSP(p), 0x20), h.dda, 0xffff);
	reg_w16(R(HVSP(p), 0x21), v.dda, 0xffff);
	reg_w16(R(HVSP(p), 0x22), h.out, 0xffff);
	reg_w16(R(HVSP(p), 0x23), v.out, 0xffff);
	reg_w16(R(HVSP(p), 0x60), h.dda_val ? 0x8000 | h.dda_val : 0, 0x9fff);
	reg_w16(R(HVSP(p), 0x61), v.dda_val ? 0x8000 | v.dda_val : 0, 0x9fff);
	reg_w16(R(HVSP(p), 0x62), h.in, 0xffff);
	reg_w16(R(HVSP(p), 0x63), v.in, 0xffff);
	reg_w16(R(HVSP(p), 0x64), h.dda, 0xffff);
	reg_w16(R(HVSP(p), 0x65), v.dda, 0xffff);

	reg_w16(R(WDMA(p), 0x04), pt->w, 0xffff);
	reg_w16(R(WDMA(p), 0x05), pt->h, 0xffff);
}

/* ---- DMA format, mirror and flip (§3.7) ---- */

/* the component order word of the RGB formats 0xa–0xd */
static const u16 rgb_order[4] = { 0x9e00, 0, 0x8900, 0xa100 };

/* every write mode but the plain frame and the low-latency one writes into a ring of slots */
static bool ring_mode(const struct scl_port *pt)
{
	return pt->wmode != WM_FRAME && pt->wmode != WM_LOW;
}

static void port_dma(struct scl_inst *in, u32 p)
{
	struct scl_port *pt = &in->port[p];
	u8 f = pt->fmt;
	int k = fmt_kind(f);
	u16 v02, v03 = 0, thr, lvl;

	v02 = 4 | (f == 1 || f == 3 || f == 5) | ((f == 2 || f == 3) << 1);
	if (fmt_420(f))
		v02 |= BIT(3);
	if (f == 9)
		v02 |= BIT(4);
	if (f == 7)
		v02 |= BIT(5);
	if (f == 8)
		v02 |= BIT(6);
	if (k == PK_PACKED)
		v02 |= BIT(7) | BIT(8) | BIT(9);
	if (k == PK_RGB) {
		v02 = 4 | BIT(8) | BIT(9) | BIT(14);
		v03 = rgb_order[f - 0xa];
	}
	if (pt->mirror) {
		v02 |= BIT(13);
		/* a mirrored YUV line exactly its stride long */
		if ((k == PK_PLANAR || k == PK_PACKED) && (u32)pt->req_w * (k == PK_PACKED ? 2 : 1) == pt->buf.stride[0])
			v02 |= BIT(10);
	}
	if (pt->flip)
		v02 |= BIT(12);
	reg_w16(R(WDMA(p), 0x02), v02, 0x77ff);
	reg_w16(R(HK, 0x01), k == PK_RGB ? BIT(p) : 0, BIT(p));
	if (k == PK_RGB)
		reg_w16(R(HK, 0x01), 0, BIT(8 + p));
	thr = (k == PK_PACKED || k == PK_RGB) ? 0x7e : 0x30;
	reg_w16(R(WDMA(p), 0x23), thr << 8 | thr, 0xffff);
	reg_w16(R(WDMA(p), 0x24), thr * 2, 0x00ff);
	/* the request (high) and threshold (low) levels stay while the debug flags dmareq / dmath are set */
	lvl = (scl_func[F_DMAREQ] ? 0 : 0xff00) | (scl_func[F_DMATH] ? 0 : 0x00ff);
	if (lvl)
		reg_w16(R(WDMA(p), 0x21), thr << 8 | thr, lvl);
	reg_w16(R(WDMA(p), 0x37), ring_mode(pt) ? 0x0400 : 0, 0x0700);
	reg_w16(R(WDMA(p), 0x03), v03, 0xbfff);
	if (p == 5)
		reg_w16(R(CROP(5), 0x03), f == 6, 0x0001);
}


/* the encoder handshakes a write mode takes: VENC for DUAL / RING, JPE for IMI / EMI / REMI */
static bool venc_mode(const struct scl_port *pt)
{
	return pt->wmode == WM_DUAL || pt->wmode == WM_RING;
}

static bool jpe_mode(const struct scl_port *pt)
{
	return pt->wmode >= WM_IMI && pt->wmode <= WM_REMI;
}

static bool hk_mode(const struct scl_port *pt)
{
	return venc_mode(pt) || jpe_mode(pt);
}

/* ---- buffers (§3.9) ---- */

/* Where a plane starts: its last line for a vertical flip, its last pixel (16-byte aligned) for a mirror. */
static u32 plane_addr(u64 base, u32 stride, u32 lines, u32 row_bytes, bool mirror, bool flip)
{
	u64 a = base;

	if (flip && lines)
		a += (u64)stride * (lines - 1);
	if (mirror)
		a += row_bytes - 16;
	return (u32)(a >> 4);
}

/* the frame's first port when the VENC handshake last went on or off: its frame index is written whole */
static int venc_first = -1;

static void port_buffers(struct scl_inst *in, u32 p)
{
	struct scl_port *pt = &in->port[p];
	const struct scl_frame_desc *b = &pt->buf;
	/* Use the DMA format and size requests. A refused tiled size does not change the buffer layout.
	 * An unknown format uses two planes without chroma lines. */
	u8 lf = pt->req_fmt < 0 ? 4 : pt->req_fmt;
	int k = fmt_kind(lf);
	u32 bpp = k == PK_PACKED ? 2 : k == PK_RGB ? 4 : 1;
	u32 line = (u32)pt->req_w * (k == PK_PACKED ? 2 : (k == PK_RGB || k == PK_565) ? 4 : 1);
	u32 ch = pt->req_fmt < 0 ? 0 : fmt_420(lf) ? pt->req_h / 2 : pt->req_h;
	u32 cw = fmt_3plane(lf) ? pt->req_w / 2 : pt->req_w;
	u32 y, c, v, i;
	bool named;

	y = plane_addr(b->addr[0], b->stride[0], pt->req_h, pt->req_w * bpp, pt->mirror, pt->flip);
	if (k == PK_PLANAR) {
		c = plane_addr(b->addr[1], b->stride[fmt_3plane(lf) ? 1 : 0], ch, cw, pt->mirror, pt->flip);
		v = fmt_3plane(lf) ?
		    plane_addr(b->addr[2], b->stride[2], ch, cw, pt->mirror, pt->flip) :
		    plane_addr(b->addr[2], 0, 0, pt->req_w, pt->mirror, false);
	} else {
		c = y + 1;
		v = plane_addr(b->addr[2], 0, 0, pt->req_w * bpp, pt->mirror, false);
	}
	/* the frame index: the slot the last handshake frame named, on a port that had one and on the first
	 * port of the frame the VENC handshake last went on or off in */
	named = pt->hk_named || (int)p == venc_first;
	reg_w16(R(WDMA(p), 0x37), (named ? pt->hk_slot << 12 : 0) | (ring_mode(pt) ? 0x0400 : 0) |
		(jpe_mode(pt) ? 1 : 0), named ? 0xf701 : 0x0701);
	for (i = 0; i < 4; i++) {
		if (i && !(pt->slots & BIT(i)))
			continue;
		reg_w32(R(WDMA(p), 0x08 + 2 * i), y);
		reg_w32(R(WDMA(p), 0x10 + 2 * i), c);
		reg_w32(R(WDMA(p), 0x18 + 2 * i), v);
	}
	/* the strides in pixels, and whether a line is shorter than its stride */
	reg_w16(R(WDMA(p), 0x30), k == PK_PACKED ? b->stride[0] >> 1 : (k == PK_RGB || k == PK_565) ?
		b->stride[0] >> 2 : b->stride[0], 0xffff);
	reg_w16(R(WDMA(p), 0x31), k == PK_PACKED ? b->stride[1] >> 1 : (k == PK_RGB || k == PK_565) ?
		b->stride[1] >> 2 : fmt_3plane(lf) ? b->stride[1] * 2 : b->stride[1], 0xffff);
	reg_w16(R(WDMA(p), 0x32), line != b->stride[0], 0x0001);
}

/* ---- filter tables, loaded through the CMDQ when the scaling needs another one (§3.14) ---- */

static struct scl_list tlist = SCL_LIST(322);
static struct scl_list flist = SCL_LIST(0x32);

static bool venc_hk_on = true, jpe_hk_on = true, jpd_hk_on = true;

static void reg_list_pair(u32 addr, u32 v)
{
	flist_add(&flist, addr, v & 0xffff, 0xffff);
	flist_add(&flist, addr + 2, v >> 16, 0xffff);
}

static void table_send(u32 p, bool horiz, u8 id, struct cq_iface *q)
{
	const u8 *t = scl_filter_table(id);
	u32 ph;

	flist_add(&tlist, R(HVSP(p), 0x41), 1, 0x0001);
	for (ph = 0; ph < 64; ph++, t += 5) {
		flist_add(&tlist, R(HVSP(p), 0x42), ph + (horiz ? 0x40 : 0), 0x00ff);
		flist_add(&tlist, R(HVSP(p), 0x43), t[0] | t[1] << 8, 0xffff);
		flist_add(&tlist, R(HVSP(p), 0x44), t[2] | t[3] << 8, 0xffff);
		flist_add(&tlist, R(HVSP(p), 0x45), t[4], 0x00ff);
		flist_add(&tlist, R(HVSP(p), 0x41), 0x0301, 0x0301);
	}
	flist_add(&tlist, R(HVSP(p), 0x41), 0, 0x0001);
	flist_send(&tlist, q);
}

static void port_filters(struct scl_inst *in, u32 p, struct cq_iface *q)
{
	struct scl_rect c;
	struct axis h, v;
	u8 id;

	port_axes(in, p, &c, &h, &v);
	id = filter_for(&h, in->port[p].size_mode);
	if (id != 4 && id != scl_sram_ids[p]) {
		table_send(p, true, id, q);
		scl_sram_ids[p] = id;
	}
	id = filter_for(&v, in->port[p].size_mode);
	if (id != 4 && id != scl_sram_ids[6 + p]) {
		table_send(p, false, id, q);
		scl_sram_ids[6 + p] = id;
	}
}

static bool input_live(const struct scl_inst *in)
{
	return in->port[SCL_PORT_IN].en && in->port[SCL_PORT_IN].buf.en;
}

static bool rot_live(const struct scl_inst *in)
{
	return in->port[SCL_PORT_ROT].en && in->port[SCL_PORT_ROT].buf.en;
}

/* ---- the input of the frame pipes: the read DMA (§3.7, §3.8) ---- */

static void input_dma(struct scl_inst *in)
{
	struct scl_port *pt = &in->port[SCL_PORT_IN];
	const struct scl_frame_desc *b = &pt->buf;
	u32 n = in->pipe == PIPE_RDMA1, bank = RDMA(n);
	u8 f = pt->fmt;
	int k = fmt_kind(f);
	bool rgb = k == PK_RGB, one_plane = k == PK_PACKED || rgb;
	u16 v02 = 0, thr = one_plane ? 0x40 : 0x20;
	u32 y, c, ylen, clen, q;

	/* the format word, bit by bit; a buffer to read turns the read DMA on, a ring of none in one go */
	if (fmt_420(f))
		v02 |= BIT(2) | BIT(4);
	if (f == 9)
		v02 |= BIT(3);
	if (f == 7)
		v02 |= BIT(5);
	if (f == 8)
		v02 |= BIT(6);
	if (f < 4)
		v02 |= BIT(7);
	if (!rgb)
		v02 |= BIT(8) | BIT(9);
	if (one_plane)
		v02 |= BIT(10) | BIT(11);
	if (f == 2 || f == 3)
		v02 |= BIT(12);
	if (b->en)
		reg_w16(R(bank, 0x02), v02 | (b->ring_h ? 0 : BIT(15)), 0x9ffc);
	else
		reg_w16(R(bank, 0x02), v02, 0x1ffc);
	reg_w16(R(bank, 0x03), rgb ? rgb_order[f - 0xa] : 0, 0xbf00);
	reg_w16(R(bank, 0x04), in->src_w, 0xffff);
	reg_w16(R(bank, 0x05), in->src_h, 0xffff);
	reg_w16(R(bank, 0x21), thr << 8 | thr, 0xffff);
	reg_w16(R(bank, 0x23), thr << 8 | thr, 0xffff);
	reg_w16(R(bank, 0x24), thr * 2, 0x00ff);
	reg_w16(R(bank, 0x37), 0, b->en ? 0x0701 : 0x0700);
	reg_w16(R(bank, 0x50), rgb, 0x0001);
	reg_w16(R(bank, 0x52), 0, 0x0001);
	reg_w16(R(bank, 0x53), rgb ? 0x11 : 0, 0x0011);
	/* the scaler of every output port takes the input's chroma order */
	for (q = 0; q < SCL_OUT_PORTS; q++)
		if (in->port[q].en)
			reg_w16(R(HVSP(q), 0x55), (f == 1 || f == 3 || f == 5) ? 0x0008 : 0, 0x0008);
	if (!b->en)
		return;
	/* the planes: where each starts (and its ring's first and last 16 bytes), the strides */
	ylen = b->stride[0] * in->src_h;
	clen = b->stride[1] * (fmt_420(f) ? in->src_h / 2 : in->src_h);
	y = (u32)(b->addr[0] >> 4);
	/* a one-plane format's second plane 16 bytes after its first */
	c = (u32)((one_plane ? b->addr[0] + 16 : b->addr[1]) >> 4);
	reg_w32(R(bank, 0x08), y);
	reg_w32(R(bank, 0x10), c);
	reg_w32(R(bank, 0x18), (u32)(b->addr[2] >> 4));
	reg_w32(R(bank, 0x28), y);
	reg_w32(R(bank, 0x2a), y + (ylen >> 4) - 1);
	reg_w32(R(bank, 0x2c), c);
	reg_w32(R(bank, 0x2e), c + (clen >> 4) - 1);
	/* the strides in pixels, as the write DMA's: the engine reads them only for a line shorter than its stride */
	reg_w16(R(bank, 0x30), k == PK_PACKED ? b->stride[0] >> 1 : rgb ? b->stride[0] >> 2 : b->stride[0], 0xffff);
	reg_w16(R(bank, 0x31), k == PK_PACKED ? b->stride[1] >> 1 : rgb ? b->stride[1] >> 2 : b->stride[1], 0xffff);
	reg_w16(R(bank, 0x32), (u32)in->src_w * (k == PK_PACKED ? 2 : rgb ? 4 : 1) != b->stride[0], 0x0001);
}

/* ---- the rotate DMA (§3.11) ---- */

static u16 rot_format(u8 f)
{
	switch (f) {
	case 0: return 4;
	case 2: return 0x104;
	case 4: return 8;
	case 7: return 5;
	case 8: return 6;
	case 9: return 9;
	case 0xe: return 1;
	}
	return 0;
}

static void rot_list(struct scl_inst *in, struct cq_iface *q)
{
	const struct scl_frame_desc *src = &in->port[SCL_PORT_IN].buf, *dst = &in->port[SCL_PORT_ROT].buf;
	u32 i;

	flist_add(&flist, R(TOP, 0x06), 0x8000, 0x8000);
	flist_add(&flist, R(CROP(5), 0x02), 0, 0x0001);
	flist_add(&flist, R(ROT, 0x00), 0x0100, 0x0100);
	flist_add(&flist, R(ROT, 0x01), rot_format(in->port[SCL_PORT_IN].fmt) | in->rot << 4, 0x013f);
	flist_add(&flist, R(ROT, 0x02), in->src_w, 0xffff);
	flist_add(&flist, R(ROT, 0x03), in->src_h, 0xffff);
	if (input_live(in)) {
		flist_add(&flist, R(ROT, 0x04), src->stride[0], 0xffff);
		flist_add(&flist, R(ROT, 0x05), src->stride[1], 0xffff);
		for (i = 0; i < 3; i++) {
			flist_add(&flist, R(ROT, 0x08 + 2 * i), (u32)src->addr[i] & 0xffff, 0xffff);
			flist_add(&flist, R(ROT, 0x09 + 2 * i), (u32)src->addr[i] >> 16, 0xffff);
		}
	}
	if (rot_live(in)) {
		flist_add(&flist, R(ROT, 0x06), dst->stride[0], 0xffff);
		flist_add(&flist, R(ROT, 0x07), dst->stride[1], 0xffff);
		for (i = 0; i < 3; i++) {
			flist_add(&flist, R(ROT, 0x10 + 2 * i), (u32)dst->addr[i] & 0xffff, 0xffff);
			flist_add(&flist, R(ROT, 0x11 + 2 * i), (u32)dst->addr[i] >> 16, 0xffff);
		}
	}
	flist_send(&flist, q);
	if (!rot_live(in))
		return;
	/* the rotate engine is still busy with the last frame: wait up to 2 s */
	if (q) {
		q->poll_by_time(q, R(WDMA(5), 0x40), 0, 0x0001, true, 2000000000);
	} else {
		u32 n;

		for (n = 0; n < 2000 && (riu_r16(R(WDMA(5), 0x40)) & 1); n++)
			msleep(1);
	}
}

/* ---- the pattern generator, the timing a special pipe 6 runs on (§3.16) ---- */

static void pattern_timing(struct scl_inst *in)
{
	u8 g = in->ptgen;
	u16 w = in->src_w, h = in->src_h;
	u16 vt = h * 13 / 10, ht = w * 13 / 10;
	u16 vs = (vt - h) / 2 + 3, hs = (ht - w) / 2 + 26;

	if (!(g & PTG_SET) && in->input == 5)
		g = PTG_SET | PTG_ON | PTG_SELF;
	if (!(g & PTG_SET))
		return;
	/* a generator switched off before it was on: the timing stays for input 5 only */
	if (!(g & PTG_USED) && in->input != 5) {
		reg_w16(R(TOP, 0x1c), 0, 0x0001);
		reg_w16(R(TOP, 0x18), 0, 0x8017);
		reg_w16(R(TOP, 0x30), 0, 0x0003);
		return;
	}
	/* the frame's timing: vertical sync, active and total lines, then the same in pixels, then its size in
	 * blocks of 8; the generator goes on last */
	reg_w16(R(TOP, 0x31), 1, 0xffff);
	reg_w16(R(TOP, 0x32), 5, 0xffff);
	reg_w16(R(TOP, 0x33), vs, 0xffff);
	reg_w16(R(TOP, 0x34), vs + h - 1, 0xffff);
	reg_w16(R(TOP, 0x35), vs, 0xffff);
	reg_w16(R(TOP, 0x36), vs + h - 1, 0xffff);
	reg_w16(R(TOP, 0x37), vt, 0xffff);
	reg_w16(R(TOP, 0x39), 4, 0xffff);
	reg_w16(R(TOP, 0x3a), 0x2f, 0xffff);
	reg_w16(R(TOP, 0x3b), hs, 0xffff);
	reg_w16(R(TOP, 0x3c), hs + w - 1, 0xffff);
	reg_w16(R(TOP, 0x3d), hs, 0xffff);
	reg_w16(R(TOP, 0x3e), hs + w - 1, 0xffff);
	reg_w16(R(TOP, 0x3f), ht, 0xffff);
	reg_w16(R(TOP, 0x1a), (h / 8) << 8 | (w / 8), 0xffff);
	reg_w16(R(TOP, 0x30), (in->pipe == PIPE_VIF ? 0x0004 : 0) | ((g & PTG_ON) && (g & PTG_SELF) ? 0x0003 : 0),
		0x0007);
	reg_w16(R(TOP, 0x18), !(g & PTG_ON) ? 0 : (g & PTG_DYNAMIC) ? 0x8017 : 0x8013, 0x8017);
	reg_w16(R(TOP, 0x1c), !!(g & PTG_ON), 0x0001);
}

/* ---- a frame (§3.10) ---- */


/* The handshakes are off until a port asks for one; the first frame says so to the hardware, on its first port. */
static void venc_handshake_off(struct cq_iface *q, u32 first)
{
	u32 r;

	if (!venc_hk_on)
		return;
	venc_first = first;
	flist_add(&flist, R(HK, 0x10), 0x0007, 0x003f);
	for (r = 0x11; r <= 0x18; r++)
		flist_add(&flist, R(HK, r), 0, 0xffff);
	flist_send(&flist, q);
	venc_hk_on = false;
}

/* the JPE handshake off, its buffer sizes cleared on the frame's first port */
static void jpe_handshake_off(struct cq_iface *q, u32 port)
{
	u32 r;

	if (!jpe_hk_on)
		return;
	flist_add(&flist, R(HK, 0x10), 0, 0x1f00);
	for (r = 0x3c; r <= 0x3f; r++)
		flist_add(&flist, R(WDMA(port), r), 0, 0xffff);
	flist_send(&flist, q);
	jpe_hk_on = false;
}

/* A ring in a frame buffer as the handshake sees it: offsets from the plane in 16-byte units, the end short
 * of the line's unused tail. */
static u32 ring_start(u64 start, u64 plane)
{
	return (u32)((s32)(u32)(start - plane) >> 4);
}

static u32 ring_end(u64 end, u64 plane, u32 stride, u32 row)
{
	return (u32)(((s32)(u32)(end - plane) >> 4) - (s32)((stride - row) / 16) - 1);
}

static void port_rings(const struct scl_inst *in, u32 p, u32 r[4])
{
	const struct scl_port *pt = &in->port[p];
	const struct scl_frame_desc *b = &pt->buf;
	int k = fmt_kind(pt->fmt);

	r[0] = ring_start(b->ring_start[0], b->addr[0]);
	if (k == PK_PACKED) {
		/* one plane: its line counted in pixel pairs, the chroma ring the luma one */
		r[1] = ring_end(b->ring_end[0], b->addr[0], b->stride[0] / 2, pt->w);
		r[2] = r[0];
		r[3] = r[1];
		return;
	}
	/* planes, or RGB with its lines counted in pixels */
	r[1] = ring_end(b->ring_end[0], b->addr[0], k == PK_RGB ? b->stride[0] / 4 : b->stride[0], pt->w);
	r[2] = ring_start(b->ring_start[1], b->addr[1]);
	r[3] = ring_end(b->ring_end[1], b->addr[1], k == PK_RGB ? b->stride[1] / 4 : b->stride[1], pt->w);
}

static void venc_handshake_on(struct scl_inst *in, u32 p, u32 first, struct cq_iface *q)
{
	u32 r[4], i;

	venc_first = first;

	port_rings(in, p, r);
	flist_add(&flist, R(HK, 0x10), p | (scl_func[F_VEN2SC] ? 0x0008 : 0) |
		  (in->port[p].wmode == WM_DUAL ? 1 : 2) << 4, 0x003f);
	for (i = 0; i < 4; i++) {
		flist_add(&flist, R(HK, 0x11 + 2 * i), r[i] & 0xffff, 0xffff);
		flist_add(&flist, R(HK, 0x12 + 2 * i), r[i] >> 16, 0xffff);
	}
	flist_send(&flist, q);
	venc_hk_on = true;
}

static void jpe_handshake_on(struct scl_inst *in, u32 p, struct cq_iface *q)
{
	const struct scl_port *pt = &in->port[p];
	const struct scl_frame_desc *b = &pt->buf;
	int k = fmt_kind(pt->fmt);

	flist_add(&flist, R(HK, 0x10), p << 8 | (scl_func[F_JPE2SC] ? 0x0800 : 0) | (pt->wmode == WM_IMI ? 0x1000 : 0),
		  0x1f00);
	if (pt->wmode == WM_REMI) {
		u32 r[4];

		port_rings(in, p, r);
		reg_list_pair(R(WDMA(p), 0x38), r[0]);
		reg_list_pair(R(WDMA(p), 0x3c), r[1]);
		reg_list_pair(R(WDMA(p), 0x3a), r[2]);
		reg_list_pair(R(WDMA(p), 0x3e), r[3]);
	} else {
		/* an IMI / EMI buffer of the ring's lines, 32 when none given */
		u32 lines = b->ring_h ? b->ring_h : 32;
		u32 ylen, clen;

		if (k == PK_PACKED) {
			/* half the lines when none given; the chroma a quarter of the lines' size */
			ylen = (b->ring_h ? lines : lines / 2) * b->stride[0];
			clen = lines * b->stride[0] / 4;
		} else if (k == PK_RGB) {
			ylen = lines * b->stride[0] / 4;
			clen = ylen / 2;
		} else {
			ylen = lines * b->stride[0];
			clen = (fmt_420(pt->fmt) ? lines / 2 : lines) * b->stride[1];
		}

		reg_list_pair(R(WDMA(p), 0x3c), ylen / 16 - 1);
		reg_list_pair(R(WDMA(p), 0x3e), clen / 16 - 1);
	}
	flist_send(&flist, q);
	jpe_hk_on = true;
}

/* JPD decoding into a read DMA: off until asked for, said once by the first frame of a frame pipe. */
static void jpd_handshake_off(struct scl_inst *in, struct cq_iface *q)
{
	u32 n = in->pipe == PIPE_RDMA1;

	if (!jpd_hk_on)
		return;
	flist_add(&flist, R(HK, 0x10), n ? 0x4000 : 0, 0xc000);
	flist_add(&flist, R(RDMA(n), 0x38), 0, 0xffff);
	flist_add(&flist, R(RDMA(n), 0x39), 0, 0xffff);
	flist_send(&flist, q);
	jpd_hk_on = false;
}

static bool port_live(const struct scl_inst *in, u32 p)
{
	return in->port[p].en && in->port[p].buf.en;
}


static void count_now(const struct pipe_regs *pr, u32 cnt)
{
	riu_w16(pr->cpu_cnt, cnt, 0xffff);
	/* the ports the last frame wrote leave the record, the pipe leaves the CMDQ's idle */
	if (riu_r16(pr->active) & 0x3f)
		riu_w16(pr->active, 0, 0x003f);
	if (riu_r16(pr->idle) & 1)
		riu_w16(pr->idle, 0, 0x0001);
}

static int frame_cmds(struct scl_inst *in, struct cq_iface *q)
{
	const struct pipe_regs *pr = pregs(in);
	u16 bit = pr->group_bit;
	bool venc_free, jpe_free, venc, jpe, special;
	u32 cnt;
	int first, venc_port, jpe_port;
	u32 p;

	/* A realtime pipe counts every frame. A frame pipe counts its input and rotate output buffers. */
	if (pr->realtime || !pr->cnt_start)
		pipe_frames[in->pipe]++;
	else
		pipe_frames[in->pipe] += input_live(in) + (in->pipe == PIPE_ROT && rot_live(in));
	cnt = pipe_frames[in->pipe];
	in->frames = cnt;

	special = in->pipe == PIPE_SPECIAL5 || in->pipe == PIPE_SPECIAL6;
	if (pr->realtime) {
		count_now(pr, cnt);
		scl_stats_frame(in->pipe, cnt, true);
	}
	scl_stats_inst(in, !special);
	if (!in->out_mask)
		return -1;
	if (hw_frame_check(in)) {
		pr_err("scl: a crop is larger than the source\n");
		return -1;
	}
	/* the encoder a frame has no port for is let go first; then port by port the locks are taken and a
	 * handshake goes on, one port of a frame for each encoder: a second one refuses the frame there */
	venc = jpe = false;
	first = -1;
	for (p = 0; p < SCL_OUT_PORTS; p++) {
		if (!port_live(in, p))
			continue;
		venc |= venc_mode(&in->port[p]);
		jpe |= jpe_mode(&in->port[p]);
		if (first < 0)
			first = p;
	}
	if (venc || jpe) {
		if (!venc)
			venc_handshake_off(q, first);
		if (!jpe)
			jpe_handshake_off(q, first);
	}
	venc_free = jpe_free = true;
	venc_port = jpe_port = -1;
	for (p = 0; p < SCL_OUT_PORTS; p++) {
		struct scl_port *pt = &in->port[p];

		if (!port_live(in, p))
			continue;
		if ((venc_mode(pt) && venc_port >= 0) || (jpe_mode(pt) && jpe_port >= 0))
			return -1;
		jpe_free &= lock_admits(LOCK_JPE, p);
		venc_free &= lock_admits(LOCK_VENC, p);
		if (hk_mode(pt)) {
			pt->hk_named = true;
			pt->hk_slot = pt->buf.slot & 0xf;
			pt->slots |= BIT(pt->buf.slot & 3);
		}
		if (venc_mode(pt)) {
			venc_port = p;
			venc_handshake_on(in, p, first, q);
		}
		if (jpe_mode(pt)) {
			jpe_port = p;
			jpe_handshake_on(in, p, q);
		}
	}
	/* no port handshakes: each encoder's handshake goes off when its lock lets every port of the frame in */
	if (!venc && !jpe && first >= 0) {
		if (venc_free)
			venc_handshake_off(q, first);
		if (jpe_free)
			jpe_handshake_off(q, first);
	}
	if (pipe_rdma(in) && input_live(in))
		jpd_handshake_off(in, q);

	flist_add(&flist, pr->idle, 0, 0x0001);
	if (pr->blank)
		flist_add(&flist, pr->blank, 0, 0x0002);
	if (pr->cnt_start)
		flist_add(&flist, pr->cnt_start, cnt, 0xffff);
	flist_send(&flist, q);

	chan_regs(in);
	for (p = 0; p < SCL_OUT_PORTS; p++) {
		if (in->port[p].en) {
			port_dma(in, p);
			port_size(in, p);
		}
	}
	if (pipe_rdma(in) && in->port[SCL_PORT_IN].en)
		input_dma(in);
	pattern_timing(in);
	for (p = 0; p < SCL_OUT_PORTS; p++) {
		in->port[p].had_buf |= port_live(in, p);
		if (in->port[p].en && in->port[p].had_buf)
			port_buffers(in, p);
	}
	reg_queue_send(q);
	if (in->pipe == PIPE_ROT)
		rot_list(in, q);
	for (p = 0; p < SCL_OUT_PORTS; p++)
		if (port_live(in, p))
			port_filters(in, p, q);

	flist_add(&flist, R(TOP, 0x20 + 4 * pr->group), 0, bit);
	flist_add(&flist, R(TOP, 0x23 + 4 * pr->group), bit, bit);
	for (p = 0; p < SCL_OUT_PORTS; p++) {
		if (!in->port[p].en)
			continue;
		flist_add(&flist, R(WDMA(p), 0x01), in->port[p].buf.en ? 1 : 0, 0x0001);
		if (in->port[p].buf.en)
			flist_add(&flist, pr->trig, BIT(p), BIT(p));
	}
	if (pr->start)
		flist_add(&flist, pr->start, 1, 0x0001);
	if (in->pipe == PIPE_ROT && rot_live(in)) {
		flist_add(&flist, pr->trig, 0x0080, 0x0080);
		flist_add(&flist, R(WDMA(5), 0x40), 1, 0x0001);
		flist_add(&flist, R(TOP, 0x01), 0xc000, 0xc000);
		flist_add(&flist, R(TOP, 0x01), 0, 0xc000);
		flist_add(&flist, R(ROT, 0x00), 1, 0x0001);
	}
	if (pr->realtime)
		scl_stats_frame_accepted(in->pipe);
	flist_send(&flist, q);
	return 0;
}

int hw_frame(struct scl_inst *in, struct cq_iface *q)
{
	int r;

	mutex_lock(&frame_lock);
	r = frame_cmds(in, q);
	mutex_unlock(&frame_lock);
	return r;
}

void hw_wait_done(struct scl_inst *in, struct cq_iface *q)
{
	const struct pipe_regs *pr = pregs(in);
	u16 bit = pr->group_bit;
	u16 active = 0;
	u32 p, n;

	for (p = 0; p < SCL_OUT_PORTS; p++)
		if (port_live(in, p))
			active |= BIT(p);
	if (q) {
		q->add_wait(q, pr->event);
	} else {
		if (in->pipe == PIPE_ROT)
			riu_w16(R(ROT, 0x1e), 0x0300, 0x0300);
		for (n = 0; n < 200 && !(riu_r16(R(TOP, 0x22 + 4 * pr->group)) & bit); n++)
			msleep(10);
	}
	/* the frame is done: its interrupt cleared, the pipe back to idle with its count; the ports it wrote
	 * recorded and their triggers down, a realtime pipe in blanking; the rotate engine let go */
	mutex_lock(&frame_lock);
	flist_add(&flist, R(TOP, 0x23 + 4 * pr->group), bit, bit);
	flist_add(&flist, pr->idle, 1, 0x0001);
	if (pr->cnt_done)
		flist_add(&flist, pr->cnt_done, pipe_frames[in->pipe], 0xffff);
	if (pr->active) {
		flist_add(&flist, pr->active, in->pipe == PIPE_ROT ? 0x0080 : active, 0x00ff);
		flist_add(&flist, pr->trig, 0, active);
		if (pr->blank)
			flist_add(&flist, pr->blank, 2, 0x0002);
	}
	if (in->pipe == PIPE_ROT) {
		flist_add(&flist, R(ROT, 0x1e), 0x0300, 0x0300);
		flist_add(&flist, R(TOP, 0x06), 0, 0x8000);
	}
	flist_send(&flist, q);
	mutex_unlock(&frame_lock);
}

/* The ports a pipe's trigger record has a frame armed on now. */
u16 hw_armed_ports(u8 pipe)
{
	return pipe_tab[pipe].trig ? riu_r16(pipe_tab[pipe].trig) : 0;
}

/* ---- what the debug surface shows ---- */

void scl_port_sizes(struct scl_inst *in, u32 p, struct scl_size_view *v)
{
	struct scl_rect c;
	struct axis h, ax;

	port_axes(in, p, &c, &h, &ax);
	v->crop_x = c.x;
	v->crop_y = c.y;
	v->crop_w = c.w;
	v->crop_h = c.h;
	v->dda_w = h.dda;
	v->dda_h = ax.dda;
	v->htbl = filter_for(&h, in->port[p].size_mode);
	v->vtbl = filter_for(&ax, in->port[p].size_mode);
}

/* The first byte a port writes of its Y and C planes: the last line for a flip, the line's last byte for a mirror. */
void scl_port_addrs(const struct scl_inst *in, u32 p, u64 *y, u64 *c)
{
	const struct scl_port *pt = &in->port[p];
	const struct scl_frame_desc *b = &pt->buf;
	int k = fmt_kind(pt->fmt);
	u32 row = (u32)pt->w * (k == PK_PACKED ? 2 : k == PK_RGB ? 4 : 1);
	u32 ch = fmt_420(pt->fmt) ? pt->h / 2 : pt->h;

	*y = b->addr[0];
	*c = b->addr[1];
	if (p >= SCL_OUT_PORTS)
		return;
	if (pt->flip) {
		*y += (u64)b->stride[0] * (pt->h - 1);
		*c += (u64)b->stride[1] * (ch - 1);
	}
	if (pt->mirror) {
		*y += row - 1;
		*c += row - 1;
	}
	/* one plane: the chroma is the next 16 bytes of it */
	if (k != PK_PLANAR)
		*c = *y + 16;
}

/* the bytes of a pixel of a port's one-plane format, 1 for planes */
u32 scl_port_bpp(const struct scl_inst *in, u32 p)
{
	int k = fmt_kind(in->port[p].fmt);

	return k == PK_PACKED ? 2 : k == PK_RGB ? 4 : 1;
}

/* ---- reset and close (§3.11) ---- */

/* the frame counts start again */
void hw_frames_reset(void)
{
	memset(pipe_frames, 0, sizeof(pipe_frames));
}

/* the soft reset pulse of a pipe in 1210:01 */
void hw_reset(struct scl_inst *in)
{
	switch (in->pipe) {
	case PIPE_ISP:
		riu_w16(R(TOP, 0x01), 0x0002, 0xffff);
		break;
	case PIPE_VIF:
		riu_w16(R(TOP, 0x01), 0x0004, 0xffff);
		break;
	case PIPE_RDMA0:
		riu_w16(R(TOP, 0x01), 0x0008, 0xffff);
		break;
	case PIPE_RDMA1:
	case PIPE_ROT:
		riu_w16(R(TOP, 0x01), 0x0010, 0xffff);
		riu_w16(R(TOP, 0x01), 0x4000, 0xffff);
		riu_w16(R(TOP, 0x01), 0x8000, 0xffff);
		break;
	}
	riu_w16(R(TOP, 0x01), 0, 0xffff);
}

/* The last instance of a pipe leaves: its CMDQ-trigger interrupt forced and cleared; its ports leave the pipe,
 * switched off with their scalers and DMAs, and give back the encoders' locks; the scaler reset. */
void hw_close(struct scl_inst *in, bool reset)
{
	const struct pipe_regs *pr = &pipe_tab[in->pipe];
	u16 outs = inst_ports(in, false), bits;
	u32 p, g = pr->group, type = pipe_type_reg(in->pipe, inst_ports(in, true), &bits);

	riu_w16(R(TOP, 0x21 + 4 * g), 0xffff, 0xffff);
	riu_w16(R(TOP, 0x21 + 4 * g), 0, 0xffff);
	riu_w16(R(TOP, 0x23 + 4 * g), 0xffff, 0xffff);
	riu_w16(R(TOP, 0x23 + 4 * g), 0, 0xffff);
	if (type && bits)
		riu_w16(type, 0, bits);
	if (outs)
		riu_w16(R(TOP, 0x07), outs, outs);
	if (in->pipe == PIPE_ROT && in->port[SCL_PORT_IN].en)
		riu_w16(R(TOP, 0x06), 0, 0x8000);
	for (p = 0; p < SCL_OUT_PORTS; p++) {
		if (!(outs & BIT(p)))
			continue;
		if (p < 5)
			riu_w16(R(CROP(p), 0x02), 1, 0x0001);
		riu_w16(R(HVSP(p), 0x60), 0, 0x8000);
		riu_w16(R(HVSP(p), 0x62), 0, 0xffff);
		riu_w16(R(HVSP(p), 0x64), 0, 0xffff);
		riu_w16(R(WDMA(p), 0x01), 0, 0x8000);
		riu_w16(R(WDMA(p), 0x37), 0, 0x0001);
		scl_lock_set(LOCK_VENC, p, false);
		scl_lock_set(LOCK_JPE, p, false);
	}
	if (in->port[SCL_PORT_IN].en && pipe_rdma(in)) {
		u32 n = in->pipe == PIPE_RDMA1;

		riu_w16(R(RDMA(n), 0x01), 0, 0x8000);
		riu_w16(R(RDMA(n), 0x37), 0, 0x0001);
		scl_lock_set(LOCK_JPD, in->pipe, false);
	}
	if (reset) {
		riu_w16(R(TOP, 0x01), 0x0001, 0xffff);
		riu_w16(R(TOP, 0x01), 0, 0xffff);
	}
}
