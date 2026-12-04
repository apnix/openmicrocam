/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * Opening a channel. The channel data is made (or kept, when the channel is open already and
 * is opened again), the sensor's limits are read, the hardware and the work the channels share
 * are set up, then the in-kernel algorithms start and the first frame's settings go out.
 * A failed open releases the channel data, the buffers it took and the channel's slot.
 */
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <microcam_linux.h>
#include "../hal/hal.h"
#include "../stats/stats.h"
#include "mid.h"

/* What one open works with. */
struct mid_open {
	struct isp_open_attr *attr;
	struct isp_channel *ch;
	void *isp;
	u32 id, others, vif;
	bool yuv, opened;
	struct mid_shutter_info shutter;
	u32 gain_min, gain_max;
	struct isp_attr out;
};

static bool realtime(struct isp_channel *ch)
{
	return !isp_mid_is_frame_mode(ch->mode);
}

/* Debug switch bit 7: a frame-mode channel set up as a realtime one. */
static bool realtime_setup(struct isp_channel *ch)
{
	return realtime(ch) || (isp_skip_flags & BIT(7));
}

/* The sensor's plane, shutter range and gain range; an unbound sensor leaves the defaults. */
static int open_sensor(struct mid_open *o)
{
	struct isp_channel *ch = o->ch;
	s32 sensor = ch->sensor;

	o->vif = isp_mid_sensor_to_vif(sensor);
	if (!isp_mid_sensor_is_bound(sensor)) {
		memset(&ch->plane, 0, sizeof(ch->plane));
		return 0;
	}
	if (DrvSensorGetPlaneInfoByChn(o->vif, &ch->plane) ||
	    DrvSensorGetShutterInfo(o->vif, &o->shutter) ||
	    DrvSensorGetAEMinMaxGain(o->vif, &o->gain_min, &o->gain_max)) {
		mid_log(1, "isp ch %u: sensor %d on VIF %u gives no limits\n", o->id, sensor, o->vif);
		return -1;
	}
	return 0;
}

/* An open of an open channel: let the hardware's work on it end first. */
static void open_drain(struct mid_open *o)
{
	struct isp_channel *ch = o->ch;

	if (isp_mid_yuv_pipe(ch))
		return;
	if (realtime(ch)) {
		isp_cmdq_reset_buffer();
		isp_cmdq_free_buffer(ch);
		isp_hdr_stop(isp_mid_yuv_pipe(ch), ch);
	} else if (ch->stats_get != ch->stats_put) {
		isp_fmode_frame_done(NULL, 0);
		mid_log(1, "isp ch %u: a frame was still out\n", o->id);
	}
	isp_frame_drain_workers(ch, o->others == 1 ? 0 : 0xff, 1);
}

static int open_queue(struct mid_open *o)
{
	void *isp = o->isp;

	if (isp_frame_start_workers(o->ch)) {
		mid_log(2, "isp ch %u: no work queue\n", o->id);
		return -1;
	}
	if (o->attr->memory)
		g_tIspMidHandler.memory = *o->attr->memory;
	DrvIsp_SetDebugFenceID(isp, 7, DrvIsp_GetDebugFenceID(isp, 7) | BIT(o->id));
	return 0;
}

/* A YUV input has no sensor algorithms of its own: only the path through the ISP is set. */
static void open_yuv_path(struct mid_open *o)
{
	struct isp_open_attr *attr = o->attr;
	struct isp_channel *ch = o->ch;
	void *isp = o->isp;

	attr->nr3d = 0;
	isp_mid_set_channel_formats(attr, ch);
	isp_mid_build_mode(attr, ch, &o->out);
	if (!isp_mid_yuv_pipe(ch)) {
		DrvIsp_SetDebugFenceID(isp, 6, isp_mid_is_frame_mode(attr->mode));
		isp_mid_bind_callbacks(ch);
	}
	if (!o->others)
		DrvIsp_PowerOn(isp, !realtime(ch));
	if (realtime_setup(ch)) {
		DrvIsp_ApplyIspBypassMode(isp);
		isp_nr3d_enable(ch->dnr_level);
		DrvIsp_InOutModeConfig(isp, &ch->inout);
		isp_hdr_start(isp_mid_yuv_pipe(ch), attr, ch, &ch->inout);
	}
	ch->cus3a = 0;
}

/* No IQ file: the algorithms stay off and the gains stay at unity, the exposure at a middle value. */
static void open_without_iq(struct isp_channel *ch)
{
	u32 slot = ch->iq_slot;
	struct isp_wbg_cfg *wbg = &ch->iq[slot].wb;
	struct isp_ae_out *ae = &ch->ae_out;
	struct isp_awb_out *awb = &ch->awb_out;
	u32 i;

	ch->ctrl = 0;
	for (i = 0; i < ARRAY_SIZE(wbg->ch); i++)
		wbg->ch[i].gain = 0x400;
	ch->iq[slot].main_gain = ch->iq[slot].second_gain = ch->iq[slot].post_gain = 0x400;
	ae->long_exp = (struct isp_exposure){ .shutter = 5000, .sensor_gain = 0xc00, .isp_gain = 0x400 };
	ae->short_exp = (struct isp_exposure){ .shutter = 500, .sensor_gain = 0xc00, .isp_gain = 0x400 };
	for (i = 0; i < ARRAY_SIZE(awb->gains); i++)
		awb->gains[i] = 0x400;
}

/* The early attribute's AWB gains (R, G, B), where its version keeps them; unity without one. */
static void early_gains(const struct isp_early_attr *early, u16 gain[3])
{
	static const u8 at[] = { 0x1c, 0x18 };
	u32 i;

	for (i = 0; i < 3; i++)
		gain[i] = 0x400;
	if (!early->size || early->version >= ARRAY_SIZE(at))
		return;
	for (i = 0; i < 3; i++)
		memcpy(&gain[i], early->data + at[early->version] + 2 * i, sizeof(gain[i]));
}

/* The in-kernel algorithms: restarted on a reopen, started from the IQ file on a first open. */
static int open_algorithms(struct mid_open *o)
{
	struct isp_open_attr *attr = o->attr;
	struct isp_channel *ch = o->ch;
	void *isp = o->isp;
	s32 sensor = ch->sensor;
	u16 gain[3];
	u32 algo;

	if (o->opened) {
		if (realtime(ch))
			isp_nr3d_stop();
		isp_nr3d_free(ch);
		isp_mid_enable_channel_3a(o->id, 0);
		isp_stats_save_config(o->id, ch, &ch->inout);
		if (realtime(ch)) {
			DrvIsp_PowerOff(isp, 0);
			isp_stats_stop_3a();
			isp_mid_stop_wdr(ch);
			DrvIsp_ExtWdmaActDisable(isp, 7, 1);
			isp_mid_wdr_free(ch);
			isp_hdr_free(isp_mid_yuv_pipe(ch), ch);
		}
		if (isp_mid_sensor_is_bound(sensor))
			isp_fmode_convert_hdr_exposure(o->vif, attr->mode, ch, &o->shutter,
							      o->gain_min, o->gain_max);
		if (ch->ctrl & (ISP_CTRL_AE | ISP_CTRL_AWB | ISP_CTRL_AF))
			isp_stats_reopen_events(o->vif);
		AeInitParamConversion(ch->ae,
				      &ch->ae_init);
		DrvAlgo_IF_IQ_ForceTrigIQ(ch->iq[ch->iq_slot].ctx, 1, 0);
	}
	if (!o->yuv) {
		isp_mid_set_channel_formats(attr, ch);
		isp_mid_build_mode(attr, ch, &o->out);
	}
	isp_mid_enable_channel_3a(o->id, g_tIspMidHandler.cus3a[o->id]);
	mid_log(8, "isp ch %u: nCtrlFlag %#x, user 3A %#x\n", o->id, ch->ctrl,
		ch->cus3a);
	if (o->opened)
		return 0;

	if ((ch->ctrl & (ISP_CTRL_AE | ISP_CTRL_AWB | ISP_CTRL_AF | BIT(0))) &&
	    isp_stats_alloc(attr, ch)) {
		mid_log(1, "isp ch %u: no statistics buffers\n", o->id);
		return -1;
	}
	if (isp_mid_start_mload(attr, ch)) {
		mid_log(1, "isp ch %u: no MLoad\n", o->id);
		return -1;
	}
	if (isp_mid_load_iq(isp_mid_sensor_is_bound(sensor) ? sensor : 0,
				     &ch->iq_cfg)) {
		open_without_iq(ch);
		mid_log(2, "isp ch %u: no IQ file, the algorithms stay off\n", o->id);
		return 0;
	}
	early_gains(&attr->early, gain);
	isp_mid_start_algorithms(ch, o->id, &o->shutter, o->gain_min, o->gain_max,
				 isp_mid_is_rgbir(ch->inout.bayer_order) ? 0x3fff : 0x3ffff,
				 o->out.crop_w, o->out.crop_h, gain[0], gain[1], gain[2]);
	for (algo = 0; algo < 3; algo++)
		if (ch->ctrl & BIT(4 + algo))
			isp_stats_signal_ready(o->id, algo, 1);
	return 0;
}

static int open_wdr(struct mid_open *o)
{
	struct isp_channel *ch = o->ch;
	struct mid_dma_buf *wdr = &ch->wdr;
	u32 size = IspMLoadGetWdrSize();

	memset(wdr, 0, sizeof(*wdr));
	if (isp_mid_alloc_dma(ch->owner, o->attr->memory != NULL, "ISP_WDR", size,
				 &wdr->pa, &wdr->va, &wdr->miu, 1) == -1) {
		mid_log(2, "isp ch %u: no WDR buffer of %u bytes\n", o->id, size);
		return -1;
	}
	wdr->width = ch->inout.crop_w;
	wdr->height = ch->inout.crop_h;
	wdr->size = size;
	return 0;
}

/* A Bayer input: its WDR, 3DNR and HDR buffers, the 3A configuration, then power. */
static int open_bayer_path(struct mid_open *o)
{
	struct isp_open_attr *attr = o->attr;
	struct isp_channel *ch = o->ch;
	void *isp = o->isp;
	bool frame_mode = !realtime(ch);
	struct isp_attr *io = &ch->inout;

	if ((!frame_mode || !o->opened) && open_wdr(o))
		return -1;
	if (!frame_mode || !o->others)
		isp_frame_wdr_init(ch, ch->inout.crop_w, ch->inout.crop_h);
	if (isp_nr3d_alloc(ch, &ch->dnr_cfg, &ch->inout, attr->memory,
				      ch->dnr_level)) {
		mid_log(1, "isp ch %u: no 3DNR buffers\n", o->id);
		return -1;
	}
	if (realtime_setup(ch)) {
		isp_stats_match_config(o->id, ch, io);
		isp_stats_configure_3a(o->id, ch, io);
		isp_stats_restore_config(o->id, ch, io);
		DrvIsp_InOutModeConfig(isp, &ch->inout);
		if (isp_hdr_alloc(isp_mid_yuv_pipe(ch), attr, ch, &ch->inout)) {
			mid_log(1, "isp ch %u: no HDR pipe buffers\n", o->id);
			return -1;
		}
		isp_hdr_start(isp_mid_yuv_pipe(ch), attr, ch, &ch->inout);
	} else if (isp_skip_flags & BIT(10)) {
		/* Debug switch bit 10: the HDR pipe's buffers for a frame-mode channel. */
		isp_hdr_alloc(isp_mid_yuv_pipe(ch), attr, ch, &ch->inout);
	} else {
		isp_stats_match_config(o->id, ch, io);
		isp_stats_restore_config(o->id, ch, io);
	}
	isp_mid_bind_callbacks(ch);
	if (!frame_mode || !o->others)
		DrvIsp_PowerOn(isp, frame_mode);
	return 0;
}

/* The channel is open: compute the first frame's IQ, give it to every slot and queue its first work. */
static void open_first_frame(struct mid_open *o)
{
	struct isp_channel *ch = o->ch;
	void *isp = o->isp;
	void *queue = &ch->work;
	u32 id = o->id, slot, history, other;
	bool frame_mode = !realtime(ch);

	g_tIspMidHandler.active_channel = id;
	ch->opened = 1;
	isp_frame_run_iq(ch, NULL);
	slot = ch->iq_slot;
	history = ch->iq_history;
	memcpy(ch->black_level_history[history], ch->iq[slot].shadow.black_level, sizeof(ch->black_level_history[history]));
	isp_frame_refresh_iq_gains(ch);
	for (other = 0; other < MID_IQ_SLOTS; other++)
		if (other != slot)
			ch->iq[other] = ch->iq[slot];

	if (realtime_setup(ch)) {
		isp_frame_shadow_apply(id, 0, slot, history);
		isp_frame_shadow_apply(id, 1, slot, history);
		DrvIsp_ClrCmdqIrq(isp, 0x40);
		isp_frame_queue_digital_gain(id, ch, 0, 0);
		isp_frame_run_work(queue, 0, 0, 2, 1);
	}
	/* The sensor's first exposure, unless the user's AE sets it and no early attribute does. */
	if ((ch->ctrl & ISP_CTRL_AE) &&
	    (!(ch->cus3a & BIT(1)) || o->attr->early.size)) {
		isp_frame_queue_sensor_exposure(o->vif, ch, 0, 0, 0);
		isp_frame_run_work(queue, 0, 0, 1, 1);
	}
	if (frame_mode) {
		isp_frame_queue_iq_shadow(id, ch, 1, 0, 0);
		isp_frame_queue_iq_shadow(id, ch, 1, 0, 1);
		isp_frame_queue_digital_gain(id, ch, 1, 0);
	}
	if (!o->yuv && (!o->others || !frame_mode)) {
		u32 level = ch->dnr_level;

		isp_nr3d_enable(0);
		isp_mid_dnr_first_frame(0);
		isp_nr3d_start(ch, &ch->dnr_cfg, &ch->inout, level);
		isp_mid_dnr_first_frame(level);
		isp_nr3d_enable(level);
	}
}

static int open_channel(struct mid_open *o)
{
	struct isp_open_attr *attr = o->attr;
	struct isp_channel *ch = o->ch;

	/* The MHAL CMDQ is taken without the lock: its owner may be waiting for it. */
	if (!isp_mid_is_frame_mode(attr->mode) || !o->others) {
		mutex_unlock(&g_tIspMidHandler.process_lock.lock);
		isp_frame_use_cmdq(NULL, 0);
		mutex_lock(&g_tIspMidHandler.process_lock.lock);
	}
	/* A frame-mode channel that changes between YUV and Bayer is closed and set up anew. */
	o->opened = ch->opened;
	if (o->opened && ch->inout.yuv != o->yuv && !realtime(ch)) {
		isp_mid_reset_channel(o->id);
		ch->owner = 0;
		ch->sensor = attr->sensor;
		o->opened = false;
	}
	ch->vif = attr->wdma;
	if (open_sensor(o))
		return -1;
	if (isp_skip_flags & BIT(2))
		attr->ack_tie = 1;
	if (!isp_mid_is_frame_mode(attr->mode))
		isp_mid_check_vif_mask("isp open", attr->hdr);
	mid_log(8, "isp ch %u: open dev %u mode %u sensor %d VIF %d, %ux%u pixel %u bayer %u HDR %u, 3DNR %u, rotation %u, ack tie %u, %u open\n",
		o->id, attr->dev, attr->mode, attr->sensor, attr->wdma, attr->width, attr->height, attr->pixel,
		attr->bayer, attr->hdr, attr->nr3d, attr->rotation, attr->ack_tie, o->others);
	isp_index_cmdq_acquire();

	if (o->opened)
		open_drain(o);
	else if (open_queue(o))
		return -1;
	isp_frame_enable_reg_shadow(attr->mode, 0, 0);

	if (o->yuv) {
		open_yuv_path(o);
		if (!(ch->ctrl & (BIT(1) | BIT(3)))) {
			g_tIspMidHandler.active_channel = o->id;
			ch->opened = 1;
			return 0;
		}
	} else {
		DrvIsp_SetDebugFenceID(o->isp, 6, isp_mid_is_frame_mode(attr->mode));
	}
	if (open_algorithms(o))
		return -1;
	if (!o->yuv && open_bayer_path(o))
		return -1;
	open_first_frame(o);
	return 0;
}

/* The end of every open past the channel data: the input goes back on, or the channel goes. */
static int open_finish(struct mid_open *o, int rc)
{
	struct isp_channel *ch = o->ch;
	u32 mode;

	if (realtime(ch))
		isp_frame_enable_reg_shadow(o->attr->mode, 0, 1);
	mode = ch->mode;
	if (realtime_setup(ch))
		isp_frame_mask_isp_input(mode, isp_mid_yuv_pipe(ch), 0);
	if (!rc) {
		if (!isp_mid_yuv_pipe(ch))
			isp_cmdq_alloc_buffer(o->attr, ch);
		return 0;
	}
	isp_hdr_free(isp_mid_yuv_pipe(ch), ch);
	isp_nr3d_free(ch);
	isp_mid_wdr_free(ch);
	isp_mid_stop_mload(ch);
	isp_stats_free(ch);
	isp_frame_stop_workers(ch);
	g_tIspMidHandler.channel[o->id] = NULL;
	kvfree(ch);
	return -1;
}

int MhalCameraOpen(struct isp_open_attr *attr)
{
	struct mid_open o = {
		.attr = attr,
		.isp = DrvIsp_GetHandle(),
		/* the shutter range without a sensor: 30556 ns to 1/3 s */
		.shutter = { .max = 333333333, .min = 30556, .step = 30556 },
	};
	int rc = -1;

	if (!attr)
		return -1;
	mutex_lock(&g_tIspMidHandler.process_lock.lock);
	if (DrvIsp_CheckChipCapability(attr->width, attr->height) != 1) {
		mid_log(2, "isp open: %ux%u is beyond the chip\n", attr->width, attr->height);
		goto unlock;
	}
	if (!o.isp || isp_mid_check_open_args(attr))
		goto unlock;
	o.id = attr->channel;
	o.yuv = isp_mid_uses_yuv(attr->pixel, NULL);
	o.others = isp_mid_count_open_channels();
	o.ch = g_tIspMidHandler.channel[o.id];
	if (o.ch && o.ch->sensor != attr->sensor) {
		mid_log(1, "isp ch %u: open for sensor %d, but it has sensor %d\n", o.id, attr->sensor,
			o.ch->sensor);
		rc = open_finish(&o, -1);
		goto unlock;
	}
	if (!o.ch) {
		o.ch = kvzalloc(sizeof(*o.ch), GFP_KERNEL);
		if (!o.ch) {
			mid_log(1, "isp ch %u: no memory for the channel data\n", o.id);
			goto unlock;
		}
		memset(o.ch, 0, sizeof(*o.ch));
		o.ch->sensor = attr->sensor;
		g_tIspMidHandler.channel[o.id] = o.ch;
		mid_log(8, "isp ch %u: new channel data\n", o.id);
	}
	rc = open_finish(&o, open_channel(&o));
unlock:
	mutex_unlock(&g_tIspMidHandler.process_lock.lock);
	return rc;
}
EXPORT_SYMBOL(MhalCameraOpen);
