/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/* Wave5 encoder instance, reference frames, bitstream and reports. */
#include <linux/bug.h>
#include <linux/kernel.h>
#include "enc_priv.h"

#define BS_ENDIAN	0x4f
#define REPORT_OK	0x1dc
#define REPORT_WARN	0x1d4
#define REPORT_ERR	0x1d8
#define CYCLE_PER_TICK	32768u

static int enc_query(u32 opt)
{
	u32 reason;
	int ret = w5_op_issue(ENC_QUERY, opt, &reason);

	if (ret == W5_FAIL && reason == 0x40)
		return W5_MEMORY_ACCESS;
	if (ret == W5_FAIL || ret == W5_QUEUE_FULL)
		return W5_QUERY_FAIL;
	return ret;
}

int w5enc_create(struct w5enc_state *e, const struct enc_cfg *c,
		 const struct w5enc_bufs *b)
{
	int ret;

	if (e->idx < 0 || e->idx >= W5_INSTANCES || !b->queue_depth)
		return W5_BAD_PARAM;

	w5_op_begin((enc_standard(c) << 16) | e->idx);
	e->cfg = c;
	e->task_vpu = b->task_vpu;
	e->task_size = b->task_size;
	e->rd = c->bs_vpu;
	e->wr = c->bs_vpu;
	e->sram_base = b->sram_base;
	e->sram_size = b->sram_size;
	e->queue_status = 0;
	e->first_report = true;

	w5_wr(0x114, lower_32_bits(b->work_vpu));
	w5_wr(0x118, b->work_size);
	w5_wr(0x124, BS_ENDIAN);
	w5_wr(0x128, c->ring_input);
	w5_wr(0x130, 0);
	w5_wr(0x13c, b->queue_depth - 1);
	w5_wr(0x140, b->sram_base);
	w5_wr(0x144, b->sram_size);
	w5_wr(0x148, c->ring_mode);
	w5_wr(0x194, 1);
	ret = w5_op_issue(ENC_CREATE, ~0u, NULL);
	w5_op_end();
	return ret;
}

int w5enc_seq_info(struct w5enc_state *e, struct w5enc_seq *s)
{
	int ret;

	w5_op_begin(enc_instance(e));
	ret = enc_query(0x40);
	if (!ret) {
		e->queue_status = w5_rd(ENC_QUEUE_REPORT);
		if (w5_rd(REPORT_OK) == 1) {
			s->warn = w5_rd(REPORT_WARN);
			s->err = 0;
		} else {
			s->warn = 0;
			s->err = w5_rd(REPORT_ERR);
			ret = W5_FAIL;
		}
		s->min_fb = w5_rd(0x11c);
		s->min_src = w5_rd(0x120);
		s->max_latency = w5_rd(0x16c);
	}
	w5_op_end();
	return ret;
}

/* SET_FB takes the frames seven at a time, the groups each a command: the first and the last marked, the indices named */
#define SET_FB_GROUP	7

int w5enc_set_fb(struct w5enc_state *e, const struct w5enc_fbs *f)
{
	const struct enc_cfg *c = e->cfg;
	u32 px = c->bit_depth > 8 ? 5 : 4;
	u32 first, last, i;
	int ret = W5_OK;

	if (!f->count || f->count > W5ENC_FB_MAX)
		return W5_BAD_FB;

	w5_op_begin(enc_instance(e));
	/* the layout all frames share: the luma stride, the picture, the line widths of the compressed frame (4 bytes per
	 * 16-step pixel, 5 above 8 bits) */
	w5_wr(0x118, 1u << 16 | f->stride);
	w5_wr(0x11c, ALIGN(c->width, c->codec == CODEC_AVC ? 16 : 8) << 16 | f->height);
	w5_wr(0x128, ALIGN(px * ALIGN(c->width, 16), 32) << 16 | (ALIGN(px * ALIGN(c->width / 2, 16), 32) & 0xffe0));
	w5_wr(0x1dc, (1u << 24) | !!f->ring_ref);
	w5_wr(0x12c, lower_32_bits(f->sub_sampled));
	w5_wr(0x130, f->sub_sampled_size);
	w5_wr(0x1d4, e->task_vpu);
	w5_wr(0x1d8, e->task_size);
	for (first = 0; first < f->count && !ret; first = last + 1) {
		last = min(first + SET_FB_GROUP, f->count) - 1;
		for (i = first; i <= last; i++) {
			u32 at = 0x10 * (i - first);

			w5_wr(0x1b4 + 4 * (i - first), lower_32_bits(f->mv[i]));
			w5_wr(0x13c + at, lower_32_bits(f->fbc_y[i]));
			w5_wr(0x140 + at, lower_32_bits(f->fbc_c[i]));
			w5_wr(0x134 + at, lower_32_bits(f->luma[i]));
			w5_wr(0x138 + at, lower_32_bits(f->chroma[i]));
		}
		if (!first && f->ring_ref) {	/* the ring's last luma and chroma bytes, in the first frame */
			w5_wr(0x1a4, lower_32_bits(f->luma[0]) + f->ring_luma - 1);
			w5_wr(0x1a8, lower_32_bits(f->chroma[0]) + f->ring_luma / 2 - 1);
		}
		w5_wr(0x120, first << 8 | last);
		w5_wr(0x104, (first ? 0 : 0x8) | (last == f->count - 1 ? 0x10 : 0));
		ret = w5_op_issue(ENC_SET_FB, ~0u, NULL);
	}
	w5_op_end();
	return ret;
}

int w5enc_sram(struct w5enc_state *e, u32 base, u32 size)
{
	w5_op_begin(-1);
	e->sram_base = base;
	e->sram_size = size;
	w5_op_end();
	return W5_OK;
}

int w5enc_stream_on(struct w5enc_state *e)
{
	w5_op_begin(-1);
	e->first_report = true;
	w5_op_end();
	return W5_OK;
}

int w5enc_queue(struct w5enc_state *e, u32 *pending, u32 *reports)
{
	w5_op_begin(-1);
	*pending = e->queue_status >> 16;
	*reports = e->queue_status & 0xffff;
	w5_op_end();
	return W5_OK;
}

int w5enc_bs(struct w5enc_state *e, u32 selector, u64 *rd, u64 *wr)
{
	int ret;

	w5_wr(0x110, enc_instance(e));
	w5_wr(0x11c, selector);
	ret = enc_query(6);
	if (!ret) {
		*rd = w5_rd(0x114);
		*wr = w5_rd(0x118);
	}
	return ret;
}

int w5enc_bs_update(struct w5enc_state *e, u64 addr, u32 size)
{
	int ret;

	w5_op_begin(enc_instance(e));
	w5_wr(0x118, size);
	w5_wr(0x11c, lower_32_bits(addr));
	w5_wr(0x120, BS_ENDIAN);
	ret = w5_op_issue(ENC_UPDATE_BS, ~0u, NULL);
	if (!ret)
		e->rd = addr;
	w5_op_end();
	return ret;
}

static void report_cycles(struct w5enc_state *e, struct enc_result *r)
{
	u32 start = r->tick[0];

	if (!e->first_report && (s32)(e->last_tick - start) > 0)
		start = e->last_tick;
	r->cycle_frame = (r->tick[6] - start) * CYCLE_PER_TICK;
	r->cycle_prepare = (r->tick[2] - r->tick[1]) * CYCLE_PER_TICK;
	r->cycle_process = (r->tick[4] - r->tick[3]) * CYCLE_PER_TICK;
	r->cycle_encode = (r->tick[6] - r->tick[5]) * CYCLE_PER_TICK;
	e->first_report = false;
	e->last_tick = r->tick[6];
}

int w5enc_result(struct w5enc_state *e, struct enc_result *r)
{
	int ret, i;

	w5_op_begin(enc_instance(e));
	ret = enc_query(2);
	if (ret)
		goto done;
	e->queue_status = w5_rd(ENC_QUEUE_REPORT);
	if (w5_rd(REPORT_OK) != 1) {
		r->err = w5_rd(REPORT_ERR);
		ret = r->err == 0x100 ? W5_VLC_FULL : W5_FAIL;
		goto done;
	}
	r->err = 0;
	r->warn = w5_rd(REPORT_WARN);
	/* the stream: its pointers, the bytes this picture added */
	r->rd = e->rd = w5_rd(0x114);
	r->wr = e->wr = w5_rd(0x118);
	r->bytes = w5_rd(0x14c);
	/* the picture: its kind and place in the stream, the frames it used */
	r->pic_type = w5_rd(0x124) & 0xffff;
	r->nut_vcl = w5_rd(0x15c);
	r->poc = w5_rd(0x128);
	r->gop_idx = w5_rd(0x150);
	r->pic_count = w5_rd(0x158);
	r->recon_idx = w5_rd(0x12c);
	r->src_idx = w5_rd(0x154);
	r->release_src = w5_rd(0x18c);
	r->skipped = w5_rd(0x134);
	/* its statistics */
	r->slices = w5_rd(0x130);
	r->n_intra = w5_rd(0x138);
	r->n_merge = w5_rd(0x13c);
	r->n_skip = w5_rd(0x144);
	r->avg_qp = w5_rd(0x148);
	r->dist_lo = w5_rd(0x164);
	r->dist_hi = w5_rd(0x168);
	r->r140 = w5_rd(0x140);
	r->r160 = w5_rd(0x160);
	r->r170 = w5_rd(0x170);
	r->r190 = w5_rd(0x190);
	for (i = 0; i < ARRAY_SIZE(r->tick); i++)
		r->tick[i] = w5_rd(0x1b8 + 4 * i);
	report_cycles(e, r);
done:
	w5_op_end();
	return ret;
}

int w5enc_debug(struct w5enc_state *e, u32 *info)
{
	int ret;

	w5_op_begin(enc_instance(e));
	ret = enc_query(0x61);
	if (!ret)
		*info = w5_rd(0x114);
	w5_op_end();
	return ret;
}

int w5enc_destroy(struct w5enc_state *e)
{
	u32 reason;
	int ret;

	if (w5_in_reset())		/* the VPU's clocks are off: its registers are not touched */
		return W5_OK;
	w5_op_begin(enc_instance(e));
	w5_wr(0x114, e->rd);
	w5_wr(0x118, e->wr);
	ret = w5_op_issue(ENC_DESTROY, ~0u, &reason);
	if (ret == W5_FAIL && reason == 0x1000)
		ret = W5_STILL_RUNNING;
	w5_op_end();
	return ret;
}
