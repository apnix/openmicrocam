// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * The framebuffer operations of a plane: open and close, mode checks, palette, panning and mmap.
 */
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/string.h>
#include "fbdev.h"

static bool gops_up;		/* the display GOPs initialised (first open, again after a resume) */

/* bytes a pixel takes in a line: 4 and 2 for the true-colour depths, 1 for the palette ones */
u32 pixel_bytes(u32 bpp)
{
	return bpp == 32 ? 4 : bpp == 16 ? 2 : 1;
}

u32 depth_visual(u32 bpp)
{
	return bpp == 1 ? FB_VISUAL_MONO01 : bpp == 16 || bpp == 32 ? FB_VISUAL_TRUECOLOR : FB_VISUAL_PSEUDOCOLOR;
}

struct bits { u8 off, len; };
struct layout { u8 ufmt; struct bits r, g, b, a; };
static const struct layout layouts[] = {
	{ UF_ARGB8888, { 16, 8 }, { 8, 8 }, { 0, 8 }, { 24, 8 } },
	{ UF_RGB565,   { 11, 5 }, { 5, 6 }, { 0, 5 }, { 0, 0 } },
	{ UF_ARGB4444, { 8, 4 },  { 4, 4 }, { 0, 4 }, { 12, 4 } },
	{ UF_ARGB1555, { 10, 5 }, { 5, 5 }, { 0, 5 }, { 15, 1 } },
	{ UF_RGBA5551, { 11, 5 }, { 6, 5 }, { 1, 5 }, { 0, 1 } },
	{ UF_YUV422,   { 0, 16 }, { 0, 16 }, { 0, 16 }, { 0, 0 } },
	{ UF_I8,       { 0, 8 },  { 0, 8 }, { 0, 8 }, { 0, 0 } },
};

static const struct layout *layout_of(u32 ufmt)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(layouts); i++)
		if (layouts[i].ufmt == ufmt)
			return &layouts[i];
	return NULL;
}

static void put_bits(struct fb_bitfield *f, struct bits b)
{
	f->offset = b.off;
	f->length = b.len;
	f->msb_right = 0;
}

static void put_layout(struct fb_var_screeninfo *v, const struct layout *l)
{
	put_bits(&v->red, l->r);
	put_bits(&v->green, l->g);
	put_bits(&v->blue, l->b);
	put_bits(&v->transp, l->a);
}

/* a var for an ABI format the GOP shows; for a code without a GOP format only its size changes */
void var_set_fmt(struct fb_var_screeninfo *v, u32 ufmt)
{
	v->bits_per_pixel = ufmt_bpp(ufmt);
	if (ufmt_hw(ufmt) != HW_NONE)
		put_layout(v, layout_of(ufmt));
}

/*
 * The ABI format a var means: by its depth; at 16 bits without an alpha field YUV422 when red spans the pixel, with
 * one by where the alpha sits. 0: none.
 */
u32 var_ufmt(const struct fb_var_screeninfo *v)
{
	if (v->bits_per_pixel == 1 || v->bits_per_pixel == 8)
		return UF_I8;
	if (v->bits_per_pixel == 32)
		return UF_ARGB8888;
	if (v->bits_per_pixel != 16)
		return 0;
	if (!v->transp.length)
		return v->red.length == 16 ? UF_YUV422 : UF_RGB565;
	switch (v->transp.offset) {
	case 0:
		return UF_RGBA5551;
	case 12:
		return UF_ARGB4444;
	case 15:
		return UF_ARGB1555;
	default:
		return UF_RGB565;
	}
}

static int plane_check_var(struct fb_var_screeninfo *var, struct fb_info *info);

/*
 * The plane's GOP state from nothing, for a mode that fits its memory: base settings, format, ARGB1555's levels at
 * full, the stretch window over the output, scan-out and visibility.
 */
int plane_bring_up(struct plane *p)
{
	struct fb_info *info = p->info;

	if (plane_check_var(&info->var, info)) {
		pr_err("microcam_fbdev: fb%d's %ux%u mode does not fit its %u bytes\n", p->index, info->var.xres,
		       info->var.yres, info->fix.smem_len);
		return -EPERM;
	}
	out_timing(p->layer, &p->timing);
	p->set_up = true;
	vsync_hook(p->layer);
	gop_base(p->layer, p->gop, p->gwin, p->out_yuv);
	plane_set_fmt(p);
	if (p->fmt == UF_ARGB1555 && layer_has_1555_alpha(p->layer)) {
		gop_1555_pair(p->gop, p->gwin, p->layer, 0xff, 0xff);
		p->alpha.alpha0 = p->alpha.alpha1 = 0xff;
	}
	plane_follow(p, true);
	p->out.w = p->timing.w;
	p->out.h = p->timing.h;
	plane_fit(p);
	plane_scan(p, &info->var);
	gop_show(p->gop, p->gwin, p->shown);
	return 0;
}

static int plane_open(struct fb_info *info, int user)
{
	struct plane *p = info->par;
	int err;

	if (!user)
		return 0;
	debug_up();
	if (p->users++)
		return 0;
	if (p->from_mma && !p->pa) {
		if (mi_sys_MMA_Alloc(NULL, "fbdev", p->size, &p->pa)) {
			pr_err("microcam_fbdev: no %u bytes in the media heap for fb%d\n", p->size, p->index);
			p->users--;
			return -ENOMEM;
		}
		info->fix.smem_start = p->pa;
	}
	if (!gops_up) {
		MHAL_RGN_GopInitByType(GOP_TYPE_DISPLAY);
		gops_up = true;
	}
	p->va = mi_sys_Vmap(p->pa, p->size, 0);
	if (p->va)
		memset(p->va, 0, p->size);
	info->screen_base = p->va;
	plane_reset(p);
	err = plane_bring_up(p);
	if (err) {
		p->users--;
		p->shown = 0;
		return err;
	}
	cursor_show(true);
	return 0;
}

static int plane_release(struct fb_info *info, int user)
{
	struct plane *p = info->par;

	if (!user)
		return 0;
	if (!p->users)
		return -EINVAL;
	if (--p->users)
		return 0;
	if (p->va)
		mi_sys_UnVmap(p->va);
	p->va = NULL;
	info->screen_base = NULL;
	plane_follow(p, false);		/* closed, it keeps its window until the next open fits it again */
	cursor_show(false);
	return 0;
}

void planes_suspend(void)
{
	MHAL_RGN_GopDeinitByType(GOP_TYPE_DISPLAY);
	gops_up = false;
	memset(fbd.gop_fmt, 0, sizeof(fbd.gop_fmt));
}

/*
 * each plane that has memory set up again, the cursor shown after each; the first that fails ends the resume. The
 * next pan is time-stamped as the first after a load.
 */
int planes_resume(void)
{
	int i;

	fbd.pan_stamped = false;
	MHAL_RGN_GopInitByType(GOP_TYPE_DISPLAY);
	gops_up = true;
	for (i = 0; i < fbd.nplanes; i++) {
		if (!fbd.planes[i].pa)
			continue;
		if (plane_bring_up(&fbd.planes[i]))
			return -1;
		cursor_show(true);
	}
	return 0;
}

static int plane_check_var(struct fb_var_screeninfo *var, struct fb_info *info)
{
	/* a console update keeps the panning it has */
	if (var->vmode & FB_VMODE_CONUPDATE) {
		var->vmode |= FB_VMODE_YWRAP;
		var->xoffset = info->var.xoffset;
		var->yoffset = info->var.yoffset;
	}
	/* the colour fields of the layout the var means, before anything can fail */
	switch (var->bits_per_pixel) {
	case 1:
	case 8:
	case 16:
	case 32:
		put_layout(var, layout_of(var_ufmt(var)));
		break;
	default:
		return -EINVAL;
	}
	if (!pitch_fits(var_ufmt(var), var->xres * pixel_bytes(var->bits_per_pixel)))
		return -EINVAL;
	if (!var->xres)
		var->xres = info->var.xres;
	if (!var->yres)
		var->yres = info->var.yres;
	var->xres_virtual = max3(var->xres_virtual, var->xres, var->xoffset + var->xres);
	var->yres_virtual = max3(var->yres_virtual, var->yres, var->yoffset + var->yres);
	/* every line asked for in the memory; a mode with no width fits only with no lines, as stock */
	if (var->xres_virtual ? info->fix.smem_len / (var->xres_virtual * pixel_bytes(var->bits_per_pixel)) <
				var->yres_virtual : var->yres_virtual > 0)
		return -ENOMEM;
	return 0;
}

static int plane_set_par(struct fb_info *info)
{
	struct fb_var_screeninfo *v = &info->var;
	u32 frame;
	u8 pages;

	if (v->xres_virtual < v->xres)
		v->xres_virtual = v->xres;
	info->fix.line_length = v->xres_virtual * pixel_bytes(v->bits_per_pixel);
	info->fix.visual = depth_visual(v->bits_per_pixel);
	/* whole pages only, counted in a byte; too few lines: as many pages as the memory holds, up to three */
	frame = pixel_bytes(v->bits_per_pixel) * v->yres * v->xres_virtual;
	if (v->yres_virtual < v->yres)
		pages = frame ? min(3u, info->fix.smem_len / frame) : 0;
	else
		pages = v->yres ? v->yres_virtual / v->yres : 0;
	v->yres_virtual = pages * v->yres;
	return 0;
}

static u32 gray(u32 r, u32 g, u32 b)
{
	return (r * 77 + g * 151 + b * 28) >> 8;
}

static int plane_setcolreg(unsigned regno, unsigned r, unsigned g, unsigned b, unsigned t, struct fb_info *info)
{
	struct plane *p = info->par;
	struct fb_var_screeninfo *v = &info->var;

	if (v->grayscale)
		r = g = b = gray(r, g, b);
	switch (info->fix.visual) {
	case FB_VISUAL_TRUECOLOR:
	case FB_VISUAL_DIRECTCOLOR:
		/* the console's 16 colours as pixels of the mode; the GOP reads no palette here */
		if (regno >= 16)
			return -EINVAL;
		p->pseudo[regno] = r << v->red.offset | g << v->green.offset | b << v->blue.offset |
				   t << v->transp.offset;
		return 0;
	case FB_VISUAL_PSEUDOCOLOR:
		MHAL_RGN_GopSetPalette(p->gop, t, r, g, b, regno);
		return 0;
	}
	return 0;
}

static int plane_blank(int mode, struct fb_info *info)
{
	return 0;
}

/*
 * A pan shows var. A size other than the stretch window's source stretches the window from it, onto the same place;
 * the source then takes the plane's mode, so a pan of a foreign size stretches that frame only, and a new mode (the
 * kernel's set_par, then a pan of info->var itself) stays. A frame in another format from the GWIN's sets the GOP up
 * for it first. A hidden plane is shown.
 */
static int plane_pan(struct fb_var_screeninfo *var, struct fb_info *info)
{
	struct plane *p = info->par;
	u32 fmt = var_ufmt(var);

	if (!p->users)
		return 0;
	if (var->xres != p->src.w || var->yres != p->src.h) {
		p->src.w = var->xres;
		p->src.h = var->yres;
		plane_fit(p);
		p->src.w = info->var.xres;
		p->src.h = info->var.yres;
	}
	if (fmt != p->fmt) {
		p->fmt = fmt;
		plane_set_fmt(p);
	}
	plane_scan(p, var);
	if (!p->shown) {
		p->shown = 1;
		gop_show(p->gop, p->gwin, true);
	}
	wait_frame(p->layer);
	if (fbd.logo_kept) {
		mi_sys_FreeMMAPReservedArea(default_reserved_mem_name);
		fbd.logo_kept = false;
	}
	if (!fbd.pan_stamped) {
		fbd.pan_stamped = true;
		mi_sys_RecodeTimeStamp(__LINE__, __func__);
	}
	return 0;
}

static void plane_fill(struct fb_info *info, const struct fb_fillrect *r) { }
static void plane_copy(struct fb_info *info, const struct fb_copyarea *a) { }
static void plane_blit(struct fb_info *info, const struct fb_image *i) { }

/* the plane's memory from its start, whichever offset the caller asks; no longer than the plane */
static int plane_mmap(struct fb_info *info, struct vm_area_struct *vma)
{
	struct plane *p = info->par;

	if (!vma)
		return -ENOTTY;
	if (vma->vm_end - vma->vm_start > p->size)
		return -EINVAL;
	vma->vm_pgoff = mi_sys_Miu2Cpu_BusAddr(p->pa) >> PAGE_SHIFT;
	vma->vm_page_prot = pgprot_noncached(vma->vm_page_prot);
	return remap_pfn_range(vma, vma->vm_start, vma->vm_pgoff, vma->vm_end - vma->vm_start,
			       vma->vm_page_prot) ? -EAGAIN : 0;
}

static void plane_destroy(struct fb_info *info)
{
	vsync_unhook();
}

struct fb_ops plane_ops = {
	.owner		= THIS_MODULE,
	.fb_open	= plane_open,
	.fb_release	= plane_release,
	.fb_check_var	= plane_check_var,
	.fb_set_par	= plane_set_par,
	.fb_setcolreg	= plane_setcolreg,
	.fb_blank	= plane_blank,
	.fb_pan_display	= plane_pan,
	.fb_fillrect	= plane_fill,
	.fb_copyarea	= plane_copy,
	.fb_imageblit	= plane_blit,
	.fb_ioctl	= plane_ioctl,
	.fb_mmap	= plane_mmap,
	.fb_destroy	= plane_destroy,
};
