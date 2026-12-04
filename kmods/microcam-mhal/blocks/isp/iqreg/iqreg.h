/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#ifndef MICROCAM_MHAL_ISP_IQREG_H
#define MICROCAM_MHAL_ISP_IQREG_H

#include "../isp.h"

/* The IQ parameters the register writers pass, by cfg enum (regmap.inc). */
#define IQ_REG_FIRST 0x10b
#define IQ_REG_LAST 0x40c

/* bank: RIU bank - 0x1300 (0xff: no register); offset: in the IP's output block. */
struct iq_reg_param {
	u8 bank, reg;
	u16 offset;
	u32 mask;
};

void iq_write_shadow_fields(const struct iq_cfg *cfg, struct iq_shadow *shadow, const u8 *src, u32 param);
/* The image of RIU bank 0x1300 + bank: one 16-bit register in each 4 bytes. */
u16 *iq_bank_image(struct iq_shadow *shadow, u8 bank);

static inline u16 *iq_image(struct iq_ctx *ctx, u8 bank)
{
	return iq_bank_image(ctx->shadow, bank);
}

static inline void iq_field(u16 *image, u32 reg, u16 mask, u16 value)
{
	image[2 * reg] = (image[2 * reg] & ~mask) | (value & mask);
}

/* The output block of an IP in the context, at its ctx offset. */
#define IQ_OUT(ctx, at) ((const u8 *)(ctx) + (at))

/* Stage an IP's table from its output block in the context into the MLOAD image. */
int iq_mload_sdc(struct iq_ctx *ctx);
int iq_mload_gamma_rgb(struct iq_ctx *ctx);
int iq_mload_gamma_yuv(struct iq_ctx *ctx);
int iq_mload_alsc(struct iq_ctx *ctx);
int iq_mload_wdr_local(struct iq_ctx *ctx);

/* Write the parameters first..last of one IP from its output block. */
void iq_reg_write_range(struct iq_ctx *ctx, const void *block, u32 first, u32 last);

#endif
