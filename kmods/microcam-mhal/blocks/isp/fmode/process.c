/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * Frame-mode context switch, frame-done completion, IQ frame scheduling,
 * and MHalVpeIspProcess / DMA port entry points [R isp-2 §3.1, §8].
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include "fmode.h"

static void fmode_setup_wdr_local(struct isp_channel *ch, u16 w, u16 h)
{
	void *hal = DrvIsp_GetHandle();
	u32 wdr_miu;

	if (!ch || !hal)
		return;
	if (!ch->wdr.pa)
		return;
	wdr_miu = ch->wdr.miu;
	if (!wdr_miu)
		return;

	DrvIsp_Statistics1MiuSel(hal, wdr_miu >= isp_mid_miu_boundary());
	DrvIsp_WDRSetWdrMloadBuffer(hal, (wdr_miu + 0xfU) & 0x7ffffff0U);
	DrvIsp_WDRSetWdrLocalSizeEX(hal, w, h, 3, 3);
	DrvIsp_WDRMultipleFrameEnable(hal, isp_mid_is_frame_mode(ch->mode) == 1);
}

static void fmode_apply_iq_shadow(u32 ch_id, u32 half, u32 iq_slot, u32 hist_slot)
{
	u32 args[4] = { ch_id, iq_slot, hist_slot, half };

	isp_frame_apply_iq_shadow(args);
}

static int fmode_run_work_window(void *wq, u64 start_frame, u32 type)
{
	u64 min_frame = (start_frame < 17ULL) ? 1ULL : (start_frame - 16ULL);
	u64 f = start_frame;
	int ret = -1;

	while (f != 0) {
		ret = isp_frame_run_work(wq, 1, f, type, 1);
		if (ret == 0)
			break;
		if (f <= min_frame)
			break;
		f--;
	}
	return ret;
}

/*
 * Whether a 3A mask picks the channel's current frame: bit n stands for the n-th frame of each
 * period (a frame past bit 31 is never picked).
 */
static bool fmode_period_picks(struct isp_channel *ch, u32 mask)
{
	u32 period = ch->algo_period;
	u32 n = period ? (u32)ch->frame % period : 0;

	n &= 0xffU;
	return n < 32 && ((mask >> n) & 1U);
}

int isp_fmode_process_iq(u32 ch_id, struct isp_channel *ch, u32 force_ae, u32 force_flag)
{
	u32 frame_lo = (u32)ch->frame;
	u32 ctrl = ch->ctrl;
	bool has_sensor, ae_due, simple;
	u64 base_frame, vif_cnt = 0;
	u32 delay;
	u8 vif_ch = 0;

	if (ctrl & 0x33U)
		isp_frame_update_iq(ch, ch->stats.region, frame_lo);

	/*
	 * With a sensor the work is due on the sensor's next frame, late by its slower setting
	 * (shutter or gain); without one, on the channel's own frame.
	 */
	has_sensor = isp_mid_sensor_is_bound(ch->sensor);
	if (has_sensor) {
		vif_ch = isp_mid_sensor_to_vif(ch->sensor);
		vif_cnt = DrvVif_GetSensorFrmCnt64(isp_mid_channel_to_vif(ch));
		base_frame = vif_cnt + 1ULL;
		delay = max(ch->plane.gain_delay, ch->plane.shutter_delay) + 1U;
	} else {
		base_frame = ch->frame;
		delay = 1;
	}
	ch->vif_frame = vif_cnt;
	ch->vif_frame_done = vif_cnt;

	/* AE runs when forced or on a frame its mask picks */
	ae_due = (force_ae || fmode_period_picks(ch, ch->ae_phases)) &&
		 ((ctrl & 0x10U) || force_flag);

	if (ae_due && has_sensor && ch->ae_out.change)
		isp_frame_queue_sensor_exposure(vif_ch, ch, base_frame,
							ch->shutter_offset,
							ch->gain_offset);

	if ((ctrl & 3U) && ch->debug_freeze != 0xdb) {
		simple = ch->inout.simple_bayer != 0;
		if (!simple)
			isp_frame_queue_digital_gain(ch_id, ch, base_frame, delay);
		isp_frame_queue_iq_shadow(ch_id, ch, base_frame, delay, 0);
		if (!simple)
			isp_frame_queue_iq_shadow(ch_id, ch, base_frame, delay, 1);
	}

	if (ae_due)
		isp_fmode_queue_exposure(ch_id, ch, (u64)(frame_lo + 1U), 0);

	return 0;
}

void isp_fmode_frame_done(struct isp_channel *ch_hint, u32 event_arg)
{
	void *hal = DrvIsp_GetHandle();
	u16 last_fence, hw_fence;
	bool run_iq = false;

	if (!hal)
		return;

	last_fence = (u16)g_tIspMidHandler.last_fence;
	g_tIspMidHandler.done_count++;
	hw_fence = DrvIsp_GetRdmaFenceID(hal, 0);

	if ((u32)((u32)last_fence - (u32)hw_fence) <= 0x1fU)
		return;

	do {
		struct fmode_frame_ctx ctx;
		struct isp_channel *ch;
		u64 meta, last_meta;

		if (isp_fmode_ring_pop(g_tIspMidHandler.frame_ring, &ctx) < 0)
			return;

		ch = fmode_get_channel(ctx.channel);
		if (!fmode_ch_open(ch))
			return;

		if ((ch->ctrl & 0xcU) &&
		    ch->debug_freeze != 0xdb &&
		    ctx.mload_slot >= 0) {
			IspMLoadFreeFrame(ch->mload, ctx.mload_slot);
		}

		ch->frame++;
		{
			u32 now = isp_mid_time_now(1);
			u32 start = ch->start_time;

			ch->end_time = now;
			ch->proc_time = (now > start) ? (now - start) : 0;
		}
		ch->hw_time = event_arg >> 20;
		ch->done_fence = ctx.fence_id;
		g_tIspMidHandler.last_fence = ctx.fence_id;
		meta = ((u64)ctx.meta_hi << 32) | ctx.meta_lo;
		ch->meta_done = meta;
		last_meta = ch->meta_frame;

		if (meta <= last_meta) {
			u64 vif_cnt;

			if (ctx.stats_info[0] != 0)
				memcpy(ch->stats.region, ctx.stats_info,
				       sizeof(ctx.stats_info));

			ch->done++;
			DrvIsp_HDRReadDynamicAlign(hal, 0, ch->hdr_align);
			if ((ch->ctrl & 1U) &&
			    ch->stats.region[STAT_NE] != 0) {
				DrvIsp_DNRReadIQNoiseEst(hal, 0, ch->ne_out,
							 (const u16 *)ch->stats.region[STAT_NE]);
			}

			if (ch->ctrl & 0x10U)
				fmode_run_work_window(&ch->work,
						      ch->frame, 8);

			vif_cnt = DrvVif_GetSensorFrmCnt64(isp_mid_channel_to_vif(ch));
			ch->vif_frame = vif_cnt;

			if (!(isp_skip_flags & 2U)) {
				u64 hint_frame;

				if (vif_cnt != ch->vif_frame_done || vif_cnt == 0)
					run_iq = true;

				hint_frame = ch_hint ? ch_hint->frame :
						       ch->frame;
				if ((ch->ctrl & 0x70U) &&
				    (ch->cus3a & 0x1aU) &&
				    (hint_frame > 1ULL ||
				     !DrvIsp_RotEngineIsEnable(ch->inout.rotation))) {
					isp_stats_signal_frame(ctx.channel, 0);
				}

				if (run_iq && !(ch->cus3a & 2U))
					isp_fmode_process_iq(ctx.channel, ch, 0, 0);
			}
		}

		if (ch->stats.pool != NULL &&
		    isp_pool_return(ch->stats.pool, ctx.stats_buf) == 0) {
			ch->stats_put++;
		}

		hw_fence = DrvIsp_GetRdmaFenceID(hal, 0);
		if ((u16)ch->done_fence >= hw_fence)
			break;
	} while (1);
}

int isp_fmode_bypass_pipe(u32 ch_id, struct isp_channel *ch, u32 meta_lo, u32 meta_hi)
{
	void *hal = DrvIsp_GetHandle();
	struct fmode_frame_ctx ctx;
	u64 meta, last_meta;

	if (!hal)
		return -1;

	memset(&ctx, 0, sizeof(ctx));
	meta_hi &= 0xffffU;
	ctx.channel = ch_id;
	ctx.fence_id = g_tIspMidHandler.ctx_seq;
	ctx.meta_lo = meta_lo;
	ctx.meta_hi = meta_hi;
	ctx.mload_slot = -1;

	meta = ((u64)meta_hi << 32) | meta_lo;
	last_meta = ch->meta_frame;
	if (meta < last_meta)
		isp_frame_flush_work(&ch->work);

	ch->vif_snap = DrvVif_GetSensorFrmCnt64(isp_mid_channel_to_vif(ch));
	ch->meta_frame = meta;

	isp_frame_update_rate(ch);
	isp_nr3d_start(ch, &ch->dnr_cfg,
			&ch->inout, ch->dnr_level);
	isp_nr3d_enable(ch->dnr_level);
	DrvIsp_SetWdrClk(hal, 0);
	DrvIsp_InOutModeConfig(hal, &ch->inout);
	DrvIsp_ApplyIspBypassMode(hal);

	g_tIspMidHandler.active_channel = ch_id;
	(void)isp_fmode_ring_push(g_tIspMidHandler.frame_ring, &ctx);
	return 0;
}

int isp_fmode_activate_pipe(u32 ch_id, struct isp_channel *ch, u32 meta_lo, u32 meta_hi)
{
	void *hal = DrvIsp_GetHandle();
	struct cq_iface *cmdq = g_tIspMidHandler.target;
	struct fmode_frame_ctx ctx;
	void *stats_pool, *stats_buf = NULL;
	struct isp_attr *inout_cfg = &ch->inout;
	u32 ctrl = ch->ctrl;
	u64 meta, last_meta, work_frame;
	int work_ret;

	if (!hal)
		return -1;

	meta_hi &= 0xffffU;

	stats_pool = ch->stats.pool;
	if (stats_pool) {
		stats_buf = isp_pool_take(stats_pool);
		if (!stats_buf) {
			isp_fmode_frame_done(NULL, 0);
			stats_buf = isp_pool_take(stats_pool);
			if (!stats_buf)
				panic("BUG_ON(hStatsBuf == NULL); HW buffer can't be NULL");
		}
		ch->stats_get++;
		DrvIsp_HWBufferAssign(hal, isp_pool_buffer_miu(stats_buf), isp_pool_buffer_cpu(stats_buf));
		ch->stats.completed = stats_buf;
	}

	memset(&ctx, 0, sizeof(ctx));
	ctx.channel = ch_id;
	ctx.fence_id = g_tIspMidHandler.ctx_seq;
	ctx.meta_lo = meta_lo;
	ctx.meta_hi = meta_hi;
	ctx.stats_buf = stats_buf;
	ctx.mload_slot = -1;

	if (stats_buf) {
		DrvIsp_GetStatisBufInfo(hal, ctx.stats_info);
		if (ctx.stats_info[0] != 0) {
			fmode_flush_fn flush_fn = g_tIspMidHandler.memory.flush;

			if (flush_fn)
				flush_fn((void *)(uintptr_t)ctx.stats_info[0],
					 DrvIsp_HWBufferAllocSize());
		}
	}

	if ((ctrl & 0xcU) && ch->debug_freeze != 0xdb)
		ctx.mload_slot = IspMLoadNextFrame(ch->mload);

	meta = ((u64)meta_hi << 32) | meta_lo;
	last_meta = ch->meta_frame;
	if (meta < last_meta)
		isp_frame_flush_work(&ch->work);

	ch->vif_snap = DrvVif_GetSensorFrmCnt64(isp_mid_channel_to_vif(ch));
	ch->meta_frame = meta;
	isp_frame_update_rate(ch);

	if (g_tIspMidHandler.batch_mode == 0 && cmdq) {
		isp_frame_switch_cmdq(2);
		(void)isp_cmdq_next_buffer(ch);
	}

	isp_nr3d_start(ch, &ch->dnr_cfg,
			inout_cfg, ch->dnr_level);
	isp_nr3d_enable(ch->dnr_level);

	if (!isp_mid_uses_yuv(0xffffffffU, ch)) {
		DrvIsp_SetWdrClk(hal, 1);
		fmode_setup_wdr_local(ch, ch->inout.crop_w,
				      ch->inout.crop_h);
	} else {
		DrvIsp_SetWdrClk(hal, 0);
	}

	if (ch->inout.simple_bayer == 0) {
		if (ch->cus3a & 0x10U)
			ch->inout.af_dirty = 1;
		isp_stats_configure_3a(ch_id, ch, inout_cfg);
	} else if (g_tIspMidHandler.simple_count != 0) {
		isp_frame_apply_digital_gain(1);
		if (ch->cus3a & 0x10U)
			ch->inout.af_dirty = 1;
		isp_stats_configure_3a(ch_id, ch, inout_cfg);
		if (g_tIspMidHandler.simple_count < 0x21)
			g_tIspMidHandler.simple_count--;
	}

	DrvIsp_InOutModeConfig(hal, inout_cfg);

	{
		u16 fence11 = (DrvIsp_RotEngineIsEnable(ch->inout.rotation) &&
			       ch->ctx_count == 1) ? 0x5a5a : 0;

		DrvIsp_SetDebugFenceID(hal, 0xb, fence11);
	}

	/* in the HDR pipe the AWB and histogram statistics switch source on their frames */
	if (isp_mid_uses_hdr_pipe(ch->mode)) {
		u32 src;

		if ((ctrl & 0x20U) && fmode_period_picks(ch, ch->awb_phases)) {
			src = ch->hdr_awb_src == 2 ? 6 : 2;
			DrvIsp_AWB_StatisticConfigHDR(hal, inout_cfg, src);
			DrvIsp_AWB_SwitchHwBuffForHdrPipe(hal, src == 6);
			ch->hdr_awb_src = src;
		}
		if ((ctrl & 0x10U) && fmode_period_picks(ch, ch->ae_phases)) {
			src = ch->hdr_hist_src == 3 ? 7 : 3;
			DrvIsp_Histo_StatisticConfigHDR(hal, inout_cfg, src);
			DrvIsp_Histo_SwitchHwBuffForHdrPipe(hal, src == 7);
			ch->hdr_hist_src = src;
		}
	}

	DrvIsp_SetRdmaFenceID(hal, 1, (u16)((ch_id & 0x7fffU) | 0x8000U));
	if (ch->fps_frames < 2)
		DrvIsp_ClrCmdqIrq(hal, 0x40);

	ch->iq_applied0 = 0xffffffffU;
	ch->iq_applied1 = 0xffffffffU;
	ch->dgain_applied = 0xffffffffU;
	g_tIspMidHandler.active_channel = ch_id;

	isp_index_cmdq_enable((u16)ch_id, ch, 1);

	work_frame = isp_mid_sensor_is_bound(ch->sensor) ?
		     meta : ch->frame;
	ch->exec_frame = work_frame;
	work_ret = fmode_run_work_window(&ch->work, work_frame, 2);

	if (work_ret == -1 ||
	    ch->iq_applied0 != 0 ||
	    ch->iq_applied1 != 0 ||
	    ch->dgain_applied != 0) {
		if (ch->iq_applied0 != 0) {
			ch->iq_fs_lost++;
			fmode_apply_iq_shadow(ch_id, 0, ch->iq_slot,
					      ch->iq_history);
		}
		if (ch->iq_applied1 != 0) {
			ch->iq_fe_lost++;
			fmode_apply_iq_shadow(ch_id, 1, ch->iq_slot,
					      ch->iq_history);
		}
		if (ch->dgain_applied != 0) {
			isp_frame_queue_digital_gain(ch_id, ch, 0, 0);
			isp_frame_run_work(&ch->work, 1, 0, 2, 1);
		}
		if (ctrl & 0xcU)
			work_ret = 0;
	}

	if (isp_skip_flags & (1U << 9)) {
		DrvIsp_ApplyIspBypassMode(hal);
		isp_frame_apply_digital_gain(1);
	}

	if (ch->ctx_count == 1 && ch->dnr_level != 0)
		isp_mid_dnr_first_frame(ch->dnr_level);

	if (g_tIspMidHandler.batch_mode == 0 && cmdq) {
		isp_frame_switch_cmdq(1);
		isp_cmdq_end_batch(ch);
	}

	isp_index_cmdq_enable(0, ch, 0);

	if (g_tIspMidHandler.batch_mode == 0 && work_ret == 0 && cmdq &&
	    (ctrl & 0xcU) && ch->debug_freeze != 0xdb &&
	    ch->mload_status == 0) {
		isp_cmdq_wait_event(cmdq, 0x40);
		DrvIsp_ClrCmdqIrq(hal, 0x40);
	}

	g_tIspMidHandler.active_channel = ch_id;
	(void)isp_fmode_ring_push(g_tIspMidHandler.frame_ring, &ctx);
	return 0;
}

int isp_fmode_switch_context(u32 ch_id, u32 unused, u32 meta_lo, u32 meta_hi)
{
	struct isp_channel *ch;
	int ret;

	mutex_lock(&g_tIspMidHandler.process_lock.lock);
	ch = fmode_get_channel(ch_id);
	if (!fmode_ch_open(ch)) {
		mutex_unlock(&g_tIspMidHandler.process_lock.lock);
		return -1;
	}

	if (!isp_mid_is_frame_mode(ch->mode)) {
		mutex_unlock(&g_tIspMidHandler.process_lock.lock);
		return 0;
	}

	ch->ctx_count++;
	g_tIspMidHandler.ctx_seq++;
	g_tIspMidHandler.command_count = 0;

	if (!isp_mid_uses_yuv(0xffffffffU, ch) || (ch->ctrl & 0xaU))
		ret = isp_fmode_activate_pipe(ch_id, ch, meta_lo, meta_hi);
	else
		ret = isp_fmode_bypass_pipe(ch_id, ch, meta_lo, meta_hi);

	mutex_unlock(&g_tIspMidHandler.process_lock.lock);
	return ret;
}

/*
 * The pixel formats the ext DMA writes: the store format and ext code for each, and its planes.
 * A one-plane pitch is a multiple of 8 bytes, a two-plane one 16.
 */
struct ext_dma_layout {
	u8 pixel;
	u8 fmt;
	u8 ext_fmt;
	u8 planes;
};

static const struct ext_dma_layout ext_dma_layouts[] = {
	{ 0x00, 4, 0, 1 },
	{ 0x0e, 4, 0, 1 },
	{ 0x0f, 4, 0, 1 },
	{ 0x10, 4, 0, 1 },
	{ 0x0a, 4, 1, 2 },
	{ 0x0b, 5, 3, 2 },
};

static const struct ext_dma_layout *ext_dma_layout_of(u32 pixel)
{
	u32 i;

	for (i = 0; i < ARRAY_SIZE(ext_dma_layouts); i++)
		if (ext_dma_layouts[i].pixel == pixel)
			return &ext_dma_layouts[i];
	return NULL;
}

int MHalVpeIspExtDmaPortConfig(struct isp_instance *instance, const struct isp_ext_dma_port *port)
{
	struct fmode_raw_store_cfg store;

	if (!instance || !port)
		return 0;

	memset(&store, 0, sizeof(store));
	store.enable = port->image.enable;

	if (port->image.enable) {
		const struct ext_dma_layout *layout;
		u32 w = instance->width;
		u32 h = instance->height;
		u32 pix = port->image.pixel;

		if (fmode_rot_swaps_wh(instance->rotation)) {
			u32 tmp = w;

			w = h;
			h = tmp;
		}

		if (!port->crop) {
			store.width = w;
			store.height = h;
		} else {
			store.width = port->width;
			store.height = port->height;
			/* reported only; the port is set up as asked */
			if ((port->x + port->width > w || port->y + port->height > h) &&
			    (isp_mid_log_mask() & 2))
				printk("isp ext dma: crop %u,%u %ux%u leaves the %ux%u image\n", port->x, port->y, port->width, port->height, w, h);
		}

		layout = ext_dma_layout_of(pix);
		/* an odd width, or a pitch off its plane's alignment, is refused */
		if (!layout || (store.width & 1) ||
		    (port->image.pitch[0] & (layout->planes == 1 ? 7 : 0xf)) ||
		    (layout->planes == 2 && (port->image.pitch[1] & 0xf)))
			return 0;
		store.fmt = layout->fmt;
		store.ext_fmt = layout->ext_fmt;
	}

	store.pitch0 = port->image.pitch[0];
	store.pitch1 = port->image.pitch[1];
	store.addr0 = (u32)port->image.address[0];
	store.addr1 = (u32)port->image.address[1];
	store.comp_en = 1;
	store.ring_en = 0;
	store.crop_en = port->crop;
	store.crop_x = port->x;
	store.crop_y = port->y;
	store.crop_w = port->width;
	store.crop_h = port->height;

	return CameraRawStore((int)instance->channel, 4, (u32 *)&store) == 0 ? 1 : 0;
}
EXPORT_SYMBOL(MHalVpeIspExtDmaPortConfig);

int isp_fmode_configure_ir_port(struct isp_instance *instance, const struct isp_dma_port *port)
{
	struct fmode_raw_store_cfg store;

	if (!instance || !port)
		return 0;

	memset(&store, 0, sizeof(store));
	store.enable = port->enable;

	if (port->enable) {
		if (fmode_rot_swaps_wh(instance->rotation)) {
			store.width = instance->height;
			store.height = instance->width;
		} else {
			store.width = instance->width;
			store.height = instance->height;
		}
		store.fmt = 0;
		store.ext_fmt = 0;
	}

	store.pitch0 = port->pitch[0];
	store.pitch1 = port->pitch[1];
	store.addr0 = (u32)port->address[0];
	store.addr1 = (u32)port->address[1];
	store.crop_w = store.width;
	store.crop_h = store.height;

	return CameraRawStore((int)instance->channel, 7, (u32 *)&store) == 0 ? 1 : 0;
}

static void fmode_fill_fetch_from_inst(struct fmode_raw_fetch_cfg *fetch,
				       const struct isp_instance *inst,
				       const struct isp_process_desc *desc)
{
	memset(fetch, 0, sizeof(*fetch));
	fetch->pitch = desc->pitch[0];
	fetch->width = inst->width;
	fetch->height = inst->height;
	fetch->fmt = (u32)isp_mid_bits_per_pixel(inst->pixel, inst->precision,
						      inst->input, inst->fbc);
	fetch->bayer = isp_mid_bayer_order(inst->pixel);
	fetch->yuv_order = isp_mid_yuv_order(inst->pixel);
	fetch->addr = (u32)desc->address[0];
	fetch->hdr_mode = inst->hdr;
}

int isp_fmode_submit_yuv422(struct isp_instance *instance, struct cq_iface *cmdq,
			     const struct isp_process_desc *desc)
{
	struct fmode_raw_fetch_cfg fetch;
	struct isp_ext_dma_port tool_port;
	int ret = 0;

	fmode_fill_fetch_from_inst(&fetch, instance, desc);
	isp_frame_use_cmdq(cmdq, 0);

	if (isp_fmode_switch_context(instance->channel, 0, (u32)desc->meta, (u32)(desc->meta >> 32)) != 0)
		goto out_restore;

	if (desc->ext.image.enable == 1 && isp_mid_ext_wdma_is_420()) {
		ret = MHalVpeIspExtDmaPortConfig(instance, &desc->ext);
	} else {
		ret = 1;
		if (isp_mid_ext_wdma_is_420()) {
			memset(&tool_port, 0, sizeof(tool_port));
			if (isp_dbg_query_dma(instance, &tool_port))
				ret = MHalVpeIspExtDmaPortConfig(instance, &tool_port);
		}
	}

	CameraRawFetch(instance->channel, 0, (int)(uintptr_t)&fetch, 0);
	CameraRawFetchTrigger(instance->channel, 0);

out_restore:
	isp_frame_use_cmdq(NULL, 0);
	return ret;
}

int isp_fmode_submit_bayer(struct isp_instance *instance, struct cq_iface *cmdq,
			    const struct isp_process_desc *desc)
{
	struct fmode_raw_fetch_cfg fetch;
	struct isp_ext_dma_port tool_port;
	int ret = 0;

	fmode_fill_fetch_from_inst(&fetch, instance, desc);
	isp_frame_use_cmdq(cmdq, 0);

	if (isp_fmode_switch_context(instance->channel, 0, (u32)desc->meta, (u32)(desc->meta >> 32)) != 0)
		goto out_restore;

	if (desc->ir.enable == 1)
		ret = isp_fmode_configure_ir_port(instance, &desc->ir);
	else
		ret = 1;

	if (desc->ext.image.enable == 1 && isp_mid_ext_wdma_is_420()) {
		ret = MHalVpeIspExtDmaPortConfig(instance, &desc->ext);
	} else if (isp_mid_ext_wdma_is_420()) {
		memset(&tool_port, 0, sizeof(tool_port));
		if (isp_dbg_query_dma(instance, &tool_port))
			ret = MHalVpeIspExtDmaPortConfig(instance, &tool_port);
	}

	switch (instance->hdr) {
	case 0:
	case 3:
	case 5:
		CameraRawFetch(instance->channel, 0, (int)(uintptr_t)&fetch, 0);
		CameraRawFetchTrigger(instance->channel, 0);
		break;
	case 1:
	case 2:
		CameraRawFetch(instance->channel, 0, (int)(uintptr_t)&fetch, 0);
		CameraRawFetchTrigger(instance->channel, 0);
		fetch.addr += instance->height * desc->pitch[0];
		CameraRawFetch(instance->channel, 1, (int)(uintptr_t)&fetch, 0);
		CameraRawFetchTrigger(instance->channel, 1);
		break;
	default:
		ret = 0;
		break;
	}

out_restore:
	isp_frame_use_cmdq(NULL, 0);
	return ret;
}

int MHalVpeIspProcess(struct isp_instance *instance, struct cq_iface *cmdq,
		      const struct isp_process_desc *desc)
{
	int ret = 1;
	u32 pix;

	if (instance->input == ISP_INPUT_VIF) {
		if (!desc->ext.image.enable && !desc->ir.enable)
			return 1;

		mutex_lock(&isp_mid_mutex);
		isp_frame_use_cmdq(cmdq, 1);

		if (desc->ir.enable == 1)
			ret = isp_fmode_configure_ir_port(instance, &desc->ir);
		if (desc->ext.image.enable == 1 && isp_mid_ext_wdma_is_420())
			ret = MHalVpeIspExtDmaPortConfig(instance, &desc->ext);

		isp_fmode_switch_context(instance->channel, 0,
				    (u32)desc->meta, (u32)(desc->meta >> 32));
		mutex_unlock(&isp_mid_mutex);
		return ret;
	}

	mutex_lock(&isp_mid_mutex);
	pix = instance->pixel;

	if (pix == 0 || (pix >= 0xe && pix <= 0x10)) {
		ret = isp_fmode_submit_yuv422(instance, cmdq, desc);
	} else if (pix == 4) {
		ret = 0;
	} else if (pix >= 0x2a && pix < 0x36 && instance->input == ISP_INPUT_BAYER) {
		ret = isp_fmode_submit_bayer(instance, cmdq, desc);
	} else {
		ret = 1;
	}

	mutex_unlock(&isp_mid_mutex);
	return ret;
}
EXPORT_SYMBOL(MHalVpeIspProcess);
