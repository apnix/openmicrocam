// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * The display GOPs as this driver uses them: which GOP and DISP device a layer is, the output timing, the frame wait
 * that makes a change visible before the call returns, and the GOP settings a plane is made of.
 */
#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/interrupt.h>
#include "fbdev.h"

/* layer L is MHAL GOP 8 + L; past the last display GOP (11) it falls back to the UI GOP of device 0 */
u32 layer_gop(u8 layer)
{
	return layer + 8 > 11 ? 9 : layer + 8;
}

/* two GOPs (cursor, UI) per DISP device */
u32 layer_dev(u8 layer)
{
	u32 dev = layer_gop(layer) - 8;

	return dev >> 1 < DISP_DEVS ? dev >> 1 : 0;
}

/* the cursor GOPs take separate alpha values for ARGB1555's two alpha levels; the UI GOPs do not */
bool layer_has_1555_alpha(u8 layer)
{
	return layer == 0 || layer == 2;
}

/* only the UI GOPs scale their window up to the output */
bool layer_scales_up(u8 layer)
{
	return layer == 1 || layer == 3;
}

u32 ufmt_hw(u32 ufmt)
{
	switch (ufmt) {
	case UF_RGB565:		return HW_RGB565;
	case UF_ARGB4444:	return HW_ARGB4444;
	case UF_I8:		return HW_I8;
	case UF_ARGB8888:	return HW_ARGB8888;
	case UF_ARGB1555:	return HW_ARGB1555;
	case UF_YUV422:		return HW_YUV422;
	default:		return HW_NONE;
	}
}

/* bits per pixel of an ABI format; the codes without a GOP format (0, 3, 7, 8, 10, 11) keep the SDK's sizes */
u32 ufmt_bpp(u32 ufmt)
{
	switch (ufmt) {
	case UF_I8:		return 8;
	case UF_ARGB8888:
	case UF_7_32BPP:	return 32;
	default:		return 16;
	}
}

/* a UI GOP set up for ARGB1555 reads alpha inverted */
bool alpha_inverted(u8 layer, u32 fmt)
{
	return !layer_has_1555_alpha(layer) && fmt == UF_ARGB1555;
}

/* whether a line of len bytes in a format suits the GOP's pitch step (a format it cannot take sets none) */
bool pitch_fits(u32 ufmt, u32 len)
{
	int step = MHAL_RGN_GetChipCapability(CAP_PITCH_ALIGN, ufmt_hw(ufmt));

	return step == -1 || !step || len % step == 0;
}

/*
 * The output timing a layer's device runs now. With the device stopped the last known one stays: the plane keeps its
 * stretch window until the output comes back.
 */
void out_timing(u8 layer, struct gop_rect *t)
{
	struct disp_info di;
	void *ctx;

	if (!MHAL_DISP_DeviceGetInstance(layer_dev(layer), &ctx) || !ctx)
		return;
	MHAL_DISP_DeviceGetDisplayInfo(ctx, &di);
	t->x = 0;
	t->y = 0;
	t->w = di.width;
	t->h = di.height;
}

/* the screen the layer ioctl and the dump report: the device's timing, or 1920x1080 while it is stopped, as stock */
struct gop_rect screen_timing(u8 layer)
{
	struct gop_rect t = { 0, 0, 1920, 1080 };

	out_timing(layer, &t);
	return t;
}

static bool dev_running(u8 layer)
{
	void *ctx;

	return MHAL_DISP_DeviceGetInstance(layer_dev(layer), &ctx) && ctx;
}

/* longer than a frame of the slowest output: past it the device has stopped */
#define FRAME_WAIT_MS	100

/*
 * The next frame of the layer's device, when it runs. The GOP latches its registers at a frame's start, so a call
 * that changed them returns after it, the change on screen. A signal ends the wait, and so does a device that has
 * stopped sending frames.
 */
int wait_frame(u8 layer)
{
	struct vsync *v = &fbd.vs[layer_dev(layer)];
	int seen = atomic_read(&v->frames);
	long left;

	if (!dev_running(layer))
		return 0;
	left = wait_event_interruptible_timeout(v->wq, atomic_read(&v->frames) != seen,
						msecs_to_jiffies(FRAME_WAIT_MS));
	return left > 0 ? 0 : left ? left : -ETIMEDOUT;
}

static irqreturn_t vsync_isr(int irq, void *data)
{
	struct vsync *v = data;
	struct disp_info di;
	void *ctx;
	int i;

	if (!MHAL_DISP_DeviceGetInstance(v->dev, &ctx) || !ctx) {
		pr_err("microcam_fbdev: vsync on display %u, which is not running\n", v->dev);
		return IRQ_HANDLED;
	}
	atomic_inc(&v->frames);
	wake_up(&v->wq);
	MHAL_DISP_DeviceGetDisplayInfo(ctx, &di);
	/* the planes of this device follow its timing */
	for (i = 0; i < fbd.nplanes; i++) {
		struct plane *p = &fbd.planes[i];

		if (!p->follows || layer_dev(p->layer) != v->dev)
			continue;
		if (p->timing.w == di.width && p->timing.h == di.height)
			continue;
		p->timing.w = di.width;
		p->timing.h = di.height;
		schedule_work(&p->refit);
	}
	return IRQ_HANDLED;
}

/* the frame interrupt of the layer's device, taken once for the module's life */
int vsync_hook(u8 layer)
{
	struct vsync *v = &fbd.vs[layer_dev(layer)];

	if (v->hooked)
		return 0;
	if (!MHAL_DISP_GetDevIrqById(v->dev, &v->irq))
		return -ENODEV;
	snprintf(v->name, sizeof(v->name), "fbdev_dispVsync%u", v->dev);
	/* the flags of the mhal handler the line is shared with (the vendor's CamOsIrqRequest) */
	if (request_irq(v->irq, vsync_isr, IRQF_SHARED | IRQF_ONESHOT, v->name, v))
		return -EBUSY;
	v->hooked = true;
	return 0;
}

void vsync_unhook(void)
{
	int d;

	for (d = 0; d < DISP_DEVS; d++)
		if (fbd.vs[d].hooked) {
			free_irq(fbd.vs[d].irq, &fbd.vs[d]);
			fbd.vs[d].hooked = false;
		}
}

void gop_show(u32 gop, u32 gwin, bool on)
{
	if (on)
		MHAL_RGN_GopGwinEnable(gop, gwin);
	else
		MHAL_RGN_GopGwinDisable(gop, gwin);
}

/* the colour key: on, pixels of its RGB show what is under them; off clears its RGB too */
void gop_key(u32 gop, const struct ufb_key *k)
{
	if (k->on)
		MHAL_RGN_GopSetColorkey(gop, 1, k->r, k->g, k->b);
	else
		MHAL_RGN_GopSetColorkey(gop, 0, 0, 0, 0);
}

/*
 * ARGB1555's two alpha levels. A cursor GOP takes them as such; a UI GOP has no such registers, and its pixel alpha
 * for that format reads inverted: level 1 goes as the pixel alpha, its inverse as the constant one.
 */
void gop_1555_pair(u32 gop, u32 gwin, u8 layer, u8 alpha0, u8 alpha1)
{
	if (layer_has_1555_alpha(layer)) {
		MHAL_RGN_GopSetArgb1555AlphaVal(gop, gwin, 1, alpha1);
		MHAL_RGN_GopSetArgb1555AlphaVal(gop, gwin, 0, alpha0);
	} else {
		/* both set the alpha mode: per-pixel is the one that stays */
		MHAL_RGN_GopSetAlphaType(gop, gwin, 0, (u8)~alpha1);
		MHAL_RGN_GopSetAlphaType(gop, gwin, 1, alpha1);
	}
}

/*
 * A plane's blending as the user's alpha record asks. Off is opaque; the GOP's last real format decides whether its
 * alpha reads inverted. A plane in ARGB1555 on a UI GOP goes its own way: its constant alpha is written inverted,
 * and per-pixel alpha comes from the record's level 1, which its zero-opaque flag turns into its inverse (what the
 * record then holds).
 */
void gop_alpha(u32 gop, u32 gwin, u8 layer, u32 ufmt, struct ufb_alpha *a)
{
	bool inverted = alpha_inverted(layer, gop_fmt(layer));

	if (!a->on) {
		MHAL_RGN_GopSetAlphaType(gop, gwin, 0, inverted ? 0 : 0xff);
		return;
	}
	if (ufmt == UF_ARGB1555 && !layer_has_1555_alpha(layer)) {
		if (!a->per_pixel) {
			MHAL_RGN_GopSetAlphaType(gop, gwin, 0, (u8)~a->global);
			return;
		}
		MHAL_RGN_GopSetAlphaZeroOpaque(gop, a->zero_opaque, 0, 0);
		if (a->zero_opaque)
			a->alpha1 = ~a->alpha1;
		gop_1555_pair(gop, gwin, layer, a->alpha0, a->alpha1);
		return;
	}
	if (ufmt == UF_ARGB1555)
		gop_1555_pair(gop, gwin, layer, a->alpha0, a->alpha1);
	if (a->per_pixel)
		MHAL_RGN_GopSetAlphaType(gop, gwin, 1, a->global);
	else
		MHAL_RGN_GopSetAlphaType(gop, gwin, 0, inverted ? (u8)~a->global : a->global);
}

/* what every GWIN of ours starts from: opaque pixel alpha, no key, the output's colour space */
void gop_base(u8 layer, u32 gop, u32 gwin, u32 out_yuv)
{
	static const struct ufb_key none;

	MHAL_RGN_GopSetAlphaType(gop, gwin, 1, 0xff);
	gop_key(gop, &none);
	MHAL_RGN_GopSetOutputFormat(gop, out_yuv);
}

/* the plane's source rectangle placed on the output; a layer past the four display GOPs has no stretch window */
void plane_fit(struct plane *p)
{
	if (p->layer < 4)
		MHAL_RGN_GopSetBaseWindow(p->gop, &p->src, &p->out);
}

static void plane_refit(struct work_struct *w)
{
	struct plane *p = container_of(w, struct plane, refit);

	p->out.w = p->timing.w;
	p->out.h = p->timing.h;
	plane_fit(p);
}

/* keep the stretch window full-screen across output timing changes */
void plane_follow(struct plane *p, bool on)
{
	if (on)
		INIT_WORK(&p->refit, plane_refit);
	p->follows = on;
}

/*
 * A format new to a display GOP: its zero-alpha handling and ARGB1555's two levels start from their defaults. The
 * GOP remembers the last format it got this way, whoever set it (a plane or the cursor on the same layer); a code
 * without a GOP format leaves it as it is.
 */
void gwin_set_fmt(u8 layer, u32 gop, u32 gwin, u32 ufmt)
{
	u32 hw = ufmt_hw(ufmt);

	if (layer >= 4 || hw == HW_NONE || fbd.gop_fmt[layer] == ufmt)
		return;
	MHAL_RGN_GopSetAlphaZeroOpaque(gop, 0, hw == HW_RGB565 || hw == HW_YUV422, hw);
	if (ufmt == UF_ARGB1555)
		gop_1555_pair(gop, gwin, layer, 0, 0xff);
	fbd.gop_fmt[layer] = ufmt;
}

void plane_set_fmt(struct plane *p)
{
	gwin_set_fmt(p->layer, p->gop, p->gwin, p->fmt);
}

/* the format the layer's GOP was last set up for, 0: none */
u32 gop_fmt(u8 layer)
{
	return layer < 4 ? fbd.gop_fmt[layer] : 0;
}

/* after a format change through the layer ioctl the GWIN blends opaque until alpha is set again */
void plane_opaque(struct plane *p)
{
	MHAL_RGN_GopSetAlphaType(p->gop, p->gwin, 0, alpha_inverted(p->layer, gop_fmt(p->layer)) ? 0 : 0xff);
	MHAL_RGN_GopSetAlphaType(p->gop, p->gwin, 1, 0xff);
}

/* bytes per pixel of a horizontal pan: the GOP format's when the var means one, else the var's whole bytes */
static u32 pan_bytes(const struct fb_var_screeninfo *var)
{
	u32 ufmt = var_ufmt(var);

	return ufmt_hw(ufmt) != HW_NONE ? ufmt_bpp(ufmt) >> 3 : var->bits_per_pixel >> 3;
}

/* program the GWIN and keep it as programmed: the layer ioctl compares its new one against it */
void gwin_program(struct plane *p, const struct gwin_state *g)
{
	MHAL_RGN_GopGwinSetPixelFormat(p->gop, p->gwin, ufmt_hw(g->fmt));
	MHAL_RGN_GopGwinSetWindow(p->gop, p->gwin, g->w, g->h, g->line, 0, 0);
	MHAL_RGN_GopGwinSetBuffer(p->gop, p->gwin, g->addr);
	p->scanned = *g;
}

/* point the GWIN at the part of the plane's memory var shows */
void plane_scan(struct plane *p, const struct fb_var_screeninfo *var)
{
	struct gwin_state g = { .fmt = p->fmt, .w = var->xres, .h = var->yres, .line = p->info->fix.line_length };

	g.addr = p->pa + var->yoffset * g.line + var->xoffset * pan_bytes(var);
	gwin_program(p, &g);
}
