// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Part "vencparam": the settings a new encoder instance starts with, the VUI and SEI blocks as the firmware reads
 * them, and the small rules around the pending change. Spec: mhal-vcodec.md §7.2, §7.6, §7.7, §7.12.
 */
#include <linux/bug.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include "vp_priv.h"

/* a VUI default: its place in the block and its value */
struct vui_seed {
	u16 at;
	u32 val;
};

static const struct vui_seed vui_avc[] = {
	{ VUI_AR_IDC, 1 }, { VUI_SAR_W, 1 }, { VUI_SAR_H, 1 }, { VUI_VIDEO_FORMAT, 5 }, { VUI_FULL_RANGE, 1 },
	{ VUI_PRIMARIES, 1 }, { VUI_TRANSFER, 1 }, { VUI_MATRIX, 1 }, { VUI_TIMING, 1 },
	{ 0x54, 2 }, { 0x58, 0x5b8c }, { 0x68, 0xb70 }, { 0x88, 23 }, { 0x8c, 23 }, { 0x90, 23 }, { 0x94, 24 },
	{ 0x100, 6 }, { 0x104, 7 }, { AVC_MAX_DEC_FB, 1 },
};

static const struct vui_seed vui_hevc[] = {
	{ VUI_VIDEO_FORMAT, 5 }, { VUI_FULL_RANGE, 1 }, { VUI_PRIMARIES, 1 }, { VUI_TRANSFER, 1 }, { VUI_MATRIX, 1 },
	{ VUI_TIMING, 1 }, { 0x74, 23 }, { 0x7c, 23 }, { 0x80, 0x40 }, { 0x84, 0x40 }, { 0x8c, 23 }, { 0x90, 23 },
	{ 0x94, 23 }, { 0x98, 0x01010101 }, { 0x9c, 0x01010101 }, { 0xb4, 1 }, { 0xb8, 1 }, { 0xbc, 1 }, { 0xc0, 1 },
	{ 0xc4, 0x3d09 }, { 0xc8, 0x7a12 }, { 0xd4, 0x5eec }, { 0xd8, 0x2f76 }, { 0xf4, 0x3d09 }, { 0xf8, 0x7a12 },
	{ 0x104, 0x100 }, { 0x14c, 0x01010100 }, { 0x15c, 7 }, { 0x160, 6 },
};

static void seed_vui(struct enc_cfg *c)
{
	const struct vui_seed *s = c->codec == CODEC_HEVC ? vui_hevc : vui_avc;
	size_t n = c->codec == CODEC_HEVC ? ARRAY_SIZE(vui_hevc) : ARRAY_SIZE(vui_avc);

	memset(c->vui, 0, sizeof(c->vui));
	while (n--) {
		vui_put(c, s->at, s->val);
		s++;
	}
	c->vui_len = c->codec == CODEC_HEVC ? VUI_LEN_HEVC : VUI_LEN_AVC;
	c->vui_on = 1;
}

void enc_cfg_defaults(struct enc_cfg *c, u32 codec)
{
	int i;

	memset(c, 0, sizeof(*c));
	c->codec = codec ? CODEC_HEVC : CODEC_AVC;
	c->width = 352;
	c->height = 288;
	c->profile = codec ? 1 : 2;
	c->bit_depth = 8;
	c->vbv_size = 1000;
	c->intra_period = 30;
	c->gop_pics = 1;	/* a custom GOP of one P picture, a step after the last, on one reference */
	c->gop[0] = (struct enc_gop_pic){ .type = 1, .poc_offset = 1, .qp = 32, .use_multi_ref = 1 };
	c->refresh_type = 2;
	c->intra_qp = 32;
	c->forced_idr_header = 32;
	c->initial_qp = 63;
	c->rc_submode = RC_FIXQP;
	c->cu_size_mode = 7;
	c->tmvp = 1;
	c->max_merge = 2;
	c->lf_cross_slice = 1;
	c->skip_intra_trans = 1;
	c->sao = 1;
	c->intra_nxn = 1;
	c->transform_8x8 = 1;
	c->entropy = 1;
	c->strong_intra_smooth = 1;
	c->lambda_scaling = 1;
	c->cu_rc = 1;
	c->mb_rc = 1;
	c->hvs_qp = 1;
	c->hvs_scale = 2;
	c->hvs_max_delta = 10;
	c->mb_refresh_arg = 1;
	c->roi_on = 1;
	c->md_on = codec ? 1 : 0;
	for (i = 0; i < ENC_GOP_MAX; i++)
		c->fixed_ratio[i] = 1;
	for (i = 0; i < 3; i++) {
		c->nr_intra_w[i] = 7;
		c->nr_inter_w[i] = 4;
		c->cu_delta[2][i] = 1;
	}
	c->nr_est = 1;
	c->bg_thr_diff = 8;
	c->bg_thr_mean = 1;
	c->bg_lambda_qp = 32;
	c->bg_delta_qp = 3;
	c->qp_min_i = c->qp_min_p = c->qp_min_b = QP_LO;
	c->qp_max_i = c->qp_max_p = c->qp_max_b = QP_HI;
	c->change_pos = 80;
	c->min_still_percent = 25;
	c->motion_sensitivity = 100;
	c->avbr_motion_resp = 5;
	seed_vui(c);
}

void enc_cfg_sent(struct enc_cfg *c)
{
	c->change = 0;
}

bool enc_cfg_is_common(u32 id)
{
	return (id & 0xffff0000) == 0x80030000;
}

u32 enc_vui_write(const struct enc_cfg *c, void *dst, u32 room)
{
	u32 n = min(c->vui_len, room);

	memcpy(dst, c->vui, n);
	/* the firmware is given all 0x170 bytes of an H.265 area; past the fields, the stock area carries the start of
	 * the SEI block (its copy runs into it), and so does ours */
	if (c->codec == CODEC_HEVC && n > VUI_USED_HEVC)
		memcpy((u8 *)dst + VUI_USED_HEVC, c->sei, n - VUI_USED_HEVC);
	return n;
}

/* the part of the SEI area a payload type owns, buffering period (0) or picture timing (1); its length */
u32 enc_sei_write(const struct enc_cfg *c, u32 type, void *area, u32 *at)
{
	static const struct { u8 at, len; } part[2][2] = {
		{ { 0x04, 0x24 }, { 0x28, 0x10 } },	/* H.264 */
		{ { 0x04, 0x98 }, { 0x9c, 0x3c } },	/* H.265 */
	};

	if (type > 1)
		return 0;
	*at = part[c->codec == CODEC_HEVC][type].at;
	memcpy((u8 *)area + *at, c->sei + *at, part[c->codec == CODEC_HEVC][type].len);
	return part[c->codec == CODEC_HEVC][type].len;
}
