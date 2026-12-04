/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#ifndef MICROCAM_MHAL_IQCOLOR_H
#define MICROCAM_MHAL_IQCOLOR_H

#include <microcam_linux.h>
#include MC_UNALIGNED
#include <linux/kernel.h>
#include "../isp.h"

enum {
	BNR_OUT = offsetof(struct iq_ctx, out.bnr),
	NR3D_OUT = offsetof(struct iq_ctx, out.nr3d),
	OBC_OUT = offsetof(struct iq_ctx, out.obc),
	OBC_P1_OUT = offsetof(struct iq_ctx, out.obc_p1),
	LSC_OUT = offsetof(struct iq_ctx, out.lsc),
	ALSC_OUT = offsetof(struct iq_ctx, out.alsc),
	DPC_OUT = offsetof(struct iq_ctx, out.dpc),
	ANTICT_OUT = offsetof(struct iq_ctx, out.antict),
	RGBIR_OUT = offsetof(struct iq_ctx, out.rgbir),
	WDRLOC_OUT = offsetof(struct iq_ctx, out.wdr_local),
	SPIKE_OUT = offsetof(struct iq_ctx, out.spike_nr),
	CCM_OUT = offsetof(struct iq_ctx, out.ccm),
	HSV_OUT = offsetof(struct iq_ctx, out.hsv),
	RGB_GAMMA_OUT = offsetof(struct iq_ctx, out.gamma_rgb),
	YEE_OUT = offsetof(struct iq_ctx, out.yee),
	ADJUV_OUT = offsetof(struct iq_ctx, out.adjuv),
	YCUVM10_OUT = offsetof(struct iq_ctx, out.ycuvm10),
	COLORTRANS_OUT = offsetof(struct iq_ctx, out.colortrans),
	GNR_OUT = offsetof(struct iq_ctx, out.gnr) + 0x2c, SDC_FILE = offsetof(struct iq_ctx, file.sdc),
};

enum temperature_field {
	TEMP_OBC, TEMP_DPC = 2, TEMP_CROSSTALK, TEMP_DESPIKE,
	TEMP_NR3D_K1, TEMP_NR3D_K2, TEMP_NRLUMA,
	TEMP_SHARP_POS, TEMP_SHARP_NEG, TEMP_UV_SAT, TEMP_CCM_R,
};

static inline u8 *color_bytes(struct iq_ctx *ctx, unsigned int offset)
{
	return (u8 *)ctx + offset;
}

static inline unsigned int lower_row(unsigned int upper)
{
	return upper ? upper - 1 : 0;
}

int iq_temperature_value(struct iq_ctx *ctx, enum temperature_field field);
void iq_patch_nr3d(struct iq_ctx *ctx, u8 *out);
void iq_patch_alsc(struct iq_ctx *ctx, u8 *out);
u32 iq_smooth_ccm(struct iq_ctx *ctx, u32 target, u32 current_ct);

#endif
