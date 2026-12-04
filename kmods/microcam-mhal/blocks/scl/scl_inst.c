// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * SCL instances: mi_scl's handle for one pipe and its ports. Each export checks and keeps the caller's
 * configuration; what it changes in the scaler goes to the inquire buffer the next frame sends.
 * Specification: mhal-scl-jpe-cmdq.md §3.3, §3.5–§3.11.
 */
#include <linux/export.h>
#include <linux/kernel.h>
#include <linux/string.h>

#include "scl_inst.h"

struct scl_inst scl_insts[SCL_MAX_INST];

static bool pipe_shared(const struct scl_inst *in)
{
	u32 i;

	for (i = 0; i < SCL_MAX_INST; i++)
		if (&scl_insts[i] != in && scl_insts[i].used && scl_insts[i].pipe == in->pipe)
			return true;
	return false;
}

/* The output ports bound to each live pipe since its hardware last closed. A port serves one pipe; a pipe
 * that has ports bound takes another set only when it shares none of them, or exactly the same set again.
 * A pipe that reads its frames from memory takes the ports for a frame only and binds none. */
static u8 pipe_ports[PIPE_SPECIAL6 + 1];

static bool bind_ports(u8 pipe, u32 mask, bool frame_in)
{
	u8 want = mask & 0xff, have = pipe_ports[pipe];
	u32 q;

	for (q = 0; q < ARRAY_SIZE(pipe_ports); q++)
		if (q != pipe && (pipe_ports[q] & want))
			return false;
	if ((have & want) && have != want)
		return false;
	if (!frame_in)
		pipe_ports[pipe] |= want & 0x3f;
	return true;
}

static bool others_exist(const struct scl_inst *in)
{
	u32 i;

	for (i = 0; i < SCL_MAX_INST; i++)
		if (&scl_insts[i] != in && scl_insts[i].used)
			return true;
	return false;
}

void scl_insts_reset(void)
{
	memset(scl_insts, 0, sizeof(scl_insts));
	memset(pipe_ports, 0, sizeof(pipe_ports));
	hw_frames_reset();
}

/* the caller's structures */
struct attach_cfg {
	u16 max_w, max_h;
	u32 input, dev, mask;
};

struct crop_cfg {
	u32 port;
	u8 en;
	u8 pad;
	u16 x, y, w, h;
};

struct size_cfg {
	u32 port;
	u32 mode;
	u32 arg;
	u16 w, h;
};

struct dma_cfg {
	u32 port;
	u32 fmt;
	u32 compress;
	u32 wmode;
	u16 matchv;
};

struct mirror_cfg {
	u32 port;
	u8 mirror, flip;
};

/* The caller's port numbers: 0..5 outputs, 9 the rotate output, 10 the input; 11 the pipe's input crop. */
static int port_of(u32 mi)
{
	if (mi < SCL_OUT_PORTS)
		return mi;
	if (mi == 9)
		return SCL_PORT_ROT;
	if (mi == 10)
		return SCL_PORT_IN;
	return -1;
}

static bool inst_ok(struct scl_inst *in)
{
	return in != NULL;
}

/* MI pixel formats to the scaler's (§3.7); -1: not one of the scaler's. */
static int hal_format(u32 mi)
{
	static const s8 map[0x13] = {
		[0x00] = 0, [0x01] = 0xd, [0x02] = 0xc, [0x03] = 0xa, [0x04] = 0xe,
		[0x05] = -1, [0x06] = -1, [0x07] = -1, [0x08] = -1, [0x09] = -1,
		[0x0a] = 7, [0x0b] = 4, [0x0c] = 5, [0x0d] = 4, [0x0e] = 2,
		[0x0f] = 1, [0x10] = 3, [0x11] = 8, [0x12] = 9,
	};

	if (mi < ARRAY_SIZE(map))
		return map[mi];
	if (mi == 0x36)
		return 6;
	return -1;
}

int MHalVpeCreateSclInstance(struct scl_inst **out)
{
	u32 i;

	for (i = 0; i < SCL_MAX_INST; i++) {
		if (!scl_insts[i].used) {
			memset(&scl_insts[i], 0, sizeof(scl_insts[i]));
			scl_insts[i].used = true;
			*out = &scl_insts[i];
			return 1;
		}
	}
	pr_err("scl: no free instance\n");
	*out = NULL;
	return 0;
}
EXPORT_SYMBOL(MHalVpeCreateSclInstance);

int MHalVpeDestroySclInstance(struct scl_inst *in)
{
	if (!inst_ok(in)) {
		pr_err("scl: destroy without an instance\n");
		return 0;
	}
	if (in >= scl_insts && in < scl_insts + SCL_MAX_INST)
		in->used = false;
	return 1;
}
EXPORT_SYMBOL(MHalVpeDestroySclInstance);

/* The pipe an attach's input and device select (§3.3). */
static u8 pipe_of(u32 input, u32 dev)
{
	switch (input) {
	case 0: return PIPE_ISP;
	case 1: return dev == 1 ? PIPE_RDMA1 : PIPE_RDMA0;
	case 2: return PIPE_VIF;
	case 3: return PIPE_ROT;
	case 4: return PIPE_SPECIAL5;
	case 5: return dev == 0 ? PIPE_ISP : dev == 1 ? PIPE_VIF : PIPE_SPECIAL6;
	}
	return PIPE_ISP;
}

int MHalVpeSclInstanceAttach(struct scl_inst *in, const struct attach_cfg *cfg)
{
	u32 p, mask;
	u8 pipe;
	bool frame_in;

	if (!inst_ok(in)) {
		pr_err("scl: attach without an instance\n");
		return 0;
	}
	pipe = pipe_of(cfg->input, cfg->dev);
	frame_in = cfg->input == 1 || cfg->input == 3 || cfg->input == 4;
	mask = cfg->input == 3 ? 0x3000 :
		(cfg->mask & 0x1ff) | ((cfg->input == 1 || cfg->input == 4) ? 0x1000 : 0);
	if (!bind_ports(pipe, mask, frame_in)) {
		pr_err("scl: the ports of the attach are bound otherwise\n");
		return 0;
	}
	in->max_w = min_t(u16, cfg->max_w, 8192);
	in->max_h = min_t(u16, cfg->max_h, 8192);
	in->input = cfg->input;
	in->dev = cfg->dev;
	in->out_mask = mask;
	in->pipe = pipe;
	in->frame_in = frame_in;
	in->src_w = in->max_w;
	in->src_h = in->max_h;
	for (p = 0; p < SCL_PORTS; p++) {
		struct scl_port *pt = &in->port[p];

		pt->en = p < SCL_OUT_PORTS ? !!(in->out_mask & BIT(p)) :
			 p == SCL_PORT_IN ? !!(in->out_mask & 0x1000) : !!(in->out_mask & 0x2000);
		pt->w = in->max_w;
		pt->h = in->max_h;
		pt->req_w = in->max_w;
		pt->req_h = in->max_h;
		pt->fmt = hw_default_format(in, p);
		pt->req_fmt = pt->fmt;
	}
	in->attached = true;
	return 1;
}
EXPORT_SYMBOL(MHalVpeSclInstanceAttach);

int MHalVpeSclInstanceDetach(struct scl_inst *in)
{
	u32 p;

	if (!inst_ok(in)) {
		pr_err("scl: detach without an instance\n");
		return 0;
	}
	/* the hardware of a pipe closes when no other instance has that pipe (one not attached has pipe 0);
	 * the scaler resets when no other instance exists at all */
	if (!pipe_shared(in)) {
		hw_close(in, !others_exist(in));
		pipe_ports[in->pipe] = 0;
	}
	in->attached = false;
	in->pipe = PIPE_ISP;
	in->out_mask = 0;
	for (p = 0; p < SCL_PORTS; p++)
		in->port[p].en = false;
	return 1;
}
EXPORT_SYMBOL(MHalVpeSclInstanceDetach);

int MHalVpeSclReset(struct scl_inst *in)
{
	if (!inst_ok(in))
		return 0;
	/* a pipe another instance has is not reset under it */
	if (!pipe_shared(in))
		hw_reset(in);
	scl_stats_reset_count(in);
	return 1;
}
EXPORT_SYMBOL(MHalVpeSclReset);

/* A 16-bit mailbox in a VPU register (§3.15): {+4 type, +8 count, +0xc value, +0x10 mask}; only type 0, one. */
struct sw_msg {
	u32 unused;
	u32 type;
	u16 count;
	u16 pad;
	u16 *value;
	u16 *mask;
};

int MHalVpeSclSendSwMessage(struct scl_inst *in, const struct sw_msg *m)
{
	if (!inst_ok(in) || !m)
		return 0;
	if (m->type == 0 && m->count == 1)
		riu_w16(R(MAILBOX, 0x7b), *m->value, *m->mask ? *m->mask : 0xffff);
	else
		pr_info("scl: message type %u count %u ignored\n", m->type, m->count);
	return 1;
}
EXPORT_SYMBOL(MHalVpeSclSendSwMessage);

int MHalVpeSclReceiveSwMessage(struct scl_inst *in, struct sw_msg *m)
{
	if (!inst_ok(in) || !m)
		return 0;
	m->count = m->type == 0;
	if (m->type == 0)
		*m->value = riu_r16(R(MAILBOX, 0x7b));
	return 1;
}
EXPORT_SYMBOL(MHalVpeSclReceiveSwMessage);

/* The QP histogram a port's scaler keeps (§3.15); the rotate output has none. */
int MHalVpeSclGetQpHistogram(struct scl_inst *in, u32 mi_port, u32 *out)
{
	int p = port_of(mi_port);

	if (!inst_ok(in) || p < 0 || p == SCL_PORT_IN)
		return 0;
	if (p == SCL_PORT_ROT)
		*out = 0;
	else
		*out = riu_r16(R(HVSP(p), 0x52)) | (u32)riu_r16(R(HVSP(p), 0x53)) << 16;
	return 1;
}
EXPORT_SYMBOL(MHalVpeSclGetQpHistogram);

u32 scl_dbg_level;

int MHalVpeSclDbgLevel(const u32 *level)
{
	scl_dbg_level = *level;
	return 1;
}
EXPORT_SYMBOL(MHalVpeSclDbgLevel);

int MHalVpeSclPreCropConfig(struct scl_inst *in, const struct crop_cfg *c)
{
	struct scl_rect *r;

	if (!inst_ok(in) || !c)
		return 0;
	if (c->port == 11)
		r = &in->in_crop;
	else if (c->port < SCL_OUT_PORTS)
		r = &in->port[c->port].crop;
	else
		return 0;
	r->en = c->en;
	r->x = c->x;
	r->y = c->y;
	r->w = c->w;
	r->h = c->h;
	return 1;
}
EXPORT_SYMBOL(MHalVpeSclPreCropConfig);

int MHalVpeSclPortSizeConfig(struct scl_inst *in, const struct size_cfg *c)
{
	int p;
	bool ok;

	if (!inst_ok(in) || !c)
		return 0;
	p = port_of(c->port);
	if (p < 0)
		return 1;
	/* Tiled 4:2:0 does not accept size changes or repeated sizes. */
	if (in->port[p].fmt == 6 || in->port[p].req_fmt == 6)
		return 0;
	ok = !hw_size_check(in, p, c->w, c->h);
	in->port[p].req_w = c->w;
	in->port[p].req_h = c->h;
	if (!ok)
		return 0;
	if (p == SCL_PORT_IN) {
		in->src_w = c->w;
		in->src_h = c->h;
	}
	in->port[p].size_mode = c->mode;
	in->port[p].w = c->w;
	in->port[p].h = c->h;
	return 1;
}
EXPORT_SYMBOL(MHalVpeSclPortSizeConfig);

int MHalVpeSclDmaPortConfig(struct scl_inst *in, const struct dma_cfg *c)
{
	int p, f;

	if (!inst_ok(in) || !c)
		return 0;
	p = port_of(c->port);
	f = hal_format(c->fmt);
	if (p < 0)
		return 0;
	in->port[p].req_fmt = f;
	if (f < 0)
		return 0;
	/* no compression in this scaler; the 420 tile format only on port 5 */
	if (c->compress || (f == 6 && p != 5))
		return 0;
	in->port[p].fmt = f;
	in->port[p].wmode = c->wmode;
	in->port[p].matchv = c->matchv;
	if (p < SCL_OUT_PORTS) {
		/* the port holds an encoder's lock while its write mode hands frames to that encoder */
		scl_lock_set(LOCK_VENC, p, c->wmode == WM_DUAL || c->wmode == WM_RING);
		scl_lock_set(LOCK_JPE, p, c->wmode >= WM_IMI && c->wmode <= WM_REMI);
		/* the low-latency mode: the port's line match, at once */
		if (c->wmode == WM_LOW) {
			riu_w16(R(WDMA(p), 0x42), c->matchv, 0xffff);
			riu_w16(R(TOP, 0x1d), BIT(p), 0x00ff);
		}
	}
	return 1;
}
EXPORT_SYMBOL(MHalVpeSclDmaPortConfig);

int MHalVpeSclPortMirrorFlipConfig(struct scl_inst *in, const struct mirror_cfg *c)
{
	int p;

	if (!inst_ok(in) || !c)
		return 0;
	p = port_of(c->port);
	if (p < 0)
		return 0;
	in->port[p].mirror = c->mirror;
	in->port[p].flip = c->flip;
	return 1;
}
EXPORT_SYMBOL(MHalVpeSclPortMirrorFlipConfig);

int MHalVpeSclRotationConfig(struct scl_inst *in, const u32 *rot)
{
	if (!inst_ok(in) || !rot)
		return 0;
	in->rot = *rot & 3;
	if (in->pipe != PIPE_ROT)
		pr_info("scl: rotation needs the rotate pipe\n");
	return 1;
}
EXPORT_SYMBOL(MHalVpeSclRotationConfig);

int MHalVpeSclProcess(struct scl_inst *in, struct cq_iface *q, const struct scl_frame_desc *bufs)
{
	u32 p;

	if (!inst_ok(in) || !in->attached || !bufs)
		return 0;
	in->cmdq = q;
	/* a port the frame leaves out keeps the buffers it had */
	for (p = 0; p < SCL_PORTS; p++) {
		static const u8 mi[SCL_PORTS] = { 0, 1, 2, 3, 4, 5, 10, 9 };

		if (bufs[mi[p]].en)
			in->port[p].buf = bufs[mi[p]];
		else
			in->port[p].buf.en = 0;
	}
	return hw_frame(in, q) ? 0 : 1;
}
EXPORT_SYMBOL(MHalVpeSclProcess);

int MHalVpeSclSetWaitDone(struct scl_inst *in, struct cq_iface *q, u32 type)
{
	if (!inst_ok(in) || !in->attached)
		return 0;
	hw_wait_done(in, q);
	return 1;
}
EXPORT_SYMBOL(MHalVpeSclSetWaitDone);
