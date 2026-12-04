/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#ifndef MICROCAM_MHAL_IQ_INTERNAL_H
#define MICROCAM_MHAL_IQ_INTERNAL_H

#include "../isp.h"

static inline u8 *iq_bytes(struct iq_ctx *ctx, u32 offset)
{
	return (u8 *)ctx + offset;
}

int iq_debug_log(struct iq_ctx *ctx);

/* engine.c */
struct iq_ctx;
int iq_set_orientation(struct iq_ctx *ctx, u32 mode);
int iq_read_version(struct iq_ctx *ctx, u32 *vendor, u32 *major, u32 *minor);
int iq_set_version(struct iq_ctx *ctx, const u32 *vendor);
int iq_parameters_ready(struct iq_ctx *ctx, u8 *status);
int iq_read_iso_band(struct iq_ctx *ctx, u32 *index);
int iq_set_parameter_mode(struct iq_ctx *ctx, const u32 *mode);
int iq_read_parameter_mode(struct iq_ctx *ctx, u32 *mode);
int iq_set_fast_mode(struct iq_ctx *ctx, const u8 *fast);
int iq_read_fast_mode(struct iq_ctx *ctx, u8 *fast);

#endif
