/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * The local WDR writer [R isp-4-iq-engine.md §10.2]: its curves through the menuload, the
 * statistics grid from the picture size, and the exposure step between two frames.
 */
#include <microcam_linux.h>
#include MC_UNALIGNED
#include <linux/module.h>
#include <linux/string.h>
#include <linux/math64.h>
#include "iqreg.h"
#define OUT_WDR offsetof(struct iq_ctx, out.wdr_local)

/* Cells along the picture's long side, by its shape (short/long × 16 < 10, < 13, more) and level. */
static const u8 wdr_long_cells[3][4] = {
	{ 8, 16, 24, 30 }, { 4, 8, 16, 24 }, { 4, 8, 16, 24 },
};

/* The alpha bank's cell is a third of the grid's. */
#define WDR_ALPHA_DIV 3

/*
 * Square cells: the long side gets the level's count, the short side as many cells of
 * the same size as fit, rounded. The alpha bank keeps the cell divided by WDR_ALPHA_DIV.
 */
static void wdr_local_size(struct iq_shadow *shadow, u32 width, u32 height, u32 level)
{
	u16 *grid = iq_bank_image(shadow, 0x22), *alpha = iq_bank_image(shadow, 0x21);
	u32 tall = width < height, row = level ? min(level, 4u) - 1 : 0;
	s32 longer = tall ? height : width, shorter = tall ? width : height, shape, cells, size, across;
	s32 x_cells, y_cells, cell_x, cell_y, alpha_x, alpha_y;

	iq_field(grid, 0x0b, 0x1fff, width);
	iq_field(grid, 0x0c, 0x1fff, height);
	shape = (shorter << 4) / longer;
	cells = wdr_long_cells[shape < 10 ? 0 : shape < 13 ? 1 : 2][row];
	size = (longer - 1 + cells) / cells;
	iq_field(grid, 0x06, 0x0fff, size);
	iq_field(grid, 0x07, 0x0fff, size);
	across = (((size & 0xfff) >> 1) + shorter) / (size & 0xfff);
	x_cells = tall ? across : cells;
	y_cells = tall ? cells : across;
	iq_field(grid, 0x08, 0x1f1f, ((y_cells - 1) & 0x1f) << 8 | ((x_cells - 1) & 0x1f));

	cell_x = grid[2 * 0x06] & 0xfff;
	cell_y = grid[2 * 0x07] & 0xfff;
	iq_field(grid, 0x09, 0x1fff, 0x10000 / cell_x);
	iq_field(grid, 0x0a, 0x1fff, 0x10000 / cell_y);
	alpha_x = cell_x / WDR_ALPHA_DIV;
	alpha_y = cell_y / WDR_ALPHA_DIV;
	iq_field(alpha, 0x00, 0x01ff, alpha_x);
	iq_field(alpha, 0x01, 0x01ff, alpha_y);
	iq_field(alpha, 0x02, 0x0fff, 0x3fff / (alpha_x & 0x1ff));
	iq_field(alpha, 0x03, 0x0fff, 0x3fff / (alpha_y & 0x1ff));
}

/* The curves; the curve sent last frame is kept as the previous one. */
int iq_mload_wdr_local(struct iq_ctx *ctx)
{
	struct iq_mload_tables *table = &ctx->mload->table;
	const u8 *out = IQ_OUT(ctx, OUT_WDR);
	u32 curve = ctx->input->pipe == 1 ? 0xb8 : 0x58, i;
	u16 *entry;

	memcpy(table->wdr_curve_prev, table->wdr_curve, sizeof(table->wdr_curve));
	/* 32 nodes: the value, its 4-bit exponent on top. */
	entry = (u16 *)table->wdr_curve;
	for (i = 0; i < 32; i++)
		entry[i] = get_unaligned((const u16 *)(out + curve + 0x20) + i) + (out[curve + i] << 12);
	memcpy(table->wdr_nonlinear, out + 0x19c, 0x42);
	memcpy(table->wdr_linear, out + 0x15a, 0x42);
	memcpy(table->wdr_alpha, out + 0x118, 0x42);
	/* 33 entries, a 16-bit value in the even ones. */
	entry = (u16 *)table->wdr_sat;
	for (i = 0; i < 33; i++)
		entry[i] = i & 1 ? 0 : get_unaligned_le16(out + 0x1de + i);
	ctx->mload->dirty[IQ_ML_WDR_CURVE_PREV] = 1;
	ctx->mload->dirty[IQ_ML_WDR_NONLINEAR] = 1;
	ctx->mload->dirty[IQ_ML_WDR_LINEAR] = 1;
	ctx->mload->dirty[IQ_ML_WDR_CURVE] = 1;
	ctx->mload->dirty[IQ_ML_WDR_ALPHA] = 1;
	ctx->mload->dirty[IQ_ML_WDR_SAT] = 1;
	return 0;
}

/* The ratio a/b × 1024 as {12-bit mantissa, 2-bit shift}. */
static void wdr_ratio(u16 *image, u32 reg, u64 a, u64 b)
{
	u32 ratio = div64_u64(a << 10, b ? b : 1), shift;

	shift = ratio < 0x1000 ? 0 : ratio < 0x2000 ? 1 : ratio < 0x4000 ? 2 : 3;
	iq_field(image, reg, 0x0fff, min(ratio >> shift, 0xfffu));
	iq_field(image, reg + 1, 0x0003, shift);
}

int iq_write_wdr_local(struct iq_ctx *ctx, const void *output)
{
	const u8 *out = output;
	const struct iq_input *in = ctx->input;
	u32 gain = in->total_gain, shutter = in->shutter;
	u32 last_gain = ctx->run.exposure_gain, last_shutter = ctx->run.exposure_shutter;
	u16 *grid, *alpha;

	iq_reg_write_range(ctx, out, 0x294, 0x2bd);
	if (out[0] == 1)
		iq_mload_wdr_local(ctx);
	wdr_local_size(ctx->shadow, (u16)in->width, (u16)in->height, out[2]);
	grid = iq_image(ctx, 0x22);
	alpha = iq_image(ctx, 0x21);

	/* The first frame asks for the curves once and runs the IQ again. */
	if (!ctx->run.frame) {
		if (!ctx->run.ran[IQ_WDR_LOCAL] && out[0] == 1)
			iq_field(grid, 0x00, 0x0200, 0x0200);
		ctx->run.methods.trigger(ctx, 4, 0x14);
	} else {
		ctx->run.ran[IQ_WDR_LOCAL] = out[0];
		iq_field(grid, 0x00, 0x0200, 0);
	}
	if (ctx->run.frame && (gain != last_gain || shutter != last_shutter)) {
		wdr_ratio(alpha, 0x60, (u64)last_gain * last_shutter, (u64)gain * shutter);
		wdr_ratio(alpha, 0x62, (u64)gain * shutter, (u64)last_gain * last_shutter);
	} else {
		wdr_ratio(alpha, 0x60, 1, 1);
		wdr_ratio(alpha, 0x62, 1, 1);
	}
	ctx->run.exposure_gain = gain;
	ctx->run.exposure_shutter = shutter;
	ctx->shadow->dirty[IQ_SH_WDR_LOCAL] = 1;
	return 0;
}
