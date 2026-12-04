// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Part "vencparam": the whole-set check at STREAM_ON, before the firmware opens the instance. Its result is the
 * firmware layer's code, which venc turns into the MHAL code: 0 accepted, 3 a bad parameter, 4 a bad custom GOP,
 * 19 a coding standard the core does not offer. A check of a bad custom GOP comes after the field checks (a bad field
 * wins over it) and before the chroma offsets and the noise filter.
 */
#include <linux/bug.h>
#include <linux/kernel.h>
#include <linux/bitops.h>
#include <linux/stddef.h>
#include "vp_priv.h"

#define VPU_BAD_PARAM	3
#define VPU_BAD_GOP	4
#define VPU_UNSUPPORTED	19

#define ANY	0
#define AVC	1
#define HEVC	2

/* a field that must lie in [lo, hi]; a signed range is given as two's complement and compared by its offset */
struct span {
	u16 at;
	u8 only;
	s32 lo, hi;
};

#define F(f)	offsetof(struct enc_cfg, f)

/* the tables follow enc_cfg's order */
static const struct span always[] = {
	{ F(width), ANY, 256, 8192 },		{ F(height), ANY, 128, 8192 },
	{ F(profile), HEVC, 1, 3 },		{ F(lossless), ANY, 0, 1 },
	{ F(const_intra), ANY, 0, 1 },		{ F(refresh_type), ANY, 0, 2 },
	{ F(rc_on), ANY, 0, 1 },		{ F(intra_qp), ANY, 0, 63 },
	{ F(indep_slice_mode), HEVC, 0, 1 },	{ F(refresh_mode), ANY, 0, 4 },
};

static const struct span coding_tools[] = {	/* checked unless recommend is 1 or above 3 */
	{ F(scaling_list_on), ANY, 0, 1 },	{ F(tmvp), ANY, 0, 1 },
	{ F(wpp), ANY, 0, 1 },			{ F(skip_intra_trans), ANY, 0, 1 },
	{ F(intra_nxn), ANY, 0, 1 },		{ F(dblk_off), ANY, 0, 1 },
};

static const struct span rate_qp[] = {	/* with rate control on */
	{ F(vbv_size), ANY, 10, 25000 },
	{ F(qp_min_i), ANY, 0, 63 }, { F(qp_max_i), ANY, 0, 63 }, { F(qp_min_p), ANY, 0, 63 },
	{ F(qp_max_p), ANY, 0, 63 }, { F(qp_min_b), ANY, 0, 63 }, { F(qp_max_b), ANY, 0, 63 },
	{ F(cu_rc), ANY, 0, 1 },     { F(hvs_qp), ANY, 0, 1 },
};

static const struct span late[] = {	/* after the custom GOP */
	{ F(cb_qp_offset), ANY, -12, 12 },	{ F(cr_qp_offset), ANY, -12, 12 },
	{ F(nr_on[0]), HEVC, 0, 1 },		{ F(nr_on[1]), HEVC, 0, 1 },
	{ F(nr_on[2]), HEVC, 0, 1 },		{ F(nr_intra_w[0]), HEVC, 0, 31 },
	{ F(nr_intra_w[1]), HEVC, 0, 31 },	{ F(nr_intra_w[2]), HEVC, 0, 31 },
	{ F(nr_inter_w[0]), HEVC, 0, 31 },	{ F(nr_inter_w[1]), HEVC, 0, 31 },
	{ F(nr_inter_w[2]), HEVC, 0, 31 },	{ F(nr_est), HEVC, 0, 1 },
	{ F(nr_sigma[0]), HEVC, 0, 255 },	{ F(nr_sigma[1]), HEVC, 0, 255 },
	{ F(nr_sigma[2]), HEVC, 0, 255 },
};

static u32 field(const struct enc_cfg *c, u16 at)
{
	return *(const u32 *)((const u8 *)c + at);
}

static bool spans_ok(const struct enc_cfg *c, const struct span *s, size_t n)
{
	u32 kind = c->codec == CODEC_HEVC ? HEVC : AVC;

	for (; n--; s++)
		if ((s->only == ANY || s->only == kind) && field(c, s->at) - (u32)s->lo > (u32)(s->hi - s->lo))
			return false;
	return true;
}

#define SPANS_OK(c, t)	spans_ok(c, t, ARRAY_SIZE(t))

static bool in_pm6(s32 v)
{
	return v >= -6 && v <= 6;
}

/* the fields the tables cannot say: dependent ranges and combinations, in enc_cfg's order */
static bool fields_ok(const struct enc_cfg *c)
{
	bool hevc = c->codec == CODEC_HEVC;

	/* the stream: a frame rate, a depth the profile allows, one layout */
	if (!c->fps_info)
		return false;
	if (c->bit_depth != 8 && c->bit_depth != 10)
		return false;
	if (c->profile == 1 && c->bit_depth == 10)
		return false;
	if (c->packed_fmt == 1 && (c->cbcr_interleave == 1 || c->nv21 == 1))
		return false;

	/* GOP: a custom one holds 1 … 8 pictures */
	if (!c->gop_preset && (c->gop_pics < 1 || c->gop_pics > ENC_GOP_MAX))
		return false;

	/* rate control */
	if (c->bitrate > 700000000)
		return false;
	if (c->rc_on == 1 && (!SPANS_OK(c, rate_qp) || (c->hvs_qp && c->hvs_max_delta > 51)))
		return false;

	/* slices */
	if (hevc && c->indep_slice_mode && c->dep_slice_mode > 2)
		return false;

	/* a lambda map only for H.265 */
	if (!hevc && c->lambda_on == 1)
		return false;

	/* the coding tools, unless the encoder picks them */
	if (c->recommend == 1 || c->recommend > 3)
		return true;
	if (!SPANS_OK(c, coding_tools) || (c->recommend != 3 && c->max_merge > 3))
		return false;
	if (!c->dblk_off && (!in_pm6(c->dblk_alpha) || !in_pm6(c->dblk_beta)))
		return false;
	return !((!c->dblk_off || c->sao) && c->lf_cross_slice > 1);
}

/*
 * The frames of one GOP as the encoder sees them: a custom GOP's size, the presets' sizes; 1 for a low-delay GOP,
 * a custom one whose POCs never step back
 */
static u32 gop_length(const struct enc_cfg *c, bool *low_delay)
{
	u32 i;

	*low_delay = false;
	switch (c->gop_preset) {
	case 0:
		if (c->gop_pics <= 1)
			return c->gop_pics;
		for (i = 1; i < c->gop_pics; i++)
			if (c->gop[i].poc_offset < c->gop[i - 1].poc_offset)
				return c->gop_pics;
		break;
	case 1: case 2: case 3: case 6: case 7:
		break;
	case 4:
		return 2;
	case 5:
		return 4;
	case 8:
		return 8;
	default:
		return 0;
	}
	*low_delay = true;
	return 1;
}

static bool aligned(u32 w, u32 h, u32 a)
{
	return !(w % a) && !(h % a);
}

/*
 * The settings that must agree with each other, before settle() changes the slices: cropping, lossless, the GOP
 * against the intra period, rate control, slices, the picture against the coding unit.
 */
static bool agrees(const struct enc_cfg *c)
{
	bool hevc = c->codec == CODEC_HEVC, low;
	s32 period = c->intra_period, frames;
	u32 g = gop_length(c, &low), i;

	if ((c->conf_win[0] | c->conf_win[1] | c->conf_win[2] | c->conf_win[3]) & 1)
		return false;
	if (c->lossless && (!c->skip_intra_trans || c->rc_on || c->roi_on || c->bg_detect ||
			    c->nr_on[0] || c->nr_on[1] || c->nr_on[2]))
		return false;

	/* an intra period whole GOPs long; temporal layers 0 … 6 */
	if (!low && period && g) {
		if (hevc && c->refresh_type && period % (s32)g)
			return false;
		if (!c->refresh_type && period % (s32)g == 1)
			return false;
	}
	for (i = 0; !c->gop_preset && i < c->gop_pics && i < ENC_GOP_MAX; i++)
		if (c->gop[i].temporal_id < 0 || c->gop[i].temporal_id > 6)
			return false;

	/* rate control: each picture type's QP window the right way round, more bits a second than frames */
	if (c->rc_on == 1) {
		frames = (s32)(c->fps_info & 0xffff) / (s32)((c->fps_info >> 16) + 1);
		if (c->qp_min_i > c->qp_max_i || c->qp_min_p > c->qp_max_p || c->qp_min_b > c->qp_max_b ||
		    c->bitrate <= (u32)frames)
			return false;
	}

	/*
	 * slices: dependent ones only inside independent ones and no longer than them, both under 0x10000; WPP
	 * with independent slices of whole CTU rows and without dependent ones
	 */
	if (c->dep_slice_mode && (!c->indep_slice_mode || (s32)c->dep_slice_arg >= 0x10000))
		return false;
	if (c->indep_slice_mode == 1 && c->dep_slice_mode == 1 && (s32)c->indep_slice_arg < (s32)c->dep_slice_arg)
		return false;
	if (c->indep_slice_mode && (s32)c->indep_slice_arg >= 0x10000)
		return false;
	if (c->wpp == 1 && (c->dep_slice_mode ||
			    (c->indep_slice_mode == 1 && (s32)c->indep_slice_arg % (s32)((c->width + 63) >> 6))))
		return false;

	/* some coding-unit size, and the picture a multiple of each size up to the first one on */
	if (!c->cu_size_mode)
		return false;
	if (!c->recommend) {
		static const u8 cu[] = { 8, 16, 32 };

		for (i = 0; i < ARRAY_SIZE(cu) && !(c->cu_size_mode & GENMASK(i, 0)); i++)
			if (!aligned(c->width, c->height, cu[i]))
				return false;
	}
	return true;
}

/*
 * A custom GOP repeated twice: every picture of the second round refers only to pictures already coded, of no
 * higher temporal layer, and (for its first list) to an earlier one. Of the first round only the last picture's POC
 * (1 … n) and layer are bounded; the other pictures' are not (mhal-vcodec.md §7.2, the open-time check).
 */
#define POC_UNSEEN	(-1)

static bool custom_gop_ok(const struct enc_cfg *c)
{
	s32 layer[2 * ENC_GOP_MAX + 1];	/* the temporal layer of each POC coded so far */
	s32 n = c->gop_pics, k;
	const struct enc_gop_pic *last;

	if (n < 1 || n > ENC_GOP_MAX)
		return false;
	last = &c->gop[n - 1];
	if (last->poc_offset <= 0 || last->poc_offset > n || last->temporal_id < 0)
		return false;
	layer[0] = 0;
	for (k = 1; k < ARRAY_SIZE(layer); k++)
		layer[k] = POC_UNSEEN;
	for (k = 0; k < 2 * n; k++) {
		const struct enc_gop_pic *p = &c->gop[k % n];
		s32 shift = k / n * n, poc = p->poc_offset + shift, tid = p->temporal_id;
		s32 l0 = p->ref_l0 + shift, l1 = p->ref_l1 + shift;
#define LAYER(x)	((x) >= 0 && (x) < ARRAY_SIZE(layer) ? layer[x] : POC_UNSEEN)

		if (k >= n && p->type && (LAYER(l0) < 0 || LAYER(l0) > tid || poc <= l0))
			return false;
		if (k >= n && p->type != 1 && (LAYER(l1) < 0 || LAYER(l1) > tid || poc == l1))
			return false;
#undef LAYER
		if (poc >= 0 && poc < ARRAY_SIZE(layer))
			layer[poc] = tid;
	}
	return true;
}

/* the picture in coding blocks: macroblocks of 16 for H.264, CTUs of 64 for H.265 */
static void blocks(const struct enc_cfg *c, s32 *cols, s32 *rows)
{
	u32 shift = c->codec == CODEC_HEVC ? 6 : 4;

	*cols = ((s32)c->width + (1 << shift) - 1) >> shift;
	*rows = ((s32)c->height + (1 << shift) - 1) >> shift;
}

/*
 * What the encoder cannot honour is settled, not refused: an intra refresh whose step is not positive or exceeds the
 * picture is switched off; I_SPLIT's slices are sized again for the current picture (H.265 counts two rows to a CTU
 * row), and dropped with the split when the rows exceed it.
 */
static void settle(struct enc_cfg *c)
{
	s32 cols, rows, step = c->refresh_arg, most;
	u32 units;

	blocks(c, &cols, &rows);
	if (c->refresh_mode) {
		bool off = step <= 0;

		switch (c->refresh_mode) {
		case 1: most = rows; break;
		case 2: most = cols; break;
		case 3: most = rows * cols; break;
		case 4:
			most = rows * cols;
			off = off || c->lossless || c->roi_on;
			break;
		default: most = step; break;
		}
		if (off || step > most)
			c->refresh_mode = c->refresh_arg = 0;
	}
	if (!c->split_rows)
		return;
	units = c->codec == CODEC_HEVC ? (c->split_rows + 1) >> 1 : c->split_rows;
	if (units <= (u32)rows) {
		c->avc_slice_arg = c->indep_slice_arg = cols * units;
		return;
	}
	c->split_rows = 0;
	c->avc_slice_mode = c->avc_slice_arg = 0;
	c->indep_slice_mode = c->indep_slice_arg = 0;
}

/* the device limits do not bound the open: its own picture bounds are 256 … 8192 × 128 … 8192 */
int enc_cfg_check(struct enc_cfg *c, const struct codec_limits *l)
{
	bool agree;

	if (!c)
		return VPU_BAD_PARAM;
	if (c->codec != CODEC_AVC && c->codec != CODEC_HEVC)
		return VPU_UNSUPPORTED;
	if (!SPANS_OK(c, always) || !fields_ok(c))
		return VPU_BAD_PARAM;
	agree = agrees(c);
	settle(c);
	if (!agree)
		return VPU_BAD_PARAM;
	if (!c->gop_preset && !custom_gop_ok(c))
		return VPU_BAD_GOP;
	if (!SPANS_OK(c, late))
		return VPU_BAD_PARAM;
	return 0;
}
