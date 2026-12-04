/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * HDR pipe buffer/engine lifecycle, HDR-linear AE conversion, and AE output work queue
 * [R isp-2 §8, isp-1 §7].
 */
#include "fmode.h"

struct hdr_ae_conv_in {
	u32 aperture;
	u32 shutter;
	u32 sgain;
	u32 igain;
	u32 short_shutter;
	u32 short_sgain;
	u32 short_igain;
	u32 hdr_ratio;
	u32 long_sh_max;
	u32 long_sh_min;
	u32 short_sh_max;
	u32 short_sh_min;
	u32 long_gn_max;
	u32 long_gn_min;
	u32 short_gn_max;
	u32 short_gn_min;
	u8 hdr_mode;
	u8 pad[3];
};

struct hdr_ae_conv_out {
	u32 reserved0;
	u32 long_shutter;
	u32 long_gain;
	u32 reserved1;
	u32 short_shutter;
	u32 short_gain;
};

/* The AE output a work item carries to the frame it is due on: the fields of struct isp_ae_out below, in order. */
static const u16 ae_out_fields[] = {
	offsetof(struct isp_ae_out, long_exp.shutter), offsetof(struct isp_ae_out, long_exp.sensor_gain),
	offsetof(struct isp_ae_out, long_exp.isp_gain), offsetof(struct isp_ae_out, short_exp.shutter),
	offsetof(struct isp_ae_out, short_exp.sensor_gain), offsetof(struct isp_ae_out, short_exp.isp_gain),
	offsetof(struct isp_ae_out, current_y), offsetof(struct isp_ae_out, avg_y),
	offsetof(struct isp_ae_out, deband_fps),
};

struct ae_out_wq_payload {
	u32 ch_id;
	u32 val[ARRAY_SIZE(ae_out_fields)];
	u16 fnum;
};

static u32 clamp_u32(u32 val, u32 lo, u32 hi)
{
	if (val < lo)
		return lo;
	if (val > hi)
		return hi;
	return val;
}

static u32 hdr_hw_prec_to_fmt(u32 hw_prec)
{
	switch (hw_prec) {
	case 0:
		return 0;
	case 1:
		return 1;
	case 3:
		return 2;
	case 10:
		return 6;
	case 2:
	default:
		return 3;
	}
}

int isp_hdr_alloc(u32 ch_id, void *open_attr, struct isp_channel *ch, struct isp_attr *inout_cfg)
{
	u32 open_mode, dbg_flags, hdr_dbg;
	u32 width, height, prec, size, stride;
	u32 imi_addr, pa = 0, miu = 0;
	void *va = NULL;

	if (!open_attr || !ch || !inout_cfg)
		return -1;

	open_mode = *(u32 *)((u8 *)open_attr + 0x1c);
	dbg_flags = isp_skip_flags;
	hdr_dbg = (dbg_flags >> 10) & 1;

	if (!((ch_id == 0 && !isp_mid_is_frame_mode(open_mode) && isp_mid_uses_hdr_pipe(open_mode)) ||
	      (hdr_dbg && isp_mid_is_frame_mode(open_mode) && g_tIspMidHandler.hdr_buf.miu == 0)))
		return 0;

	height = inout_cfg->in.height;
	width = inout_cfg->in.width;
	if (hdr_dbg) {
		inout_cfg->depth = 2;
		prec = 2;
	} else {
		prec = inout_cfg->depth;
	}

	/* a line is 16 bytes per 8 pixels at precision 2, else the width rounded up to 16 */
	if (prec == 2) {
		stride = ((width + 7U) / 8U) * 16U;
	} else if (prec <= 3) {
		stride = (width + 15U) & ~15U;
	} else {
		if (isp_mid_log_mask() & 2)
			printk("isp fmode: unsupported hdr precision %u\n", prec);
		return -1;
	}
	g_tIspMidHandler.hdr_buf.stride = stride;
	/* outside the debug capture the buffer is an eighth of the frame */
	size = stride * height;
	if (!hdr_dbg)
		size /= 8U;

	g_tIspMidHandler.hdr_buf.width = width;
	g_tIspMidHandler.hdr_buf.height = height;

	if (ch->imi != 0) {
		u32 rot = inout_cfg->rotation;

		if (DrvIsp_IMI_ReservedSize() == 0 ||
		    DrvIsp_RotEngineIsEnable(rot) ||
		    width > DrvIsp_IMI_GetWidthLimit()) {
			ch->imi = 0;
			*(u32 *)((u8 *)open_attr + 0x48) = 0;
		} else {
			g_tIspMidHandler.hdr_buf.size = DrvIsp_IMI_ReservedSize();
		}
	}

	imi_addr = *(u32 *)((u8 *)open_attr + 0x48);
	if (imi_addr == 0) {
		const void *mem_ops = *(const void **)((u8 *)open_attr + 0x28);

		if (isp_mid_alloc_dma(ch->owner, mem_ops, "HDR_BUF",
					 size, &pa, &va, &miu, 0) != 0) {
			memset(&g_tIspMidHandler.hdr_buf, 0, sizeof(g_tIspMidHandler.hdr_buf));
			if (isp_mid_log_mask() & 2)
				printk("isp fmode: hdr buffer alloc failed\n");
			return -1;
		}
		g_tIspMidHandler.hdr_buf.pa = pa;
		g_tIspMidHandler.hdr_buf.va = va;
		g_tIspMidHandler.hdr_buf.miu = miu;
		g_tIspMidHandler.hdr_buf.size = size;
		if (isp_skip_flags & (1U << 10))
			memset(va, 0, size);
	} else {
		g_tIspMidHandler.hdr_buf.miu = imi_addr;
		g_tIspMidHandler.hdr_buf.va = NULL;
		g_tIspMidHandler.hdr_buf.pa = imi_addr;
	}

	return 0;
}

int isp_hdr_free(u32 ch_id, struct isp_channel *ch)
{
	u32 mode = ch->mode;

	if (ch_id == 0 && !isp_mid_is_frame_mode(mode) && isp_mid_uses_hdr_pipe(mode)) {
		u32 miu = g_tIspMidHandler.hdr_buf.miu;
		void *va = g_tIspMidHandler.hdr_buf.va;

		if (miu && va)
			isp_mid_free_dma(ch->owner, miu, va,
					    g_tIspMidHandler.hdr_buf.size);
		memset(&g_tIspMidHandler.hdr_buf, 0, sizeof(g_tIspMidHandler.hdr_buf));
	}
	return 0;
}

int isp_hdr_start(u32 ch_id, void *open_attr, struct isp_channel *ch, struct isp_attr *inout_cfg)
{
	void *hal = DrvIsp_GetHandle();
	u32 open_mode;

	if (!open_attr || !ch || !inout_cfg)
		return -1;

	if (ch_id != 0)
		return 0;

	open_mode = *(u32 *)((u8 *)open_attr + 0x1c);
	if (isp_mid_is_frame_mode(open_mode))
		return 0;

	if (isp_mid_uses_hdr_pipe(open_mode)) {
		struct fmode_raw_store_cfg store_cfg;
		struct fmode_raw_fetch_cfg fetch_cfg;
		u32 width = inout_cfg->in.width;
		u32 height = inout_cfg->in.height;
		u32 hdr_w = g_tIspMidHandler.hdr_buf.width;
		u32 hdr_h = g_tIspMidHandler.hdr_buf.height;
		u32 hdr_stride = g_tIspMidHandler.hdr_buf.stride;
		u32 hdr_miu = g_tIspMidHandler.hdr_buf.miu;
		u32 prec = inout_cfg->depth;
		u32 bayer = inout_cfg->bayer_phase;

		if (hdr_w < width || hdr_h < height)
			return -1;

		DrvIsp_DMA_WdmaFifoConfig(hal, 1);

		memset(&store_cfg, 0, sizeof(store_cfg));
		store_cfg.pitch0 = hdr_stride;
		store_cfg.width = hdr_w;
		store_cfg.height = hdr_h;
		store_cfg.fmt = hdr_hw_prec_to_fmt(prec);
		store_cfg.bayer = bayer;
		store_cfg.addr0 = hdr_miu;
		store_cfg.comp_en = 1;
		store_cfg.ring_en = 1;
		store_cfg.hw_prec = prec;
		fmode_raw_store_hw(1, &store_cfg);

		DrvIsp_IMI_Enable(hal, ((u8)ch->imi), hdr_miu);
		if (ch->imi != 0) {
			u32 lines = (g_tIspMidHandler.hdr_buf.size + hdr_w - 1U) / hdr_w;

			DrvIsp_DMA_RingBufferSetSize(hal, 1, lines - 1U);
		}

		memset(&fetch_cfg, 0, sizeof(fetch_cfg));
		fetch_cfg.pitch = hdr_stride;
		fetch_cfg.width = hdr_w;
		fetch_cfg.height = hdr_h;
		fetch_cfg.fmt = hdr_hw_prec_to_fmt(prec);
		fetch_cfg.bayer = bayer;
		fetch_cfg.addr = hdr_miu;
		fetch_cfg.comp_en = 1;
		fetch_cfg.ring_en = 1;
		fetch_cfg.hdr_mode = inout_cfg->hdr;
		fmode_raw_fetch_hw(1, &fetch_cfg);
	}

	DrvIsp_RawStorePipeDisable(hal, 0);
	DrvIsp_RawFetchPipeDisable(hal, 0);
	return 0;
}

int isp_hdr_stop(u32 ch_id, struct isp_channel *ch)
{
	void *hal = DrvIsp_GetHandle();
	u32 mode;

	if (!ch || !hal)
		return -1;

	DrvIsp_DMA_DoubleBuffEnable(hal, ch_id, 0);
	mode = ch->mode;

	if (!isp_mid_is_frame_mode(mode)) {
		if (ch_id == 0 && isp_mid_uses_hdr_pipe(mode)) {
			DrvIsp_RawStorePipeDisable(hal, 1);
			DrvIsp_RawFetchPipeDisable(hal, 1);
			DrvIsp_DMA_CompressEnable(hal, 0);
			DrvIsp_DMA_FbcEnable(hal, 1, 0);
			DrvIsp_DMA_FbdEnable(hal, 1, 0);
			DrvIsp_DMA_WdmaFifoConfig(hal, 0);
			DrvIsp_HDREnable(hal, 0);
			DrvIsp_DMA_RingBufferEnable(hal, 1, 0);
			DrvIsp_WdmaSetFrameIndexMode(hal, 1, 0);
			DrvIsp_RdmaSetFrameIndexMode(hal, 1, 0);
		}
	} else {
		if (ch_id == 0 && isp_mid_uses_hdr_pipe(mode)) {
			DrvIsp_RawFetchPipeDisable(hal, 0);
			DrvIsp_RawFetchPipeDisable(hal, 1);
			DrvIsp_DMA_FbdEnable(hal, 0, 0);
			DrvIsp_DMA_FbdEnable(hal, 1, 0);
			DrvIsp_HDREnable(hal, 0);
			DrvIsp_DMA_RingBufferEnable(hal, 1, 0);
		} else {
			DrvIsp_RawFetchPipeDisable(hal, 0);
			DrvIsp_DMA_FbdEnable(hal, 0, 0);
		}
	}

	DrvIsp_DMA_DoubleBuffEnable(hal, ch_id, 1);
	DrvIsp_IMI_Enable(hal, 0, 0);
	return 0;
}

int isp_fmode_exposure_hdr_mode(u32 gain_mode, u32 sh_mode,
						  u32 open_mode, u8 *hdr_mode)
{
	if (!isp_mid_uses_hdr_pipe(open_mode)) {
		*hdr_mode = 0;
	} else if (gain_mode == 1) {
		if (sh_mode == 2)
			*hdr_mode = 2;
	} else if (gain_mode == 2) {
		if (sh_mode == 1)
			*hdr_mode = 3;
		else if (sh_mode == 2)
			*hdr_mode = 1;
	}
	return 0;
}

int isp_fmode_convert_exposure_values(const void *in_ptr, void *out_ptr)
{
	const struct hdr_ae_conv_in *in = in_ptr;
	struct hdr_ae_conv_out *out = out_ptr;

	if (in->hdr_mode == 0) {
		out->long_shutter = in->shutter;
		out->long_gain = in->sgain;
		return 0;
	}

	out->long_shutter = clamp_u32(in->shutter, in->long_sh_min, in->long_sh_max);
	out->short_shutter = clamp_u32((out->long_shutter << 10) / in->hdr_ratio,
				       in->short_sh_min, in->short_sh_max);

	{
		u32 gain = in->sgain;

		if (in->shutter > in->long_sh_max || in->shutter < in->long_sh_min)
			gain = (in->shutter * gain) / out->long_shutter;
		gain = clamp_u32(gain, in->long_gn_min, in->long_gn_max);
		out->long_gain = gain;
		out->short_gain = gain;
	}
	return 0;
}

int isp_fmode_convert_hdr_exposure(u32 pad, u32 open_mode, struct isp_channel *ch,
					  const u32 *short_sh_info, u32 short_gn_min,
					  u32 short_gn_max)
{
	struct hdr_ae_conv_in conv_in;
	struct hdr_ae_conv_out conv_out;
	u32 sh_info[4] = { 0, 0, 0, 0 };
	u32 gn_min = 0, gn_max = 0;
	u32 isp_gn_max, sensor_pad;
	bool hdr;

	if (!ch || !short_sh_info || pad > 0x10)
		return -1;

	memset(&conv_in, 0, sizeof(conv_in));
	memset(&conv_out, 0, sizeof(conv_out));

	conv_in.aperture = ch->ae_out.aperture;
	conv_in.shutter = ch->ae_out.long_exp.shutter;
	conv_in.sgain = ch->ae_out.long_exp.sensor_gain;
	conv_in.igain = ch->ae_out.long_exp.isp_gain;
	conv_in.short_shutter = ch->ae_out.short_exp.shutter;
	conv_in.short_sgain = ch->ae_out.short_exp.sensor_gain;
	conv_in.short_igain = ch->ae_out.short_exp.isp_gain;

	if (isp_mid_uses_hdr_pipe(open_mode)) {
		isp_fmode_exposure_hdr_mode(
			ch->plane.gain_ctrl_num,
			ch->plane.shutter_ctrl_num,
			open_mode & 0xff, &conv_in.hdr_mode);
	}

	/*
	 * In HDR the sensor's own limits are the long exposure's and the caller's are the short
	 * one's; in linear mode the caller's limits are the only exposure's.
	 */
	hdr = conv_in.hdr_mode != 0;
	sensor_pad = hdr ? pad + DrvIsp_Vif_GetHdrChOffset() : pad;
	DrvSensorGetShutterInfo(sensor_pad, sh_info);
	DrvSensorGetAEMinMaxGain(sensor_pad, &gn_min, &gn_max);
	isp_gn_max = isp_mid_is_rgbir(ch->inout.bayer_order) ? 0x3fffU : 0x3ffffU;

	/* the limits AE reads from the channel; shutters in ms, the short ones only in HDR */
	ch->ae_init.shutter_min = (u16)(sh_info[2] / 1000U);
	ch->ae_init.gain_min = (u16)(hdr ? gn_min : short_gn_min);
	ch->ae_init.short_shutter_min = hdr ? (u16)(short_sh_info[2] / 1000U) : 0;
	ch->ae_init.short_gain_min = hdr ? (u16)short_gn_min : 0;
	ch->ae_init.shutter_step = sh_info[3];
	ch->ae_init.short_shutter_step = hdr ? short_sh_info[3] : 0;
	ch->ae_init.digital_gain = 0x400;
	ch->ae_init.digital_gain_max = isp_gn_max;
	ch->ae_init.shutter_max = sh_info[1] / 1000U;
	ch->ae_init.gain_max = gn_max;
	ch->ae_init.short_shutter_max = hdr ? short_sh_info[1] / 1000U : 0;
	ch->ae_init.short_gain_max = hdr ? short_gn_max : 0;

	if (hdr) {
		conv_in.hdr_ratio = 0x2800;
		conv_in.long_sh_min = sh_info[2] / 1000U;
		conv_in.long_sh_max = sh_info[1] / 1000U;
		conv_in.long_gn_min = gn_min;
		conv_in.long_gn_max = gn_max;
		conv_in.short_sh_min = short_sh_info[2] / 1000U;
		conv_in.short_sh_max = short_sh_info[1] / 1000U;
		conv_in.short_gn_min = short_gn_min;
		conv_in.short_gn_max = short_gn_max;
	} else {
		conv_in.long_sh_min = short_sh_info[2] / 1000U;
		conv_in.long_sh_max = short_sh_info[1] / 1000U;
		conv_in.long_gn_min = short_gn_min;
		conv_in.long_gn_max = short_gn_max;
	}

	if (isp_fmode_convert_exposure_values(&conv_in, &conv_out) == 0) {
		u32 target_pad = pad;

		if (conv_in.hdr_mode != 0) {
			if (!(isp_skip_flags & 1U)) {
				DrvSensorSetUs(pad, conv_out.short_shutter);
				DrvSensorSetGain(pad, conv_out.short_gain);
			}
			target_pad = pad + DrvIsp_Vif_GetHdrChOffset();
		}
		if (!(isp_skip_flags & 1U)) {
			DrvSensorSetUs(target_pad, conv_out.long_shutter);
			DrvSensorSetGain(target_pad, conv_out.long_gain);
		}
	}
	return 0;
}

void isp_fmode_apply_exposure(const u32 *param)
{
	const struct ae_out_wq_payload *p = (const struct ae_out_wq_payload *)param;
	struct isp_channel *ch;
	u32 i;

	if (!p || p->ch_id >= FMODE_MAX_CHANNELS)
		return;

	ch = fmode_get_channel(p->ch_id);
	if (!fmode_ch_open(ch))
		return;

	for (i = 0; i < ARRAY_SIZE(ae_out_fields); i++)
		*(u32 *)((u8 *)&ch->ae_out + ae_out_fields[i]) = p->val[i];
	ch->ae_out.aperture = p->fnum;
}

void isp_fmode_queue_exposure(u32 ch_id, struct isp_channel *ch, u64 frame, u32 offset)
{
	struct ae_out_wq_payload payload;
	u32 is_fmode, i;

	if (ch_id >= FMODE_MAX_CHANNELS || !fmode_ch_open(ch))
		return;

	memset(&payload, 0, sizeof(payload));
	payload.ch_id = ch_id;
	for (i = 0; i < ARRAY_SIZE(ae_out_fields); i++)
		payload.val[i] = *(u32 *)((u8 *)&ch->ae_out + ae_out_fields[i]);
	payload.fnum = ch->ae_out.aperture;

	is_fmode = (u32)isp_mid_is_frame_mode(ch->inout.mode);
	isp_frame_enqueue_work(&ch->work, frame + offset,
		      (void (*)(void *))isp_fmode_apply_exposure, 8,
		      &payload, "AeOutParam", is_fmode | (offset << 16));
}
