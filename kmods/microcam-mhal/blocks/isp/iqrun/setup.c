/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/* The runner's start: the fixed register values, the interpolation records and the YUV pipes. */
#include <linux/module.h>
#include "../isp.h"

#define INIT_FIRST 0x10b
#define INIT_ITEMS 88
#define ITP_FIRST 0x40f
#define ITP_ITEMS 31
#define ITP_CCM 0x41f
#define CCM_COEFF 3

/* Copy one-row items into a record; each starts at the even offset after the one before. */
static void load_items(struct iq_ctx *ctx, u32 first, u32 count, u8 *record, u32 size)
{
	struct iq_item_info info;
	u32 i, offset = 0;

	for (i = 0; i < count; i++) {
		iq_item_copy(ctx->cfg, first + i, record + offset, size);
		iq_item_lookup(ctx->cfg, first + i, &info);
		offset += info.columns * iq_item_width(info.type);
		offset += offset & 1;
	}
}

/*
 * The runner's start: the fixed registers from their items, then the
 * interpolation records. The IPs that interpolate are counted as the file
 * says; CCM then interpolates its coefficients whatever the file says.
 */
int iq_set_initial(struct iq_ctx *ctx)
{
	struct iq_item_info info;
	u8 *itp = (u8 *)&ctx->index.itp, *ccm = itp;
	u32 item, interpolating = 0;

	load_items(ctx, INIT_FIRST, INIT_ITEMS, ctx->init, sizeof(ctx->init));
	iq_write_initial(ctx);

	load_items(ctx, ITP_FIRST, ITP_ITEMS, itp, sizeof(ctx->index.itp));
	for (item = ITP_FIRST; item < ITP_FIRST + ITP_ITEMS; item++) {
		if (item == ITP_CCM)
			ccm = itp;
		interpolating += *itp;
		iq_item_lookup(ctx->cfg, item, &info);
		itp += info.columns + (info.columns & 1);
	}
	ctx->index.interpolating_ips = interpolating;
	ctx->index.gain_delta_threshold = 194;
	ccm[0] = 1;
	ccm[1 + CCM_COEFF] = 1;
	if (ctx->run.debug_trigger == 1 && ctx->run.debug_selected_ip == 42)
		pr_info("iq: CCM coefficients interpolate whatever the IQ file says\n");
	return 0;
}

/* YUV→Bayer front: every IP but demosaic and R2Y starts bypassed. */
int iq_init_yuv2bayer(struct iq_ctx *ctx)
{
	u32 ip;

	for (ip = 0; ip < IQ_IP_COUNT; ip++)
		if (ip != IQ_DM && ip != IQ_R2Y)
			iq_bypass_all(ctx, 0, ip);
	return 0;
}

/* YUV sensor: every IP starts bypassed. */
int iq_init_yuv(struct iq_ctx *ctx)
{
	u32 ip;

	for (ip = 0; ip < IQ_IP_COUNT; ip++)
		iq_bypass_all(ctx, 0, ip);
	return 0;
}
