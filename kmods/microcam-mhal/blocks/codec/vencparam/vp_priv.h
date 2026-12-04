/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/* Part "vencparam": what its files share. */
#ifndef CODEC_VP_PRIV_H
#define CODEC_VP_PRIV_H

#include <mhal/core.h>
#include "../include/venc_cfg.h"

#define MHAL_OK		0
#define MHAL_BAD_ARG	3
#define MHAL_UNSUPPORTED 8
#define MHAL_BUSY	0x10

/* the bits of enc_cfg.change that venc_cfg.h does not name (mhal-vcodec.md §7.2) */
#define ENC_CH_PROFILE	0x001
#define ENC_CH_ENTROPY	0x008
#define ENC_CH_REFRESH	0x040
#define ENC_CH_BITRATE	0x100
#define ENC_CH_SLICE	0x10000

#define QP_LO		12
#define QP_HI		48

/* rc_submode: SigmaStar's rate-control kind; FIXQP when rate control is off */
#define RC_CBR		0
#define RC_VBR		1
#define RC_AVBR		2
#define RC_UBR		3
#define RC_FIXQP	(-1)

/* ref_mode */
#define REF_IPPP	0
#define REF_TSVC2	1
#define REF_TSVC3	2
#define REF_LTR		3

/* places in the VUI block (§7.6); the H.264 and H.265 blocks share these */
#define VUI_AR_PRESENT	0x00
#define VUI_AR_IDC	0x04
#define VUI_SAR_W	0x08
#define VUI_SAR_H	0x0c
#define VUI_VIDEO_FORMAT 0x1c
#define VUI_FULL_RANGE	0x20
#define VUI_PRIMARIES	0x28
#define VUI_TRANSFER	0x2c
#define VUI_MATRIX	0x30
#define VUI_TIMING	0x34
#define VUI_TICK	0x38
#define VUI_SCALE	0x3c
#define AVC_MAX_DEC_FB	0x10c
#define VUI_LEN_AVC	0x110
#define VUI_LEN_HEVC	0x170
#define VUI_USED_HEVC	0x164	/* the bytes of the H.265 area the VUI fields fill */

static inline void vui_put(struct enc_cfg *c, u32 at, u32 v)
{
	*(u32 *)&c->vui[at] = v;
}

static inline u32 vui_get(const struct enc_cfg *c, u32 at)
{
	return *(const u32 *)&c->vui[at];
}

#endif
