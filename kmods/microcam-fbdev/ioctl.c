// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * The SDK's 'F' ioctls on a plane: visibility, screen location, alpha, colour key, layer attributes, the cursor, and
 * FBIO_WAITFORVSYNC. The ones that place a window read the output timing they place it on; a change goes to the GOP
 * and the call returns after the frame that shows it, or done all the same when no frame comes. The timing a plane
 * keeps is the one it follows (vsync_isr): a call reads its own.
 */
#include <linux/kernel.h>
#include <linux/uaccess.h>
#include <linux/string.h>
#include "fbdev.h"

#define FBIOGET_SCREEN_LOCATION		_IOR('F', 0x60, struct ufb_rect)
#define FBIOSET_SCREEN_LOCATION		_IOW('F', 0x61, struct ufb_rect)
#define FBIOGET_SHOW			_IOR('F', 0x62, u8)
#define FBIOSET_SHOW			_IOW('F', 0x63, u8)
#define FBIOGET_GLOBAL_ALPHA		_IOR('F', 0x64, struct ufb_alpha)
#define FBIOSET_GLOBAL_ALPHA		_IOW('F', 0x65, struct ufb_alpha)
#define FBIOGET_COLORKEY		_IOR('F', 0x66, struct ufb_key)
#define FBIOSET_COLORKEY		_IOW('F', 0x67, struct ufb_key)
#define FBIOGET_DISPLAYLAYER_ATTRIBUTES	_IOR('F', 0x68, struct ufb_layer)
#define FBIOSET_DISPLAYLAYER_ATTRIBUTES	_IOW('F', 0x69, struct ufb_layer)
#define FBIOGET_CURSOR_ATTRIBUTE	_IOR('F', 0x70, struct ufb_cursor)
#define FBIOSET_CURSOR_ATTRIBUTE	_IOW('F', 0x71, struct ufb_cursor)
#define ARG_MAX_BYTES			0x34

static int set_show(struct plane *p, u8 on)
{
	if (p->shown == on)
		return 0;
	p->shown = on;
	gop_show(p->gop, p->gwin, on);
	wait_frame(p->layer);
	return 0;
}

/* the output timing now, or the last one the plane knows while its device is stopped */
/* a new place on the output; the window can only grow from the source and must stay on screen */
static int set_location(struct plane *p, const struct ufb_rect *r)
{
	struct gop_rect t = screen_timing(p->layer);

	if (r->x == p->out.x && r->y == p->out.y && r->w == p->out.w && r->h == p->out.h)
		return 0;
	if (r->w < p->src.w || r->h < p->src.h || r->x + r->w > t.w || r->y + r->h > t.h)
		return -EINVAL;
	plane_follow(p, false);
	p->src.x = p->out.x = r->x;
	p->src.y = p->out.y = r->y;
	p->out.w = r->w;
	p->out.h = r->h;
	plane_fit(p);
	wait_frame(p->layer);
	return 0;
}

static int set_alpha(struct plane *p, struct ufb_alpha *a)
{
	if (!memcmp(a, &p->alpha, sizeof(*a)))
		return 0;
	gop_alpha(p->gop, p->gwin, p->layer, p->fmt, a);
	p->alpha = *a;
	wait_frame(p->layer);
	return 0;
}

/* the key the plane has is taken as set, whatever the format */
static int set_key(struct plane *p, const struct ufb_key *k)
{
	if (!memcmp(k, &p->key, sizeof(*k)))
		return 0;
	if (p->fmt == UF_YUV422 || p->fmt == UF_NO_KEY) {
		pr_err("microcam_fbdev: no colour key for fb%d's format %u\n", p->index, p->fmt);
		return -EINVAL;
	}
	gop_key(p->gop, k);
	p->key = *k;
	wait_frame(p->layer);
	return 0;
}

static void get_layer(struct plane *p, struct ufb_layer *l)
{
	struct fb_var_screeninfo *v = &p->info->var;
	struct gop_rect t = screen_timing(p->layer);

	memset(l, 0, sizeof(*l));
	l->x = p->out.x;
	l->y = p->out.y;
	l->out_w = p->out.w;
	l->out_h = p->out.h;
	l->buf_w = v->xres;
	l->buf_h = v->yres;
	l->screen_w = t.w;
	l->screen_h = t.h;
	l->premul = p->premul;
	l->fmt = p->fmt;
	l->out_yuv = p->out_yuv;
	l->dst = p->dst;
}

static bool same_rect(const struct gop_rect *a, const struct gop_rect *b)
{
	return a->x == b->x && a->y == b->y && a->w == b->w && a->h == b->h;
}

static bool same_gwin(const struct gwin_state *a, const struct gwin_state *b)
{
	return a->fmt == b->fmt && a->w == b->w && a->h == b->h && a->line == b->line && a->addr == b->addr;
}

#define LA_PLACE	(LA_POS | LA_OUT_SIZE | LA_BUF_SIZE | LA_FMT)

/*
 * The layer ioctl's GWIN shows the buffer from its start. One other than the GWIN as programmed (a pan elsewhere
 * counts) clears the whole buffer first; with a new buffer size or format it also becomes the plane's mode, shown
 * from the start. The stretch window is set again only when it moves or resizes.
 */
static void place_layer(struct plane *p, const struct gwin_state *g, const struct gop_rect *out, bool new_mode)
{
	struct fb_info *info = p->info;
	struct fb_var_screeninfo *v = &info->var;
	struct gop_rect src = { out->x, out->y, g->w, g->h };
	bool new_fmt = g->fmt != p->scanned.fmt;

	if (!same_gwin(g, &p->scanned)) {
		if (info->screen_base)
			memset(info->screen_base, 0, info->fix.smem_len);
		if (new_mode) {
			v->xres = v->xres_virtual = g->w;
			v->yres = g->h;
			v->yres_virtual = g->line ? g->h * min(3u, info->fix.smem_len / (g->line * g->h)) : 0;
			v->xoffset = v->yoffset = 0;
			var_set_fmt(v, g->fmt);
			info->fix.line_length = g->line;
			info->fix.visual = depth_visual(v->bits_per_pixel);
			p->fmt = g->fmt;
			plane_set_fmt(p);
		}
		gwin_program(p, g);
		if (new_fmt)
			plane_opaque(p);
	}
	if (!same_rect(&src, &p->src) || !same_rect(out, &p->out)) {
		plane_follow(p, false);
		p->src = src;
		p->out = *out;
		plane_fit(p);
	}
}

/*
 * Position, output size, buffer size, format, premultiplied alpha and output colour space in one call. The buffer
 * must fit the output timing and, with a new size or format, the GOP's pitch; the window can only grow from the
 * buffer and must stay on screen, and the frame fit the memory. A refusal of the window or the memory, like a change,
 * returns after a frame; only what changes reaches the GOP.
 */
static int set_layer(struct plane *p, const struct ufb_layer *l)
{
	struct fb_var_screeninfo *v = &p->info->var;
	struct gop_rect out = p->out, t = screen_timing(p->layer);
	u32 fmt = l->mask & LA_FMT ? l->fmt : p->fmt;
	u32 bw = l->mask & LA_BUF_SIZE ? l->buf_w : v->xres, bh = l->mask & LA_BUF_SIZE ? l->buf_h : v->yres;
	struct gwin_state g = { .fmt = fmt, .w = bw, .h = bh, .line = bw * ufmt_bpp(fmt) >> 3, .addr = p->pa };
	int err = 0;

	if (l->mask & LA_FMT && (fmt == UF_YUV422 || fmt == UF_NO_KEY))
		return -EINVAL;
	if (l->mask & (LA_BUF_SIZE | LA_FMT) && !pitch_fits(fmt, g.line))
		return -EINVAL;
	if (!bw || !bh || bw > t.w || bh > t.h || l->mask & LA_DST)
		return -EINVAL;
	if (l->mask & LA_POS) {
		out.x = l->x;
		out.y = l->y;
	}
	if (l->mask & LA_OUT_SIZE) {
		out.w = l->out_w;
		out.h = l->out_h;
	}
	if (l->mask & LA_PLACE) {
		if (out.w < bw || out.h < bh || out.x + out.w > t.w || out.y + out.h > t.h)
			err = -EINVAL;
		else if ((u64)g.line * bh > p->info->fix.smem_len)
			err = -ENOMEM;
		else
			place_layer(p, &g, &out, l->mask & (LA_BUF_SIZE | LA_FMT));
	}
	if (!err && l->mask & LA_PREMUL)
		p->premul = l->premul;
	if (!err && l->mask & LA_OUT_COLOR && p->out_yuv != l->out_yuv) {
		p->out_yuv = l->out_yuv;
		MHAL_RGN_GopSetOutputFormat(p->gop, !!p->out_yuv);
	}
	wait_frame(p->layer);
	return err;
}

int plane_ioctl(struct fb_info *info, unsigned int cmd, unsigned long arg)
{
	struct plane *p = info->par;
	void __user *up = (void __user *)arg;
	u32 size = _IOC_SIZE(cmd);
	union {
		u8 on;
		struct ufb_rect rect;
		struct ufb_alpha alpha;
		struct ufb_key key;
		struct ufb_layer layer;
		struct ufb_cursor cur;
		u8 raw[ARG_MAX_BYTES];
	} a;
	int err;

	if (_IOC_TYPE(cmd) != 'F')
		return -ENOTTY;
	if (size > ARG_MAX_BYTES)
		return -EINVAL;
	if (_IOC_DIR(cmd) & _IOC_WRITE && cmd != FBIO_WAITFORVSYNC && copy_from_user(&a, up, size))
		return -EFAULT;

	switch (cmd) {
	case FBIO_WAITFORVSYNC:
		return wait_frame(p->layer);
	case FBIOGET_SHOW:
		return put_user(p->shown, (u8 __user *)up);
	case FBIOSET_SHOW:
		return set_show(p, a.on);
	case FBIOGET_SCREEN_LOCATION:
		a.rect = (struct ufb_rect){ p->out.x, p->out.y, p->out.w, p->out.h };
		break;
	case FBIOSET_SCREEN_LOCATION:
		return set_location(p, &a.rect);
	case FBIOGET_GLOBAL_ALPHA:
		a.alpha = p->alpha;
		break;
	case FBIOSET_GLOBAL_ALPHA:
		return set_alpha(p, &a.alpha);
	case FBIOGET_COLORKEY:
		a.key = p->key;
		break;
	case FBIOSET_COLORKEY:
		return set_key(p, &a.key);
	case FBIOGET_DISPLAYLAYER_ATTRIBUTES:
		get_layer(p, &a.layer);
		break;
	case FBIOSET_DISPLAYLAYER_ATTRIBUTES:
		return set_layer(p, &a.layer);
	case FBIOGET_CURSOR_ATTRIBUTE:
		err = cursor_get(p, &a.cur);
		if (err)
			return err;
		break;
	case FBIOSET_CURSOR_ATTRIBUTE:
		return cursor_set(p, screen_timing(p->layer), &a.cur);
	default:
		return -ENOTTY;
	}
	return copy_to_user(up, &a, size) ? -EFAULT : 0;
}
