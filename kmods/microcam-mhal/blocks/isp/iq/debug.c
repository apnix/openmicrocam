/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <microcam_linux.h>
#include MC_UNALIGNED
#include "internal.h"

static const struct {
	u32 output;
	int (*write)(struct iq_ctx *, const void *);
	u8 clear[7];
	u8 count;
} debug_blocks[IQ_IP_COUNT] = {
	[IQ_DECOMP] = { offsetof(struct iq_ctx, out.decomp), iq_write_decomp, { 0 }, 1 },
	[IQ_BNR] = { offsetof(struct iq_ctx, out.bnr), iq_write_bnr, { 0 }, 1 },
	[IQ_NR3D] = { offsetof(struct iq_ctx, out.nr3d), iq_write_nr3d, { 10, 12 }, 2 },
	[IQ_OBC] = { offsetof(struct iq_ctx, out.obc), iq_write_obc, { 0 }, 1 },
	[IQ_OBC_P1] = { offsetof(struct iq_ctx, out.obc_p1), iq_write_obc_p1, { 0 }, 1 },
	[IQ_LSC] = { offsetof(struct iq_ctx, out.lsc), iq_write_lsc, { 0 }, 1 },
	[IQ_ALSC] = { offsetof(struct iq_ctx, out.alsc), iq_write_alsc, { 0 }, 1 },
	[IQ_DPC] = { offsetof(struct iq_ctx, out.dpc), iq_write_dpc, { 0 }, 1 },
	[IQ_ANTICT] = { offsetof(struct iq_ctx, out.antict), iq_write_antict, { 0 }, 1 },
	[IQ_WDR_LOCAL] = { offsetof(struct iq_ctx, out.wdr_local), iq_write_wdr_local, { 0 }, 1 },
	[IQ_SPIKE_NR] = { offsetof(struct iq_ctx, out.spike_nr), iq_write_spike_nr, { 0 }, 1 },
	[IQ_SDC] = { offsetof(struct iq_ctx, out.sdc), iq_write_sdc, { 0 }, 1 },
	[IQ_DM] = { offsetof(struct iq_ctx, out.dm), iq_write_dm, { 0 }, 1 },
	[IQ_CCM] = { offsetof(struct iq_ctx, out.ccm), iq_write_ccm, { 0 }, 1 },
	[IQ_HSV] = { offsetof(struct iq_ctx, out.hsv), iq_write_hsv, { 0 }, 1 },
	[IQ_GAMMA_RGB] = { offsetof(struct iq_ctx, out.gamma_rgb), iq_write_gamma_rgb, { 0 }, 1 },
	[IQ_R2Y] = { offsetof(struct iq_ctx, out.r2y), iq_write_r2y, { 0 }, 1 },
	[IQ_XNR] = { offsetof(struct iq_ctx, out.xnr), iq_write_xnr, { 0 }, 1 },
	[IQ_YEE] = { offsetof(struct iq_ctx, out.yee), iq_write_yee, { 0x56 }, 1 },
	[IQ_SIIR] = { offsetof(struct iq_ctx, out.siir), iq_write_siir, { 0 }, 1 },
	[IQ_PFC] = { offsetof(struct iq_ctx, out.pfc), iq_write_pfc, { 0 }, 1 },
	[IQ_GNR] = { offsetof(struct iq_ctx, out.gnr), iq_write_gnr, { 0x30, 0x31, 0x32, 0x33, 2, 6, 10 }, 7 },
	[IQ_UVM] = { offsetof(struct iq_ctx, out.uvm), iq_write_uvm, { 0, 2 }, 2 },
	[IQ_ADJUV] = { offsetof(struct iq_ctx, out.adjuv), iq_write_adjuv, { 0, 4 }, 2 },
	[IQ_MXNR] = { offsetof(struct iq_ctx, out.mxnr), iq_write_mxnr, { 0 }, 1 },
	[IQ_GAMMA_YUV] = { offsetof(struct iq_ctx, out.gamma_yuv), iq_write_gamma_yuv, { 0 }, 1 },
	[IQ_YCUVM10] = { offsetof(struct iq_ctx, out.ycuvm10), iq_write_ycuvm10, { 0 }, 1 },
	[IQ_COLORTRANS] = { offsetof(struct iq_ctx, out.colortrans), iq_write_colortrans, { 0 }, 1 },
};

static const struct {
	u32 offset;
	u8 count;
	const char *names;
} debug_flags[IQ_IP_COUNT] = {
#include "debug_names.inc"
};

static int iq_read_interpolation_flags(struct iq_ctx *ctx, int verbose, u32 ip)
{
	const u32 *flags;
	const char *name;
	u32 i;

	if (!verbose || ip >= IQ_IP_COUNT || !debug_flags[ip].count)
		return 0;
	flags = (const u32 *)iq_bytes(ctx, debug_flags[ip].offset);
	name = debug_flags[ip].names;
	for (i = 0; i < debug_flags[ip].count; i++) {
		pr_info("iq interpolation %s = %u\n", name, flags[i]);
		name += strlen(name) + 1;
	}
	return 0;
}

int iq_bypass_all(struct iq_ctx *ctx, int verbose, u32 ip)
{
	u8 *out;
	u32 i;

	if (ip >= IQ_IP_COUNT || !debug_blocks[ip].write)
		return 0;
	out = iq_bytes(ctx, debug_blocks[ip].output);
	for (i = 0; i < debug_blocks[ip].count; i++)
		out[debug_blocks[ip].clear[i]] = 0;
	debug_blocks[ip].write(ctx, out);
	ctx->run.present[ip] = 0;
	if (verbose)
		pr_info("iq: bypass block %u\n", ip);
	return 0;
}

static int iq_reset_blocks(struct iq_ctx *ctx, int verbose, u32 ip)
{
	if (ip >= IQ_IP_COUNT || !debug_flags[ip].count || ctx->run.present[ip])
		return 0;
	ctx->run.present[ip] = 1;
	ctx->run.methods.trigger(ctx, 4, ip);
	if (verbose)
		pr_info("iq: restore block %u\n", ip);
	return 0;
}

static void test_rgb_gamma(u8 *out)
{
	u32 row, i;

	for (row = 0; row < 3; row++)
		for (i = 0; i < 256; i++)
			put_unaligned_le16(min(32 * i, 1023U), out + 2 + (row * 256 + i) * 2);
}

static void test_shading(struct iq_ctx *ctx, u8 *out)
{
	u32 width = ctx->run.alsc_width, height = ctx->run.alsc_height;
	u32 i;

	for (i = 0; i < width * height; i++) {
		put_unaligned_le16(i % width == 0 ? 0x1fff : 1024, out + 0x4a + i * 2);
		put_unaligned_le16(i % width == width - 1 ? 0x1fff : 1024, out + 0x3e0 + i * 2);
		put_unaligned_le16(i < height || i > (width - 1) * height ? 0x1fff : 1024,
				   out + 0x776 + i * 2);
	}
}

static void test_wdr(struct iq_ctx *ctx, u8 *out)
{
	u32 curve = ctx->input->pipe == 1 ? 0xd8 : 0x78;
	u32 i;

	put_unaligned_le16(255, out + 0x20);
	for (i = 0; i < 32; i++)
		put_unaligned_le16(i * 128, out + curve + i * 2);
}

static int iq_apply_special_modes(struct iq_ctx *ctx, int verbose, u32 ip)
{
	u8 *out;

	switch (ip) {
	case IQ_GAMMA_RGB:
		out = iq_bytes(ctx, debug_blocks[ip].output);
		test_rgb_gamma(out);
		break;
	case IQ_ALSC:
		out = iq_bytes(ctx, debug_blocks[ip].output);
		test_shading(ctx, out);
		break;
	case IQ_WDR_LOCAL:
		out = iq_bytes(ctx, debug_blocks[ip].output);
		test_wdr(ctx, out);
		break;
	case IQ_GAMMA_YUV:
		out = iq_bytes(ctx, debug_blocks[ip].output);
		memset(out + 0x204, 0, 0x200);
		break;
	default:
		return 0;
	}
	out[0] = 1;
	debug_blocks[ip].write(ctx, out);
	ctx->run.present[ip] = 0;
	if (verbose)
		pr_info("iq: wrote the test pattern for block %u\n", ip);
	return 0;
}

static void print_array(const char *what, const u32 *words, u32 count)
{
	u32 i;

	for (i = 0; i < count; i++)
		pr_info("iq %s %u = %u\n", what, i, words[i]);
}

int iq_debug_log(struct iq_ctx *ctx)
{
	u16 command = ctx->input->ne ? get_unaligned_le16((const u8 *)ctx->input->ne + 0x1fc) : 0;
	u16 code = command & 0xfff;
	u8 ip = command;
	bool verbose;
	u32 i;

	if (!command || command == 0xdb) {
		ctx->run.print_mode = ctx->run.last_command = 0;
		return 0;
	}

	verbose = command >> 12 == 1 || code != ctx->run.last_command;
	ctx->run.last_command = ctx->run.print_mode = code;
	if (verbose) {
		pr_info("iq: frame %u, command %#x\n", ctx->run.frame, command);
		switch (code) {
		case 1:
			pr_info("iq: ISO row %u at gain %u\n", ctx->index.plain_index, ctx->index.total_gain);
			break;
		case 2:
			pr_info("iq: CCM row %u at %u K\n", ctx->index.ct_index, ctx->index.ct);
			break;
		case 3:
			pr_info("iq: shading row %u at %u K\n", ctx->index.alsc_target, ctx->index.ct);
			print_array("shading threshold", ctx->index.alsc_ct, ARRAY_SIZE(ctx->index.alsc_ct));
			break;
		case 0x102:
			print_array("API enable", ctx->run.api_enabled, IQ_API_SLOTS);
			break;
		case 0x103:
			print_array("block mode", ctx->run.mode, IQ_IP_COUNT);
			break;
		case 0x104:
			print_array("block present", ctx->run.present, IQ_IP_COUNT);
			break;
		}
	}

	if (code < 0x500) {
		if (code & 0xc00)
			iq_read_interpolation_flags(ctx, verbose, ip);
	} else if (code < 0x600) {
		if (ip != 0xff)
			iq_bypass_all(ctx, verbose, ip);
		else
			for (i = 0; i < IQ_IP_COUNT; i++)
				if (i != IQ_DM && i != IQ_R2Y)
					iq_bypass_all(ctx, verbose, i);
	} else if (code < 0x700) {
		if (ip != 0xff)
			iq_reset_blocks(ctx, verbose, ip);
		else
			for (i = 0; i < IQ_IP_COUNT; i++)
				iq_reset_blocks(ctx, verbose, i);
	} else if (!(code & BIT(11))) {
		iq_apply_special_modes(ctx, verbose, ip);
	}
	return 0;
}
