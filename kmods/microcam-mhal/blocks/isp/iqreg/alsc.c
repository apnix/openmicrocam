/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * The ALSC writer [R isp-4-iq-engine.md §10.2]: the shading grid follows the sensor's
 * mirror, flip and rotation. The three colour gain tables of the output block are turned
 * the same way before the menuload carries them; on a rotation the grid's columns and rows
 * change places.
 */
#include <linux/module.h>
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <microcam_linux.h>
#include "iqreg.h"
#define OUT_ALSC offsetof(struct iq_ctx, out.alsc)
#define ALSC_TABLE(i) (OUT_ALSC + 0x4a + 0x396 * (i))

enum { ALSC_MIRROR = 1, ALSC_FLIP = 2, ALSC_ROTATE = 4, ALSC_MODES = 8 };

/*
 * Turn the three w × h gain tables as the sensor is mirrored, flipped or rotated: mirror,
 * flip, then rotation (row r column c goes to row c column r). Each step writes the other
 * of the table and one work buffer; a table whose result ends in the buffer is copied back.
 * Without the buffer the tables stay as they are.
 */
static void alsc_turn_tables(struct iq_ctx *ctx, u32 mode)
{
	u32 w = ctx->run.alsc_width, h = ctx->run.alsc_height, r, c, i;
	u16 *buf, *src, *dst;

	if (mode >= ALSC_MODES)
		return;
	buf = kvcalloc(w * h, sizeof(u16), GFP_KERNEL);
	if (!buf)
		return;
	for (i = 0; i < 3; i++) {
		u16 *table = (u16 *)((u8 *)ctx + ALSC_TABLE(i));

		src = table;
		dst = buf;
		if (mode & ALSC_MIRROR) {
			for (r = 0; r < h; r++)
				for (c = 0; c < w; c++)
					dst[r * w + c] = src[r * w + w - 1 - c];
			swap(src, dst);
		}
		if (mode & ALSC_FLIP) {
			for (r = 0; r < h; r++)
				memcpy(dst + r * w, src + (h - 1 - r) * w, w * sizeof(*dst));
			swap(src, dst);
		}
		if (mode & ALSC_ROTATE) {
			for (r = 0; r < h; r++)
				for (c = 0; c < w; c++)
					dst[c * h + r] = src[r * w + c];
			swap(src, dst);
		}
		if (src != table)
			memcpy(table, src, w * h * sizeof(*table));
	}
	kvfree(buf);
}

/* Per grid node one entry {R, G, B, 0}. */
int iq_mload_alsc(struct iq_ctx *ctx)
{
	u16 *entry = (u16 *)ctx->mload->table.alsc;
	const u16 *gains[3];
	s32 n = ctx->run.alsc_width * ctx->run.alsc_height, k, c;

	for (c = 0; c < 3; c++)
		gains[c] = (const u16 *)IQ_OUT(ctx, ALSC_TABLE(c));
	for (k = 0; k < n; k++, entry += 4) {
		for (c = 0; c < 3; c++)
			entry[c] = gains[c][k];
		entry[3] = 0;
	}
	ctx->mload->dirty[IQ_ML_ALSC] = 1;
	return 0;
}

/* The grid spans the picture: the sum of the cell steps × 1024 / the picture size. */
static u32 alsc_span(const u8 *steps, u8 cells)
{
	u32 sum = 0, i;

	for (i = 0; i < cells; i++)
		sum += steps[i] * 16;
	return sum << 10;
}

int iq_write_alsc(struct iq_ctx *ctx, const void *output)
{
	const u8 *out = output, *x_steps = out + 0x14, *y_steps = out + 0x2e;
	u8 cols = ctx->run.alsc_width, rows = ctx->run.alsc_height;
	u32 mode = ctx->run.mirror;
	bool rotated = mode >= ALSC_ROTATE && mode < ALSC_MODES;
	u16 *alsc;

	iq_reg_write_range(ctx, out, 0x1f3, 0x202);
	if (out[0] == 1) {
		if (mode)
			alsc_turn_tables(ctx, mode);
		iq_mload_alsc(ctx);
	}

	alsc = iq_image(ctx, 0x1d);
	if (rotated) {
		swap(cols, rows);
		swap(x_steps, y_steps);
		iq_write_shadow_fields(ctx->cfg, ctx->shadow, out + 0x14, 0x1fe);
		iq_write_shadow_fields(ctx->cfg, ctx->shadow, out + 0x2e, 0x1fd);
	}
	iq_field(alsc, 0x40, 0x0004, rotated ? 0x0004 : 0);
	iq_field(alsc, 0x43, 0xffff, (u8)(rows - 1) << 8 | (u8)(cols - 1));
	iq_field(alsc, 0x44, 0x00ff, cols);
	iq_field(alsc, 0x4a, 0x0fff, alsc_span(x_steps, cols - 1) / ctx->input->width);
	iq_field(alsc, 0x4b, 0x0fff, alsc_span(y_steps, rows - 1) / ctx->input->height);
	ctx->shadow->dirty[IQ_SH_ALSC] = 1;
	return 0;
}
