// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Part "vdec": the decoder instance's life — create, stream on / off, destroy — its parameters, the VLC buffers of
 * the device and what core asks of the decoder side (§8.1–§8.3).
 */
#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include "vdec_priv.h"

#define VD_WORK_SIZE	0x31000

struct codec_buf vd_vlc[VD_VLC_BUFS];
int vd_vlc_holder[VD_VLC_BUFS] = { VD_VLC_FREE, VD_VLC_FREE, VD_VLC_FREE };

int vd_vlc_fill(void)
{
	char name[24];
	int i, ret;

	for (i = 0; i < VD_VLC_BUFS; i++) {
		snprintf(name, sizeof(name), "vde_tmp_%d", i);
		ret = codec_buf_alloc(CODEC_DEC, NULL, name, VD_VLC_FIRST, 0, 0, &vd_vlc[i]);
		if (ret)
			return ret;
	}
	return 0;
}

void vd_vlc_drop(void)
{
	int i;

	for (i = 0; i < VD_VLC_BUFS; i++)
		if (vd_vlc[i].size)
			codec_buf_free(CODEC_DEC, NULL, &vd_vlc[i]);
	memset(vd_vlc, 0, sizeof(vd_vlc));
	vd_vlc_release(-1);
}

int vdec_dev_open(void)
{
	return vd_vlc_fill();
}

void vdec_dev_close(void)
{
	vd_vlc_drop();
}

/* every decoder instance in the one table of w5 */
static struct vd_inst *vd_at(int idx)
{
	enum codec_side side;
	void *owner = w5_inst_owner(idx, &side);

	return owner && side == CODEC_DEC ? owner : NULL;
}

static bool vd_live(void)
{
	int i;

	for (i = 0; i < W5_INSTANCES; i++)
		if (vd_at(i))
			return true;
	return false;
}

bool vdec_busy(void)
{
	struct vd_inst *v;
	int i;

	for (i = 0; i < W5_INSTANCES; i++) {
		v = vd_at(i);
		if (v && v->state != VD_CREATED && v->state != VD_STOPPED)
			return true;
	}
	return false;
}

bool vdec_dump_set(u32 chn, bool out, const struct codec_dump *req)
{
	struct vd_inst *v;

	codec_lock();
	v = chn < W5_INSTANCES ? vd_at(chn) : NULL;
	if (v)
		codec_dump_set(&v->dump[out], req);
	codec_unlock();
	return v;
}

void vdec_fw_dump(const char *dir)
{
	char path[0x40];
	struct vd_inst *v;
	int i;

	codec_lock();
	for (i = 0; i < W5_INSTANCES; i++) {
		v = vd_at(i);
		if (!v)
			continue;
		if (!v->work.size) {
			pr_info("codec: fw_dbg: decoder channel %d has no firmware instance\n", i);
			continue;
		}
		snprintf(path, sizeof(path), "%s/fw_vde_work_%d.data", dir, i);
		VcodecDumpBuffer(path, v->work.size, v->work.vpu, (u32)(uintptr_t)v->work.va, v->work.size);
	}
	codec_unlock();
}

int vdec_proc_ctx_show(void *seq_file, int dev_id, long ctx)
{
	struct seq_file *s = seq_file;
	struct vd_inst *v;
	int i, shown = 0;

	codec_lock();
	for (i = 0; i < W5_INSTANCES; i++) {
		v = vd_at(i);
		if (!v || (ctx >= 0 && ctx != i))
			continue;
		shown++;
		seq_printf(s, "Vdec Dev%d-Ctx%d Info\n", dev_id, i);
		seq_puts(s, "    Resolution   Type State:Dev/Ctx  Miu  Count:(Dec ERR WARN)   DispFlag\n");
		seq_printf(s, " Inf:%4dx%4d       %s    %2d/%2d       %2d     %d      %d     %d     %04x\n",
			   v->cmd.sequence.width, v->cmd.sequence.height, v->pic_type ? "P" : "I", v->state,
			   v->run, v->work.heap == CODEC_HEAP_PROTECT, v->frames, v->errors, v->warnings,
			   v->cmd.held);
		vd_stat_show(s, v);
	}
	codec_unlock();
	return shown;
}

int vdec_proc_dev_show(void *seq_file, int dev_id)
{
	const struct dec_pic *p;
	struct vd_inst *v;
	u32 ow, oh;
	int i;

	codec_lock();
	for (i = 0; i < W5_INSTANCES; i++) {
		v = vd_at(i);
		if (!v)
			continue;
		p = &v->pic;	/* scale, crop, tiles and skip as the last DecodeOneFrame gave them */
		/* the output size: the caller's, or the output configuration's scale, else the stream's */
		ow = v->mhal_bufs && !v->out.scale_on ? v->cmd.sequence.width : p->out_w;
		oh = v->mhal_bufs && !v->out.scale_on ? v->cmd.sequence.height : p->out_h;
		seq_printf(seq_file, "  %s    %2d   %2d  %4d  %4d    %d           %d|%d         %d          %d       %4d"
			   "      %4d   %4d    %4d    %4d    %4d       %d     (%d %d %d)\n",
			   v->codec == CODEC_HEVC ? "H265" : "H264", dev_id, i, v->cmd.sequence.width,
			   v->cmd.sequence.height, v->cmd.open.input_mode, v->inplace, v->mv_range, p->tiled,
			   v->mhal_bufs, ow, oh, p->crop_left, p->crop_top,
			   p->crop_right + 1 - p->crop_left, p->crop_bottom + 1 - p->crop_top, p->skip_mode,
			   v->frames, v->errors, v->warnings);
	}
	codec_unlock();
	return 0;
}

int MHAL_VDEC_CreateInstance(void *dev, u32 codec, void **inst)
{
	struct vd_inst *v;

	if (!dev || !inst)
		return VD_NULL;
	v = kzalloc(sizeof(*v), GFP_KERNEL);
	if (!v)
		return VD_NULL;
	v->codec = codec ? CODEC_HEVC : CODEC_AVC;
	v->cmd.idx = w5_inst_get(CODEC_DEC, v);
	if (v->cmd.idx < 0) {
		kfree(v);
		return VD_BAD_ARG;
	}
	codec_mem_count++;
	v->cmd.open.codec = ~0u;	/* until StreamOn: the slot has no standard, */
	v->cmd.open.input_mode = 2;	/* picture-end input: no ring yet, nothing sent for its pointers */
	v->mv_range = 0x100;
	v->state = VD_CREATED;
	*inst = v;
	return VD_OK;
}
EXPORT_SYMBOL(MHAL_VDEC_CreateInstance);

int MHAL_VDEC_DestroyInstance(void *inst)
{
	struct vd_inst *v = inst;

	if (!v)
		return VD_NULL;
	/* an instance still streaming is stopped, a stopped one's pictures given back */
	if (v->state >= VD_STREAMING && v->state <= VD_SEQ_CHANGED)
		MHAL_VDEC_StreamOff(v);
	if (v->state == VD_STOPPED)
		MHAL_VDEC_SeqDeinit(v);
	vd_vlc_release(v->cmd.idx);
	codec_lock();
	w5_inst_put(v->cmd.idx);
	/* with the last decoder gone the VLC buffers go back to their first size */
	if (!vd_live()) {
		vd_vlc_drop();
		vd_vlc_fill();
	}
	codec_unlock();
	kfree(v);
	codec_mem_count--;
	return VD_OK;
}
EXPORT_SYMBOL(MHAL_VDEC_DestroyInstance);

int MHAL_VDEC_StreamOn(void *inst, void *p)
{
	struct vd_inst *v = inst;
	struct dec_open *o;
	u32 input_mode;
	char name[24];
	int ret;

	if (!v || !p)
		return VD_NULL;
	/* a created or stopped-and-released instance only, up to 4 extra display pictures */
	if (!vd_param_is(p, 0x40, 2) || v->state != VD_CREATED || vd_u32(p, 0x38) > 4)
		return VD_BAD_ARG;
	o = &v->cmd.open;
	input_mode = o->input_mode;	/* SetParam 0x80020004 may come first */
	v->mhal_bufs = *((u8 *)p + 0x30);
	v->max_ref = vd_u32(p, 0x34);
	v->extra_disp = vd_u32(p, 0x38);
	v->es_va = (void *)(uintptr_t)vd_u32(p, 0x28);

	snprintf(name, sizeof(name), "vde_work_%d", v->cmd.idx);
	ret = codec_buf_alloc(CODEC_DEC, NULL, name, VD_WORK_SIZE, 0, CODEC_BUF_PROTECT_FIRST | CODEC_BUF_MAP, &v->work);
	if (ret)
		return VD_BAD_ARG;

	*o = (struct dec_open) {
		.codec = v->codec,
		.es_vpu = (u64)vd_u32(p, 0x14) << 32 | vd_u32(p, 0x10),
		.es_size = vd_u32(p, 0x18),
		.out_mode = v->mhal_bufs,
		.input_mode = input_mode,
		.work_vpu = v->work.vpu, .work_size = v->work.size,
		.temp_vpu = vd_vlc[0].vpu, .temp_size = vd_vlc[0].size,
		.cbcr_interleave = 1,
		.stream_endian = 0x10,
		.queue_depth = 1,
	};
	ret = w5dec_create(&v->cmd);
	if (ret) {
		codec_buf_free(CODEC_DEC, v, &v->work);
		return VD_BAD_ARG;
	}
	w5dec_bs_set(&v->cmd, v->cmd.wr, 0, false);	/* an open-ended stream */
	v->stream_end = false;
	v->state = VD_STREAMING;
	v->run = 0;
	return VD_OK;
}
EXPORT_SYMBOL(MHAL_VDEC_StreamOn);

int MHAL_VDEC_StreamOff(void *inst)
{
	struct vd_inst *v = inst;
	struct dec_result res;

	if (!v)
		return VD_NULL;
	if (v->state < VD_STREAMING || v->state > VD_SEQ_CHANGED)
		return VD_BAD_ARG;
	w5dec_bs_set(&v->cmd, v->cmd.wr, 0, true);
	/* a picture still in the firmware: its report taken, its VLC buffer given back, and the close tried again */
	while (w5dec_destroy(&v->cmd) == W5_STILL_RUNNING) {
		msleep(100);
		if (!w5dec_result(&v->cmd, &res))
			vd_vlc_back(res.vlc_used);
	}
	vd_fb_release(v, false);
	codec_buf_free(CODEC_DEC, v, &v->work);
	/* with a sequence its pictures stay until SeqDeinit */
	v->state = v->state < VD_SEQ_DONE ? VD_CREATED : VD_STOPPED;
	v->wait = VD_NONE;
	v->header_done = false;
	return VD_OK;
}
EXPORT_SYMBOL(MHAL_VDEC_StreamOff);

/*
 * SetParam 0x8002000a: the display byte, then the scaler, then the crop, each kept as soon as it passes — a refused
 * crop leaves the scaler just set
 */
static int vd_output_set(struct vd_inst *v, const u8 *p)
{
	struct vd_output *o = &v->out;
	u32 sw = vd_u32(p, 0x10), sh = vd_u32(p, 0x14);
	u32 cx = vd_u32(p, 0x1c), cy = vd_u32(p, 0x20), cw = vd_u32(p, 0x24), ch = vd_u32(p, 0x28);

	if (v->mhal_bufs != 1)
		return VD_UNSUPP;
	o->tiled = p[8];
	if (p[0xc] && (!sw || !sh || (sw | sh) & 1))
		return VD_BAD_ARG;
	o->scale_on = p[0xc];
	o->scale_w = sw;
	o->scale_h = sh;
	if (p[0x18] && (!cw || !ch || (cx | cw) & 15 || (cy | ch) & 1))
		return VD_BAD_ARG;
	o->crop_on = p[0x18];
	o->crop_x = cx;
	o->crop_y = cy;
	o->crop_w = cw;
	o->crop_h = ch;
	return VD_OK;
}

/* a parameter call, in any state: a known id, and for the ids that act, their one struct {size, version 1} */
static int vd_param_check(u32 id, const void *p)
{
	u32 size;

	if (id <= 0x80020000 || id > 0x8002000f)
		return VD_UNSUPP;
	switch (id) {
	case 0x80020001: size = 0x10; break;
	case 0x80020004: size = 0xc; break;
	case 0x8002000a: size = 0x2c; break;
	default: return VD_OK;
	}
	return vd_param_is(p, size, 1) ? VD_OK : VD_BAD_ARG;
}

int MHAL_VDEC_SetParam(void *inst, u32 id, void *p)
{
	struct vd_inst *v = inst;
	u32 mode;
	int ret;

	if (!v || !p)
		return VD_NULL;
	ret = vd_param_check(id, p);
	if (ret)
		return ret;
	switch (id) {
	case 0x80020001:
		mode = vd_u32(p, 8);
		if (mode >= 3 || (mode && v->mhal_bufs))	/* in-place pictures need the caller's buffers */
			return VD_BAD_ARG;
		v->inplace = mode;
		v->mv_range = vd_u32(p, 0xc);
		break;
	case 0x80020004:
		mode = vd_u32(p, 8);
		if (mode > 1)
			return VD_BAD_ARG;
		v->cmd.open.input_mode = mode ? 2 : 0;
		break;
	case 0x8002000a:
		return vd_output_set(v, p);
	}
	return VD_OK;
}
EXPORT_SYMBOL(MHAL_VDEC_SetParam);

int MHAL_VDEC_GetParam(void *inst, u32 id, void *p)
{
	struct vd_inst *v = inst;
	const struct vd_output *o = &v->out;
	u8 *b = p;
	int ret;

	if (!v || !p)
		return VD_NULL;
	ret = vd_param_check(id, p);
	if (ret)
		return ret;
	switch (id) {
	case 0x80020001:
		vd_put(p, 8, v->inplace);
		vd_put(p, 0xc, v->mv_range);
		break;
	case 0x80020004:
		vd_put(p, 8, v->cmd.open.input_mode == 2);
		break;
	case 0x8002000a:
		b[8] = o->tiled;
		b[0xc] = o->scale_on;
		vd_put(p, 0x10, o->scale_w);
		vd_put(p, 0x14, o->scale_h);
		b[0x18] = o->crop_on;
		vd_put(p, 0x1c, o->crop_x);
		vd_put(p, 0x20, o->crop_y);
		vd_put(p, 0x24, o->crop_w);
		vd_put(p, 0x28, o->crop_h);
		break;
	}
	return VD_OK;
}
EXPORT_SYMBOL(MHAL_VDEC_GetParam);

/* in mi_vdec's table, not served by this mhal */
int MHAL_VDEC_QueryBufSize(void *inst, void *p) { return VD_UNSUPP; }
EXPORT_SYMBOL(MHAL_VDEC_QueryBufSize);
int MHAL_VDEC_GetEngStatus(void *inst, void *p) { return VD_UNSUPP; }
EXPORT_SYMBOL(MHAL_VDEC_GetEngStatus);
int MHAL_VDEC_DecodeAddInBuff(void *inst, void *p) { return VD_UNSUPP; }
EXPORT_SYMBOL(MHAL_VDEC_DecodeAddInBuff);
int MHAL_VDEC_DecodeCancel(void *inst) { return VD_UNSUPP; }
EXPORT_SYMBOL(MHAL_VDEC_DecodeCancel);
int MHAL_VDEC_CheckInstanceStatus(void *inst, void *p) { return VD_UNSUPP; }
EXPORT_SYMBOL(MHAL_VDEC_CheckInstanceStatus);
