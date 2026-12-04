// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * DISP mop: the input ports — a MOPG window of layer 0 / 2 or the MOPS window of layer 1 / 3: opening, enable,
 * display window and source, crop, frame flip, ring input; a rotating window's crop and flip go to rotate.c
 * (§3.5, §11.2, §11.3).
 */
#include "mop.h"

/* the MHal pixel formats of a frame whose second plane is the first plus 16 and whose stride counts pairs */
#define FMT_YUYV	0
#define FMT_SP422	10

static void write_src(struct disp_ch *ch, const struct disp_port_ref *p, u16 sw, u16 sh)
{
	disp_w16(ch, mop_wreg(p->layer, p->port, W_SRCW), sw - 1, 0x1FFF);
	disp_w16(ch, mop_wreg(p->layer, p->port, W_SRCH), sh - 1, 0x1FFF);
}

static void write_scale(struct disp_ch *ch, const struct disp_port_ref *p, struct mop_win *w, u16 sw, u16 sh)
{
	disp_w16(ch, mop_wreg(p->layer, p->port, W_HSCALE), mop_scale(sw, w->w), 0x1FFF);
	disp_w16(ch, mop_wreg(p->layer, p->port, W_VSCALE), mop_scale(sh, w->h), 0x1FFF);
}

static void write_window(struct disp_ch *ch, const struct disp_port_ref *p, const MHAL_DISP_VidWinRect_t *r)
{
	disp_w16(ch, mop_wreg(p->layer, p->port, W_HST), r->x, 0x1FFF);
	disp_w16(ch, mop_wreg(p->layer, p->port, W_HEND), r->x + r->w - 1, 0x1FFF);
	disp_w16(ch, mop_wreg(p->layer, p->port, W_VST), r->y, 0x1FFF);
	disp_w16(ch, mop_wreg(p->layer, p->port, W_VEND), r->y + r->h - 1, 0x1FFF);
}

/* the first port of a MOP brings its units out of reset: the MOPS's only with the MOPG's, which it works through */
int disp_mop_port_open(const struct disp_port_ref *p)
{
	static const MHAL_DISP_VidWinRect_t first = { .w = 1, .h = 1 };
	u8 m = mop_of(p->layer);
	struct mop_win *w = mop_win(p->layer, p->port);

	if (!p->ch)
		return DISP_CFGERR;
	if (!mop_rot_ready())
		mop_rot_init();
	if (!layer_is_s(p->layer)) {
		if (mop_g_in_reset(m))
			mop_g_init();
	} else if (mop_s_in_reset(m)) {
		mop_s_init();
		if (mop_g_in_reset(m))
			mop_g_init();
	}
	/* disabled, a 1 × 1 window at 0, 0 of a 1 × 1 source */
	*w = (struct mop_win){ .used = true, .w = 1, .h = 1 };
	disp_w16(p->ch, mop_wreg(p->layer, p->port, W_EN), 0, 1);
	write_src(p->ch, p, 1, 1);
	write_window(p->ch, p, &first);
	if (!layer_is_s(p->layer))
		mop_lb_open(m, p->port);
	return DISP_OK;
}

/* the window keeps its place in the line-buffer order */
void disp_mop_port_close(const struct disp_port_ref *p)
{
	mop_win(p->layer, p->port)->used = false;
}

int disp_mop_port_enable(const struct disp_port_ref *p, bool on)
{
	struct mop_win *w = mop_win(p->layer, p->port);

	w->on = on;
	mop_lb_write(p->ch, p->layer);
	disp_w16(p->ch, mop_wreg(p->layer, p->port, W_EN), on, 1);
	return DISP_OK;
}

int disp_mop_port_attr(const struct disp_port_ref *p, const MHAL_DISP_InputPortAttr_t *a)
{
	struct mop_win *w = mop_win(p->layer, p->port);

	w->x = a->win.x;
	w->w = a->win.w;
	w->h = a->win.h;
	w->crop.w = a->src_w;
	w->crop.h = a->src_h;
	write_window(p->ch, p, &a->win);
	write_src(p->ch, p, a->src_w, a->src_h);
	write_scale(p->ch, p, w, a->src_w, a->src_h);
	if (!layer_is_s(p->layer)) {
		mop_lb_place(mop_of(p->layer), p->port);
		mop_lb_write(p->ch, p->layer);
	}
	return DISP_OK;
}

int disp_mop_port_show(const struct disp_port_ref *p, bool show)
{
	return DISP_NOTSUP;
}

int disp_mop_port_batch(struct disp_ch *ch, u8 layer, bool begin)
{
	return DISP_NOTSUP;
}

/* every plane's address and stride on 16 bytes */
static int frame_ok(const MHAL_DISP_VideoFrameData_t *f)
{
	int i, rc = DISP_OK;

	for (i = 0; i < 3; i++)
		if ((f->phy[i] | f->stride[i]) & 0xF) {
			mop_err("frame plane %d: address %llx, stride %u not on 16 bytes", i, f->phy[i], f->stride[i]);
			rc = DISP_CFGERR;
		}
	return rc;
}

int disp_mop_port_flip(const struct disp_port_ref *p, const MHAL_DISP_VideoFrameData_t *f)
{
	struct mop_win *w = mop_win(p->layer, p->port);
	const MHAL_DISP_VidWinRect_t *c = &w->crop;
	u32 stride, y, cb;
	u16 off;
	int rc;

	rc = frame_ok(f);
	if (rc)
		return rc;
	stride = f->stride[0];
	cb = f->phy[1];
	if (f->pixfmt == FMT_YUYV || f->pixfmt == FMT_SP422) {
		stride /= 2;
		cb = f->phy[0] + 16;
	}
	if (w->rot != ROT_NONE) {
		mop_rot_flip(p, w, f->phy[0], cb, stride);
		return DISP_OK;
	}
	/* the source starts inside a 16-byte unit: the window reads from the unit's start and drops off bytes */
	off = c->x & 0xF;
	y = f->phy[0] + c->x + stride * c->y;
	cb += c->x + stride * (c->y / 2);
	disp_w16(p->ch, mop_wreg(p->layer, p->port, W_LB), off << LB_OFFSET_SHIFT, LB_OFFSET);
	disp_w16(p->ch, mop_wreg(p->layer, p->port, W_YLO), y >> 4, 0xFFFF);
	disp_w16(p->ch, mop_wreg(p->layer, p->port, W_YHI), y >> 20, 0x0FFF);
	disp_w16(p->ch, mop_wreg(p->layer, p->port, W_CLO), cb >> 4, 0xFFFF);
	disp_w16(p->ch, mop_wreg(p->layer, p->port, W_CHI), cb >> 20, 0x0FFF);
	disp_w16(p->ch, mop_wreg(p->layer, p->port, W_PITCH), stride >> 4, 0x1FFF);
	if (off)
		write_src(p->ch, p, c->w + off, c->h);
	return DISP_OK;
}

int disp_mop_port_crop(const struct disp_port_ref *p, const MHAL_DISP_VidWinRect_t *c)
{
	struct mop_win *w = mop_win(p->layer, p->port);
	u8 m = mop_of(p->layer);

	if ((c->x | c->y | c->w | c->h) & 1) {
		mop_err("crop %ux%u at %u,%u not on even pixels", c->w, c->h, c->x, c->y);
		return DISP_CFGERR;
	}
	w->crop = *c;
	if (w->rot != ROT_NONE) {
		mop_rot_crop(p, w);
		return DISP_OK;
	}
	/* the rotation engine's crop off */
	disp_w16(p->ch, DISP_REG(BK_ROT(m), layer_is_s(p->layer) ? 0x4A : 0x2A), 0, 0xC000);
	write_src(p->ch, p, c->w, c->h);
	write_scale(p->ch, p, w, c->w, c->h);
	return DISP_OK;
}

/* the MOPS reads its frame from a ring of lines: on [15], its source [14] (set when access is 0), its height [12:0] */
int disp_mop_port_ring(const struct disp_port_ref *p, const MHAL_DISP_RingBufferAttr_t *r)
{
	u8 m = mop_of(p->layer);

	if (r->enable && !r->height) {
		mop_err("ring on with no height");
		return DISP_CFGERR;
	}
	disp_w16(p->ch, DISP_REG(BK_S(m), G_RING),
		 (r->enable ? 0x8000 : 0) | (r->access ? 0 : 0x4000) | (r->height & 0x1FFF), 0xDFFF);
	disp_w16(p->ch, DISP_REG(BK_S(m), G_RINGST), r->start_line, 0x1FFF);
	return DISP_OK;
}

int disp_mop_port_rotate(const struct disp_port_ref *p, const MHAL_DISP_RotateConfig_t *r)
{
	return mop_rotate(p, r->rotate);
}

int disp_mop_port_imi(const struct disp_port_ref *p, u32 addr)
{
	mop_imi_start(addr);
	return DISP_OK;
}
