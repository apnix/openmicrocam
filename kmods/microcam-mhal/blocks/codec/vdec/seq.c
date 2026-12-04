// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/* Part "vdec": the sequence — its header parse, its frame buffers, its change mid-stream, its end (§8.1, §8.2). */
#include <linux/errno.h>
#include <linux/export.h>
#include "vdec_priv.h"

/* the tables a reference frame carries beside its picture; each ends on a 4 KiB page, then one page more */
static u32 vd_page_more(u32 n)
{
	return ALIGN(n, 0x1000) + 0x1000;
}

static u32 vd_mv_size(u32 codec, u32 w, u32 h)
{
	if (codec == CODEC_HEVC)
		return vd_page_more((ALIGN(w, 64) / 64) * (ALIGN(h, 64) / 64) * 256 + 64);
	return vd_page_more(((ALIGN(w, 256) / 16) * (ALIGN(h, 16) / 16) + 16) * 80);
}

static int vd_take(struct vd_inst *v, const char *kind, int n, u32 size, struct codec_buf *b)
{
	char name[24];

	snprintf(name, sizeof(name), "vde_%s_%d_%d", kind, n, v->cmd.idx);
	return codec_buf_alloc(CODEC_DEC, v, name, size, 0, 0, b);
}

static void vd_give(struct vd_inst *v, struct codec_buf *b)
{
	if (b->size)
		codec_buf_free(CODEC_DEC, v, b);
	b->size = 0;
}

void vd_fb_release(struct vd_inst *v, bool pictures)
{
	u32 i;

	for (i = 0; i < W5DEC_FB_MAX; i++) {
		if (pictures) {
			vd_give(v, &v->ref[i].pic);
			continue;
		}
		vd_give(v, &v->ref[i].mv);
		vd_give(v, &v->ref[i].fbc_y);
		vd_give(v, &v->ref[i].fbc_c);
	}
	if (pictures)
		for (i = 0; i < W5DEC_FB_MAX; i++)
			vd_give(v, &v->disp[i]);
}

/*
 * the counts for the sequence: a table set for every frame the stream needs; reference pictures as many, or fewer by
 * StreamOn's limit, or the in-place ones, which may fall short of the stream by one; display pictures in mhal-buffer mode
 */
int vd_fb_counts(struct vd_inst *v)
{
	const struct dec_seq *s = &v->cmd.sequence;

	v->tab_count = min_t(u32, s->min_fb, W5DEC_FB_MAX);
	if (v->inplace) {
		if (v->tab_count > v->inplace + 1) {
			pr_err("vdec %d: %u in-place pictures, the stream needs %u\n", v->cmd.idx, v->inplace, s->min_fb);
			return -EINVAL;
		}
		v->ref_count = v->inplace;
	} else {
		v->ref_count = v->max_ref ? min(v->tab_count, v->max_ref + 1) : v->tab_count;
	}
	v->disp_count = v->mhal_bufs ? v->extra_disp + 1 + s->fb_delay : 0;
	v->disp_count = min_t(u32, v->disp_count, W5DEC_FB_MAX - v->ref_count);
	return 0;
}

/*
 * the display pool's pictures, linear: the sequence's size, or the scaler's, or the crop's when they are on, each
 * side up to 128 for a tiled output
 */
static void vd_disp_size(const struct vd_inst *v, u32 *w, u32 *h)
{
	const struct vd_output *o = &v->out;

	*w = v->cmd.sequence.width;
	*h = v->cmd.sequence.height;
	if (!v->mhal_bufs)
		return;
	if (o->scale_on) {
		*w = o->scale_w;
		*h = o->scale_h;
	}
	if (o->crop_on) {
		*w = o->crop_w;
		*h = o->crop_h;
	}
	if (o->tiled) {
		*w = ALIGN(*w, 128);
		*h = ALIGN(*h, 128);
	}
}

/*
 * the scaler size goes with the display pool: mhal-buffer mode's when it scales; in caller-buffer mode, after a
 * sequence change, the output size UpdateSeqChange was given
 */
int vd_fb_register(struct vd_inst *v, bool change)
{
	static struct dec_fbs f;
	const struct dec_seq *s = &v->cmd.sequence;
	u32 stride = w5_stride(s->width, W5_FB_COMPRESSED);
	u32 lines, size, dw, dh, dstride, dsize;
	u32 i, n;
	int ret = 0;

	/* a motion range is no taller than the picture; one decoded in place has room for it below, in 4-line steps */
	v->mv_range = min(v->mv_range, s->height);
	lines = ALIGN(s->height + (v->inplace ? ALIGN(v->mv_range + 8, 4) : 0), 32);
	size = ALIGN(w5_fb_size(stride, lines, W5_FB_COMPRESSED), 0x1000);
	vd_disp_size(v, &dw, &dh);
	dstride = w5_stride(dw, W5_FB_LINEAR);
	dsize = ALIGN(w5_fb_size(dstride, dh, W5_FB_LINEAR), 0x1000);
	v->disp_stride = dstride;
	v->disp_lines = dh;
	memset(&f, 0, sizeof(f));
	/* an entry per picture; in place, one per table set, the pictures in the first ones */
	f.count = v->inplace ? v->tab_count : v->ref_count;
	f.disp_count = v->disp_count;
	f.stride = stride;
	f.disp_stride = dstride;
	f.height = s->height;
	f.fb_kind = W5_FB_COMPRESSED;
	f.mv_range = v->mv_range;
	f.ring_ref = v->inplace;
	if (v->mhal_bufs && v->out.scale_on) {
		f.scale_w = v->out.scale_w;
		f.scale_h = v->out.scale_h;
	} else if (!v->mhal_bufs && change) {
		f.scale_w = v->pic.out_w;
		f.scale_h = v->pic.out_h;
	}
	/* frame by frame: its picture when a reference one, its tables when the stream needs them; the display pool last */
	for (i = 0; i < max(v->ref_count, v->tab_count) && !ret; i++) {
		struct vd_fb *fb = &v->ref[i];

		if (i < v->ref_count)
			ret = vd_take(v, "rec", i, size, &fb->pic);
		if (i < v->tab_count && !ret)
			ret = vd_take(v, "mv", i, vd_mv_size(v->codec, s->width, s->height), &fb->mv) ?:
			      vd_take(v, "fcty", i, vd_page_more(ALIGN(s->width, 256) * ALIGN(s->height, 16) / 32),
				      &fb->fbc_y) ?:
			      vd_take(v, "fctc", i, vd_page_more(ALIGN(s->width / 2, 256) * ALIGN(s->height, 16) / 32),
				      &fb->fbc_c);
	}
	for (n = 0; n < f.disp_count && !ret; n++)
		ret = vd_take(v, "disp", v->ref_count + n, dsize, &v->disp[n]);
	if (ret)
		return ret;
	for (i = 0; i < f.count; i++) {
		if (i < v->ref_count) {
			f.luma[i] = v->ref[i].pic.vpu;
			f.chroma[i] = w5_fb_chroma(f.luma[i], stride, lines);
		}
		f.mv[i] = v->ref[i].mv.vpu;
		f.fbc_y[i] = v->ref[i].fbc_y.vpu;
		f.fbc_c[i] = v->ref[i].fbc_c.vpu;
	}
	for (n = 0; n < f.disp_count; n++) {
		f.disp_luma[n] = v->disp[n].vpu;
		f.disp_chroma[n] = w5_fb_chroma(f.disp_luma[n], dstride, dh);
	}
	return w5dec_set_fb(&v->cmd, &f);
}

/* the sequence fits the device: no wider than its limit, no larger in area, eight-bit samples */
static bool vd_seq_fits(const struct dec_seq *s)
{
	const struct codec_limits *l = codec_limits();
	u32 w = l->max_w[CODEC_DEC], h = l->max_h[CODEC_DEC];

	return s->width <= w && s->width * s->height <= w * h && s->luma_depth <= 8 && s->chroma_depth <= 8;
}

int MHAL_VDEC_SeqInit(void *inst, void *p)
{
	struct vd_inst *v = inst;

	if (!p)
		return VD_NULL;
	if (!vd_param_is(p, 0x68, 2))
		return VD_BAD_ARG;
	vd_put(p, 0x5c, 0);
	if (!v)
		return VD_NULL;
	if (v->state != VD_STREAMING && v->state != VD_SEQ_ISSUED)
		return VD_BAD_ARG;
	v->st.seq_calls++;
	/* one header per stream; a refusal names no firmware error */
	if (v->state == VD_SEQ_ISSUED || w5dec_init_seq(&v->cmd)) {
		vd_put(p, 0x5c, 0xfffff);
		return VD_BAD_ARG;
	}
	v->st.seq_issued++;
	vd_put(p, 0x5c, 0);
	v->state = VD_SEQ_ISSUED;
	v->header_done = false;
	return VD_OK;
}
EXPORT_SYMBOL(MHAL_VDEC_SeqInit);

static void vd_seq_out(struct vd_inst *v, void *out, bool window)
{
	const struct dec_seq *s = &v->cmd.sequence;

	vd_put(out, 8, s->width);
	vd_put(out, 0xc, s->height);
	if (window) {
		vd_put(out, 0x10, s->crop_l);
		vd_put(out, 0x14, s->crop_t);
		vd_put(out, 0x18, s->crop_r - s->crop_l);
		vd_put(out, 0x1c, s->crop_b - s->crop_t);
	}
	vd_put(out, 0x54, v->disp_count);
	vd_put(out, 0x58, s->min_fb);
}

int MHAL_VDEC_CompletSeqInit(void *inst, void *out)
{
	struct vd_inst *v = inst;
	struct dec_seq *s;
	int ret;

	if (!out)
		return VD_NULL;
	if (!vd_param_is(out, 0x68, 2))
		return VD_BAD_ARG;
	vd_put(out, 0x5c, 0xfffff);
	if (!v)
		return VD_NULL;
	if (v->state != VD_STREAMING && v->state != VD_SEQ_ISSUED)
		return VD_BAD_ARG;
	v->st.complete_calls++;
	s = &v->cmd.sequence;
	ret = w5dec_seq_info(&v->cmd, s);
	if (!ret && !vd_seq_fits(s)) {		/* the header stands, the stream goes back to before it */
		v->state = VD_STREAMING;
		return VD_UNSUPP;
	}
	if (!ret && vd_fb_counts(v)) {
		vd_put(out, 0x5c, 0xfffff);
		return VD_BAD_ARG;
	}
	vd_put(out, 0x48, lower_32_bits(s->rd));
	vd_put(out, 0x4c, lower_32_bits(s->wr));
	if (ret) {
		vd_put(out, 0x5c, vd_err_status(s->err, v->codec, false));
		if (s->err != 0x5000)	/* 0x5000: the stream holds no full header yet */
			pr_err("vdec %d: no sequence, firmware error 0x%x\n", v->cmd.idx, s->err);
		return VD_BAD_ARG;
	}
	ret = vd_fb_register(v, false);
	vd_seq_out(v, out, true);
	vd_put(out, 0x5c, 0);
	if (ret)
		return VD_BAD_ARG;
	v->state = VD_SEQ_DONE;
	v->header_done = true;
	v->st.complete_done++;
	return VD_OK;
}
EXPORT_SYMBOL(MHAL_VDEC_CompletSeqInit);

int MHAL_VDEC_SeqChange(void *inst, void *out)
{
	struct vd_inst *v = inst;

	if (!v)
		return VD_NULL;
	if (v->state != VD_SEQ_CHANGED)
		return VD_SEQ_STATE;
	if (!out)
		return VD_NULL;
	if (!vd_param_is(out, 0x68, 2))
		return VD_BAD_ARG;
	w5dec_seq_info(&v->cmd, &v->cmd.sequence);
	if (!vd_seq_fits(&v->cmd.sequence)) {
		vd_put(out, 0x5c, 0x20007);
		return VD_UNSUPP;
	}
	vd_put(out, 0x48, lower_32_bits(v->cmd.sequence.rd));
	vd_put(out, 0x4c, lower_32_bits(v->cmd.sequence.wr));
	/* the counts of the buffers still registered; UpdateSeqChange registers the new sequence's */
	vd_seq_out(v, out, false);
	vd_put(out, 0x5c, 0);
	return VD_OK;
}
EXPORT_SYMBOL(MHAL_VDEC_SeqChange);

int MHAL_VDEC_UpdateSeqChange(void *inst, void *p)
{
	struct vd_inst *v = inst;

	if (!p)
		return VD_NULL;
	if (!vd_param_is(p, 0xd0, 2))
		return VD_BAD_ARG;
	if (!v)
		return VD_NULL;
	/* the old sequence's buffers go only when the consumer has given back every picture held for display */
	if (v->cmd.held || v->state != VD_SEQ_CHANGED)
		return VD_SEQ_STATE;
	vd_fb_release(v, false);
	vd_fb_release(v, true);
	v->cmd.held = 0;
	if (vd_check_picture(v, p, false))
		return VD_BAD_ARG;
	w5dec_linear(&v->cmd, &v->pic);		/* the output words; a refusal of them does not stop the change */
	if (vd_fb_counts(v))
		return VD_BAD_ARG;
	if (vd_fb_register(v, true)) {
		vd_fb_release(v, false);
		vd_fb_release(v, true);
		return VD_BAD_ARG;
	}
	/* the picture that opened the sequence goes on in the new buffers: the next waits for its done */
	v->wait = VD_PICTURE;
	v->run = 1;
	v->state = VD_SEQ_DONE;
	return VD_OK;
}
EXPORT_SYMBOL(MHAL_VDEC_UpdateSeqChange);

int MHAL_VDEC_SeqDeinit(void *inst)
{
	struct vd_inst *v = inst;

	if (!v)
		return VD_NULL;
	if (v->state < VD_SEQ_DONE)
		return VD_BAD_ARG;
	vd_fb_release(v, true);
	v->state = v->state == VD_STOPPED ? VD_CREATED : VD_STREAMING;
	return VD_OK;
}
EXPORT_SYMBOL(MHAL_VDEC_SeqDeinit);
