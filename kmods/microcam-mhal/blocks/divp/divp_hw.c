// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * DIP hardware programming, constraint validation, DDA/HVSP scaling solver,
 * and interrupt handling for the YIZHAN 4K microscope camera
 * (SigmaStar SSC8836 / Mercury6).
 *
 * Specification: docs/firmware/components/mhal-core.md §8.5, §8.6.
 */
#include <linux/bitops.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/math64.h>

#include <mhal/core.h>
#include "divp_internal.h"

/* BT.601 RGB->YUV coefficients programmed into bank 1213 (AA..BA). */
static const u16 dip_r2y_coeff[9] = {
	0x01C2U, 0x1E87U, 0x1FB7U,
	0x0107U, 0x0204U, 0x0064U,
	0x1F68U, 0x1ED6U, 0x01C2U,
};

/* BT.601 limited-range YUV->RGB coefficients programmed into bank 1211 (04..18). */
static const u16 dip_y2r_coeff[11] = {
	0x1080U, 0x8080U, 0x0CC4U, 0x0950U, 0x3FFCU, 0x397EU,
	0x0950U, 0x3CDEU, 0x3FFEU, 0x0950U, 0x1024U,
};

/* What the engine needs to know of each format. */
struct dip_fmt_desc {
	u8 bpp;		/* bytes per pixel of the first plane */
	u8 chroma420;	/* a second, half-height chroma plane */
	u8 vu;		/* V comes before U */
	u8 rgb32;
	u8 in_ok;	/* taken as the scaler's input */
	u8 out_ok;	/* taken as the scaler's output */
	u8 rot_ok;	/* taken by the rotator */
	u8 rot_code;	/* the rotator's format code */
	u8 rot_align;	/* the rotator's pitch multiple */
	u16 rd_fmt;	/* RDMA format words 1213:04, 1213:06 */
	u16 rd_order;
	u16 wr_fmt;	/* WDMA format words 1225:04, 1225:06 */
	u16 wr_order;
};

static const struct dip_fmt_desc dip_fmts[DIP_FMT_COUNT] = {
	[DIP_FMT_NONE]     = { .bpp = 1 },
	[DIP_FMT_YUYV]     = { .bpp = 2, .in_ok = 1, .out_ok = 1, .rot_ok = 1, .rot_code = 4,
			       .rot_align = 8, .rd_fmt = 0x0E80, .wr_fmt = 0x0384 },
	[DIP_FMT_YVYU]     = { .bpp = 2, .vu = 1, .in_ok = 1, .out_ok = 1,
			       .rd_fmt = 0x0E80, .wr_fmt = 0x0385 },
	[DIP_FMT_UYVY]     = { .bpp = 2, .in_ok = 1, .out_ok = 1,
			       .rd_fmt = 0x1E80, .wr_fmt = 0x0386 },
	[DIP_FMT_VYUY]     = { .bpp = 2, .vu = 1, .in_ok = 1, .out_ok = 1,
			       .rd_fmt = 0x1E80, .wr_fmt = 0x0387 },
	[DIP_FMT_RGB565]   = { .bpp = 2, .rot_ok = 1, .rot_code = 1, .rot_align = 8,
			       .rd_fmt = 0x0C00, .wr_fmt = 0x0304 },
	[DIP_FMT_ARGB8888] = { .bpp = 4, .rgb32 = 1, .in_ok = 1, .out_ok = 1, .rot_ok = 1,
			       .rot_code = 0, .rot_align = 4, .rd_fmt = 0x0C00, .rd_order = 0xA100,
			       .wr_fmt = 0x4304, .wr_order = 0xA100 },
	[DIP_FMT_ABGR8888] = { .bpp = 4, .rgb32 = 1, .in_ok = 1, .out_ok = 1,
			       .rd_fmt = 0x0C00, .rd_order = 0x8900,
			       .wr_fmt = 0x4304, .wr_order = 0x8900 },
	[DIP_FMT_NV12]     = { .bpp = 1, .chroma420 = 1, .in_ok = 1, .out_ok = 1, .rot_ok = 1,
			       .rot_code = 8, .rot_align = 16, .rd_fmt = 0x0204, .wr_fmt = 0x000C },
	[DIP_FMT_NV21]     = { .bpp = 1, .chroma420 = 1, .vu = 1, .in_ok = 1, .out_ok = 1,
			       .rd_fmt = 0x0204, .wr_fmt = 0x000D },
	[DIP_FMT_TILED420] = { .bpp = 1, .chroma420 = 1, .out_ok = 1,
			       .rd_fmt = 0x0204, .wr_fmt = 0x000C },
};

static const struct dip_fmt_desc *dip_fmt(u32 fmt)
{
	return &dip_fmts[fmt < DIP_FMT_COUNT ? fmt : DIP_FMT_NONE];
}

u32 dip_fmt_bpp(u32 fmt)
{
	return dip_fmt(fmt)->bpp;
}

/* The TOP mux bits 1210:0C[11:10] for each input source. */
static u16 dip_src_mux(u32 source)
{
	static const u16 mux[4] = { 0x0C00U, 0x0000U, 0x0800U, 0x0400U };

	return mux[source & 3U];
}

void dip_hw_init(void)
{
	u32 i;

	/* forceDipr keeps the source it set */
	if (!dip_force_dipr) {
		dip_reg_wr_direct(DIP_REG(DIP_BANK_TOP, 0x0C), dip_src_mux(1U), 0x0C00U);
		dip_reg_wr_direct(DIP_REG(DIP_BANK_RDMA, 0x02), 0x0000U, 0x8000U);
	}
	for (i = 0; i < ARRAY_SIZE(dip_y2r_coeff); i++)
		dip_reg_wr_direct(DIP_REG(DIP_BANK_Y2R, 0x04U + i * 2U),
				  dip_y2r_coeff[i], 0xFFFFU);
	dip_reg_wr_direct(DIP_REG(DIP_BANK_RDMA, 0x04), 0x8000U, 0x8000U);
	dip_reg_wr_direct(DIP_REG(DIP_BANK_RDMA, 0x64), 0x0001U, 0x0001U);
	for (i = 0; i < ARRAY_SIZE(dip_r2y_coeff); i++)
		dip_reg_wr_direct(DIP_REG(DIP_BANK_RDMA, 0xAAU + i * 2U),
				  dip_r2y_coeff[i], 0xFFFFU);
	dip_reg_wr_direct(DIP_REG(DIP_BANK_CROP, 0x04), 0x0001U, 0x0001U);
	dip_reg_wr_direct(DIP_REG(DIP_BANK_WDMA, 0x02), 0x000EU, 0x801EU);
	dip_reg_wr_direct(DIP_REG(DIP_BANK_WDMA, 0x64), 0x0001U, 0x0001U);
	dip_reg_wr_direct(DIP_REG(DIP_BANK_ROT, 0x00), 0x0100U, 0x0100U);
}

void dip_hw_deinit(void)
{
	dip_reg_wr_direct(DIP_REG(DIP_BANK_CROP, 0x04), 0x0001U, 0x0001U);
	dip_reg_wr_direct(DIP_REG(DIP_BANK_WDMA, 0x02), 0x000EU, 0x801EU);
}

void dip_hw_force_dipr(void)
{
	dip_reg_wr_direct(DIP_REG(DIP_BANK_TOP, 0x0C), 0x0C00U, 0x0C00U);
	dip_reg_wr_direct(DIP_REG(DIP_BANK_RDMA, 0x02), 0x8000U, 0x8000U);
}

/* With the register log on, the moment a frame starts and the moment its interrupt is cleared. */
static void dip_log_moment(const char *what)
{
	struct timespec64 now;

	if (!(dip_dbg_mask & BIT(1)))
		return;
	ktime_get_ts64(&now);
	pr_info("mhal-divp: %s at %lu.%09ld\n", what, (unsigned long)now.tv_sec, now.tv_nsec);
}

void dip_hw_clear_isr(struct cq_iface *cmdq)
{
	dip_log_moment("frame-done cleared");
	if (!cmdq) {
		dip_reg_wr_direct(DIP_REG(DIP_BANK_ROT, 0x3C), 0x0300U, 0x0300U);
		dip_reg_wr_direct(DIP_REG(DIP_BANK_TOP, 0x92), 0x3000U, 0xFFFFU);
		dip_reg_wr_direct(DIP_REG(DIP_BANK_TOP, 0x94), 0x0000U, 0xFFFFU);
		dip_reg_wr_direct(DIP_REG(DIP_BANK_TOP, 0x96), 0x8000U, 0xFFFFU);
	} else {
		dip_reg_wr(cmdq, DIP_REG(DIP_BANK_TOP, 0x5E), 0x8880U, 0xFFFFU);
	}
}

/* ---- What a frame may ask: each refusal says why ---- */

static int dip_refuse(const char *why)
{
	pr_err("mhal-divp: frame refused: %s\n", why);
	return -1;
}

static bool dip_misaligned(const struct dip_surface *s)
{
	return (s->addr[0] & 0xFU) ||
	       (dip_fmt(s->fmt)->chroma420 && (s->addr[1] & 0xFU));
}

static int dip_check_rotation(const struct dip_job *j)
{
	const struct dip_fmt_desc *f = dip_fmt(j->src.fmt);
	const struct dip_surface *s = &j->src;

	if (j->set.source)
		return dip_refuse("the rotator reads DRAM only");
	if (j->crop_on || j->hvsp.h_on || j->hvsp.v_on)
		return dip_refuse("the rotator neither crops nor scales");
	if (j->set.mirror || j->set.flip)
		return dip_refuse("the rotator does not mirror");
	if (!f->rot_ok || j->dst.fmt != j->src.fmt)
		return dip_refuse("format for the rotator");
	if (s->width < 16U || s->width > 0x2000U || s->height < 16U ||
	    s->height > 0x2000U || s->pitch < 16U || s->pitch > 0x2000U)
		return dip_refuse("input size for the rotator");
	if ((s->width | s->height) & 1U ||
	    s->pitch % f->rot_align || j->dst.pitch % f->rot_align)
		return dip_refuse("size alignment for the rotator");
	return 0;
}

static int dip_check_scaling(const struct dip_job *j)
{
	const struct dip_fmt_desc *in = dip_fmt(j->src.fmt);
	const struct dip_fmt_desc *out = dip_fmt(j->dst.fmt);
	bool dram = !j->set.source;

	if (!in->in_ok || !out->out_ok)
		return dip_refuse("format");
	if (j->src.width < 16U || j->src.height < 2U ||
	    j->dst.width < 16U || j->dst.height < 2U ||
	    j->dst.pitch < 16U || (dram && j->src.pitch < 16U))
		return dip_refuse("size too small");
	if ((in->chroma420 && (j->src.width > 0x1080U || j->crop.w > 0x1080U)) ||
	    (out->chroma420 && j->dst.width > 0x1000U))
		return dip_refuse("4:2:0 width too large");
	if ((j->src.width & 0xFU) || (j->dst.width & 1U) ||
	    (dram && (j->src.pitch & 0xFU)) ||
	    (j->dst.pitch & (j->dst.fmt == DIP_FMT_TILED420 ? 0x7FU : 0xFU)))
		return dip_refuse("size alignment");
	if ((j->hvsp.h_on && j->hvsp.in_w > (u32)j->hvsp.out_w * 4096U) ||
	    (j->hvsp.v_on && j->hvsp.in_h > (u32)j->hvsp.out_h * 4096U))
		return dip_refuse("downscale beyond 1/4096");
	return 0;
}

int dip_hw_check(const struct dip_job *j)
{
	const struct dip_rect *c = &j->crop;

	if (j->set.source > 3U)
		return dip_refuse("input source");
	if ((!j->set.source && dip_misaligned(&j->src)) || dip_misaligned(&j->dst))
		return dip_refuse("buffer address not on 16 bytes");
	if ((c->x | c->y | c->w | c->h) & 1U)
		return dip_refuse("odd crop");
	/* A crop that is on has a size and lies inside the input. */
	if (j->crop_on && (!c->w || !c->h ||
			   (u32)c->x + c->w > j->src.width ||
			   (u32)c->y + c->h > j->src.height))
		return dip_refuse("crop outside the input");
	return j->rot90 ? dip_check_rotation(j) : dip_check_scaling(j);
}

/* ---- DDA / HVSP scaling solver ---- */

static u16 dip_refine_dda_dim(u16 in_dim, u16 target)
{
	s32 n = (s32)in_dim;
	s32 c = (s32)target;

	if (n <= 1)
		return (u16)c;

	while (c > 0) {
		s32 q0 = (n + 4096 * c - 1) / n;
		s32 q1 = (n + 4096 * c - 2) / (n - 1);

		if (q0 != q1)
			break;
		c--;
	}
	return (u16)c;
}

static void dip_solve_scaling(struct dip_job *job)
{
	struct dip_scaler *dda = &job->dda, *hvsp = &job->hvsp;
	struct dip_filter *f = &job->filt;
	u16 in_w = hvsp->in_w;
	u16 in_h = hvsp->in_h;
	u16 out_w = hvsp->out_w;
	u16 out_h = hvsp->out_h;
	u32 o4_w = (u32)out_w * 4U;
	u32 o4_h = (u32)out_h * 4U;
	u16 mid_w, mid_h;

	if (in_w <= 4096U && (u32)in_w <= o4_w && (u32)in_h <= o4_h) {
		mid_w = in_w;
		mid_h = in_h;
	} else if (o4_h < (u32)in_h) {
		u32 cap_w = min_t(u32, min_t(u32, o4_w, in_w), 1024U);

		mid_w = dip_refine_dda_dim(in_w, (u16)cap_w);
		mid_h = dip_refine_dda_dim(in_h, (u16)o4_h);
	} else {
		u32 lim_w = (out_w <= 2048U) ? 2048U : 4096U;
		u32 cap_w = min_t(u32, min_t(u32, o4_w, in_w), lim_w);

		mid_w = dip_refine_dda_dim(in_w, (u16)cap_w);
		mid_h = in_h;
	}

	if (dip_dda_override_w)
		mid_w = (u16)dip_dda_override_w;
	if (dip_dda_override_h)
		mid_h = (u16)dip_dda_override_h;

	dda->in_w = in_w;
	dda->in_h = in_h;
	dda->out_w = mid_w;
	dda->out_h = mid_h;
	dda->h_on = in_w != mid_w;
	dda->v_on = in_h != mid_h;
	dda->h_step = in_w ? (u64)(((s32)in_w - 1 + 4096 * (s32)mid_w) / (s32)in_w) : 0U;
	dda->v_step = in_h ? (u64)(((s32)in_h - 1 + 4096 * (s32)mid_h) / (s32)in_h) : 0U;

	hvsp->in_w = mid_w;
	hvsp->in_h = mid_h;
	hvsp->h_on = mid_w != out_w;
	hvsp->v_on = mid_h != out_h;
	hvsp->h_step = out_w ? div_u64((u64)mid_w << 20, out_w) : 0U;
	hvsp->v_step = out_h ? div_u64((u64)mid_h << 20, out_h) : 0U;

	f->luma_limit = DIP_LUMA_STEP_LIMIT;
	f->wide = mid_w > 2048U;
	f->h_luma = hvsp->h_on ? (hvsp->h_step <= f->luma_limit ? 1U : 2U) : 0U;
	f->h_chroma = hvsp->h_on;
	if (!hvsp->v_on)
		f->v_luma = 0U;
	else if (hvsp->v_step <= f->luma_limit || f->wide)
		f->v_luma = 1U;
	else
		f->v_luma = 2U;
	f->v_chroma = hvsp->v_on;
}

/* ---- Programming a frame ----
 *
 * The engine acts on two moments only: the reset pulse that starts a frame and
 * the start write that ends it. Between them it is stopped, and the setup is
 * written bank by bank.
 */

static void dip_prog_reset(struct cq_iface *q)
{
	dip_reg_wr(q, DIP_REG(DIP_BANK_TOP, 0x02), 0x0010U, 0x0010U);
	/* the DDA sizes are cleared while the engine is held in reset */
	dip_reg_wr(q, DIP_REG(DIP_BANK_HVSP, 0xC4), 0x0000U, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_HVSP, 0xC8), 0x0000U, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_TOP, 0x02), 0x0000U, 0x0010U);
}

/* TOP: the frame-done interrupt, the input mux and the rotator select. */
static void dip_prog_top(const struct dip_job *j)
{
	struct cq_iface *q = j->cmdq;
	u16 irq_on = 0U, mask_e0 = 0xFFFFU, mask_e4 = 0xFFFFU, mask_58 = 0xFFFFU;
	u16 sel = j->rot90 ? 0x8000U : 0x0000U, sel_mask = 0x8000U;

	if (j->irq && j->rot90) {
		irq_on = 0x2000U;
		mask_e4 = 0x7FFFU;
		mask_58 = 0x7FFFU;
	} else if (j->irq) {
		irq_on = j->set.source ? 0x2000U : 0x6000U;
		mask_e0 = 0xEFFFU;
		mask_58 = 0xF7FFU;
	}
	if (!dip_force_dipr) {
		sel |= dip_src_mux(j->set.source);
		sel_mask |= 0x0C00U;
	}

	dip_reg_wr(q, DIP_REG(DIP_BANK_TOP, 0x06), irq_on, 0xFF00U);
	dip_reg_wr(q, DIP_REG(DIP_BANK_TOP, 0x0C), sel, sel_mask);
	dip_reg_wr(q, DIP_REG(DIP_BANK_TOP, 0x58), mask_58, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_TOP, 0xE0), mask_e0, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_TOP, 0xE2), 0xFFFFU, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_TOP, 0xE4), mask_e4, 0xFFFFU);
}

/* RDMA: the DRAM reader; the RGB->YUV matrix is on for 32-bit RGB input. */
static void dip_prog_rdma(const struct dip_job *j)
{
	struct cq_iface *q = j->cmdq;
	const struct dip_fmt_desc *f = dip_fmt(j->src.fmt);
	const struct dip_surface *s = &j->src;
	u32 luma = s->addr[0] >> 4, chroma = s->addr[1] >> 4;
	s32 luma_units = ((s32)s->height * (s32)s->pitch * (s32)f->bpp) / 16;
	u32 luma_last = (u32)((s32)luma + luma_units - 1);
	u32 chroma_last = f->chroma420 ?
		(u32)((s32)chroma + ((s32)s->height * (s32)s->pitch) / 32 - 1) : 0U;

	if (!dip_force_dipr)
		dip_reg_wr(q, DIP_REG(DIP_BANK_RDMA, 0x02),
			   !j->set.source && !j->rot90 ? 0x8000U : 0x0000U, 0x8000U);
	if (j->set.source)
		return;

	dip_reg_wr(q, DIP_REG(DIP_BANK_RDMA, 0x04), f->rd_fmt, 0x1F84U);
	dip_reg_wr(q, DIP_REG(DIP_BANK_RDMA, 0x06), f->rd_order, 0xBF00U);
	dip_reg_wr(q, DIP_REG(DIP_BANK_RDMA, 0x08), s->width, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_RDMA, 0x0A), s->height, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_RDMA, 0x10), (u16)luma, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_RDMA, 0x12), (u16)(luma >> 16), 0x0FFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_RDMA, 0x20), (u16)chroma, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_RDMA, 0x22), (u16)(chroma >> 16), 0x0FFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_RDMA, 0x42), 0x3E02U, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_RDMA, 0x44), 0x3E02U, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_RDMA, 0x46), 0x3E3EU, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_RDMA, 0x48), 0x007CU, 0x00FFU);
	/* the window the reader may touch: first and last 16-byte unit per plane */
	dip_reg_wr(q, DIP_REG(DIP_BANK_RDMA, 0x50), (u16)luma, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_RDMA, 0x52), (u16)(luma >> 16), 0x0FFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_RDMA, 0x54), (u16)luma_last, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_RDMA, 0x56), (u16)(luma_last >> 16), 0x0FFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_RDMA, 0x58), (u16)chroma, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_RDMA, 0x5A), (u16)(chroma >> 16), 0x0FFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_RDMA, 0x5C), (u16)chroma_last, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_RDMA, 0x5E), (u16)(chroma_last >> 16), 0x0FFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_RDMA, 0x60), s->pitch, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_RDMA, 0x62), f->chroma420 ? s->pitch : 0U, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_RDMA, 0xA0), f->rgb32, 0x0001U);
	dip_reg_wr(q, DIP_REG(DIP_BANK_RDMA, 0xA4), f->rgb32, 0x0001U);
	dip_reg_wr(q, DIP_REG(DIP_BANK_RDMA, 0xA6), f->rgb32 ? 0x0011U : 0U, 0x0011U);
}

/* CROP: the engine on, the tiled output switch and the crop window. */
static void dip_prog_crop(const struct dip_job *j)
{
	struct cq_iface *q = j->cmdq;

	dip_reg_wr(q, DIP_REG(DIP_BANK_CROP, 0x04), 0x0000U, 0x0001U);
	dip_reg_wr(q, DIP_REG(DIP_BANK_CROP, 0x06),
		   j->dst.fmt == DIP_FMT_TILED420, 0x0001U);
	dip_reg_wr(q, DIP_REG(DIP_BANK_CROP, 0x20), j->crop_on, 0x0001U);
	dip_reg_wr(q, DIP_REG(DIP_BANK_CROP, 0x22), j->src.width, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_CROP, 0x24), j->src.height, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_CROP, 0x26), j->crop.x, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_CROP, 0x28), j->crop.w, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_CROP, 0x2A), j->crop.y, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_CROP, 0x2C), j->crop.h, 0xFFFFU);
}

/* A scaling step's register: the step in its low bits, bit 15 = on. */
static u16 dip_dda_word(u8 on, u64 step)
{
	return on ? (u16)((step & 0x7FFFU) | 0x8000U) : 0U;
}

/* An HVSP step: 24 bits over two registers, bit 24 = on. */
static void dip_prog_hvsp_step(struct cq_iface *q, u32 lo_reg, u8 on, u64 step)
{
	dip_reg_wr(q, DIP_REG(DIP_BANK_HVSP, lo_reg), on ? (u16)step : 0U, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_HVSP, lo_reg + 2U),
		   on ? (u16)(((step >> 16) & 0xFFU) | 0x100U) : 0U, 0x01FFU);
}

/* HVSP: the filter scaler and, before it, the DDA pre-scaler. */
static void dip_prog_hvsp(const struct dip_job *j)
{
	struct cq_iface *q = j->cmdq;
	const struct dip_filter *f = &j->filt;
	u16 mode = 0U;

	if (f->h_luma)
		mode |= BIT(0);
	if (f->h_chroma)
		mode |= BIT(1);
	if (f->h_luma == 2U)
		mode |= BIT(6);
	if (f->v_luma)
		mode |= BIT(8);
	if (f->v_chroma)
		mode |= BIT(9);
	if (f->wide)
		mode |= BIT(11);
	if (f->v_luma == 2U)
		mode |= BIT(14);

	dip_prog_hvsp_step(q, 0x0E, j->hvsp.h_on, j->hvsp.h_step);
	dip_prog_hvsp_step(q, 0x12, j->hvsp.v_on, j->hvsp.v_step);
	dip_reg_wr(q, DIP_REG(DIP_BANK_HVSP, 0x16), mode, 0xEFEFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_HVSP, 0x18), 0xFFF0U, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_HVSP, 0x40), j->hvsp.in_w, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_HVSP, 0x42), j->hvsp.in_h, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_HVSP, 0x44), j->hvsp.out_w, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_HVSP, 0x46), j->hvsp.out_h, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_HVSP, 0xA2), 0x0008U, 0x0008U);
	dip_reg_wr(q, DIP_REG(DIP_BANK_HVSP, 0xAA),
		   dip_fmt(j->src.fmt)->vu ? 0x0008U : 0U, 0x0008U);
	dip_reg_wr(q, DIP_REG(DIP_BANK_HVSP, 0xC0),
		   dip_dda_word(j->dda.h_on, j->dda.h_step), 0x9FFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_HVSP, 0xC2),
		   dip_dda_word(j->dda.v_on, j->dda.v_step), 0x9FFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_HVSP, 0xC4), j->dda.in_w, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_HVSP, 0xC6), j->dda.in_h, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_HVSP, 0xC8), j->dda.out_w, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_HVSP, 0xCA), j->dda.out_h, 0xFFFFU);
}

/*
 * WDMA: the DRAM writer. A mirrored or flipped picture is written from its
 * last pixel or line backwards, so the start address moves there.
 */
static void dip_prog_wdma(const struct dip_job *j)
{
	struct cq_iface *q = j->cmdq;
	const struct dip_fmt_desc *f = dip_fmt(j->dst.fmt);
	const struct dip_surface *d = &j->dst;
	u32 luma = d->addr[0], chroma = d->addr[1];
	u16 fmt = f->wr_fmt;

	if (j->set.mirror) {
		u32 last_x = ALIGN((u32)d->width, 16U) - 1U;

		luma += f->bpp * last_x;
		if (f->chroma420)
			chroma += last_x;
		fmt |= 0x2000U;
	}
	if (j->set.flip) {
		luma += f->bpp * (u32)d->pitch * ((u32)d->height - 1U);
		if (f->chroma420)
			chroma += (u32)d->pitch * (((u32)d->height >> 1) - 1U);
		fmt |= 0x1000U;
	}

	dip_reg_wr(q, DIP_REG(DIP_BANK_WDMA, 0x02), 0x800EU, 0x801EU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_WDMA, 0x04), fmt, 0x738FU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_WDMA, 0x06), f->wr_order, 0xBFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_WDMA, 0x08), d->width, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_WDMA, 0x0A), d->height, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_WDMA, 0x10), (u16)(luma >> 4), 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_WDMA, 0x12), (u16)(luma >> 20), 0x0FFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_WDMA, 0x20), (u16)(chroma >> 4), 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_WDMA, 0x22), (u16)(chroma >> 20), 0x0FFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_WDMA, 0x42), 0x3030U, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_WDMA, 0x44), 0x1818U, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_WDMA, 0x46), 0x3030U, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_WDMA, 0x48), 0x0060U, 0x00FFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_WDMA, 0x60), d->pitch, 0xFFFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_WDMA, 0x62), f->chroma420 ? d->pitch : 0U, 0xFFFFU);
	/* Y2R: the YUV->RGB matrix is on for 32-bit RGB output */
	dip_reg_wr(q, DIP_REG(DIP_BANK_Y2R, 0x02), f->rgb32 ? 0x0020U : 0U, 0x0020U);
}

/* ROT: the frame-done interrupt of the rotator and, for a turned frame, its setup. */
static void dip_prog_rot(const struct dip_job *j)
{
	struct cq_iface *q = j->cmdq;
	const struct dip_fmt_desc *f = dip_fmt(j->src.fmt);
	u16 ctrl = f->rot_code;
	u32 p;

	dip_reg_wr(q, DIP_REG(DIP_BANK_ROT, 0x3C),
		   j->irq && j->rot90 ? 0xFFEFU : 0xFFFFU, 0x0030U);
	if (!j->rot90)
		return;

	if (j->set.rotate == DIP_ROT_90)
		ctrl |= 0x10U;
	else
		ctrl |= 0x30U;

	dip_reg_wr(q, DIP_REG(DIP_BANK_ROT, 0x02), ctrl, 0x003FU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_ROT, 0x04), j->src.width, 0x3FFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_ROT, 0x06), j->src.height, 0x3FFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_ROT, 0x08), j->src.pitch, 0x3FFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_ROT, 0x0A), f->chroma420 ? j->src.pitch : 0U, 0x3FFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_ROT, 0x0C), j->dst.pitch, 0x3FFFU);
	dip_reg_wr(q, DIP_REG(DIP_BANK_ROT, 0x0E), f->chroma420 ? j->dst.pitch : 0U, 0x3FFFU);
	/* each plane: the input address at 10 + 4p, the output's at 20 + 4p */
	for (p = 0; p < 3U; p++) {
		u32 in = j->src.addr[p];

		dip_reg_wr(q, DIP_REG(DIP_BANK_ROT, 0x10U + p * 4U), (u16)in & 0xFFF0U, 0xFFF0U);
		dip_reg_wr(q, DIP_REG(DIP_BANK_ROT, 0x12U + p * 4U), (u16)(in >> 16), 0xFFFFU);
	}
	for (p = 0; p < 3U; p++) {
		u32 out = j->dst.addr[p];

		dip_reg_wr(q, DIP_REG(DIP_BANK_ROT, 0x20U + p * 4U), (u16)out & 0xFFF0U, 0xFFF0U);
		dip_reg_wr(q, DIP_REG(DIP_BANK_ROT, 0x22U + p * 4U), (u16)(out >> 16), 0xFFFFU);
	}
}

void dip_hw_run(struct dip_job *j)
{
	struct cq_iface *q = j->cmdq;

	dip_solve_scaling(j);

	dip_prog_reset(q);
	dip_prog_top(j);
	dip_prog_rdma(j);
	dip_prog_crop(j);
	dip_prog_hvsp(j);
	dip_prog_wdma(j);
	dip_prog_rot(j);

	dip_log_moment("frame started");
	/* Start: the rotator alone, or the writer before the reader. */
	if (j->rot90) {
		dip_reg_wr(q, DIP_REG(DIP_BANK_ROT, 0x00), 0x0001U, 0x0001U);
		return;
	}
	dip_reg_wr(q, DIP_REG(DIP_BANK_WDMA, 0x02), 0x0001U, 0x0001U);
	if (!j->set.source)
		dip_reg_wr(q, DIP_REG(DIP_BANK_TOP, 0x26), 0x0001U, 0x0001U);
}
