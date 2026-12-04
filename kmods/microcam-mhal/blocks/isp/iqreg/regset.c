/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * The register writers whose IP has no derived registers [R isp-4-iq-engine.md §10.2]:
 * every parameter of the IP into the shadow image, then the IP's dirty byte for the apply.
 */
#include <linux/module.h>
#include "iqreg.h"

static int iq_reg_ip_plain(struct iq_ctx *ctx, const void *out, u32 first, u32 count,
			   enum iq_shadow_id id)
{
	iq_reg_write_range(ctx, out, first, first + count - 1);
	ctx->shadow->dirty[id] = 1;
	return 0;
}

/* The fixed values of the IQ file's INIT section. They ride on the other IPs' applies. */
int iq_write_initial(struct iq_ctx *ctx)
{
	iq_reg_write_range(ctx, ctx->init, 0x10b, 0x162);
	return 0;
}

int iq_write_decomp(struct iq_ctx *ctx, const void *out)
{
	return iq_reg_ip_plain(ctx, out, 0x165, 17, IQ_SH_DECOMP);
}

int iq_write_obc_p1(struct iq_ctx *ctx, const void *out)
{
	return iq_reg_ip_plain(ctx, out, 0x1da, 10, IQ_SH_OBC_P1);
}

int iq_write_gamma_16_to_12(struct iq_ctx *ctx, const void *out)
{
	return iq_reg_ip_plain(ctx, out, 0x24b, 5, IQ_SH_GAMMA_16_TO_12);
}

int iq_write_dpc(struct iq_ctx *ctx, const void *out)
{
	return iq_reg_ip_plain(ctx, out, 0x252, 40, IQ_SH_DPC);
}

int iq_write_antict(struct iq_ctx *ctx, const void *out)
{
	return iq_reg_ip_plain(ctx, out, 0x27c, 8, IQ_SH_ANTICT);
}

int iq_write_rgbir(struct iq_ctx *ctx, const void *out)
{
	return iq_reg_ip_plain(ctx, out, 0x286, 12, IQ_SH_RGBIR);
}

int iq_write_dm(struct iq_ctx *ctx, const void *out)
{
	return iq_reg_ip_plain(ctx, out, 0x2da, 33, IQ_SH_DM);
}

int iq_write_ccm(struct iq_ctx *ctx, const void *out)
{
	return iq_reg_ip_plain(ctx, out, 0x2fd, 6, IQ_SH_CCM);
}

int iq_write_hsv(struct iq_ctx *ctx, const void *out)
{
	return iq_reg_ip_plain(ctx, out, 0x305, 3, IQ_SH_HSV);
}

int iq_write_r2y(struct iq_ctx *ctx, const void *out)
{
	return iq_reg_ip_plain(ctx, out, 0x312, 3, IQ_SH_R2Y);
}

int iq_write_xnr(struct iq_ctx *ctx, const void *out)
{
	return iq_reg_ip_plain(ctx, out, 0x372, 18, IQ_SH_XNR);
}

int iq_write_siir(struct iq_ctx *ctx, const void *out)
{
	return iq_reg_ip_plain(ctx, out, 0x386, 18, IQ_SH_SIIR);
}

int iq_write_uvm(struct iq_ctx *ctx, const void *out)
{
	return iq_reg_ip_plain(ctx, out, 0x3d3, 3, IQ_SH_UVM);
}

int iq_write_adjuv(struct iq_ctx *ctx, const void *out)
{
	return iq_reg_ip_plain(ctx, out, 0x3d8, 17, IQ_SH_ADJUV);
}

int iq_write_mxnr(struct iq_ctx *ctx, const void *out)
{
	return iq_reg_ip_plain(ctx, out, 0x3eb, 7, IQ_SH_MXNR);
}

int iq_write_ycuvm10(struct iq_ctx *ctx, const void *out)
{
	return iq_reg_ip_plain(ctx, out, 0x3ff, 5, IQ_SH_CCR);
}

int iq_write_colortrans(struct iq_ctx *ctx, const void *out)
{
	return iq_reg_ip_plain(ctx, out, 0x406, 7, IQ_SH_COLORTRANS);
}
