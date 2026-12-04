/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * The register writers whose IP has registers computed from its parameters
 * [R isp-4-iq-engine.md §10.2]: the IP's parameters into the shadow image, the derived
 * registers, then the IP's dirty byte. Some read their output block in the context.
 */
#include <microcam_linux.h>
#include MC_UNALIGNED
#include <linux/module.h>
#include "iqreg.h"

#define OUT_OBC offsetof(struct iq_ctx, out.obc)
#define OUT_LSC offsetof(struct iq_ctx, out.lsc)

static u16 lo8(const u16 *image, u32 reg) { return image[2 * reg] & 0xff; }
static u16 hi8(const u16 *image, u32 reg) { return image[2 * reg] >> 8; }

/* The slope between two thresholds: 256 × (high value − low value) / (high − low). */
int iq_write_bnr(struct iq_ctx *ctx, const void *out)
{
	u16 *bnr;
	s32 slope;

	iq_reg_write_range(ctx, out, 0x178, 0x181);
	bnr = iq_image(ctx, 0x26);
	slope = ((s32)(bnr[2 * 0x16] & 0x1ff) - (s32)(bnr[2 * 0x15] & 0x1ff)) * 256 /
		((s32)hi8(bnr, 0x14) - (s32)lo8(bnr, 0x14));
	slope = clamp(slope, -0xffff, 0xffff);
	iq_field(bnr, 0x17, 0xffff, slope);
	iq_field(bnr, 0x18, 0x0001, slope >> 16);
	ctx->shadow->dirty[IQ_SH_BNR] = 1;
	return 0;
}

/* A fixed setting of the NR3D's second bank: {register, mask, value}. */
static const struct { u8 reg; u16 mask, value; } nr3d_fixed[] = {
	{ 0x00, 0xff1f, 0xf800 }, { 0x01, 0x001f, 0x0004 }, { 0x02, 0x0fff, 0x0fff },
	{ 0x03, 0x003f, 0x0020 }, { 0x04, 0x0f0f, 0x020f }, { 0x53, 0x3fff, 0x0020 },
	{ 0x54, 0x3fff, 0x0020 }, { 0x55, 0x3fff, 0x0020 }, { 0x56, 0x001f, 0x000c },
	{ 0x57, 0xffff, 0x0301 }, { 0x58, 0xffff, 0x0705 }, { 0x59, 0xffff, 0x0e0a },
	{ 0x5a, 0xffff, 0x1c14 }, { 0x5b, 0xffff, 0x4028 }, { 0x5c, 0x00ff, 0x0070 },
};

/* q / (high − low) of a threshold pair, the span at least 1. */
static s32 span_step(s32 q, s32 low, s32 high)
{
	return q / max(high - low, 1);
}

int iq_write_nr3d(struct iq_ctx *ctx, const void *out)
{
	u16 *nr, *nr2;
	u32 i;
	u16 level;

	iq_reg_write_range(ctx, out, 0x184, 0x1cb);
	nr = iq_image(ctx, 0x28);
	iq_field(nr, 0x47, 0x1fff, span_step(-4096, lo8(nr, 0x45), hi8(nr, 0x45)));
	iq_field(nr, 0x48, 0x1fff, span_step(-4096, lo8(nr, 0x46), hi8(nr, 0x46)));
	iq_field(nr, 0x73, 0x1fff, span_step(4096, lo8(nr, 0x72), hi8(nr, 0x72)));
	iq_field(nr, 0x75, 0x01ff, span_step(256, nr[2 * 0x74] & 0xf, nr[2 * 0x74] >> 4 & 0xf));
	if (ctx->run.flip == 1)
		iq_field(nr, 0x70, 1, 1);
	/* The first frame with the reset asked for resets once and runs the IQ again. */
	if (!ctx->run.ran[IQ_NR3D] && ((const u8 *)out)[10]) {
		iq_field(nr, 0x04, 1, 1);
		ctx->run.ran[IQ_NR3D] = 1;
		ctx->run.methods.trigger(ctx, 4, 2);
	} else {
		iq_field(nr, 0x04, 1, 0);
	}

	nr2 = iq_image(ctx, 0x29);
	for (i = 0; i < ARRAY_SIZE(nr3d_fixed); i++)
		iq_field(nr2, nr3d_fixed[i].reg, nr3d_fixed[i].mask, nr3d_fixed[i].value);
	for (i = 0x05; i <= 0x52; i++)
		if (i < 0x11 || i > 0x19)
			iq_field(nr2, i, 0x3fff, 0x0020);
	level = ctx->input->width <= 3000 ? 9 : 12;
	iq_field(nr2, 0x70, 0x1f1f, level << 8 | level);
	ctx->shadow->dirty[IQ_SH_NR3D] = 1;
	return 0;
}

/*
 * On the Bayer pipe the digital gain splits each channel's black level in two: what the
 * gain lifts above 1024 goes to the first stage, the rest to the second.
 */
int iq_write_obc(struct iq_ctx *ctx, const void *out)
{
	const u8 *obc = IQ_OUT(ctx, OUT_OBC);
	u32 gain = ctx->input->digital_gain, level, before, i;
	u16 *second;

	iq_reg_write_range(ctx, out, 0x1ce, 0x1d7);
	ctx->shadow->dirty[IQ_SH_OBC] = 1;
	second = iq_image(ctx, 0x12);
	if (ctx->input->pipe >= 1 && ctx->input->pipe <= 3) {
		iq_field(second, 0x50, 1, 0);
		return 0;
	}
	if (ctx->input->pipe)
		return 0;

	iq_field(second, 0x00, 1, obc[0] != 0);
	iq_field(second, 0x50, 1, obc[0] != 0);
	for (i = 0; i < 4; i++) {
		level = gain * get_unaligned((const u16 *)(obc + 4) + i) >> 10;
		before = level > 0x400 ? (level - 0x400) * 0x400 / gain : 0;
		iq_field(second, 0x01 + i, 0xffff, before);
		iq_field(second, 0x51 + i, 0xffff, level - (gain * before >> 10));
		iq_field(second, 0x05 + i, 0x3fff, 0x0400);
		iq_field(second, 0x55 + i, 0x3fff, get_unaligned((const u16 *)(obc + 0xc) + i));
	}
	return 0;
}

/* The shading centre is the picture centre, its radius scale from the half diagonal. */
int iq_write_lsc(struct iq_ctx *ctx, const void *out)
{
	s32 cx, cy, r2, scale = -8;
	u16 *lsc;

	iq_reg_write_range(ctx, out, 0x1e6, 0x1f0);
	ctx->shadow->dirty[IQ_SH_LSC] = 1;
	if (IQ_OUT(ctx, OUT_LSC)[8])
		return 0;
	cx = (s32)ctx->input->width / 2;
	cy = (s32)ctx->input->height / 2;
	for (r2 = cx * cx + cy * cy; r2 > 1; r2 >>= 1)
		scale++;
	lsc = iq_image(ctx, 0x19);
	iq_field(lsc, 0x01, 0x1fff, cx);
	iq_field(lsc, 0x02, 0x1fff, cy);
	iq_field(lsc, 0x03, 0x001f, clamp(scale, 0, 31));
	return 0;
}

/* The curve through (0, 0), five points and (600, 1024): the slope of each piece × 1024. */
int iq_write_spike_nr(struct iq_ctx *ctx, const void *out)
{
	s32 x = 0, y = 0, nx, ny;
	u16 *spike;
	u32 i;

	iq_reg_write_range(ctx, out, 0x2c0, 0x2ce);
	spike = iq_image(ctx, 0x17);
	for (i = 0; i < 6; i++, x = nx, y = ny) {
		nx = i < 5 ? spike[2 * (0x30 + i)] & 0xfff : 600;
		ny = i < 5 ? spike[2 * (0x35 + i)] & 0x7ff : 1024;
		iq_field(spike, 0x3a + i, 0xffff, (ny - y) * 1024 / (nx - x));
	}
	ctx->shadow->dirty[IQ_SH_SPIKE_NR] = 1;
	return 0;
}

static int iq_reg_span(struct iq_ctx *ctx, const void *out, u32 first, u32 last,
		       enum iq_shadow_id id, u8 bank, u32 pair)
{
	u16 *image;

	iq_reg_write_range(ctx, out, first, last);
	image = iq_image(ctx, bank);
	iq_field(image, pair + 1, 0x1fff,
		 span_step(4096, image[2 * pair] & 0x7f, image[2 * pair] >> 8 & 0x7f));
	ctx->shadow->dirty[id] = 1;
	return 0;
}

int iq_write_yee(struct iq_ctx *ctx, const void *out)
{
	return iq_reg_span(ctx, out, 0x317, 0x36f, IQ_SH_YEE, 0x3a, 0x5c);
}

int iq_write_gnr(struct iq_ctx *ctx, const void *out)
{
	return iq_reg_span(ctx, out, 0x3bb, 0x3d0, IQ_SH_GNR, 0x30, 0x4c);
}

/*
 * The purple-fringe white balance: the OBC second-stage levels and the white balance
 * gains with their inverses; on pipe 1 neutral ones.
 */
int iq_write_pfc(struct iq_ctx *ctx, const void *out)
{
	const struct iq_input *in = ctx->input;
	const u32 gains[4] = { in->r, in->g, in->g, in->b };
	u16 *pfc, *second;
	u32 i;

	iq_reg_write_range(ctx, out, 0x39a, 0x3b8);
	pfc = iq_image(ctx, 0x27);
	second = iq_image(ctx, 0x12);
	for (i = 0; i < 4; i++) {
		if (in->pipe == 1) {
			iq_field(pfc, 0x04 + i, 0x0fff, 0);
			iq_field(pfc, 0x08 + i, 0x1fff, 0x0400);
			iq_field(pfc, 0x0c + i, 0x1fff, 0x1000);
		} else {
			iq_field(pfc, 0x04 + i, 0x0fff, second[2 * (0x51 + i)] >> 4);
			iq_field(pfc, 0x08 + i, 0x1fff, gains[i]);
			iq_field(pfc, 0x0c + i, 0x1fff, 0x400000 / (s32)(gains[i] & 0x1fff));
		}
	}
	if (ctx->run.flip == 1) {
		iq_field(pfc, 0x00, 0x0100, 0);
		iq_field(pfc, 0x30, 0x0001, 0);
	} else {
		iq_field(pfc, 0x00, 0x0100, 0x0100);
	}
	ctx->shadow->dirty[IQ_SH_PFC] = 1;
	return 0;
}

/*
 * The scene's luma level, followed slowly: a quarter step towards the mean of the HDR
 * alignment values near it. One level for the module, whatever the channel.
 */
static u16 hdr_level = 0x400;

static u16 hdr_follow_level(const u16 *alignment)
{
	u16 near = hdr_level / 2, far = hdr_level * 3 / 2, sum = 0, mean = 0x400;
	s32 count = 0, i;

	for (i = 0; i < 16; i++)
		if (alignment[i] > near && alignment[i] < far) {
			sum += alignment[i];
			count++;
		}
	if (count)
		mean = sum / count;
	hdr_level = (hdr_level * 3 + mean) / 4;
	return hdr_level;
}

/* 0x10000 / (high − low) of a 14- or 10-bit range, the span at least 1, at most 0xffff. */
static u16 hdr_inverse_span(const u16 *image, u32 low, u32 high, u16 width)
{
	return min(0x10000 / max((image[2 * high] & width) - (image[2 * low] & width), 1), 0xffff);
}

/* The registers follow the sensor's exposure ratio e and the white balance gains. */
int iq_write_hdr(struct iq_ctx *ctx, const void *out)
{
	const struct iq_input *in = ctx->input;
	u32 ratio = get_unaligned_le16((const u8 *)out + 0xe), reg, copy;
	s32 inverse, level;
	u16 *hdr;

	iq_reg_write_range(ctx, out, 0x205, 0x248);
	hdr = iq_image(ctx, 0x1e);

	inverse = min_t(s32, 0x1000000 / (s32)ratio, 0x1fff);
	iq_field(hdr, 0x01, 0x1fff, inverse);
	iq_field(hdr, 0x08, 0x1fff, inverse * 10 >> 10);
	iq_field(hdr, 0x09, 0x1fff, inverse * 1000 >> 10);
	iq_field(hdr, 0x07, 0xffff, 0x10000 / (((inverse * 1000 >> 10) - (inverse * 10 >> 10)) >> 4));
	iq_field(hdr, 0x40, 0x0fff, min_t(s32, 0x100000 / inverse, 0xfff));
	iq_field(hdr, 0x59, 0x0fff, 0x3ffc00 / (s32)ratio);
	iq_field(hdr, 0x6a, 0xffff, ((inverse * 0xfff + 0x200) * 64) >> 16);
	iq_field(hdr, 0x54, 0x0fff, ratio * 64 < 0x20000 ? 0x80 : ratio >> 4);

	/* 16 registers of the level; the last one the level × 64, a level from 0x8000 as 0. */
	level = hdr_follow_level(in->hdr_alignment);
	for (reg = 0x0b; reg <= 0x1a; reg++)
		iq_field(hdr, reg, 0x07ff, level);
	iq_field(hdr, 0x73, 0xffff, clamp((s16)level * 64, 0, 0xffff));

	iq_field(hdr, 0x05, 0xffff, hdr_inverse_span(hdr, 0x03, 0x04, 0x3fff));
	iq_field(hdr, 0x2e, 0xffff, hdr_inverse_span(hdr, 0x2c, 0x2d, 0x03ff));
	iq_field(hdr, 0x00, 0x003c, 0x0028);
	/* 0x55–0x61 cleared but 0x59; of the odd ones from 0x5b only bits 1:0. */
	for (reg = 0x55; reg <= 0x61; reg++)
		if (reg != 0x59)
			iq_field(hdr, reg, reg >= 0x5b && reg & 1 ? 0x0003 : 0xffff, 0);

	/* The gains R, G, G, B twice. */
	for (copy = 0; copy < 2; copy++) {
		iq_field(hdr, 0x66 + 9 * copy, 0x3fff, in->r);
		iq_field(hdr, 0x67 + 9 * copy, 0x3fff, in->g);
		iq_field(hdr, 0x68 + 9 * copy, 0x3fff, in->g);
		iq_field(hdr, 0x69 + 9 * copy, 0x3fff, in->b);
	}
	ctx->shadow->dirty[IQ_SH_HDR] = 1;
	return 0;
}
