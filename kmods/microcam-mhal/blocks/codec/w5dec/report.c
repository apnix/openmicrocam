// SPDX-License-Identifier: MIT-0 OR GPL-2.0
#include <linux/bug.h>
#include <linux/string.h>
#include "dec_priv.h"

#define REPORT_OK	0x1dc
#define REPORT_WARN	0x1d4
#define REPORT_ERR	0x1d8
#define QUERY_REPORT	2	/* the report of the last INIT_SEQ or DEC_PIC */

static void read_sequence(struct w5dec_state *d, struct dec_seq *s)
{
	u32 size = w5_rd(0x14c);
	u32 lr = w5_rd(0x154), tb = w5_rd(0x150);
	u32 header = w5_rd(0x120), color = w5_rd(0x124);

	s->width = size >> 16;
	s->height = size & 0xffff;
	s->crop_l = lr >> 16;
	s->crop_r = s->width - (lr & 0xffff);
	s->crop_t = tb >> 16;
	s->crop_b = s->height - (tb & 0xffff);
	s->fps_num = w5_rd(0x130);
	s->fps_den = w5_rd(0x134);
	s->min_fb = w5_rd(0x138);
	s->fb_delay = w5_rd(0x13c);
	s->max_sub_layers = (header >> 21) & 7;
	s->profile = (header >> 24) & 0x1f;
	s->level = header & 0xff;
	s->tier = (header >> 29) & 1;
	s->interlace = d->open.codec == CODEC_HEVC ? !(header & BIT(20)) : 0;
	if (d->open.codec == CODEC_HEVC && !s->profile)
		s->profile = 1;
	s->aspect = (color >> 16) & 0xff;
	s->bitrate = w5_rd(0x12c);
	s->chroma_idc = (color >> 8) & 0xf;
	s->luma_depth = color & 0xf;
	s->chroma_depth = (color >> 4) & 0xf;
}

int w5dec_seq_info(struct w5dec_state *d, struct dec_seq *s)
{
	struct dec_seq *seq = &d->sequence;
	int ret = W5_OK;

	w5_op_begin(-1);
	if (d->seq_pending) {
		w5_wr(0x110, dec_instance(d));
		ret = dec_query(QUERY_REPORT);
		if (!ret) {
			seq->err = 0;
			seq->warn = 0;
			if (w5_rd(REPORT_OK) == 1) {
				seq->warn = w5_rd(REPORT_WARN);
				read_sequence(d, seq);
				d->held = w5_rd(0x17c);
			} else {
				seq->err = w5_rd(REPORT_ERR);
				ret = W5DEC_SEQ_ERROR;
			}
			d->seq_pending = false;
		}
		dec_read_pointer(d);
		seq->rd = d->rd;
		seq->wr = d->wr;
	}
	*s = *seq;
	w5_op_end();
	return ret;
}

/* Slice-type bits 2, 1, 0: B, P, I; an I picture in NAL unit 19 or 20 is an IDR; none set is no type. */
static u32 picture_type(u32 bits, u32 nal)
{
	if (bits & 4)
		return 2;
	if (bits & 2)
		return 1;
	if (bits & 1)
		return nal == 19 || nal == 20 ? 5 : 0;
	return 7;
}

/* The decoded rectangle: the sequence's crop for a picture given a frame index, else the whole picture; kept by index. */
static void decoded_frame(struct w5dec_state *d, struct dec_result *r)
{
	const struct dec_seq *s = &d->sequence;
	struct w5dec_frame *f;

	if (r->idx_decoded < 0 || r->idx_decoded >= W5DEC_FB_MAX) {
		r->dec_rect[0] = 0;
		r->dec_rect[1] = 0;
		r->dec_rect[2] = r->dec_w;
		r->dec_rect[3] = r->dec_h;
		return;
	}
	r->dec_rect[0] = s->crop_l;
	r->dec_rect[1] = s->crop_t;
	r->dec_rect[2] = s->crop_r;
	r->dec_rect[3] = s->crop_b;
	f = &d->frame[r->idx_decoded];
	memcpy(f->rect, r->dec_rect, sizeof(f->rect));
	f->width = r->dec_w;
	f->height = r->dec_h;
	f->err_units = r->err_mbs;
	f->total_units = r->total_mbs;
}

/*
 * The frame shown now is described by its own decode, reported earlier or just now (zero for an index not decoded since
 * create). A scaler with a size gives the shown size and the rectangle's far corner.
 */
static void shown_frame(struct w5dec_state *d, struct dec_result *r)
{
	const struct w5dec_frame *f;
	u32 w = d->scale_w, h = d->scale_h;

	if (r->idx_display < 0 || r->idx_display >= W5DEC_FB_MAX) {
		memset(r->disp_rect, 0, sizeof(r->disp_rect));
		r->disp_w = r->disp_h = 0;
		r->err_mbs_disp = r->total_mbs_disp = 0;
		return;
	}
	f = &d->frame[r->idx_display];
	memcpy(r->disp_rect, f->rect, sizeof(r->disp_rect));
	r->disp_w = f->width;
	r->disp_h = f->height;
	r->err_mbs_disp = f->err_units;
	r->total_mbs_disp = f->total_units;
	if (!w || !h)
		return;
	r->disp_rect[2] = r->disp_w = w;
	r->disp_rect[3] = r->disp_h = h;
}

static void read_picture(struct w5dec_state *d, struct dec_result *r)
{
	u32 bits = w5_rd(0x160);
	u32 size = w5_rd(0x14c);
	u32 units = w5_rd(0x180);
	u32 rd = w5_rd(0x11c);
	u32 i;

	r->success = w5_rd(REPORT_OK);
	r->err = r->success ? 0 : w5_rd(REPORT_ERR);
	r->warn = r->success ? w5_rd(REPORT_WARN) : 0;
	r->idx_decoded = w5_rd(0x170);
	r->idx_display = w5_rd(0x174);
	r->idx_inter = 0;
	if (!d->open.out_mode) {	/* the planes the shown picture was written to */
		r->out_y = w5_rd(0x188);
		r->out_c = w5_rd(0x18c);
		r->out_cr = w5_rd(0x190);
	}
	for (i = 0; i < ARRAY_SIZE(r->tick); i++)
		r->tick[i] = w5_rd(0x1b8 + i * 4);
	r->nal_type = (bits >> 4) & 0x3f;
	r->pic_type = picture_type(bits, r->nal_type);
	r->seq_changed = w5_rd(0x144);
	/* A picture that opens a new sequence is still decoded at the old size. */
	r->dec_w = r->seq_changed ? d->sequence.width : size >> 16;
	r->dec_h = r->seq_changed ? d->sequence.height : size & 0xffff;
	r->err_mbs = units >> 16;
	r->total_mbs = units & 0xffff;
	decoded_frame(d, r);
	if (r->seq_changed && d->scale_w && d->scale_h) {	/* a scaler with a size takes the new sequence's */
		d->scale_w = size >> 16;
		d->scale_h = size & 0xffff;
	}
	shown_frame(d, r);
	r->temporal_id = w5_rd(0x140) & 0xff;
	r->long_term = w5_rd(0x19c);
	r->consumed = rd >= d->rd ? rd - d->rd : rd + d->open.es_size - d->rd;
	r->byte_start = w5_rd(0x158);
	r->byte_end = w5_rd(0x15c);
	r->disp_flags = d->held = w5_rd(0x17c);
	r->stream_end = r->idx_display == -1;
	r->err_ext = 0;
	r->seq_no = d->sequence.seq_no;
	r->fw_packed[0] = w5_rd(0x1a8);
	r->ctu_size = d->open.codec == CODEC_AVC ? 16 : 16u << (r->fw_packed[0] & 3);
	r->out_flag = r->fw_packed[1] = w5_rd(0x1b0);
	r->vlc_used = w5_rd(0x1ac);
}

int w5dec_result(struct w5dec_state *d, struct dec_result *r)
{
	int ret;

	w5_op_begin(dec_instance(d));
	ret = dec_query(QUERY_REPORT);
	if (!ret) {
		read_picture(d, r);
		if (r->seq_changed) {	/* the saved sequence keeps the pointers of its header */
			d->sequence.seq_no++;
			read_sequence(d, &d->sequence);
		}
		dec_read_pointer(d);
		r->rd = d->rd;
		r->wr = d->wr;
	}
	w5_op_end();
	return ret;
}
