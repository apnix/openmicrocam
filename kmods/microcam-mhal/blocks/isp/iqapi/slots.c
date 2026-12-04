/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <linux/bitops.h>
#include <linux/kernel.h>
#include "iqapi.h"

/* The API slots whose settings feed each ISP block, in the order they are looked at. */
struct ip_feeds {
	u8 count, slot[4];
};

#define FEEDS(...) { .count = sizeof((u8[]){ __VA_ARGS__ }), .slot = { __VA_ARGS__ } }

static const struct ip_feeds ip_feeds[IQ_IP_COUNT] = {
	[IQ_BNR]        = FEEDS(IQ_API_NR_LUMA),
	[IQ_NR3D]       = FEEDS(IQ_API_NR3D, IQ_API_NR3D_EX),
	[IQ_NR3D_P1]    = FEEDS(IQ_API_NR3D_P1),
	[IQ_FPN]        = FEEDS(IQ_API_FPN),
	[IQ_OBC]        = FEEDS(IQ_API_OBC),
	[IQ_OBC_P1]     = FEEDS(IQ_API_OBC_P1),
	[IQ_LSC]        = FEEDS(IQ_API_LSC, IQ_API_LSC_CTRL),
	[IQ_ALSC]       = FEEDS(IQ_API_ALSC, IQ_API_ALSC_CTRL),
	[IQ_HDR]        = FEEDS(IQ_API_HDR, IQ_API_HDR_EX),
	[IQ_DPC]        = FEEDS(IQ_API_DPC, IQ_API_DPC_CLUSTER),
	[IQ_GE]         = FEEDS(IQ_API_CROSSTALK),
	[IQ_ANTICT]     = FEEDS(IQ_API_CROSSTALK),
	[IQ_RGBIR]      = FEEDS(IQ_API_RGBIR),
	[IQ_WDR_LOCAL]  = FEEDS(IQ_API_WDR, IQ_API_DEFOG, IQ_API_WDR_ADV, IQ_API_WDR_FULL),
	[IQ_SPIKE_NR]   = FEEDS(IQ_API_DESPIKE),
	[IQ_DM]         = FEEDS(IQ_API_DEMOSAIC, IQ_API_FALSE_COLOR),
	[IQ_CCM]        = FEEDS(IQ_API_CCM),
	[IQ_HSV]        = FEEDS(IQ_API_HSV),
	[IQ_GAMMA_RGB]  = FEEDS(IQ_API_GAMMA, IQ_API_BRIGHTNESS, IQ_API_LIGHTNESS, IQ_API_CONTRAST),
	[IQ_R2Y]        = FEEDS(IQ_API_R2Y),
	[IQ_NLM]        = FEEDS(IQ_API_NR_LUMA, IQ_API_NR3D),
	[IQ_XNR]        = FEEDS(IQ_API_NR_CHROMA_PRE),
	[IQ_YEE]        = FEEDS(IQ_API_SHARPNESS, IQ_API_SHARPNESS_EX),
	[IQ_SIIR]       = FEEDS(IQ_API_NR_CHROMA_ADV),
	[IQ_ACLUT]      = FEEDS(IQ_API_SHARPNESS, IQ_API_NR3D),
	[IQ_PFC]        = FEEDS(IQ_API_PFC, IQ_API_PFC_EX),
	[IQ_GNR]        = FEEDS(IQ_API_NR_LUMA_ADV),
	[IQ_UVM]        = FEEDS(IQ_API_NR_CHROMA_ADV),
	[IQ_ADJUV]      = FEEDS(IQ_API_SATURATION),
	[IQ_MXNR]       = FEEDS(IQ_API_NR_CHROMA),
	[IQ_GAMMA_YUV]  = FEEDS(IQ_API_GAMMA_YUV, IQ_API_DEFOG),
	[IQ_YCUVM10]    = FEEDS(IQ_API_SATURATION, IQ_API_GRAY),
	[IQ_COLORTRANS] = FEEDS(IQ_API_COLORTRANS),
	[IQ_EFFECT]     = FEEDS(IQ_API_EFFECT),
	[IQ_DUMMY]      = FEEDS(IQ_API_DUMMY, IQ_API_DUMMY_EX),
};

/* Offset of each slot's enable byte within struct iq_api_payloads (0xffffffff = none). */
#define PAY_OFF(field) ((u32)offsetof(struct iq_api_payloads, field))
#define EN_NONE (~0u)

static const u32 slot_enable_offset[IQ_API_SLOTS] = {
	[0 ... IQ_API_SLOTS - 1] = EN_NONE,
	[IQ_API_FPN]           = PAY_OFF(fpn),
	[IQ_API_CCM]           = PAY_OFF(ccm),
	[IQ_API_SATURATION]    = PAY_OFF(saturation),
	[IQ_API_OBC]           = PAY_OFF(blacklevel),
	[IQ_API_OBC_P1]        = PAY_OFF(blacklevel_p1),
	[IQ_API_FALSE_COLOR]   = PAY_OFF(antifalsecolor),
	[IQ_API_CROSSTALK]     = PAY_OFF(crosstalk),
	[IQ_API_DESPIKE]       = PAY_OFF(nrdespike),
	[IQ_API_SHARPNESS]     = PAY_OFF(sharpness),
	[IQ_API_NR3D]          = PAY_OFF(nr3d),
	[IQ_API_BRIGHTNESS]    = PAY_OFF(brightness),
	[IQ_API_LIGHTNESS]     = PAY_OFF(lightness),
	[IQ_API_CONTRAST]      = PAY_OFF(contrast),
	[IQ_API_GAMMA]         = PAY_OFF(gamma),
	[IQ_API_GRAY]          = PAY_OFF(colortogray),
	[IQ_API_NR_LUMA]       = PAY_OFF(nrluma),
	[IQ_API_DEFOG]         = PAY_OFF(defog),
	[IQ_API_DPC]           = PAY_OFF(dynamicdp),
	[IQ_API_HSV]           = PAY_OFF(hsv),
	[IQ_API_WDR]           = PAY_OFF(wdr),
	[IQ_API_RGBIR]         = PAY_OFF(rgbir),
	[IQ_API_GAMMA_YUV]     = PAY_OFF(yuvgamma),
	[IQ_API_COLORTRANS]    = PAY_OFF(colortrans),
	[IQ_API_HDR]           = PAY_OFF(hdr),
	[IQ_API_EFFECT]        = PAY_OFF(effect),
	[IQ_API_PFC]           = PAY_OFF(pfc),
	[IQ_API_NR_CHROMA_ADV] = PAY_OFF(nrchroma_adv),
	[IQ_API_DEMOSAIC]      = PAY_OFF(demosaic),
	[IQ_API_NR3D_P1]       = PAY_OFF(nr3d_p1),
	[IQ_API_WDR_ADV]       = PAY_OFF(wdrcurveadv),
	[IQ_API_NR_CHROMA]     = PAY_OFF(nrchroma),
	[IQ_API_R2Y]           = PAY_OFF(r2y),
	[IQ_API_LSC]           = PAY_OFF(lsc),
	[IQ_API_LSC_CTRL]      = PAY_OFF(lsc_ctrl),
	[IQ_API_ALSC]          = PAY_OFF(alsc),
	[IQ_API_ALSC_CTRL]     = PAY_OFF(alsc_ctrl),
	[IQ_API_DPC_CLUSTER]   = PAY_OFF(dynamicdp_cluster),
	[IQ_API_PFC_EX]        = PAY_OFF(pfc_ex),
	[IQ_API_HDR_EX]        = PAY_OFF(hdr_ex),
	[IQ_API_SHARPNESS_EX]  = PAY_OFF(sharpness_ex),
	[IQ_API_NR3D_EX]       = PAY_OFF(nr3d_ex),
	[IQ_API_NR_LUMA_ADV]   = PAY_OFF(nrluma_adv),
	[IQ_API_DUMMY]         = PAY_OFF(dummy),
	[IQ_API_DUMMY_EX]      = PAY_OFF(dummy_ex),
	[IQ_API_WDR_FULL]      = PAY_OFF(wdrcurvefull),
	[48]                   = PAY_OFF(adaptivegamma),
	[IQ_API_NR_CHROMA_PRE] = PAY_OFF(nrchroma_pre),
	[IQ_API_TEMP]          = PAY_OFF(temperature),
};

void iq_api_bind_setters(struct iq_api_payloads *payloads)
{
}

u32 iq_api_read_enabled(struct iq_ctx *ctx, u32 slot)
{
	const struct iq_api_payloads *p = &ctx->api_payloads;
	const u8 *base = (const u8 *)p;
	u32 enabled = 0;

	if (slot >= IQ_API_SLOTS)
		return 0;

	if (slot == IQ_API_GAMMA) {
		if (p->brightness.enable || p->lightness.enable || p->contrast.enable)
			enabled = 1;
		else
			enabled = (u8)p->gamma.enable;
	} else if (slot == IQ_API_WDR_FULL) {
		enabled = (p->wdrcurvefull[0] || p->wdrcurvefull[4] || p->wdrcurvefull[8]) ? 1 : 0;
	} else if (slot_enable_offset[slot] != EN_NONE) {
		enabled = base[slot_enable_offset[slot]];
	}

	if (ctx->run.debug_reset == slot || ctx->run.debug_reset == IQ_API_SLOTS)
		enabled = 0;

	ctx->run.api_enabled[slot] = enabled;
	return enabled;
}

int iq_api_triggers(struct iq_ctx *ctx)
{
	int any_dirty = 0;
	u32 slot;

	for (slot = 0; slot < IQ_API_SLOTS; slot++) {
		if (ctx->api_dirty[slot] == 1) {
			iq_api_read_enabled(ctx, slot);
			any_dirty = 1;
		}
	}
	return any_dirty;
}

static bool effect_retriggers_ip(u32 ip)
{
	return ip == IQ_YEE || ip == IQ_ADJUV || ip == IQ_YCUVM10 || ip == IQ_COLORTRANS;
}

int iq_api_modes(struct iq_ctx *ctx)
{
	u32 ip;

	for (ip = 0; ip < IQ_IP_COUNT; ip++) {
		const struct ip_feeds *feeds = &ip_feeds[ip];
		bool active = false;
		bool dirty = false;
		u32 i;

		for (i = 0; i < feeds->count; i++) {
			u32 slot = feeds->slot[i];

			if (ctx->api_dirty[slot])
				dirty = true;
			if (ctx->api_bypass[slot] || iq_api_read_enabled(ctx, slot))
				active = true;
		}

		if (effect_retriggers_ip(ip) && ctx->api_dirty[IQ_API_EFFECT] &&
		    iq_api_read_enabled(ctx, IQ_API_EFFECT) == 1)
			dirty = true;

		ctx->run.mode[ip] = active ? 3 : 0;
		if (dirty)
			ctx->run.trigger[ip] |= BIT(4);
	}
	return 0;
}

typedef int (*iq_slot_conv_fn)(struct iq_ctx *ctx, u32 iso);

static const iq_slot_conv_fn slot_converter[IQ_API_SLOTS] = {
	[IQ_API_CCM]           = iq_api_set_ccm,
	[IQ_API_OBC]           = iq_api_set_obc,
	[IQ_API_OBC_P1]        = iq_api_set_obc_p1,
	[IQ_API_FALSE_COLOR]   = iq_api_set_false_color,
	[IQ_API_CROSSTALK]     = iq_api_set_ge,
	[IQ_API_DESPIKE]       = iq_api_set_spike_nr,
	[IQ_API_SHARPNESS]     = iq_api_set_yee,
	[IQ_API_NR3D]          = iq_api_set_nr3d,
	[IQ_API_BRIGHTNESS]    = iq_api_set_gamma_rgb,
	[IQ_API_LIGHTNESS]     = iq_api_set_gamma_rgb,
	[IQ_API_CONTRAST]      = iq_api_set_gamma_rgb,
	[IQ_API_GAMMA]         = iq_api_set_gamma_rgb,
	[IQ_API_GRAY]          = iq_api_set_ctg,
	[IQ_API_NR_LUMA]       = iq_api_set_nlm,
	[IQ_API_DEFOG]         = iq_api_set_defog,
	[IQ_API_DPC]           = iq_api_set_dpc,
	[IQ_API_HSV]           = iq_api_set_hsv,
	[IQ_API_WDR]           = iq_api_set_wdr_local,
	[IQ_API_RGBIR]         = iq_api_set_rgbir,
	[IQ_API_GAMMA_YUV]     = iq_api_set_gamma_yuv,
	[IQ_API_COLORTRANS]    = iq_api_set_colortrans,
	[IQ_API_HDR]           = iq_api_set_hdr,
	[IQ_API_EFFECT]        = iq_api_set_effect,
	[IQ_API_PFC]           = iq_api_set_pfc,
	[IQ_API_NR_CHROMA_ADV] = iq_api_set_siir,
	[IQ_API_DEMOSAIC]      = iq_api_set_demosaic,
	[IQ_API_NR_CHROMA]     = iq_api_set_mxnr,
	[IQ_API_R2Y]           = iq_api_set_r2y,
	[IQ_API_LSC]           = iq_api_set_lsc,
	[IQ_API_ALSC]          = iq_api_set_alsc,
	[IQ_API_DPC_CLUSTER]   = iq_api_set_dpc_cluster,
	[IQ_API_PFC_EX]        = iq_api_set_pfc_extra,
	[IQ_API_HDR_EX]        = iq_api_set_hdr_extra,
	[IQ_API_SHARPNESS_EX]  = iq_api_set_yee_extra,
	[IQ_API_NR3D_EX]       = iq_api_set_nr3d_extra,
	[IQ_API_NR_LUMA_ADV]   = iq_api_set_gnr,
	[IQ_API_DUMMY]         = iq_api_set_test_pattern,
	[IQ_API_DUMMY_EX]      = iq_api_set_test_pattern_extra,
	[IQ_API_WDR_FULL]      = iq_api_set_wdr_curve,
	[48]                   = iq_api_set_gamma_rgb,
	[IQ_API_NR_CHROMA_PRE] = iq_api_set_xnr,
	[IQ_API_TEMP]          = iq_api_set_temperature,
};

int iq_api_apply(struct iq_ctx *ctx, u32 slot, u32 iso)
{
	if (slot == IQ_API_SATURATION) {
		iq_api_set_ycuvm10(ctx, iso);
		iq_api_set_adjuv(ctx, iso);
	} else if (slot < IQ_API_SLOTS && slot_converter[slot]) {
		slot_converter[slot](ctx, iso);
	}
	return 1;
}
