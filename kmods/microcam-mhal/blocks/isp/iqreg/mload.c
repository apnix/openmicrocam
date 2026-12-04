/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * The writers whose IP has a table the menuload carries [R isp-2 §12.3, isp-4 §10.4]:
 * when the output block's first byte is 1, the table goes from the IP's output block in
 * the context into the MLOAD image, in the layout the SRAM takes, and its MLOAD dirty byte
 * is set.
 */
#include <microcam_linux.h>
#include MC_UNALIGNED
#include <linux/module.h>
#include "iqreg.h"

#define OUT_SDC offsetof(struct iq_ctx, out.sdc)
#define OUT_GAMMA_RGB offsetof(struct iq_ctx, out.gamma_rgb)
#define OUT_GAMMA_YUV offsetof(struct iq_ctx, out.gamma_yuv)

static u16 out16(struct iq_ctx *ctx, u32 at, u32 i)
{
	return get_unaligned((const u16 *)IQ_OUT(ctx, at) + i);
}

/* The defect table, 512 entries in a row. */
int iq_mload_sdc(struct iq_ctx *ctx)
{
	u16 *table = (u16 *)ctx->mload->table.sdc;
	u32 i;

	for (i = 0; i < 0x200; i++)
		table[i] = out16(ctx, OUT_SDC + 0xc, i);
	ctx->mload->dirty[IQ_ML_SDC] = 1;
	return 0;
}

/* The RGB gamma: per input level one entry {R, G, B, 0}. */
int iq_mload_gamma_rgb(struct iq_ctx *ctx)
{
	u16 *table = (u16 *)ctx->mload->table.gamma_rgb;
	u32 i, c;

	for (i = 0; i < 0x100; i++, table += 4) {
		for (c = 0; c < 3; c++)
			table[c] = out16(ctx, OUT_GAMMA_RGB + 2, 0x100 * c + i);
		table[3] = 0;
	}
	ctx->mload->dirty[IQ_ML_GAMMA_RGB] = 1;
	return 0;
}

/* The YUV gamma: per level {U, V, Y, 0}; the 128-level U and V curves repeat. */
int iq_mload_gamma_yuv(struct iq_ctx *ctx)
{
	u16 *table = (u16 *)ctx->mload->table.gamma_yuv;
	u32 i;

	for (i = 0; i < 0x100; i++, table += 4) {
		table[0] = out16(ctx, OUT_GAMMA_YUV + 0x204, i % 0x80);
		table[1] = out16(ctx, OUT_GAMMA_YUV + 0x304, i % 0x80);
		table[2] = out16(ctx, OUT_GAMMA_YUV + 4, i);
		table[3] = 0;
	}
	ctx->mload->dirty[IQ_ML_GAMMA_YUV] = 1;
	return 0;
}

static void iq_reg_table(struct iq_ctx *ctx, const u8 *out, u32 first, u32 last,
			 enum iq_shadow_id id, int (*stage)(struct iq_ctx *))
{
	iq_reg_write_range(ctx, out, first, last);
	if (out[0] == 1)
		stage(ctx);
	ctx->shadow->dirty[id] = 1;
}

/* The defect correction covers the whole picture. */
int iq_write_sdc(struct iq_ctx *ctx, const void *out)
{
	u16 *sdc;

	iq_reg_table(ctx, out, 0x2d1, 0x2d7, IQ_SH_SDC, iq_mload_sdc);
	sdc = iq_image(ctx, 0x16);
	iq_field(sdc, 0x6e, 0x1fff, ctx->input->width - 1);
	iq_field(sdc, 0x6f, 0x1fff, ctx->input->height - 1);
	return 0;
}

int iq_write_gamma_rgb(struct iq_ctx *ctx, const void *out)
{
	iq_reg_table(ctx, out, 0x30a, 0x30f, IQ_SH_GAMMA_RGB, iq_mload_gamma_rgb);
	return 0;
}

int iq_write_gamma_yuv(struct iq_ctx *ctx, const void *out)
{
	iq_reg_table(ctx, out, 0x3f4, 0x3fc, IQ_SH_GAMMA_YUV, iq_mload_gamma_yuv);
	return 0;
}
