/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * Part "vencparam": the encoder's settings and every rule between an MHAL parameter id and them. Pure functions,
 * no hardware. Spec: mhal-vcodec.md §7.2–§7.8, §7.12.
 */
#ifndef CODEC_VENC_CFG_H
#define CODEC_VENC_CFG_H

#include "codec.h"

#define ENC_GOP_MAX	8

struct enc_gop_pic {			/* one picture of a custom GOP */
	s32 type, poc_offset, qp, ref_l0, ref_l1, temporal_id, use_multi_ref;
};

struct enc_cfg {
	/* stream */
	u32 codec;			/* enum codec_std */
	u32 width, height, pix_fmt;	/* pix_fmt: 0 NV12, 1 NV21, 2 YUYV, 3 YVYU; width / height: the encoded window */
	u32 src_w, src_h;		/* the source picture of RESOLUTION; CROP's window lies inside it */
	u32 bs_vpu, bs_size;		/* the bitstream buffer as the firmware sees it */
	u32 fps_info;			/* the firmware's frame-rate word */
	u32 fps_int;			/* the rate as a whole number of frames per second (0x1c8) */
	u32 profile, level, tier, bit_depth, still_picture;
	u32 conf_win[4];		/* top, bottom, left, right */
	u32 crop_x, crop_y;		/* CROP's corner in the source; its size is width / height */
	u32 lossless, const_intra, monochrome, strong_intra_smooth, weight_pred;
	u32 cbcr_interleave, nv21, packed_fmt;
	u32 frame_endian, source_endian;
	u32 ring_input, ring_mode;	/* 0x80030015: ring input and its sub-mode 1 … 3 */

	/* GOP and references */
	u32 gop_preset, intra_period, refresh_type, forced_idr_header;
	u32 gop_pics;
	struct enc_gop_pic gop[ENC_GOP_MAX];
	u32 ref_mode;			/* 0 IPPP, 1 TSVC-2, 2 TSVC-3, 3 LTR (REF id) */
	u32 ref_base, ref_enhance, ref_pred, long_term;

	/* rate control */
	u32 rc_on, rc_mode, rc_submode;	/* rc_submode: GetParam's mode code (§7.8) */
	u32 bitrate, vbv_size;
	s32 intra_qp, initial_qp;
	s32 qp_min_i, qp_max_i, qp_min_p, qp_max_p, qp_min_b, qp_max_b;
	u32 cu_rc, mb_rc, hvs_qp, hvs_scale, hvs_max_delta;
	u32 bit_alloc, fixed_ratio[ENC_GOP_MAX];

	/* rate control, SigmaStar's own (RC advanced §7.5, AVBR, the 0x3c-byte parameter area of §7.8) */
	u32 change_pos, min_still_percent, motion_sensitivity, avbr_motion_resp;
	s32 ip_qp_delta; u32 max_i_size, max_p_size, max_ip_prop;	/* RC advanced [5], [8]…[10] */
	u32 avbr_still_comp, avbr_md_down_ratio, gradient_level;
	u32 reencode, reencode_w0, reencode_w1;	/* 0x8003000c */
	u32 smart_still, smart_frames;		/* 0x8003001b */

	/* motion search */
	u32 s2fme_off, rdo_skip;

	/* slices */
	u32 indep_slice_mode, indep_slice_arg, dep_slice_mode, dep_slice_arg;
	u32 avc_slice_mode, avc_slice_arg;
	u32 split_rows, split_ll;	/* I_SPLIT_CTL: the rows asked, the low-latency byte; the slices: avc_ / indep_slice_* */

	/* intra refresh */
	u32 refresh_mode, refresh_arg, mb_refresh_mode, mb_refresh_arg;

	/* ROI and maps */
	u32 roi_on;
	u32 roi_used;			/* set by any ROI id, never cleared */
	struct { u32 on; s32 qp; u32 x, y, w, h; } roi[16];
	u32 bg_src_fps, bg_dst_fps;	/* ROI mode 2: the background's source and lower target frame rate */
	u32 map_vpu, map_on;			/* 0x80030018 custom map */
	u32 lambda_on, lambda_vpu, md_on, scaling_list_on, scaling_list_vpu, lambda_scaling;
	s32 pu_delta[4], pu_intra_delta[4][3], cu_delta[3][3];	/* customMD rates: PU 4 / 8 / 16 / 32, CU 8 / 16 / 32 */
	u32 bg_detect, bg_thr_diff, bg_thr_mean; s32 bg_lambda_qp, bg_delta_qp;
	u32 coef_clear_off;

	/* coding tools */
	u32 cu_size_mode, tmvp, wpp, max_merge, skip_intra_trans, sao, intra_nxn, transform_8x8, recommend;
	u32 entropy;				/* 0 CAVLC, 1 CABAC */
	u32 dblk_off, lf_cross_slice; s32 dblk_alpha, dblk_beta;	/* H.264: alpha / beta; H.265: tc / beta */
	s32 cb_qp_offset, cr_qp_offset;
	u32 nr_on[3], nr_intra_w[3], nr_inter_w[3], nr_est, nr_sigma[3];	/* Y, Cb, Cr */

	/* timing and VUI / SEI */
	u32 units_in_tick, time_scale, ticks_poc_diff;
	u32 vui_on;
	u8  vui[0x170];				/* the VUI bytes as the firmware reads them (§7.6) */
	u32 vui_len;
	u8  sei[0xe0];				/* the SEI buffer as the firmware reads it (§7.7) */

	/* pending change: the firmware's change bits, set by enc_cfg_set, cleared by venc (enc_cfg_sent) */
	u32 change;
};

/* the effects of one SetParam that venc applies on the instance (enc_cfg_set's *fx) */
#define ENC_FX_RESTART_GOP	0x01	/* zero the frame count since the last I picture (§7.2) */
#define ENC_FX_VUI_WRITE	0x02	/* write cfg->vui into "ven_inst_<idx>" and flush it */
#define ENC_FX_SEI_WRITE	0x04	/* the same for the SEI area */
#define ENC_FX_RATE_CHECK	0x08	/* the OTP rate check (codec_rate_ok) decides the return code */
#define ENC_FX_INST_BUF		0x10	/* venc takes "ven_inst_<idx>" now when it has none (§7.12) */
#define ENC_FX_USER_DATA	0x20	/* p is a user-data entry for venc's queue (≤ 4 × ≤ 1024 B) */

/* the change bits: what ENC_SET_PARAM sends again (§7.2) */
#define ENC_CH_GOP		0x002
#define ENC_CH_FPS		0x004
#define ENC_CH_RC_ADV		0x010
#define ENC_CH_VUI		0x020
#define ENC_CH_FPS_INT		0x080
#define ENC_CH_VBV		0x200
#define ENC_CH_QP		0x400
#define ENC_CH_RC_MODE		0x716

void enc_cfg_defaults(struct enc_cfg *c, u32 codec);		/* CreateInstance: the settings, the VUI and the SEI (§7.2) */
/*
 * One per-codec id (§7.3–§7.7). state is the instance state (1 … 6). An id refused after a part of its change keeps
 * that part in cfg; *fx names what venc must apply.
 * Returns the MHAL return code.
 */
int  enc_cfg_set(struct enc_cfg *c, u32 id, const void *p, u32 state, u32 *fx);
int  enc_cfg_get(const struct enc_cfg *c, u32 id, void *p);
/*
 * STREAM_ON: the check before the firmware opens the instance. Returns the firmware layer's code (0, 3 a bad parameter,
 * 4 a bad custom GOP, 19 an unsupported coding standard), which venc turns into the MHAL code. It also settles two
 * things in cfg: a refresh it cannot honour is switched off, and I_SPLIT's slices follow the size.
 */
int  enc_cfg_check(struct enc_cfg *c, const struct codec_limits *l);
void enc_cfg_sent(struct enc_cfg *c);				/* ENC_SET_PARA_CHANGE accepted: change = 0 */
u32  enc_vui_write(const struct enc_cfg *c, void *dst, u32 room);
u32  enc_sei_write(const struct enc_cfg *c, u32 type, void *area, u32 *at);
bool enc_cfg_is_common(u32 id);					/* 0x8003_00xx: venc's */

#endif
