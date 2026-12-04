// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/* Encoder instance lifetime and ownership of the firmware buffers. */
#include <linux/delay.h>
#include <linux/slab.h>
#include <mhal/params.h>
#include "venc_priv.h"

#define VE_SRAM_BASE 0x26800
struct ve_inst *ve_at(int idx)
{
	enum codec_side side;
	void *owner = w5_inst_owner(idx, &side);

	return owner && side == CODEC_ENC ? owner : NULL;
}

bool venc_busy(void)
{
	int i;

	for (i = 0; i < W5_INSTANCES; i++) {
		struct ve_inst *v = ve_at(i);

		if (v && READ_ONCE(v->state) > VE_NEW)
			return true;
	}
	return false;
}

bool venc_dump_set(u32 chn, bool out, const struct codec_dump *req)
{
	struct ve_inst *v;

	codec_lock();
	v = chn < W5_INSTANCES ? ve_at(chn) : NULL;
	if (v)
		codec_dump_set(&v->dump[out], req);
	codec_unlock();
	return v;
}

int ve_create(void *dev, void **out, u32 codec)
{
	struct ve_inst *v;

	if (!dev || !out)
		return VE_NULL;
	v = kzalloc(sizeof(*v), GFP_KERNEL);
	if (!v)
		return VE_NULL;
	enc_cfg_defaults(&v->cfg, codec ? CODEC_HEVC : CODEC_AVC);
	v->cmd.cfg = &v->cfg;
	v->state = VE_NEW;
	v->bs_selector = 1;
	codec_lock();
	v->cmd.idx = w5_inst_get(CODEC_ENC, v);
	codec_unlock();
	if (v->cmd.idx < 0) {
		kfree(v);
		return VE_ARG;
	}
	codec_mem_count += VE_MEM_CNT_CHANNEL;
	*out = v;
	return VE_OK;
}

static int take(struct ve_inst *v, struct codec_buf *b, const char *label,
		int frame, u32 size, u32 fallback, u32 flags)
{
	char name[24];

	if (frame >= 0)
		snprintf(name, sizeof(name), "ven_%s_%d_%d", label, v->cmd.idx, frame);
	else
		snprintf(name, sizeof(name), "ven_%s_%d", label, v->cmd.idx);

	return codec_buf_alloc(CODEC_ENC, flags & CODEC_BUF_PROTECT_ONLY ? NULL : v,
			       name, size, fallback, flags, b);
}

/* the instance's buffers, last taken first */
static void release_buffers(struct ve_inst *v)
{
	int i;

	codec_buf_free(CODEC_ENC, v, &v->common);
	codec_buf_free(CODEC_ENC, v, &v->task);
	codec_buf_free(CODEC_ENC, v, &v->rdo);
	codec_buf_free(CODEC_ENC, v, &v->fbc_c);
	codec_buf_free(CODEC_ENC, v, &v->fbc_y);
	codec_buf_free(CODEC_ENC, v, &v->mv);
	for (i = W5ENC_FB_MAX - 1; i >= 0; i--)
		codec_buf_free(CODEC_ENC, v, &v->recon[i]);
	codec_buf_free(CODEC_ENC, v, &v->work);
}

static u32 pool_size(u32 frame_size, u32 count)
{
	return ALIGN(frame_size * count, 0x1000) + 0x1000;
}

static int setup_references(struct ve_inst *v, u32 count)
{
	u32 width = v->cfg.width;
	u32 height = ALIGN(v->cfg.height, v->cfg.codec == CODEC_AVC ? 16 : 8);
	u32 stride = w5_stride(width, W5_FB_COMPRESSED);
	/* a reference buffer: the rows rounded to 16, and 256 rows more for the ring; with the ring, a width whose 16-step
	 * stride is short of the 32-step one takes the 32-step stride and 4 rows more of luma */
	u32 lines = ALIGN(v->cfg.height, 16) + (v->ring_ref ? 256 : 0);
	u32 rec_stride = ALIGN(stride, 32);
	u32 more_rows = v->ring_ref && stride != rec_stride ? 4 : 0;
	u32 rec = ALIGN(w5_fb_size(rec_stride, lines, W5_FB_COMPRESSED) + more_rows * rec_stride, 0x1000);
	u32 mv = ALIGN(width, 64) / 64 * (ALIGN(height, 64) / 64) * 128;
	/* the compression tables and the quarter-size picture: from the picture in steps of 8 */
	u32 w8 = ALIGN(width, 8), h8 = ALIGN(v->cfg.height, 8);
	u32 ty = ALIGN(w8, 256) * ALIGN(h8, 16) / 32;
	u32 tc = ALIGN(w8 / 2, 256) * ALIGN(h8, 16) / 32;
	u32 rdo = v->cfg.codec == CODEC_AVC ? ALIGN(w8 / 4, 32) * ALIGN(h8 / 4, 4) : ALIGN(w8 / 4, 16) * ALIGN(h8 / 4, 8);
	struct w5enc_fbs fb = {
		.count = count, .stride = rec_stride, .height = height,
		.fb_kind = W5_FB_COMPRESSED, .ring_ref = v->ring_ref,
		.sub_sampled_size = rdo, .ring_luma = v->ring_ref ? rec_stride * lines : 0,
	};
	u32 i, alloc_count;

	if (!count || count > W5ENC_FB_MAX)
		return W5_BAD_FB;
	alloc_count = count - !!v->ring_ref;
	for (i = 0; i < alloc_count; i++) {
		if (take(v, &v->recon[i], "rec", i, rec, 0, 0))
			return W5_NO_RESOURCE;
		fb.luma[i] = v->recon[i].vpu;
		fb.chroma[i] = w5_fb_chroma(fb.luma[i], rec_stride, lines + more_rows);
	}
	if (take(v, &v->mv, "mv", -1, pool_size(mv, count), 0, 0) ||
	    take(v, &v->fbc_y, "fcty", -1, pool_size(ty, count), 0, 0) ||
	    take(v, &v->fbc_c, "fctc", -1, pool_size(tc, count), 0, 0) ||
	    take(v, &v->rdo, "rdo", -1, pool_size(rdo, count), 0, 0))
		return W5_NO_RESOURCE;
	if (v->work.heap != CODEC_HEAP_PROTECT) {
		if (take(v, &v->task, "task", -1, v->cmd.task_size, 0, 0))
			return W5_NO_RESOURCE;
		v->cmd.task_vpu = v->task.vpu;
	}
	fb.sub_sampled = v->rdo.vpu;
	for (i = 0; i < count; i++) {
		fb.mv[i] = v->mv.vpu + i * mv;
		fb.fbc_y[i] = v->fbc_y.vpu + i * ty;
		fb.fbc_c[i] = v->fbc_c.vpu + i * tc;
	}
	return w5enc_set_fb(&v->cmd, &fb);
}

static void firmware_options(struct ve_inst *v)
{
	u16 hevc, avc;
	u8 *options = (u8 *)v->work.va + VE_FW_PARAM;

	venc_minqp_scaling(&hevc, &avc);
	put_unaligned_le16(v->cfg.codec == CODEC_AVC ? avc : hevc, options + 0x34);
	put_unaligned_le16(mhal_param_venc_rc_scene_recover, options + 0x36);
	put_unaligned_le16(min(mhal_param_venc_rc_bitrate_tol, 15u), options + 0x38);
	options[0x3a] = mhal_param_venc_change_rc_force_i;
	codec_buf_flush(CODEC_ENC, &v->work, VE_FW_PARAM, 0x3c);
}

/* the VUI, SEI and user-data buffer: taken by the first SetParam of one of them or by STREAM_ON, kept until stop */
int ve_take_inst_buf(struct ve_inst *v)
{
	if (v->common.va)
		return 0;
	if (take(v, &v->common, "inst", -1, 0x1000, 0, CODEC_BUF_ZERO) || !v->common.va)
		return -1;
	return 0;
}

void ve_write_vui(struct ve_inst *v)
{
	u32 len;

	if (!v->common.va)
		return;
	len = enc_vui_write(&v->cfg, v->common.va, ve_vui_area(v));
	if (len)
		codec_buf_flush(CODEC_ENC, &v->common, 0, len);
}

/* one payload type's part of the SEI area after the VUI */
void ve_write_sei(struct ve_inst *v, u32 type)
{
	u32 at, len;

	if (!v->common.va)
		return;
	len = enc_sei_write(&v->cfg, type, (u8 *)v->common.va + ve_vui_area(v), &at);
	if (len)
		codec_buf_flush(CODEC_ENC, &v->common, ve_vui_area(v) + at, len);
}

int ve_start(struct ve_inst *v)
{
	struct w5enc_seq seq = {};
	struct w5enc_bufs buf = {
		.work_size = VE_FW_WORK, .sram_base = VE_SRAM_BASE,
		.sram_size = codec_limits()->sram_enc, .queue_depth = 3,
	};
	int ret, attempt;

	if (v->state != VE_NEW)
		return VE_STATE;
	ret = enc_cfg_check(&v->cfg, codec_limits());
	if (ret)
		return ret == W5_UNSUPPORTED ? VE_UNSUPPORTED : VE_ARG;
	ret = take(v, &v->work, "work_ven_task", -1, 0x31000, 0,
		   CODEC_BUF_PROTECT_ONLY | CODEC_BUF_ZERO);
	if (ret && take(v, &v->work, "work", -1, VE_FW_WORK, 0, CODEC_BUF_ZERO))
		goto failed;
	if (!v->work.va)
		goto failed;
	v->state = VE_WORK;
	firmware_options(v);
	buf.work_vpu = v->work.vpu;
	buf.param_vpu = v->work.vpu + VE_FW_PARAM;
	if (v->work.heap == CODEC_HEAP_PROTECT)
		buf.task_vpu = v->work.vpu + VE_FW_WORK;
	ret = w5enc_create(&v->cmd, &v->cfg, &buf);
	if (ret)
		goto failed;
	v->state = VE_OPEN;
	w5enc_sram(&v->cmd, buf.sram_base, buf.sram_size);
	w5enc_stream_on(&v->cmd);
	for (attempt = 0; ; attempt++) {
		ret = w5enc_init_seq(&v->cmd, &v->cfg);
		if (ret != W5_QUEUE_FULL || attempt == 10)
			break;
		msleep(5);
	}
	if (ret)
		goto failed;
	v->state = VE_WAIT;
	/* the firmware reports the sequence some milliseconds after SET_PARAM: asked after 3 ms, up to 30 times */
	for (attempt = 0; ; attempt++) {
		usleep_range(3000, 3000 + 10);
		ret = w5enc_seq_info(&v->cmd, &seq);
		if (!ret || attempt == 29)
			break;
	}
	if (ret)
		goto failed;
	v->state = VE_SEQUENCE;
	if (seq.min_fb > VE_REF_MAX || setup_references(v, seq.min_fb))
		goto failed;
	if (ve_take_inst_buf(v))
		goto failed;
	ve_write_vui(v);
	v->cfg.change |= ENC_CH_VUI;
	v->phase = 0;
	v->force_next_idr = true;
	v->since_i = 0;
	v->fires = 0;
	v->state = VE_STREAMING;
	return VE_OK;

failed:
	ve_stop(v);
	return VE_ARG;
}

int ve_stop(struct ve_inst *v)
{
	int ret = W5_OK;

	/* the firmware refuses the destroy while a picture runs: its result taken, asked again after 100 ms until it ends */
	while (v->state >= VE_OPEN && (ret = w5enc_destroy(&v->cmd)) == W5_STILL_RUNNING) {
		struct enc_result r;

		msleep(100);
		w5enc_result(&v->cmd, &r);
	}
	if (ret)
		return VE_REPORT;
	v->state = VE_NEW;
	v->phase = 0;
	v->drop = false;
	v->output_full = false;
	release_buffers(v);
	ve_clear_user(v);
	return VE_OK;
}

int ve_destroy(struct ve_inst *v)
{
	int ret;

	if (!v)
		return VE_NULL;
	codec_lock();
	ret = ve_stop(v);
	if (!ret)
		w5_inst_put(v->cmd.idx);
	codec_unlock();
	if (!ret) {
		kfree(v);
		codec_mem_count -= VE_MEM_CNT_CHANNEL;
	}
	return ret;
}
