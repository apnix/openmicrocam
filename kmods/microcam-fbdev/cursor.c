// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * The hardware cursor: a GWIN of the [FB_CURSOR] layer showing one of two icon buffers. A new icon goes into the
 * buffer not on screen, then the GWIN moves to it; the window is the icon placed at the pointer less its hotspot,
 * clipped to the output.
 */
#include <linux/kernel.h>
#include <linux/uaccess.h>
#include <linux/string.h>
#include "fbdev.h"

#define ICON_PITCH	(ICON_MAX * 4)

/*
 * The stretch window onto the output timing t, when it changed: a UI GOP stretches the cursor from fb0's ini size, as
 * it does fb0; a cursor GOP shows it 1:1.
 */
static void cursor_fit(struct cursor *c, struct gop_rect t)
{
	struct plane *fb0 = &fbd.planes[0];
	struct gop_rect out = { 0, 0, t.w, t.h };
	struct gop_rect src = layer_scales_up(c->layer) ? (struct gop_rect){ 0, 0, fb0->width, fb0->height } : out;

	if (!memcmp(&out, &c->out, sizeof(out)) && !memcmp(&src, &c->src, sizeof(src)))
		return;
	c->out = out;
	c->src = src;
	MHAL_RGN_GopSetBaseWindow(c->gop, &c->src, &c->out);
}

static int cursor_up(struct cursor *c)
{
	struct plane *fb0 = &fbd.planes[0];

	if (!c->pa && fbd.nplanes && fb0->pa)
		c->pa = fb0->pa + fb0->size - 2 * ICON_BYTES;
	if (!c->pa)
		return -ENOMEM;
	vsync_hook(c->layer);
	gop_base(c->layer, c->gop, c->gwin, c->out_yuv);
	memset(&c->now, 0, sizeof(c->now));
	c->now.alpha.on = 1;
	c->pixel_alpha = 0;
	c->now.fmt = c->fmt;
	if (layer_has_1555_alpha(c->layer)) {
		gop_1555_pair(c->gop, c->gwin, c->layer, 0xff, 0xff);
		c->now.alpha.alpha0 = c->now.alpha.alpha1 = 0xff;
	}
	c->va = mi_sys_Vmap(c->pa, 2 * ICON_BYTES, 0);
	if (!c->va)
		return -ENOMEM;
	memset(c->va, 0, 2 * ICON_BYTES);
	c->front = 1;
	memset(&c->src, 0, sizeof(c->src));
	memset(&c->out, 0, sizeof(c->out));
	c->ready = true;
	return 0;
}

/* the cursor's GWIN: a format new to it starts from the format's alpha defaults */
static void cursor_gwin(struct cursor *c, u32 w, u32 h, u32 x, u32 y, u64 addr)
{
	u32 ufmt = c->now.fmt, hw = ufmt_hw(ufmt);

	gwin_set_fmt(c->layer, c->gop, c->gwin, ufmt);
	MHAL_RGN_GopGwinSetPixelFormat(c->gop, c->gwin, hw);
	MHAL_RGN_GopGwinSetWindow(c->gop, c->gwin, w, h, ICON_PITCH, x, y);
	MHAL_RGN_GopGwinSetBuffer(c->gop, c->gwin, addr);
}

/* the icon into the buffer off screen, a GWIN line per icon line; the user's line is pitch pixels long */
static int cursor_load(struct cursor *c, const struct ufb_cursor *u)
{
	u32 px = ufmt_bpp(u->fmt) >> 3, back = (1 - c->front) * ICON_BYTES, y;

	for (y = 0; y < u->h; y++)
		if (copy_from_user((u8 *)c->va + back + y * ICON_PITCH,
				   (const u8 __user *)u->data + y * u->pitch * px, u->w * px))
			return -EFAULT;
	c->front = 1 - c->front;
	return 0;
}

/*
 * The part of the icon on screen: its window and where in the icon buffer the window starts. Clipped on the right,
 * the window starts on an even x; its width is always even, and 0 with the icon off the screen.
 */
static void cursor_place(struct cursor *c)
{
	struct gop_rect t = c->src;		/* the cursor's own space, before the GOP stretches it */
	int x = c->now.x - c->now.hot_x, y = c->now.y - c->now.hot_y;
	int skip_x = 0, skip_y = 0, w = c->now.w, h = c->now.h;

	if (x < 0) {
		skip_x = -x;
		w -= skip_x;
		x = 0;
	}
	if (y < 0) {
		skip_y = -y;
		h -= skip_y;
		y = 0;
	}
	if (x + w > (int)t.w) {
		w = t.w - x;
		x &= ~1;
	}
	if (y + h > (int)t.h)
		h = t.h - y;
	c->vis_x = x;
	c->vis_y = y;
	c->vis_w = max(w, 0) & ~1;
	c->vis_h = max(h, 0);
	c->vis_off = skip_y * ICON_PITCH + skip_x * (ufmt_bpp(c->now.fmt) >> 3);
	/* the window's start in the buffer on screen, which the dump shows; CURSOR_DUMP, as the SDK's driver does,
	 * writes that buffer while the window is clipped at the left or the top, else the first one */
	c->icon_addr = c->pa + c->front * ICON_BYTES + c->vis_off;
	c->dump_buf = c->vis_off ? c->front : 0;
}

/* the window onto the GOP, when it differs from the one it shows */
static void cursor_scan(struct cursor *c)
{
	struct cursor_win g = { .w = c->vis_w, .h = c->vis_h, .x = c->vis_x, .y = c->vis_y,
				.addr = c->pa + c->front * ICON_BYTES + c->vis_off };

	if (c->shown.addr && !memcmp(&g, &c->shown, sizeof(g)))
		return;
	cursor_gwin(c, g.w, g.h, g.x, g.y, g.addr);
	c->shown = g;
}

/*
 * The cursor's blending, kept as given: off is opaque (inverted on a UI GOP set up for ARGB1555); constant alpha sets only
 * ARGB1555's levels where the GOP has them; per-pixel alpha in ARGB1555 on a UI GOP becomes a constant one.
 */
static void cursor_alpha(struct cursor *c, const struct ufb_alpha *a)
{
	bool inverted = alpha_inverted(c->layer, gop_fmt(c->layer));
	bool levels = c->now.fmt == UF_ARGB1555 && layer_has_1555_alpha(c->layer);

	if (!a->on) {
		MHAL_RGN_GopSetAlphaType(c->gop, c->gwin, 0, inverted ? 0 : 0xff);
	} else {
		if (levels)
			gop_1555_pair(c->gop, c->gwin, c->layer, a->alpha0, a->alpha1);
		if (!a->per_pixel && c->pixel_alpha)
			MHAL_RGN_GopSetAlphaType(c->gop, c->gwin, 1, 0xff);	/* per-pixel alpha off */
		if (a->per_pixel) {
			if (c->now.fmt == UF_ARGB1555 && !levels)
				MHAL_RGN_GopSetAlphaType(c->gop, c->gwin, 0, inverted ? (u8)~a->global : a->global);
			else
				MHAL_RGN_GopSetAlphaType(c->gop, c->gwin, 1, a->global);
		}
		c->pixel_alpha = a->per_pixel;
	}
	c->now.alpha = *a;
}

int cursor_get(struct plane *p, struct ufb_cursor *u)
{
	struct cursor *c = &fbd.cur;

	if (!c->configured || !c->ready) {
		pr_err("microcam_fbdev: fb%d's cursor is not set up\n", p->index);
		return -EINVAL;
	}
	memset(u, 0, sizeof(*u));
	u->x = c->vis_x;
	u->y = c->vis_y;
	u->hot_x = c->now.hot_x;
	u->hot_y = c->now.hot_y;
	u->alpha = c->now.alpha;
	u->key = c->now.key;
	u->shown = c->now.shown;
	u->w = c->now.w;
	u->h = c->now.h;
	u->pitch = ICON_PITCH;
	u->fmt = c->now.fmt;
	return 0;
}

/*
 * One call sets any of: hidden, icon, position, shown, colour key, alpha; the window follows last. Each call first
 * fits the stretch window to the output timing; a key or an alpha record the cursor already has is not written again.
 */
int cursor_set(struct plane *p, struct gop_rect timing, const struct ufb_cursor *u)
{
	struct cursor *c = &fbd.cur;
	int err = 0;

	if (!u->mask)
		return 0;
	if (!c->configured)
		return -EINVAL;
	if (u->mask & CUR_ICON && (u->w > ICON_MAX || u->h > ICON_MAX)) {
		pr_err("microcam_fbdev: a %ux%u icon, the cursor takes up to %dx%d\n", u->w, u->h, ICON_MAX, ICON_MAX);
		return -EINVAL;
	}
	if (u->mask & CUR_POS && (u->x > U16_MAX || u->y > U16_MAX))
		return -EINVAL;
	mutex_lock(&c->lock);
	if (!c->ready)
		err = cursor_up(c);
	if (err)
		goto out;
	cursor_fit(c, timing);
	if (u->mask & CUR_HIDE && c->now.shown) {
		gop_show(c->gop, c->gwin, false);
		c->now.shown = 0;
	}
	/* the GOP takes the icon's format first; the window moves to the icon, and its size and hotspot are kept, only
	 * once it is in */
	if (u->mask & CUR_ICON) {
		c->now.fmt = u->fmt;
		gwin_set_fmt(c->layer, c->gop, c->gwin, u->fmt);
		err = cursor_load(c, u);
		if (err)
			goto done;
		c->now.w = u->w;
		c->now.h = u->h;
		c->now.hot_x = u->hot_x;
		c->now.hot_y = u->hot_y;
	}
	if (u->mask & CUR_POS) {
		c->now.x = u->x;
		c->now.y = u->y;
	}
	if (u->mask & (CUR_ICON | CUR_POS))
		cursor_place(c);
	if (u->mask & CUR_SHOW && !c->now.shown) {
		gop_show(c->gop, c->gwin, true);
		c->now.shown = 1;
	}
	if (u->mask & CUR_KEY && memcmp(&u->key, &c->now.key, sizeof(u->key))) {
		gop_key(c->gop, &u->key);
		c->now.key = u->key;
	}
	if (u->mask & CUR_ALPHA && memcmp(&u->alpha, &c->now.alpha, sizeof(u->alpha)))
		cursor_alpha(c, &u->alpha);
	if (u->mask & (CUR_ICON | CUR_POS))
		cursor_scan(c);
done:
	wait_frame(c->layer);
out:
	mutex_unlock(&c->lock);
	return err;
}

/* with the planes: off when the last user closes fb0, on again when one opens it or the system resumes */
void cursor_show(bool on)
{
	struct cursor *c = &fbd.cur;

	if (c->ready)
		gop_show(c->gop, c->gwin, on);
}

void cursor_drop(void)
{
	struct cursor *c = &fbd.cur;

	if (c->va)
		mi_sys_UnVmap(c->va);
	c->va = NULL;
	c->ready = false;
	memset(&c->shown, 0, sizeof(c->shown));
	c->icon_addr = 0;
	c->dump_buf = 0;
}

/* the buffer CURSOR_DUMP writes (cursor_place): NULL before the cursor is set up, nothing before it was placed */
const void *cursor_icon(u32 *bytes)
{
	struct cursor *c = &fbd.cur;

	*bytes = c->icon_addr ? ICON_BYTES : 0;
	return c->ready ? (u8 *)c->va + c->dump_buf * ICON_BYTES : NULL;
}
