// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/* Per-picture validation, submission and collection. */
#include <linux/delay.h>
#include <linux/string.h>
#include "venc_priv.h"

static u32 write_user_nal(const struct ve_inst *v, const struct ve_user *entry, u8 *dst)
{
	const u32 payload = entry->len + 16;
	u32 length = payload, pos = 0;

	dst[pos++] = 0;
	dst[pos++] = 0;
	dst[pos++] = 0;
	dst[pos++] = 1;
	if (v->cfg.codec == CODEC_AVC) {
		dst[pos++] = 6;
	} else {
		dst[pos++] = 0x4e;
		dst[pos++] = 1;
	}
	dst[pos++] = 5;
	while (length >= 255) {
		dst[pos++] = 255;
		length -= 255;
	}
	dst[pos++] = length;
	memset(dst + pos, 0xaa, 16);
	pos += 16;
	memcpy(dst + pos, entry->data, entry->len);
	pos += entry->len;
	dst[pos++] = 0x80;
	return pos;
}

static void picture_metadata(struct ve_inst *v, struct enc_pic *pic)
{
	u32 off = ve_vui_area(v);

	pic->sei_vpu = v->common.vpu + off;
	pic->sei_len = sizeof(v->cfg.sei);
	off += pic->sei_len;
	if (v->user_count) {
		u8 *dst = (u8 *)v->common.va + off;
		u32 i;

		pic->user_vpu = v->common.vpu + off;
		for (i = 0; i < v->user_count; i++) {
			u32 len = v->user[i]->len;
			u32 head = v->cfg.codec == CODEC_AVC ? 8 : 9;

			if (head + 16 + len + (16 + len) / 255 > VE_USER_AREA - pic->user_len)
				break;
			pic->user_len += write_user_nal(v, v->user[i], dst + pic->user_len);
		}
		if (pic->user_len)
			codec_buf_flush(CODEC_ENC, &v->common, off, pic->user_len);
	}
}

static int source_picture(const struct ve_inst *v, const void *input, struct enc_pic *pic)
{
	const u8 *in = input;
	const struct enc_cfg *c = &v->cfg;
	u32 lines = ALIGN(c->height, 2);
	u32 start = get_unaligned_le16(in + 0x24);
	u32 stride = ve_get(in, 0x3c);
	u32 min_stride = ALIGN(c->width, 32);

	if (c->packed_fmt)
		min_stride *= 2;
	if (c->ring_input) {
		u32 window = get_unaligned_le16(in + 0x1c);

		if (c->ring_mode == 1 ? window != ALIGN(c->height / 2, 2) :
		    window < lines)
			return VE_ARG;
		lines = window;
		pic->ring_lines = window;
		pic->ring_start = start;
		pic->ring_sync_mode = c->ring_mode;
	} else {
		start = 0;
	}
	if (stride < min_stride || (stride & 31) ||
	    (u64)lines * stride > ve_get(in, 0x38))
		return VE_ARG;
	pic->src_stride = stride;
	pic->src_idx = get_unaligned_le16(in + 0x1e);
	pic->src_y = ve_get64(in, 0x28) + (u64)stride * (start + c->crop_y) + c->crop_x;
	pic->src_cb = ve_get64(in, 0x40) + (u64)stride * (start + c->crop_y) / 2 + c->crop_x;
	pic->src_cr = U32_MAX;
	pic->ring_on = true;
	return VE_OK;
}

static int prepare_picture(struct ve_inst *v, void *input, struct enc_pic *pic)
{
	const struct enc_cfg *c = &v->cfg;
	u8 *in = input;
	bool idr = v->force_next_idr || in[0x14];
	u32 sram_size = ve_get(in, 0xbc);
	s32 qp = in[0xa4];

	if (!ve_rate_ok(c))
		return VE_UNSUPPORTED;
	if (ve_get(in, 0xc8) != 1)
		return VE_UNSUPPORTED;
	if (sram_size < codec_sram_min(CODEC_ENC, c->width))
		return VE_SRAM;
	pic->sram_base = ve_get(in, 0xb0);
	pic->sram_size = sram_size;
	w5enc_sram(&v->cmd, pic->sram_base, sram_size);
	if (source_picture(v, in, pic))
		return VE_ARG;

	in[0x14] = 0;
	pic->bs_vpu = ve_get64(in, 0x68);
	pic->bs_size = ve_get(in, 0x78);
	pic->force_type_on = idr;
	pic->force_type = idr ? 3 : 0;
	if (c->ref_mode == 3) {
		u32 use_period = c->ref_enhance + 1;
		u32 save_period = c->ref_pred ? use_period : c->intra_period;

		pic->longterm_ref = idr || (save_period && !(v->submitted_gop % save_period));
		pic->longterm_use = idr || (use_period && !(v->submitted_gop % use_period));
	}
	pic->force_qp_i = clamp(qp, c->qp_min_i, c->qp_max_i);
	pic->force_qp_p = clamp(qp, c->qp_min_p, c->qp_max_p);
	pic->force_qp_b = clamp(qp, c->qp_min_b, c->qp_max_b);
	pic->force_qp_on = !c->rc_on;
	pic->bs_flags = 1 | c->reencode << 16;
	pic->map_on = c->map_on;
	pic->map_vpu = c->lambda_on ? c->lambda_vpu : 0;
	pic->map_kinds = c->map_on ? c->map_vpu : 0;
	picture_metadata(v, pic);
	return VE_OK;
}

static void dump_input(struct ve_inst *v, const void *p)
{
	char dir[128], path[192];
	int count = codec_dump_take(&v->dump[0], dir, sizeof(dir));
	u32 y, c;

	if (!count)
		return;
	if (!v->yuv_path) {
		v->yuv_path = true;
		codec_mem_count++;
	}
	snprintf(path, sizeof(path), "%s/yuv_%ux%u_dev00_chn%02d_Cnt%d.yuv",
		 dir, v->cfg.width, v->cfg.height, v->cmd.idx, count);
	y = ve_get(p, 0x38);
	c = ve_get(p, 0x50);
	VcodecDumpBuffer(path, y, ve_get64(p, 0x28), 0, y);
	VcodecDumpBuffer(path, c, ve_get64(p, 0x40), 0, c);
	if (count == 1) {
		v->yuv_path = false;
		codec_mem_count--;
	}
}

/* an output piece of a frame fired while an ES dump is asked for */
void ve_es_piece(struct ve_inst *v, bool more)
{
	if ((!more || v->es_pieces) && codec_dump_left(&v->dump[1])) {
		v->es_pieces++;
		codec_mem_count++;
	}
}

/* the ES dump starts at the first I frame (reference type 0): a decoder can start the file at its first byte. The
 * frames before it are dropped, not written ahead of the I frame within its size (decided; mhal-vcodec.md §2.8) */
static void dump_output(struct ve_inst *v, const struct enc_result *r, u32 ref_type)
{
	char dir[128], path[192];
	int count;

	codec_mem_count -= v->es_pieces;
	v->es_pieces = 0;
	if (!v->es_on && ref_type != 0)
		return;
	count = codec_dump_take(&v->dump[1], dir, sizeof(dir));
	if (!count) {
		v->es_on = false;
		return;
	}
	v->es_on = true;
	if (!v->es_path) {
		v->es_path = true;
		codec_mem_count++;
	}
	snprintf(path, sizeof(path), "%s/es_dev00_chn%02d.es", dir, v->cmd.idx);
	VcodecDumpBuffer(path, r->bytes, r->rd, 0, r->bytes);
	if (count == 1) {
		v->es_on = v->es_path = false;
		codec_mem_count--;
	}
}

int ve_encode(struct ve_inst *v, void *p)
{
	struct enc_pic pic = {};
	u32 pending, reports;
	int ret, attempt;

	if (!v || !p)
		return VE_NULL;
	if (READ_ONCE(v->state) < VE_STREAMING)
		return 7;
	v->fire_calls++;
	v->fire_start = ve_now();
	v->start_gap = v->last_done ? v->fire_start - v->last_done : 0;
	ret = prepare_picture(v, p, &pic);
	if (ret)
		return ret;
	dump_input(v, p);
	for (attempt = 0; ; attempt++) {
		ret = w5enc_queue(&v->cmd, &pending, &reports);
		if (ret)
			return VE_REPORT;
		if (pending < 3)
			break;
		if (attempt == 10)
			return VE_QUEUE;
		msleep(5);
	}
	v->fire_mid++;
	ve_es_piece(v, false);
	if (v->cfg.change && !w5enc_change(&v->cmd, &v->cfg, v->common.vpu))
		enc_cfg_sent(&v->cfg);

	if (!pic.bs_size || (pic.bs_size & 15) || (pic.bs_vpu & 15))
		return VE_REPORT;
	/* The interrupt can arrive as soon as the VPU accepts the command. */
	w5_op_begin(-1);
	v->last_input = ve_get64(p, 0x28);
	v->bs_start = pic.bs_vpu;
	v->phase = 1;
	w5_op_end();
	v->fire_tries++;
	ret = w5enc_encode(&v->cmd, &pic);	/* the queue was polled above: a refusal now is not retried (§6.1) */
	if (ret)
		return ret == W5_QUEUE_FULL ? VE_QUEUE : VE_REPORT;
	v->fires++;
	v->submitted_gop = pic.force_type_on ? 1 : v->submitted_gop + 1;
	if (pic.map_kinds)
		v->map_frames++;
	v->fire_end = ve_now();
	v->force_next_idr = false;
	ve_clear_user(v);
	return VE_OK;
}

static u32 reference_type(struct ve_inst *v, const struct enc_result *r)
{
	u32 n;

	if (r->pic_type == 0 || r->pic_type == 5) {
		v->since_i = 1;
		v->last_gop_bytes = v->gop_bytes;
		v->gop_bytes = 0;
		return 0;
	}
	n = v->since_i++;
	if (v->cfg.ref_mode == 1)
		return (n & 1) ? 5 : 2;
	if (v->cfg.ref_mode == 2)
		return (n & 1) ? 5 : (n & 3) ? 4 : 2;
	if (v->cfg.ref_mode == 3) {
		u32 period = v->cfg.ref_enhance + 1;
		u32 pos = period ? n % period : 0;

		return !pos ? 1 : pos == period - 1 ? 5 : 4;
	}
	return n == 1 ? 1 : 2;
}

static void dropped(void *p)
{
	ve_put(p, 8, 2);
	put_unaligned_le64(0, p + 0x10);
	ve_put(p, 0x18, 0);
	memset(p + 0x20, 0, 0x38);
	ve_put(p, 0x4c, 6);
}

int ve_done(struct ve_inst *v, void *p)
{
	struct enc_result r = {};
	int ret;
	bool drop;
	u32 start;

	if (!v || !p)
		return VE_NULL;
	start = ve_now();
	v->done_calls++;
	w5_op_begin(-1);
	drop = v->drop;
	v->drop = false;
	w5_op_end();
	if (v->state < VE_STREAMING)		/* no STREAM_ON yet */
		return 7;
	ret = w5enc_result(&v->cmd, &r);
	if (drop || r.err == 0x700) {
		dropped(p);
		v->reports++;
		ve_record(v, start, &r, true);
		return VE_OK;
	}
	if (ret)
		return VE_REPORT;
	ve_put(p, 8, (r.warn & 0x800000) || (r.warn && r.warn <= 4) ? 0x800000 : 0);
	put_unaligned_le64((s64)(s32)r.rd, p + 0x10);
	ve_put(p, 0x18, r.bytes);
	ve_put(p, 0x20, 0);
	ve_put(p, 0x24, 0);
	ve_put(p, 0x28, 0);
	ve_put(p, 0x30, r.dist_lo);
	ve_put(p, 0x34, r.dist_hi);
	ve_put(p, 0x38, 0);
	ve_put(p, 0x3c, r.n_intra);
	ve_put(p, 0x40, r.n_merge + r.n_skip);
	ve_put(p, 0x44, r.n_skip);
	ve_put(p, 0x48, r.n_merge);
	ve_put(p, 0x4c, reference_type(v, &r));
	ve_put(p, 0x50, r.poc);
	*(u8 *)(p + 0x54) = r.avg_qp;
	v->reports++;
	v->phase = 0;			/* a picture reported: the phase goes back to 0; refused, dropped or early, it stays */
	v->last_type = r.pic_type;
	v->last_qp = (u8)r.avg_qp;
	v->last_size = r.bytes;
	v->gop_bytes += r.bytes;
	ve_record(v, start, &r, false);
	dump_output(v, &r, ve_get(p, 0x4c));
	return VE_OK;
}
