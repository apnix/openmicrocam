/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#ifndef MICROCAM_MHAL_ISP_IQAPI_H
#define MICROCAM_MHAL_ISP_IQAPI_H

#include <microcam_linux.h>
#include MC_UNALIGNED
#include "../isp.h"

static inline u8 *iq_mut(struct iq_ctx *ctx, u32 offset)
{
	return (u8 *)ctx + offset;
}

static inline const u8 *iq_ro(const struct iq_ctx *ctx, u32 offset)
{
	return (const u8 *)ctx + offset;
}

static inline s32 iq_sign13(u16 raw)
{
	return raw >= 0x1000 ? (s32)raw - 0x2000 : (s32)raw;
}

static inline bool iq_api_blocked(const struct iq_ctx *ctx)
{
	return ctx->run.conv_state == 4;
}

/* Converters owned by iqapi. */
int iq_api_set_ccm(struct iq_ctx *ctx, u32 iso);
int iq_api_set_ctg(struct iq_ctx *ctx, u32 iso);
int iq_api_set_ycuvm10(struct iq_ctx *ctx, u32 iso);
int iq_api_set_adjuv(struct iq_ctx *ctx, u32 iso);
int iq_api_set_hsv(struct iq_ctx *ctx, u32 iso);
int iq_api_set_gamma_rgb(struct iq_ctx *ctx, u32 iso);
int iq_api_set_r2y(struct iq_ctx *ctx, u32 iso);
int iq_api_set_colortrans(struct iq_ctx *ctx, u32 iso);
int iq_api_set_effect(struct iq_ctx *ctx, u32 iso);
int iq_api_set_temperature(struct iq_ctx *ctx, u32 iso);
int iq_api_set_false_color(struct iq_ctx *ctx, u32 iso);
int iq_api_set_gamma_yuv(struct iq_ctx *ctx, u32 iso);

/* Slot table query owned by iqapi. */
u32 iq_api_read_enabled(struct iq_ctx *ctx, u32 slot);

/* Converters owned by the sibling converter part. */
int iq_api_set_obc_p1(struct iq_ctx *ctx, u32 iso);
int iq_api_set_ge(struct iq_ctx *ctx, u32 iso);
int iq_api_set_spike_nr(struct iq_ctx *ctx, u32 iso);
int iq_api_set_yee(struct iq_ctx *ctx, u32 iso);
int iq_api_set_nr3d(struct iq_ctx *ctx, u32 iso);
int iq_api_set_nlm(struct iq_ctx *ctx, u32 iso);
int iq_api_set_defog(struct iq_ctx *ctx, u32 iso);
int iq_api_set_dpc(struct iq_ctx *ctx, u32 iso);
int iq_api_set_wdr_local(struct iq_ctx *ctx, u32 iso);
int iq_api_set_rgbir(struct iq_ctx *ctx, u32 iso);
int iq_api_set_hdr(struct iq_ctx *ctx, u32 iso);
int iq_api_set_pfc(struct iq_ctx *ctx, u32 iso);
int iq_api_set_siir(struct iq_ctx *ctx, u32 iso);
int iq_api_set_demosaic(struct iq_ctx *ctx, u32 iso);
int iq_api_set_mxnr(struct iq_ctx *ctx, u32 iso);
int iq_api_set_dpc_cluster(struct iq_ctx *ctx, u32 iso);
int iq_api_set_pfc_extra(struct iq_ctx *ctx, u32 iso);
int iq_api_set_hdr_extra(struct iq_ctx *ctx, u32 iso);
int iq_api_set_yee_extra(struct iq_ctx *ctx, u32 iso);
int iq_api_set_nr3d_extra(struct iq_ctx *ctx, u32 iso);
int iq_api_set_gnr(struct iq_ctx *ctx, u32 iso);
int iq_api_set_test_pattern(struct iq_ctx *ctx, u32 iso);
int iq_api_set_test_pattern_extra(struct iq_ctx *ctx, u32 iso);
int iq_api_set_wdr_curve(struct iq_ctx *ctx, u32 iso);
int iq_api_set_xnr(struct iq_ctx *ctx, u32 iso);

#endif
