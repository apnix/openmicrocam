/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * The per-IP runner: one IP's parameters from the IQ file or the API tables,
 * blended for the current gain or colour temperature, patched and written.
 */
#include <microcam_linux.h>
#include MC_UNALIGNED
#include <linux/module.h>
#include "../isp.h"

enum iq_axis { IQ_AXIS_NONE, IQ_AXIS_GAIN, IQ_AXIS_CT, IQ_AXIS_COPY };

/*
 * Where one IP keeps its rows in the IQ context. rows is their place in the IQ
 * file's and in the API's rows (stride bytes, one per ISO step or per CT step,
 * a single one for the copied IPs), out its blended block. itp is its interpolation record, flags the
 * per-parameter interpolation words, both loaded from the IQ file at init.
 */
struct iq_ip_rows {
	u8 axis, count;
	u16 first, itp_item, stride;
	u32 rows, out, itp, flags;
	int (*patch)(struct iq_ctx *ctx);
	int (*write)(struct iq_ctx *ctx, const void *out);
};

#define IP_FIELD(part, name) offsetof(struct iq_ctx, part.name)
#define ROWS(ip, name, ax, item, itp_id, fix) \
	[IQ_##ip] = { IQ_AXIS_##ax, ARRAY_SIZE(((struct iq_itp_flags *)0)->name), item, itp_id, \
		      sizeof(((struct iq_outputs *)0)->name), offsetof(struct iq_rows, name), \
		      IP_FIELD(out, name), IP_FIELD(index.itp, name), IP_FIELD(run.itp_flags, name), fix, \
		      iq_write_##name }

static const struct iq_ip_rows ip_rows[IQ_IP_COUNT] = {
	ROWS(DECOMP, decomp, COPY, 0x165, 0x40f, NULL),
	ROWS(BNR, bnr, GAIN, 0x178, 0x410, iq_adjust_bnr),
	ROWS(NR3D, nr3d, GAIN, 0x184, 0x411, iq_adjust_nr3d),
	ROWS(OBC, obc, GAIN, 0x1ce, 0x412, iq_adjust_obc),
	ROWS(OBC_P1, obc_p1, GAIN, 0x1da, 0x413, iq_adjust_obc_p1),
	ROWS(LSC, lsc, CT, 0x1e6, 0x414, iq_adjust_lsc),
	ROWS(ALSC, alsc, CT, 0x1f3, 0x415, iq_adjust_alsc),
	ROWS(HDR, hdr, GAIN, 0x205, 0x416, NULL),
	ROWS(GAMMA_16_TO_12, gamma_16_to_12, COPY, 0x24b, 0x417, NULL),
	ROWS(DPC, dpc, GAIN, 0x252, 0x418, iq_adjust_dpc),
	ROWS(ANTICT, antict, GAIN, 0x27c, 0x419, iq_adjust_antict),
	ROWS(RGBIR, rgbir, GAIN, 0x286, 0x41a, iq_adjust_rgbir),
	ROWS(WDR_LOCAL, wdr_local, GAIN, 0x294, 0x41b, iq_adjust_wdr_local),
	ROWS(SPIKE_NR, spike_nr, GAIN, 0x2c0, 0x41c, iq_adjust_spike_nr),
	ROWS(SDC, sdc, COPY, 0x2d1, 0x41d, NULL),
	ROWS(DM, dm, GAIN, 0x2da, 0x41e, NULL),
	ROWS(GAMMA_RGB, gamma_rgb, GAIN, 0x30a, 0x421, NULL),
	ROWS(R2Y, r2y, COPY, 0x312, 0x422, NULL),
	ROWS(XNR, xnr, GAIN, 0x372, 0x424, NULL),
	ROWS(YEE, yee, GAIN, 0x317, 0x423, iq_adjust_yee),
	ROWS(SIIR, siir, GAIN, 0x386, 0x425, NULL),
	ROWS(PFC, pfc, GAIN, 0x39a, 0x426, NULL),
	ROWS(GNR, gnr, GAIN, 0x3bb, 0x427, NULL),
	ROWS(UVM, uvm, GAIN, 0x3d3, 0x428, NULL),
	ROWS(ADJUV, adjuv, GAIN, 0x3d8, 0x429, NULL),
	ROWS(MXNR, mxnr, GAIN, 0x3eb, 0x42a, NULL),
	ROWS(GAMMA_YUV, gamma_yuv, GAIN, 0x3f4, 0x42b, NULL),
	ROWS(YCUVM10, ycuvm10, GAIN, 0x3ff, 0x42c, iq_adjust_ycuvm10),
	ROWS(COLORTRANS, colortrans, COPY, 0x406, 0x42d, NULL),
};

/*
 * The IPs a YUV pipe runs, each only while the application drives it through
 * the API: on the YUV→Bayer front the Bayer IPs it keeps, on a YUV sensor the
 * YUV-domain IPs.
 */
static const u64 yuv2bayer_api_ips = BIT_ULL(IQ_BNR) | BIT_ULL(IQ_NR3D) | BIT_ULL(IQ_WDR_LOCAL) |
	BIT_ULL(IQ_DM) | BIT_ULL(IQ_CCM) | BIT_ULL(IQ_HSV) | BIT_ULL(IQ_GAMMA_RGB) |
	BIT_ULL(IQ_YEE) | BIT_ULL(IQ_GNR);
static const u64 yuv_api_ips = BIT_ULL(IQ_XNR) | BIT_ULL(IQ_YEE) | BIT_ULL(IQ_SIIR) |
	BIT_ULL(IQ_GNR) | BIT_ULL(IQ_UVM) | BIT_ULL(IQ_ADJUV) | BIT_ULL(IQ_MXNR) |
	BIT_ULL(IQ_GAMMA_YUV) | BIT_ULL(IQ_YCUVM10) | BIT_ULL(IQ_COLORTRANS);

static u8 *at(struct iq_ctx *ctx, u32 offset)
{
	return (u8 *)ctx + offset;
}

/* A parameter's elements and width; its row offset is the running sum, kept even. */
static u32 next_param(const struct iq_ctx *ctx, u32 item, u32 offset, struct iq_item_info *info,
		      u32 *width)
{
	iq_item_lookup(ctx->cfg, item, info);
	*width = iq_item_width(info->type);
	offset += info->columns * *width;
	return offset + (offset & 1);
}

/* Load the IP's rows and its interpolation flags from the IQ file. */
static void load_rows(struct iq_ctx *ctx, u32 ip, const struct iq_ip_rows *r)
{
	u32 *flags = (u32 *)at(ctx, r->flags);
	const u8 *itp = at(ctx, r->itp);
	struct iq_item_info info;
	u32 i, width, offset = 0, next;
	u8 itp_count;

	for (i = 0; i < r->count; i++, offset = next) {
		next = next_param(ctx, r->first + i, offset, &info, &width);
		iq_item_copy(ctx->cfg, r->first + i, (u8 *)&ctx->file + r->rows + offset, r->stride);
	}
	iq_item_lookup(ctx->cfg, r->itp_item, &info);
	itp_count = info.columns - 1;
	if (itp_count != r->count)
		pr_warn("iq: IP %u has %u interpolation flags for %u parameters\n",
			ip, itp_count, r->count);
	memset(flags, 0, r->count * sizeof(*flags));
	if (itp[0] == 1)
		for (i = 0; i < r->count; i++)
			flags[i] = itp[1 + i];
}

/* Blend every element of the IP between two rows, weighted by x within x0..x1. */
static void blend(struct iq_ctx *ctx, const struct iq_ip_rows *r, const u8 *low, const u8 *high,
		  u32 x, u32 x0, u32 x1)
{
	const u32 *flags = (const u32 *)at(ctx, r->flags);
	u8 *out = at(ctx, r->out);
	struct iq_item_info info;
	u32 i, j, width, offset = 0, next;

	for (i = 0; i < r->count; i++, offset = next) {
		next = next_param(ctx, r->first + i, offset, &info, &width);
		for (j = 0; j < info.columns; j++) {
			u32 o = offset + j * width;

			if (width == 4)
				put_unaligned(iq_param_blend(0, flags[i], x, x0, x1,
							    get_unaligned((const u32 *)(low + o)),
							    get_unaligned((const u32 *)(high + o))),
					      (u32 *)(out + o));
			else if (width == 2)
				put_unaligned((u16)iq_param_blend(0, flags[i], x, x0, x1,
								 get_unaligned((const u16 *)(low + o)),
								 get_unaligned((const u16 *)(high + o))),
					      (u16 *)(out + o));
			else
				out[o] = iq_param_blend(0, flags[i], x, x0, x1, low[o], high[o]);
		}
	}
}

/* Rows by ISO step: the step below the current one and the current one. */
static void blend_by_gain(struct iq_ctx *ctx, const struct iq_ip_rows *r, const u8 *rows, u32 iso)
{
	u32 below = iso ? iso - 1 : 0;

	blend(ctx, r, rows + below * r->stride, rows + iso * r->stride, ctx->index.gain,
	      ctx->index.gain_table[below], ctx->index.gain_table[iso]);
}

/*
 * Rows by CT step, against the three ALSC calibration temperatures. Without
 * interpolation the step the ALSC hysteresis chose is taken whole.
 */
static void blend_by_ct(struct iq_ctx *ctx, const struct iq_ip_rows *r, const u8 *rows)
{
	const u32 *cct = ctx->index.alsc_ct;
	u32 ct = ctx->index.ct, upper = 0, lower;

	if (at(ctx, r->itp)[0] != 1) {
		memcpy(at(ctx, r->out), rows + ctx->index.alsc_target * r->stride, r->stride);
		return;
	}
	if (ct > cct[0])
		upper = ct > cct[1] ? 2 : 1;
	lower = upper ? upper - 1 : 0;
	blend(ctx, r, rows + lower * r->stride, rows + upper * r->stride, ct, cct[lower], cct[upper]);
}

/*
 * On a YUV pipe an IP of its API set runs only under the API and is bypassed
 * otherwise (demosaic stays on); NR3D starts over each time it runs. The other
 * IPs are off, their blocks left as they are.
 */
static void yuv_pipe_ip(struct iq_ctx *ctx, u32 ip, u64 api_ips)
{
	bool api = ip < 64 && (api_ips & BIT_ULL(ip));
	bool run = api && ctx->run.mode[ip] == 3;

	ctx->run.present[ip] = run;
	if (run && ip == IQ_NR3D)
		ctx->run.methods.trigger(ctx, 4, IQ_NR3D);
	else if (api && !run && ip != IQ_DM)
		iq_bypass_all(ctx, 0, ip);
}

int iq_run_ip(struct iq_ctx *ctx, u32 ip, u32 iso, u32 mode)
{
	u8 ct_index = ctx->index.ct_index;
	u32 pipe = ctx->input->pipe;
	const struct iq_ip_rows *r;
	const u8 *rows;

	if (mode != 1 && (pipe == 4 || pipe == 5))
		yuv_pipe_ip(ctx, ip, pipe == 4 ? yuv2bayer_api_ips : yuv_api_ips);
	if (!ctx->run.present[ip])
		return 0;
	/* An IP runs once per frame; frame 0 runs every request. */
	if (ctx->run.last_run[ip] && ctx->run.last_run[ip] == ctx->run.frame)
		return 0;
	ctx->run.last_run[ip] = ctx->run.frame;

	if (ip == IQ_CCM)
		iq_set_ccm(ctx, iso, ct_index, mode);
	if (ip == IQ_CCM || ip == IQ_HSV) {
		iq_set_hsv(ctx, iso, ct_index, mode);
		return 0;
	}
	if (ip >= IQ_IP_COUNT || !ip_rows[ip].axis)
		return 0;
	if (mode == 4)
		return -1;

	r = &ip_rows[ip];
	if (mode == 1)
		load_rows(ctx, ip, r);
	rows = (u8 *)(mode == 3 ? &ctx->api : &ctx->file) + r->rows;
	if (r->axis == IQ_AXIS_GAIN)
		blend_by_gain(ctx, r, rows, iso);
	else if (r->axis == IQ_AXIS_CT)
		blend_by_ct(ctx, r, rows);
	else
		memcpy(at(ctx, r->out), rows, r->stride);

	iq_apply_style(ctx, ip);
	if (r->patch)
		r->patch(ctx);
	r->write(ctx, at(ctx, r->out));
	return 0;
}
