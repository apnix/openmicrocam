/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/* Wave5 encoder sequence setup and streaming parameter changes. */
#include "enc_priv.h"

static u32 pair(u32 lo, u32 hi)
{
	return bits(lo, 16, 0) | bits(hi, 16, 16);
}

static u32 four_bytes(const u32 *v)
{
	return bits(v[0], 8, 0) | bits(v[1], 8, 8) |
	       bits(v[2], 8, 16) | bits(v[3], 8, 24);
}

static u32 sequence_profile(const struct enc_cfg *c)
{
	u32 val = bits(c->profile, 3, 0) | bits(c->level, 9, 3) |
		  bits(c->bit_depth, 4, 14) | bits(c->long_term, 1, 21) |
		  bits(c->scaling_list_on, 1, 22);

	if (hevc(c))
		val |= bits(c->tier, 1, 12) | bits(c->tmvp, 1, 23) |
		       bits(c->sao, 1, 24) | bits(c->skip_intra_trans, 1, 25) |
		       bits(c->strong_intra_smooth, 1, 27) | bits(c->still_picture, 1, 30);
	return val;
}

static u32 sequence_tools(const struct enc_cfg *c)
{
	u32 val = bits(c->lossless, 1, 0) | bits(c->const_intra, 1, 1) |
		  bits(c->lf_cross_slice, 1, 2) | bits(c->wpp, 1, 4) |
		  bits(c->dblk_off, 1, 5) | bits(c->dblk_beta, 4, 6) |
		  bits(c->dblk_alpha, 4, 10) | bits(c->cb_qp_offset, 5, 14) |
		  bits(c->cr_qp_offset, 5, 19);

	return val | bits(c->weight_pred, 1, 3) | bits(c->transform_8x8, 1, 29) | bits(c->entropy, 1, 30);
}

static u32 sequence_gop(const struct enc_cfg *c, bool init)
{
	return bits(c->intra_qp, 6, 3) | bits(c->forced_idr_header, 7, 9) |
	       bits(c->intra_period, 16, 16) | (init ? bits(c->refresh_type, 3, 0) : 0);
}

static u32 sequence_rdo(const struct enc_cfg *c)
{
	return bits(c->recommend, 2, 0) | bits(c->rdo_skip, 1, 2) |
	       bits(c->lambda_scaling, 1, 3) | bits(c->coef_clear_off, 1, 4) |
	       bits(c->cu_size_mode, 3, 5) | bits(c->intra_nxn, 1, 8) |
	       bits(c->max_merge, 3, 18) | bits(c->md_on, 1, 20) |
	       bits(c->lambda_on, 1, 21) | bits(c->monochrome, 1, 22) |
	       (hevc(c) ? 1u << 20 : 0);
}

static u32 sequence_refresh(const struct enc_cfg *c)
{
	return hevc(c) ? pair(c->refresh_mode, c->refresh_arg) :
			 pair(c->mb_refresh_mode, c->mb_refresh_arg);
}

static u32 sequence_slice(const struct enc_cfg *c)
{
	return hevc(c) ? pair(c->indep_slice_mode, c->indep_slice_arg) :
			 pair(c->avc_slice_mode, c->avc_slice_arg);
}

static void rate_limits(const struct enc_cfg *c)
{
	w5_wr(0x15c, bits(c->qp_min_i, 6, 0) | bits(c->qp_max_i, 6, 6) |
		      bits(c->hvs_max_delta, 6, 12) | bits(c->motion_sensitivity, 8, 18) |
		      bits(c->avbr_motion_resp, 6, 26));
	w5_wr(0x168, bits(c->qp_min_p, 6, 0) | bits(c->qp_max_p, 6, 6) |
		      bits(c->qp_min_b, 6, 12) | bits(c->qp_max_b, 6, 18) |
		      bits(c->avbr_md_down_ratio, 4, 24) | bits(c->avbr_still_comp, 4, 28));
}

static u32 rate_control(const struct enc_cfg *c)
{
	return bits(c->rc_on, 1, 0) | bits(hevc(c) ? c->cu_rc : c->mb_rc, 1, 1) |
	       bits(c->hvs_qp, 1, 2) | bits(c->hvs_scale, 4, 4) |
	       bits(c->bit_alloc, 1, 8) | bits(c->rc_submode, 4, 9) |
	       bits(c->roi_on, 1, 13) | bits(c->initial_qp, 6, 14) |
	       bits(c->vbv_size / 10, 12, 20);
}

static void rate_advanced(const struct enc_cfg *c)
{
	w5_wr(0x180, c->reencode_w0);
	w5_wr(0x1b8, c->reencode_w1);
	w5_wr(0x1bc, c->max_i_size);
	w5_wr(0x1c0, c->max_p_size);
	w5_wr(0x16c, bits(c->ip_qp_delta, 8, 0) | bits(c->change_pos, 7, 8) |
		      bits(c->max_ip_prop, 8, 15) | bits(c->min_still_percent, 7, 23) |
		      bits(c->gradient_level, 2, 30));
}

static void fixed_ratio(const struct enc_cfg *c)
{
	w5_wr(0x160, four_bytes(&c->fixed_ratio[0]));
	w5_wr(0x164, four_bytes(&c->fixed_ratio[4]));
}

static u32 background(const struct enc_cfg *c)
{
	return bits(c->bg_detect, 1, 0) | bits(c->bg_thr_diff, 9, 1) |
	       bits(c->bg_thr_mean, 8, 10) | bits(c->bg_lambda_qp, 6, 18) |
	       bits(c->bg_delta_qp, 5, 24) | bits(c->s2fme_off, 1, 29);
}

static void custom_gop(const struct enc_cfg *c)
{
	unsigned int n;

	w5_wr(0x11c, c->gop_pics);
	for (n = 0; n < ENC_GOP_MAX; n++) {
		const struct enc_gop_pic *p = &c->gop[n];
		u32 val = 0;

		if (n < c->gop_pics)
			val = bits(p->type, 2, 0) | bits(p->poc_offset, 4, 2) |
			      bits(p->qp, 6, 6) | bits(p->use_multi_ref, 2, 12) |
			      bits(p->ref_l0, 5, 14) | bits(p->ref_l1, 5, 19) |
			      bits(p->temporal_id, 3, 24);
		w5_wr(0x120 + 4 * n, val);
	}
}

static void hevc_tools(const struct enc_cfg *c)
{
	unsigned int n;
	u32 control = bits(c->nr_est, 1, 3);
	u32 weights = 0;

	for (n = 0; n < 3; n++) {
		control |= bits(c->nr_on[n], 1, n) | bits(c->nr_sigma[n], 8, 4 + 8 * n);
		weights |= bits(c->nr_intra_w[n], 5, 5 * n) |
			   bits(c->nr_inter_w[n], 5, 15 + 5 * n);
		w5_wr(0x194 + 4 * n, bits(c->cu_delta[n][0], 8, 0) |
				      bits(c->cu_delta[n][1], 8, 8) |
				      bits(c->cu_delta[n][2], 8, 16));
	}
	for (n = 0; n < 4; n++)
		w5_wr(0x184 + 4 * n, bits(c->pu_delta[n], 8, 0) |
				      bits(c->pu_intra_delta[n][0], 8, 8) |
				      bits(c->pu_intra_delta[n][1], 8, 16) |
				      bits(c->pu_intra_delta[n][2], 8, 24));
	w5_wr(0x144, pair(c->dep_slice_mode, c->dep_slice_arg));
	w5_wr(0x1a0, control);
	w5_wr(0x1a4, weights);
}

/* the sequence by subject: the picture, the coding tools, the GOP, the rate, the timing, the tables in memory */
static void common_sequence(const struct enc_cfg *c)
{
	w5_wr(0x11c, pair(c->width, c->height));
	w5_wr(0x134, pair(c->conf_win[0], c->conf_win[1]));
	w5_wr(0x138, pair(c->conf_win[2], c->conf_win[3]));
	w5_wr(0x124, sequence_profile(c));

	w5_wr(0x128, sequence_tools(c));
	w5_wr(0x12c, 0);
	w5_wr(0x13c, sequence_rdo(c));
	w5_wr(0x140, sequence_slice(c));
	w5_wr(0x148, sequence_refresh(c));
	w5_wr(0x1a8, background(c));

	w5_wr(0x120, c->gop_preset);
	w5_wr(0x130, sequence_gop(c, true));

	w5_wr(0x150, c->fps_info);
	w5_wr(0x1c8, c->fps_int);
	w5_wr(0x154, c->bitrate);
	w5_wr(0x158, rate_control(c));
	rate_limits(c);
	fixed_ratio(c);
	rate_advanced(c);

	w5_wr(0x170, 0);
	w5_wr(0x174, c->units_in_tick);
	w5_wr(0x178, c->time_scale);
	w5_wr(0x17c, c->ticks_poc_diff);

	w5_wr(0x1ac, c->lambda_vpu);
	w5_wr(0x1b0, c->scaling_list_vpu);
	if (hevc(c)) {
		w5_wr(0x1c4, pair(0x20, 0x10));
		hevc_tools(c);
	} else {	/* no VUI buffer at the start; in HEVC these two words carry PU deltas */
		w5_wr(0x188, 0);
		w5_wr(0x18c, 0);
	}
}

int w5enc_init_seq(struct w5enc_state *e, const struct enc_cfg *c)
{
	int ret = W5_OK;

	if (c->gop_pics > ENC_GOP_MAX)
		return W5_BAD_PARAM;
	w5_op_begin(enc_instance(e));
	/* the custom GOP goes first; only a firmware that stays busy on it stops the sequence, a refusal does not */
	if (!c->gop_preset) {
		custom_gop(c);
		if (w5_op_issue(ENC_SET_PARAM, 1, NULL) == W5_TIMEOUT)
			ret = W5_TIMEOUT;
	}
	if (!ret) {
		common_sequence(c);
		ret = w5_op_issue(ENC_SET_PARAM, 0, NULL);
	}
	w5_op_end();
	return ret;
}

int w5enc_change(struct w5enc_state *e, const struct enc_cfg *c, u64 vui_vpu)
{
	u32 mask = c->change;
	int ret;

	w5_op_begin(enc_instance(e));
	if (mask & 0x8)
		w5_wr(0x124, c->profile);
	if (mask & 0x1)
		w5_wr(0x128, sequence_tools(c));
	if (mask & 0x1000)
		w5_wr(0x13c, sequence_rdo(c));
	if (mask & 0x2000)
		w5_wr(0x140, sequence_slice(c));
	if (mask & 0x40)
		w5_wr(0x148, sequence_refresh(c));
	if (mask & 0x4000)
		w5_wr(0x1a8, background(c));
	if (mask & ENC_CH_GOP)
		w5_wr(0x130, sequence_gop(c, false));
	if (mask & ENC_CH_FPS)
		w5_wr(0x150, c->fps_info);
	if (mask & ENC_CH_FPS_INT)
		w5_wr(0x1c8, c->fps_int);
	if (mask & 0x100)
		w5_wr(0x154, c->bitrate);
	if (mask & ENC_CH_VBV)
		w5_wr(0x158, rate_control(c));
	if (mask & ENC_CH_QP)
		rate_limits(c);
	if (mask & 0x800)
		fixed_ratio(c);
	if (mask & ENC_CH_RC_ADV)
		rate_advanced(c);
	/* the VUI buffer is named only with its change */
	w5_wr(0x188, mask & ENC_CH_VUI ? (u32)vui_vpu : 0);
	w5_wr(0x18c, mask & ENC_CH_VUI ? c->vui_len : 0);
	w5_wr(0x118, mask);
	ret = enc_issue(e, ENC_SET_PARAM, 0x10);
	w5_op_end();
	return ret;
}
