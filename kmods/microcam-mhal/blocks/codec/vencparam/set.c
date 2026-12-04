// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Part "vencparam": each per-codec MHAL parameter id turned into the encoder's settings, and back (§7.3–§7.7).
 * A parameter is {u32 size, u32 version, words...}. A refused value leaves the settings as they were, unless the
 * vendor's order of checks and stores leaves a part of them changed.
 */
#include <linux/bug.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <mhal/params.h>
#include "vp_priv.h"

/* the ids by what they set; an H.264 id and its H.265 twin are one kind */
enum kind {
	K_NONE, K_RES, K_CROP, K_REF, K_VUI, K_DBLK, K_ENTROPY, K_TRANS, K_IGNORED, K_SPLIT, K_PROFILE, K_ROI, K_RC,
	K_RC_ADV, K_USER, K_SEI,
};

static const u8 avc_kinds[16] = {
	K_RES, K_CROP, K_REF, K_VUI, K_DBLK, K_ENTROPY, K_TRANS, K_IGNORED, K_IGNORED, K_SPLIT, K_PROFILE, K_ROI,
	K_RC, K_RC_ADV, K_USER, K_SEI,
};

static const u8 hevc_kinds[15] = {
	K_RES, K_CROP, K_REF, K_VUI, K_DBLK, K_TRANS, K_IGNORED, K_IGNORED, K_SPLIT, K_ROI, K_RC, K_RC_ADV, K_USER,
	K_NONE, K_SEI,
};

static enum kind kind_of(u32 id, bool *hevc)
{
	u32 n = id & 0xffff;

	*hevc = (id & 0xffff0000) == 0x80010000;
	if ((id & 0xffff0000) == 0x80000000 && n < ARRAY_SIZE(avc_kinds))
		return avc_kinds[n];
	if (*hevc && n < ARRAY_SIZE(hevc_kinds))
		return hevc_kinds[n];
	return K_NONE;
}

/* the size and version each kind's parameter must carry; 0: not checked */
static bool header_ok(enum kind k, bool hevc, const u32 *w, bool get)
{
	static const struct { u16 size, ver; } want[] = {
		[K_RES] = { 0x14, 1 }, [K_CROP] = { 0x1c, 1 }, [K_REF] = { 0x18, 1 }, [K_DBLK] = { 0x14, 1 },
		[K_ENTROPY] = { 0x10, 1 }, [K_SPLIT] = { 0x14, 2 }, [K_PROFILE] = { 0xc, 1 },
		[K_ROI] = { 0x28, 2 }, [K_RC] = { 0xb0, 2 }, [K_RC_ADV] = { 0x34, 1 }, [K_USER] = { 0x10, 1 },
	};
	u32 size, ver;

	if (k == K_VUI) {
		if (!get)
			return true;
		size = hevc ? 0x120 : 0x70;
		ver = hevc ? 1 : 2;
	} else if (k == K_TRANS) {
		size = hevc ? 0x1c : 0x14;
		ver = 1;
	} else if (k == K_SEI) {
		size = hevc ? 0x60 : 0x2c;
		ver = 1;
	} else if (k < ARRAY_SIZE(want) && want[k].size) {
		size = want[k].size;
		ver = want[k].ver;
	} else {
		return true;
	}
	return w[0] == size && w[1] == ver;
}

static u32 pad_to(u32 v, u32 a)
{
	return (v + a - 1) / a * a - v;
}

static void mark(struct enc_cfg *c, u32 state, u32 bits)
{
	if (state > 4)
		c->change |= bits;
}

/* the macroblock (H.264, 16) or CTU (H.265, 64) columns and rows of the encoded window */
static u32 blk_cols(const struct enc_cfg *c)
{
	return c->codec == CODEC_HEVC ? (c->width + 63) / 64 : (c->width + 15) / 16;
}

static u32 blk_rows(const struct enc_cfg *c)
{
	return c->codec == CODEC_HEVC ? (c->height + 63) / 64 : (c->height + 15) / 16;
}

/* the conformance window: the window padded to 16 (H.264) or 8 (H.265) at the bottom and right */
static void set_padding(struct enc_cfg *c)
{
	u32 a = c->codec == CODEC_HEVC ? 8 : 16;

	c->conf_win[0] = 0;
	c->conf_win[1] = pad_to(c->height, a);
	c->conf_win[2] = 0;
	c->conf_win[3] = pad_to(c->width, a);
}

/* a new source size, or no crop window yet, makes the source the window; else the crop window stays */
static int set_resolution(struct enc_cfg *c, const u32 *w)
{
	const struct codec_limits *l = codec_limits();
	u32 width = w[2], height = w[3], fmt = w[4];

	if (width > l->max_w[CODEC_ENC] || width * height > l->max_area || width % 8 || height % 2)
		return MHAL_BAD_ARG;
	if (width != c->src_w || height != c->src_h || !(c->crop_x | c->crop_y | c->width | c->height)) {
		c->crop_x = 0;
		c->crop_y = 0;
		c->width = width;
		c->height = height;
	}
	c->src_w = width;
	c->src_h = height;
	c->pix_fmt = fmt;
	c->cbcr_interleave = fmt <= 1;
	c->nv21 = fmt == 1;
	c->packed_fmt = fmt == 2 || fmt == 3 ? fmt - 1 : 0;
	set_padding(c);
	return MHAL_OK;
}

static int set_crop(struct enc_cfg *c, const u32 *w)
{
	u32 x = w[3], y = w[4], cw = w[5], ch = w[6];

	if (cw > c->src_w || ch > c->src_h || x + cw > c->src_w || y + ch > c->src_h || (x | y) % 16)
		return MHAL_BAD_ARG;
	c->width = cw;
	c->height = ch;
	c->crop_x = x;
	c->crop_y = y;
	set_padding(c);
	return MHAL_OK;
}

/* the custom GOP of a reference mode: one P picture, or TSVC's temporal layers where picture n refers back */
static void gop_tsvc(struct enc_cfg *c, u32 pics)
{
	u32 n;

	c->gop_preset = 0;
	c->gop_pics = pics;
	for (n = 1; n < pics; n++) {
		c->gop[n].type = 1;
		c->gop[n].poc_offset = n + 1;
		c->gop[n].use_multi_ref = 1;
	}
	if (pics == 4)
		c->gop[2].ref_l0 = 2;
}

static int set_ref(struct enc_cfg *c, const u32 *w, u32 state, u32 *fx)
{
	u32 base = w[2], enh = w[3], pred = w[4] & 0xff, mode;

	if (!enh)
		mode = REF_IPPP;
	else if (pred == 1 && enh == 1)
		mode = REF_TSVC2;
	else if (pred == 1 && enh == 3 && base == 1)
		mode = REF_TSVC3;
	else
		mode = REF_LTR;
	if (state >= 2 && mode != c->ref_mode)
		return MHAL_BUSY;
	if ((mode == REF_TSVC2 || mode == REF_TSVC3) && c->refresh_mode) {
		pr_warn("[vencparam] no intra refresh with temporal layers\n");
		c->refresh_mode = c->refresh_arg = 0;
		c->mb_refresh_mode = c->mb_refresh_arg = 0;
		mark(c, state, ENC_CH_REFRESH);
		*fx |= ENC_FX_RESTART_GOP;
	}
	c->ref_mode = mode;
	c->ref_base = base;
	c->ref_enhance = enh;
	c->ref_pred = pred;
	c->long_term = mode == REF_LTR;
	gop_tsvc(c, mode == REF_TSVC2 ? 2 : mode == REF_TSVC3 ? 4 : 1);
	return MHAL_OK;
}

/* a coding-tool change: the firmware's change bit, and the GOP starts again with an I picture */
static int tools_changed(struct enc_cfg *c, u32 state, u32 bits, u32 *fx)
{
	mark(c, state, bits);
	*fx |= ENC_FX_RESTART_GOP;
	return MHAL_OK;
}

/* H.265 keeps the filter's idc as two flags: 0 on and across slices, 1 off, 2 on inside slices */
static s32 hevc_dblk_idc(const struct enc_cfg *c)
{
	if (!c->dblk_off)
		return c->lf_cross_slice == 1 ? 0 : c->lf_cross_slice == 0 ? 2 : -1;
	return c->dblk_off == 1 && !c->lf_cross_slice ? 1 : -1;
}

/* the deblocking filter: idc, then alpha (H.265: tc) and beta, each offset in [-6, 6] */
static int set_dblk(struct enc_cfg *c, const u32 *w, bool hevc, u32 state, u32 *fx)
{
	s32 idc = w[2], alpha = w[3], beta = w[4];

	if ((u32)idc > 2 || alpha < -6 || alpha > 6 || beta < -6 || beta > 6) {
		pr_warn("[vencparam] deblocking %d %d %d out of range\n", idc, alpha, beta);
		return MHAL_OK;
	}
	if ((hevc ? hevc_dblk_idc(c) : (s32)c->dblk_off) == idc && c->dblk_alpha == alpha && c->dblk_beta == beta)
		return MHAL_OK;
	c->dblk_off = idc == 1;
	c->lf_cross_slice = hevc ? idc == 0 : 1;
	c->dblk_alpha = alpha;
	c->dblk_beta = beta;
	return tools_changed(c, state, ENC_CH_PROFILE, fx);
}

/* H.264's entropy coding: one mode for I and P, CABAC not on Baseline */
static int set_entropy(struct enc_cfg *c, const u32 *w, u32 state, u32 *fx)
{
	u32 mode = w[2];

	if (mode != w[3]) {
		pr_warn("[vencparam] entropy mode I %u differs from P %u\n", mode, w[3]);
		return MHAL_OK;
	}
	if (c->profile == 0) {
		if (mode) {
			pr_warn("[vencparam] CABAC refused for Baseline\n");
			return MHAL_OK;
		}
		c->entropy = 0;
		*fx |= ENC_FX_RESTART_GOP;
		return MHAL_OK;
	}
	if (mode == c->entropy)
		return MHAL_OK;
	c->entropy = mode;
	return tools_changed(c, state, ENC_CH_PROFILE, fx);
}

/* the chroma QP offsets in [-12, 12]: H.264 one for both, H.265 Cb and Cr apart */
static int set_trans(struct enc_cfg *c, const u32 *w, bool hevc, u32 state, u32 *fx)
{
	s32 cb = hevc ? w[5] : w[4], cr = hevc ? w[6] : w[4];

	if (cb < -12 || cb > 12 || cr < -12 || cr > 12) {
		pr_err("[vencparam] chroma QP offset %d / %d out of [-12, 12]\n", cb, cr);
		return MHAL_OK;
	}
	c->cb_qp_offset = cb;
	c->cr_qp_offset = cr;
	return tools_changed(c, state, ENC_CH_PROFILE, fx);
}

/* I_SPLIT_CTL: slices of whole macroblock rows (H.264) or CTU rows of two such rows each (H.265) */
static int set_split(struct enc_cfg *c, const u32 *w, bool hevc, u32 state)
{
	u32 rows = w[3], units = hevc ? (rows + 1) / 2 : rows, on = w[2] & 0xff, arg;
	u32 *mode = hevc ? &c->indep_slice_mode : &c->avc_slice_mode;
	u32 *marg = hevc ? &c->indep_slice_arg : &c->avc_slice_arg;

	if (on && units > blk_rows(c)) {
		pr_err("[vencparam] split rows %u over %u rows\n", rows, blk_rows(c));
		c->split_rows = 0;
		return MHAL_BAD_ARG;
	}
	c->split_rows = rows;
	if (!header_ok(K_SPLIT, hevc, w, false))
		return MHAL_BAD_ARG;
	arg = units * blk_cols(c);
	if (!arg)		/* no rows asked: no split */
		on = 0;
	if (*mode != on || *marg != arg) {
		*mode = on;
		*marg = arg;
		c->split_ll = w[4] & 0xff;
		mark(c, state, ENC_CH_SLICE);
	}
	if (c->split_ll && (c->reencode_w0 || c->reencode_w1)) {
		pr_warn("[vencparam] low-latency slices end the re-encode\n");
		c->reencode_w0 = 0;
		c->reencode_w1 = 0;
		mark(c, state, ENC_CH_RC_ADV);
	}
	return MHAL_OK;
}

/* H.264's profile (66 Baseline, 77 Main, any other High) and the coding tools it brings */
static int set_profile(struct enc_cfg *c, const u32 *w, u32 state, u32 *fx)
{
	u32 p = w[2] == 66 ? 0 : w[2] == 77 ? 1 : 2, entropy = p != 0, t8 = p == 2;

	if (p == c->profile)
		return MHAL_OK;
	c->profile = p;
	if (c->entropy != entropy || c->transform_8x8 != t8) {
		c->entropy = entropy;
		c->transform_8x8 = t8;
		mark(c, state, ENC_CH_PROFILE);
	}
	return tools_changed(c, state, ENC_CH_ENTROPY, fx);
}

static u32 roi_mask(const struct enc_cfg *c)
{
	u32 i, m = 0;

	for (i = 0; i < ARRAY_SIZE(c->roi); i++)
		m |= c->roi[i].on << i;
	return m;
}

/* one area: its index, enable byte, QP delta and rectangle, aligned to 16 (H.264) or 32 (H.265) inside the window */
static int set_roi_area(struct enc_cfg *c, const u32 *w)
{
	const u8 *en = (const u8 *)&w[4];
	u32 i = w[3], a = c->codec == CODEC_HEVC ? 32 : 16;
	u32 x = w[6], y = w[7], rw = w[8], rh = w[9];
	u32 aw = round_up(c->width, a), ah = round_up(c->height, a);

	if (i >= ARRAY_SIZE(c->roi))
		return MHAL_BAD_ARG;
	if (en[0]) {
		if (en[1] || (s32)w[5] < -32 || (s32)w[5] > 31 || (x | y | rw | rh) % a)
			return MHAL_BAD_ARG;
		if (x > aw || rw > aw || y > ah || rh > ah || x + rw > aw || y + rh > ah)
			return MHAL_BAD_ARG;
		if (c->map_on & 0xff00ff) {
			pr_warn("[vencparam] the QP map goes off for an ROI area\n");
			c->map_on = 0;
		}
	}
	memset(&c->roi[i], 0, sizeof(c->roi[i]));
	if (en[0]) {
		c->roi[i].on = 1;
		c->roi[i].qp = w[5];
		c->roi[i].x = x;
		c->roi[i].y = y;
		c->roi[i].w = rw;
		c->roi[i].h = rh;
	}
	return MHAL_OK;
}

static int set_roi(struct enc_cfg *c, const u32 *w)
{
	int r = MHAL_OK;

	switch (w[2]) {
	case 0:
		r = set_roi_area(c, w);
		break;
	case 1:		/* the QP map's three bytes; a map is refused while an area is on */
		if ((w[3] & 0xff) && roi_mask(c))
			return MHAL_BAD_ARG;
		c->map_on = w[3] & 0xffffff;
		break;
	case 2:		/* the background frame rate: source, then the lower target */
		if (w[5] < w[6] || (c->map_on & 0xff))
			return MHAL_BAD_ARG;
		c->bg_src_fps = w[5];
		c->bg_dst_fps = w[6];
		break;
	default:
		pr_warn("[vencparam] ROI mode %u\n", w[2]);
		return MHAL_BAD_ARG;
	}
	if (r == MHAL_OK)
		c->roi_used = 1;
	return r;
}

/* ---- rate control (§7.4) ---- */

static u32 fps_num(const struct enc_cfg *c)
{
	return c->fps_info & 0xffff;
}

static u32 fps_den(const struct enc_cfg *c)
{
	return (c->fps_info >> 16) + 1;
}

/* the VUI's timing follows the frame rate when the VUI carries timing: a tick of 1001 and the scale for it */
static void vui_timing(struct enc_cfg *c, u32 scale)
{
	vui_put(c, VUI_TICK, 1001);
	vui_put(c, VUI_SCALE, scale);
}

/*
 * after RC: a scale that no longer fits the tick and the low byte of the rate's numerator (H.264 counts fields,
 * two a frame) is set again with the tick of 1001; true when it moved
 */
static bool vui_timing_rc(struct enc_cfg *c)
{
	u32 num = (fps_num(c) & 0xff) * (c->codec == CODEC_HEVC ? 1 : 2), scale = vui_get(c, VUI_SCALE);

	if (!vui_get(c, VUI_TIMING) || (scale && scale == num * vui_get(c, VUI_TICK) / fps_den(c)))
		return false;
	vui_timing(c, num * 1001 / fps_den(c));
	return true;
}

/* a setting and its change bit; true when it moved */
static bool put(u32 *field, u32 v, struct enc_cfg *c, u32 state, u32 bit)
{
	if (*field == v)
		return false;
	*field = v;
	mark(c, state, bit);
	return true;
}

static void qp_pair(s32 *max, s32 *min)
{
	if (*max < QP_LO || *max > QP_HI || *min < QP_LO || *min > *max) {
		pr_warn("[vencparam] QP range %d..%d clipped\n", *min, *max);
		*max = clamp(*max, QP_LO, QP_HI);
		*min = clamp(*min, QP_LO, *max);
	}
}

static int set_rc(struct enc_cfg *c, const u32 *w, u32 state, u32 *fx)
{
	u32 code = w[2], gop = w[3], num, den, rate = 0, kind;
	s32 sub, qmax = 0, qmin = 0;
	bool fixqp, rate_moved;

	switch (code) {
	case 1: case 6: sub = RC_CBR; break;
	case 2: case 7: sub = RC_VBR; break;
	case 3: case 8: sub = RC_AVBR; break;
	case 4: case 9: sub = RC_UBR; break;
	case 5: case 10: sub = RC_FIXQP; break;
	default: return MHAL_BAD_ARG;
	}
	fixqp = sub == RC_FIXQP;
	num = fixqp ? w[4] : w[5];
	den = fixqp ? w[5] : w[6];
	if (gop < 1 || gop > 0xffff)
		return MHAL_BAD_ARG;
	if (fixqp) {
		if (!num || !den || (s32)w[6] < 8 || (s32)w[6] > 48 || (s32)w[7] < 8 || (s32)w[7] > 48)
			return MHAL_BAD_ARG;
	} else {
		rate = w[7];
		if (sub != RC_CBR && (!num || !den))
			return MHAL_BAD_ARG;
		if (!rate && sub != RC_UBR)
			return MHAL_BAD_ARG;
		qmax = w[8];
		qmin = w[9];
	}

	kind = fixqp ? 0 : 1;
	if (c->rc_on != kind || c->rc_submode != (u32)sub) {
		c->rc_on = kind;
		c->rc_submode = sub;
		mark(c, state, ENC_CH_RC_MODE);
		*fx |= ENC_FX_RESTART_GOP;
	}
	c->rc_mode = code;
	c->rdo_skip = sub != RC_CBR;
	if (c->intra_period != gop) {
		c->intra_period = gop;
		mark(c, state, ENC_CH_GOP);
		*fx |= ENC_FX_RESTART_GOP;
	}

	while (num > 0xffff || den > 0xffff) {
		num /= 2;
		den /= 2;
	}
	rate_moved = put(&c->fps_info, num | (den - 1) << 16, c, state, ENC_CH_FPS);
	if (sub == RC_CBR || fixqp)
		c->time_scale = num * 1000 / den;

	if (fixqp) {
		if (c->intra_qp != (s32)w[6] || c->forced_idr_header != w[7])
			mark(c, state, ENC_CH_GOP);
		c->intra_qp = w[6];
		c->forced_idr_header = w[7];
		if (c->bg_dst_fps) {
			pr_warn("[vencparam] CQP does not take a background frame rate\n");
			c->bg_dst_fps = 0;
			c->bg_src_fps = 0;
		}
	} else {
		/* VBR and AVBR take a new rate only while the change position is valid */
		if (sub == RC_CBR || sub == RC_UBR || (c->change_pos >= 5 && c->change_pos <= 100))
			rate_moved |= put(&c->bitrate, rate, c, state, ENC_CH_BITRATE);
		if (sub != RC_UBR) {
			/* the buffer holds one GOP in ms, at least five frames, at most 25 s */
			s32 vbv = (s32)(gop * fps_den(c) * 1000) / (s32)fps_num(c);

			vbv = clamp(vbv, (s32)(fps_den(c) * 5000) / (s32)fps_num(c), 25000);
			rate_moved |= put(&c->vbv_size, vbv, c, state, ENC_CH_VBV);
		}
		if (sub != RC_CBR) {	/* each end, when P's moved, for all three picture types */
			qp_pair(&qmax, &qmin);
			if (c->qp_max_p != qmax) {
				c->qp_max_i = c->qp_max_p = c->qp_max_b = qmax;
				mark(c, state, ENC_CH_QP);
			}
			if (c->qp_min_p != qmin) {
				c->qp_min_i = c->qp_min_p = c->qp_min_b = qmin;
				mark(c, state, ENC_CH_QP);
			}
		}
	}
	put(&c->fps_int, max(num / den, 1u), c, state, ENC_CH_FPS_INT);
	/* UBR starts its GOP again on every new rate; the others as the module parameter says */
	if (rate_moved && (sub == RC_UBR || mhal_param_venc_change_rc_force_i))
		*fx |= ENC_FX_RESTART_GOP;
	if (vui_timing_rc(c) && (c->change & ENC_CH_FPS))
		*fx |= ENC_FX_VUI_WRITE;
	*fx |= ENC_FX_RATE_CHECK;
	return MHAL_OK;
}

/* a QP window of RC advanced: the change bit when either end moves */
static void qp_window(s32 *max, s32 *min, s32 qmax, s32 qmin, struct enc_cfg *c, u32 state)
{
	qp_pair(&qmax, &qmin);
	if (*max != qmax || *min != qmin)
		mark(c, state, ENC_CH_QP);
	*max = qmax;
	*min = qmin;
}

/* a module parameter kept within the range the firmware takes; the change bit when the parameter differs */
static void tunable(u32 *field, u32 param, u32 lo, u32 hi, struct enc_cfg *c, u32 state, u32 bit)
{
	if (*field != param)
		mark(c, state, bit);
	*field = clamp(param, lo, hi);
}

static int set_rc_adv(struct enc_cfg *c, const u32 *w, u32 state, u32 *fx)
{
	u32 sub = w[2], prop, isize, psize;
	s32 imax, imin, delta;
	bool avbr = sub == 3 || sub == 6;

	if (sub == 1 || sub == 4) {
		if (!c->rc_on) {
			pr_err("[vencparam] rate control is off: RC advanced for CBR refused\n");
			return MHAL_BAD_ARG;
		}
		delta = (s8)w[5];
		imax = w[6];
		imin = w[7];
		prop = w[8];
		isize = w[9];
		psize = w[10];
		qp_window(&c->qp_max_p, &c->qp_min_p, w[3], w[4], c, state);
		c->qp_max_b = c->qp_max_p;
		c->qp_min_b = c->qp_min_p;
	} else if (sub == 2 || sub == 3 || sub == 5 || sub == 6) {
		if (w[4] < 5 || w[4] > 100 || (avbr && (w[10] < 5 || w[10] > 100 || w[12] > 100))) {
			pr_err("[vencparam] VBR / AVBR parameters out of range\n");
			return MHAL_BAD_ARG;
		}
		delta = (s8)w[3];
		imin = w[5];
		prop = w[6];
		imax = w[7];
		isize = w[8];
		psize = w[9];
	} else {
		c->change_pos = 80;
		return MHAL_OK;
	}
	put(&c->max_i_size, min(isize, 0x0fffffffu), c, state, ENC_CH_RC_ADV);
	put(&c->max_p_size, min(psize, 0x0fffffffu), c, state, ENC_CH_RC_ADV);
	put(&c->max_ip_prop, min(prop, 256u), c, state, ENC_CH_RC_ADV);
	if (sub == 1 || sub == 4) {
		qp_window(&c->qp_max_i, &c->qp_min_i, imax, imin, c, state);
		c->change_pos = 80;
	} else {
		if (put(&c->change_pos, w[4], c, state, ENC_CH_RC_ADV))
			*fx |= ENC_FX_RESTART_GOP;
		if (avbr) {
			put(&c->min_still_percent, w[10], c, state, ENC_CH_RC_ADV);
			put(&c->motion_sensitivity, w[12], c, state, ENC_CH_QP);
			tunable(&c->avbr_motion_resp, mhal_param_venc_avbr_motion_resp, 1, 5, c, state, ENC_CH_QP);
			tunable(&c->avbr_md_down_ratio, mhal_param_venc_avbr_md_down_ratio, 0, 7, c, state, ENC_CH_QP);
			tunable(&c->avbr_still_comp, mhal_param_venc_avbr_still_comp, 0, 4, c, state, ENC_CH_QP);
		}
		qp_window(&c->qp_max_i, &c->qp_min_i, imax, imin, c, state);
	}
	if (c->ip_qp_delta != delta) {
		c->ip_qp_delta = delta;
		mark(c, state, ENC_CH_RC_ADV);
	}
	tunable(&c->gradient_level, mhal_param_venc_gradient_model_lvl, 0, 3, c, state, ENC_CH_RC_ADV);
	return MHAL_OK;
}

/* ---- VUI (§7.6): {param offset, block place, bytes read, mask} ---- */

struct vui_field {
	u16 from, to;
	u8 width, mask, bytewise;	/* bytewise: the block keeps it in a byte, not a word */
};

#define F(f, t, w)	{ f, t, w, 0, 0 }
#define F5(f, t)	{ f, t, 4, 0x1f, 0 }
#define B(f, t)		{ f, t, 1, 0, 1 }

static const struct vui_field vui_avc_fields[] = {
	F(0x08, 0x00, 1), F(0x09, 0x04, 1), F(0x0a, 0x10, 1), F(0x0b, 0x14, 1), F(0x0c, 0x08, 2), F(0x0e, 0x0c, 2),
	F(0x10, 0x34, 1), F(0x11, 0x40, 1), F(0x14, 0x38, 4), F(0x18, 0x3c, 4),
	F(0x1c, 0x18, 1), F(0x1d, 0x1c, 1), F(0x1e, 0x20, 1), F(0x1f, 0x24, 1), F(0x20, 0x28, 1), F(0x21, 0x2c, 1),
	F(0x22, 0x30, 1), F(0x24, 0x48, 1), F(0x25, 0x4c, 1), F(0x28, 0x50, 4), F(0x2c, 0x54, 4),
	F(0x30, 0x58, 4), F(0x34, 0x5c, 4), F(0x38, 0x60, 4), F(0x3c, 0x64, 4),
	F(0x40, 0x68, 4), F(0x44, 0x6c, 4), F(0x48, 0x70, 4), F(0x4c, 0x74, 4),
	F(0x50, 0x78, 1), F(0x51, 0x7c, 1), F(0x52, 0x80, 1), F(0x53, 0x84, 1),
	F5(0x54, 0x88), F5(0x58, 0x8c), F5(0x5c, 0x90), F(0x60, 0xe8, 1), F(0x64, 0xf0, 1), F(0x65, 0xf4, 1),
	F(0x68, 0xf8, 4), F(0x6c, 0xfc, 4),
};

/* H.265: the head, then the HRD (taken only when NAL or VCL HRD is present), then the bitstream restriction */
static const struct vui_field vui_hevc_head[] = {
	F(0x08, 0x00, 1), F(0x09, 0x04, 1), F(0x0a, 0x10, 1), F(0x0b, 0x14, 1), F(0x0c, 0x08, 2), F(0x0e, 0x0c, 2),
	F(0x10, 0x34, 1), F(0x14, 0x38, 4), F(0x18, 0x3c, 4), B(0x1c, 0x44), F(0x20, 0x40, 4), B(0x24, 0x45),
	F(0x28, 0x18, 1), F(0x29, 0x1c, 1), F(0x2a, 0x20, 1), F(0x2b, 0x24, 1), F(0x2c, 0x28, 1), F(0x2d, 0x2c, 1),
	F(0x2e, 0x30, 1),
};

static const struct vui_field vui_hevc_hrd[] = {
	B(0x30, 0x6c), B(0x31, 0x6d), B(0x32, 0x6e), F(0x34, 0x70, 4), F5(0x38, 0x74), B(0x3c, 0x78),
	F5(0x40, 0x7c), F(0x44, 0x80, 4), F(0x48, 0x84, 4), F(0x4c, 0x88, 4), F5(0x50, 0x8c), F5(0x54, 0x90),
	F5(0x58, 0x94),
};

static const struct vui_field vui_hevc_tail[] = {
	B(0x110, 0x14c), B(0x111, 0x14d), B(0x112, 0x14e), B(0x113, 0x14f),
	F(0x114, 0x150, 4), F(0x118, 0x154, 4), F(0x11c, 0x158, 4),
};

/* the HRD arrays: {param offset, block place, entries, bytes each} */
static const struct { u16 from, to; u8 n, width; } vui_hevc_arrays[] = {
	{ 0x5c, 0x98, 4, 1 }, { 0x60, 0x9c, 4, 1 }, { 0x64, 0xa0, 4, 4 }, { 0x74, 0xb0, 4, 1 }, { 0x78, 0xb4, 4, 4 },
	{ 0x88, 0xc4, 16, 4 }, { 0xc8, 0x104, 4, 1 }, { 0xcc, 0x108, 16, 4 }, { 0x10c, 0x148, 4, 1 },
};

static u32 rd(const u8 *p, u32 width)
{
	return width == 1 ? p[0] : width == 2 ? *(const u16 *)p : *(const u32 *)p;
}

static void wr(u8 *p, u32 width, u32 v)
{
	if (width == 1)
		p[0] = v;
	else if (width == 2)
		*(u16 *)p = v;
	else
		*(u32 *)p = v;
}

/* the fields between the parameter and the block, either way */
static void vui_move(struct enc_cfg *c, u8 *param, const struct vui_field *f, size_t n, bool to_block)
{
	for (; n--; f++) {
		u32 bw = f->bytewise ? 1 : 4;

		if (to_block)
			wr(&c->vui[f->to], bw, rd(param + f->from, f->width) & (f->mask ? f->mask : ~0u));
		else
			wr(param + f->from, f->width, rd(&c->vui[f->to], bw));
	}
}

static void vui_arrays(struct enc_cfg *c, u8 *param, bool to_block)
{
	size_t i;
	u32 k;

	for (i = 0; i < ARRAY_SIZE(vui_hevc_arrays); i++)
		for (k = 0; k < vui_hevc_arrays[i].n; k++) {
			u32 wd = vui_hevc_arrays[i].width;
			u8 *a = param + vui_hevc_arrays[i].from + k * wd, *b = &c->vui[vui_hevc_arrays[i].to + k * wd];

			if (to_block)
				wr(b, wd, rd(a, wd));
			else
				wr(a, wd, rd(b, wd));
		}
}

static int set_vui(struct enc_cfg *c, const u32 *w, bool hevc, u32 *fx)
{
	u8 *param = (u8 *)w;

	if (hevc) {
		vui_move(c, param, vui_hevc_head, ARRAY_SIZE(vui_hevc_head), true);
		if (param[0x30] || param[0x31]) {
			vui_move(c, param, vui_hevc_hrd, ARRAY_SIZE(vui_hevc_hrd), true);
			vui_arrays(c, param, true);
		}
		vui_move(c, param, vui_hevc_tail, ARRAY_SIZE(vui_hevc_tail), true);
	} else {
		vui_move(c, param, vui_avc_fields, ARRAY_SIZE(vui_avc_fields), true);
		vui_put(c, AVC_MAX_DEC_FB, c->ref_mode == REF_TSVC3 ? 2 : 1);
	}
	if (vui_get(c, VUI_TIMING) && (!vui_get(c, VUI_TICK) || !vui_get(c, VUI_SCALE)))
		vui_timing(c, (1001 * fps_num(c) / fps_den(c)) << (c->codec != CODEC_HEVC));
	c->vui_on = 1;
	c->change |= ENC_CH_VUI;	/* in every state, unlike the other bits */
	*fx |= ENC_FX_VUI_WRITE;
	return MHAL_OK;
}

static void get_vui(const struct enc_cfg *c, u32 *w, bool hevc)
{
	struct enc_cfg *cc = (struct enc_cfg *)c;	/* vui_move reads the block only in this direction */
	u8 *param = (u8 *)w;

	if (hevc) {
		vui_move(cc, param, vui_hevc_head, ARRAY_SIZE(vui_hevc_head), false);
		vui_move(cc, param, vui_hevc_hrd, ARRAY_SIZE(vui_hevc_hrd), false);
		vui_arrays(cc, param, false);
		vui_move(cc, param, vui_hevc_tail, ARRAY_SIZE(vui_hevc_tail), false);
	} else {
		vui_move(cc, param, vui_avc_fields, ARRAY_SIZE(vui_avc_fields), false);
	}
}

/* ---- SEI (§7.7): the buffer's place of each type's first word, and the words it takes ---- */

struct sei_part {
	u16 present, at;
	u8 words;
};

static const struct sei_part sei_avc[2] = { { 0x04, 0x08, 8 }, { 0x28, 0x2c, 2 } };

static int set_sei(struct enc_cfg *c, const u32 *w, bool hevc, u32 *fx)
{
	u32 type = w[2];
	u8 *b = c->sei;

	if (type > 1) {
		pr_warn("[vencparam] SEI payload type %u not supported\n", type);
		return MHAL_OK;
	}
	if (!hevc) {
		const struct sei_part *s = &sei_avc[type];

		b[s->present] = 1;
		memcpy(b + s->at, &w[3], 4 * s->words);
		if (type == 1)
			*(u32 *)(b + 0x34) = 0;
	} else if (type == 0) {
		b[0x04] = 1;
		b[0x05] = w[3];
		*(u32 *)(b + 0x08) = w[4];
		*(u32 *)(b + 0x0c) = w[5];
		b[0x10] = w[6];
		*(u32 *)(b + 0x14) = w[7];
		memcpy(b + 0x18, &w[8], 16 * 4);
	} else {
		b[0x9c] = 1;
		memcpy(b + 0xa0, &w[3], 4 * 4);
		b[0xb0] = w[7];
		*(u32 *)(b + 0xb4) = w[8];
		memcpy(b + 0xb8, &w[9], 8 * 4);
	}
	*fx |= ENC_FX_SEI_WRITE;
	return MHAL_OK;
}

static void get_sei(const struct enc_cfg *c, u32 *w, bool hevc)
{
	const u8 *b = c->sei;
	u32 type = w[2];

	if (!hevc) {
		if (type <= 1)
			memcpy(&w[3], b + sei_avc[type].at, 4 * sei_avc[type].words);
	} else if (type == 0) {		/* the block's bytes into the low bytes of their words */
		*(u8 *)&w[3] = b[0x05];
		w[4] = *(const u32 *)(b + 0x08);
		w[5] = *(const u32 *)(b + 0x0c);
		*(u8 *)&w[6] = b[0x10];
		w[7] = *(const u32 *)(b + 0x14);
		memcpy(&w[8], b + 0x18, 16 * 4);
	} else if (type == 1) {
		memcpy(&w[3], b + 0xa0, 4 * 4);
		*(u8 *)&w[7] = b[0xb0];
		w[8] = *(const u32 *)(b + 0xb4);
		memcpy(&w[9], b + 0xb8, 8 * 4);
	}
}

/* ---- the entry points ---- */

int enc_cfg_set(struct enc_cfg *c, u32 id, const void *p, u32 state, u32 *fx)
{
	const u32 *w = p;
	bool hevc;
	enum kind k = kind_of(id, &hevc);

	*fx = 0;
	if (k == K_NONE)
		return MHAL_UNSUPPORTED;
	if (k == K_VUI || k == K_USER || k == K_SEI)	/* the header buffer comes first, also for a refused request */
		*fx |= ENC_FX_INST_BUF;
	if (k != K_SPLIT && !header_ok(k, hevc, w, false))	/* SPLIT stores its rows first */
		return MHAL_BAD_ARG;
	switch (k) {
	case K_RES:
		*fx |= ENC_FX_RATE_CHECK;
		return set_resolution(c, w);
	case K_CROP:
		*fx |= ENC_FX_RATE_CHECK;
		return set_crop(c, w);
	case K_REF:
		return set_ref(c, w, state, fx);
	case K_VUI:
		return set_vui(c, w, hevc, fx);
	case K_DBLK:
		return set_dblk(c, w, hevc, state, fx);
	case K_ENTROPY:
		return set_entropy(c, w, state, fx);
	case K_TRANS:
		return set_trans(c, w, hevc, state, fx);
	case K_SPLIT:
		return set_split(c, w, hevc, state);
	case K_PROFILE:
		return set_profile(c, w, state, fx);
	case K_ROI:
		return set_roi(c, w);
	case K_RC:
		return set_rc(c, w, state, fx);
	case K_RC_ADV:
		return set_rc_adv(c, w, state, fx);
	case K_USER:
		if (!w[3] || w[3] > 1024)
			return MHAL_BAD_ARG;
		*fx |= ENC_FX_USER_DATA;
		return MHAL_OK;
	case K_SEI:
		return set_sei(c, w, hevc, fx);
	default:
		return MHAL_OK;
	}
}

static void get_rc(const struct enc_cfg *c, u32 *w, bool hevc)
{
	u32 base = hevc ? 6 : 1;

	if (!c->rc_on) {
		w[2] = base + 4;
		w[3] = c->intra_period;
		w[4] = fps_num(c);
		w[5] = fps_den(c);
		w[6] = c->intra_qp;
		w[7] = c->forced_idr_header;
		return;
	}
	w[2] = base + c->rc_submode;
	w[3] = c->intra_period;
	w[4] = 0;
	w[5] = fps_num(c);
	w[6] = fps_den(c);
	w[7] = c->bitrate;
	w[8] = c->rc_submode == RC_CBR ? 0 : c->qp_max_p;
	if (c->rc_submode != RC_CBR)	/* CBR leaves the caller's word */
		w[9] = c->qp_min_p;
}

static int get_rc_adv(const struct enc_cfg *c, u32 *w)
{
	u32 sub = w[2];

	if (sub == 1 || sub == 4) {
		w[3] = c->qp_max_p;
		w[4] = c->qp_min_p;
		w[5] = c->ip_qp_delta;
		w[6] = c->qp_max_i;
		w[7] = c->qp_min_i;
		w[8] = c->max_ip_prop;
		w[9] = c->max_i_size;
		w[10] = c->max_p_size;
	} else if (sub >= 2 && sub <= 6) {
		w[3] = c->ip_qp_delta;
		w[4] = c->change_pos;
		w[5] = c->qp_min_i;
		w[6] = c->max_ip_prop;
		w[7] = c->qp_max_i;
		w[8] = c->max_i_size;
		w[9] = c->max_p_size;
		if (sub == 3 || sub == 6) {
			w[10] = c->min_still_percent;
			w[11] = 0;
			w[12] = c->motion_sensitivity;
		}
	} else {
		return MHAL_BAD_ARG;
	}
	return MHAL_OK;
}

/* GetParam writes single bytes where the vendor keeps bytes; the caller's other bytes stay */
static void get_split(const struct enc_cfg *c, u32 *w, bool hevc)
{
	u32 cols = blk_cols(c);

	*(u8 *)&w[2] = hevc ? c->indep_slice_mode : c->avc_slice_mode;
	w[3] = !cols ? 0 : hevc ? 2 * c->indep_slice_arg / cols : c->avc_slice_arg / cols;
	*(u8 *)&w[4] = c->split_ll;
}

static int get_roi(const struct enc_cfg *c, u32 *w)
{
	u8 *b = (u8 *)&w[3];

	switch (w[2]) {
	case 0:
		if (w[3] >= ARRAY_SIZE(c->roi))
			return MHAL_BAD_ARG;
		*(u8 *)&w[4] = c->roi[w[3]].on;
		w[5] = c->roi[w[3]].on ? c->roi[w[3]].qp : -32;
		w[6] = c->roi[w[3]].x;
		w[7] = c->roi[w[3]].y;
		w[8] = c->roi[w[3]].w;
		w[9] = c->roi[w[3]].h;
		break;
	case 1:
		b[0] = c->map_on;
		b[1] = c->map_on >> 8;
		b[2] = c->map_on >> 16;
		break;
	case 2:
		w[5] = c->bg_src_fps;
		w[6] = c->bg_dst_fps;
		break;
	default:
		return MHAL_BAD_ARG;
	}
	return MHAL_OK;
}

int enc_cfg_get(const struct enc_cfg *c, u32 id, void *p)
{
	u32 *w = p;
	bool hevc;
	enum kind k = kind_of(id, &hevc);

	if (k == K_NONE)
		return MHAL_UNSUPPORTED;
	if (k == K_REF || k == K_USER)		/* set only */
		return MHAL_UNSUPPORTED;
	if (!header_ok(k, hevc, w, true))
		return MHAL_BAD_ARG;
	switch (k) {
	case K_RES:
		w[2] = c->width;
		w[3] = c->height;
		w[4] = c->packed_fmt ? c->packed_fmt + 1 : c->nv21;
		break;
	case K_CROP:		/* the window inside the conformance padding; the caller's enable word is left */
		w[3] = c->conf_win[2];
		w[4] = c->conf_win[0];
		w[5] = c->width - c->conf_win[3] - c->conf_win[2];
		w[6] = c->height - c->conf_win[1] - c->conf_win[0];
		break;
	case K_VUI:
		get_vui(c, w, hevc);
		break;
	case K_DBLK:
		if (hevc && hevc_dblk_idc(c) < 0)
			return -1;
		w[2] = hevc ? hevc_dblk_idc(c) : c->dblk_off;
		w[3] = c->dblk_alpha;
		w[4] = c->dblk_beta;
		break;
	case K_ENTROPY:
		w[2] = w[3] = c->entropy;
		break;
	case K_TRANS:		/* the words before the offsets are cleared */
		if (hevc) {
			w[2] = w[3] = w[4] = 0;
			w[5] = c->cb_qp_offset;
			w[6] = c->cr_qp_offset;
		} else {
			w[2] = w[3] = 0;
			w[4] = c->cb_qp_offset;
		}
		break;
	case K_SPLIT:
		get_split(c, w, hevc);
		break;
	case K_PROFILE:
		w[2] = c->profile;
		break;
	case K_ROI:
		return get_roi(c, w);
	case K_RC:
		get_rc(c, w, hevc);
		break;
	case K_RC_ADV:
		return get_rc_adv(c, w);
	case K_SEI:
		get_sei(c, w, hevc);
		break;
	default:
		break;
	}
	return MHAL_OK;
}
