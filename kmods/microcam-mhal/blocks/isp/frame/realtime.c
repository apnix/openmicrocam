/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <linux/string.h>
#include <linux/mutex.h>
#include "frame.h"

u16 isp_frame_batch_fence;
u32 isp_frame_fence_misses;

enum {
	NO_SENSOR_WRITE = BIT(0), SKIP_FRAME = BIT(1), BYPASS = BIT(9),
	NO_FENCE = 300, FIRST_ACTIVE_FRAME = 4, BATCH_FENCE = 2, IQ_FROZEN = 0xdb,
};

int DrvSensorGetShutterInfo(u32 vif, void *info);

u8 isp_frame_mask_vif_input(u32 mode, u32 vif, u32 mask)
{
	void *isp = DrvIsp_GetHandle();
	u8 previous;

	if (!isp || isp_mid_is_frame_mode(mode))
		return 0;

	previous = DrvIsp_Vif_InputMask(isp, vif, mask);
	if (isp_mid_uses_hdr_pipe(mode))
		DrvIsp_Vif_InputMask(isp, vif + 1, mask);
	return previous;
}

u8 isp_frame_mask_isp_input(u32 mode, u32 pipe, u32 mask)
{
	void *isp = DrvIsp_GetHandle();
	u8 previous;

	if (!isp)
		return 0;

	previous = DrvIsp_SetIspInputMask(isp, pipe, mask);
	if (!isp_mid_is_frame_mode(mode) && isp_mid_uses_hdr_pipe(mode))
		DrvIsp_SetIspInputMask(isp, pipe + 1, mask);
	return previous;
}

int isp_frame_enable_reg_shadow(u32 mode, u32 pipe, u32 enable)
{
	void *isp = DrvIsp_GetHandle();

	if (!isp)
		return -1;

	DrvIspEnableHwRegShadow(isp, pipe, enable);
	if (isp_mid_uses_hdr_pipe(mode))
		DrvIspEnableHwRegShadow(isp, pipe + 1, enable);
	return 0;
}

struct sensor_values {
	u32 vif, shutter, gain;
};

static void sensor_shutter_work(void *args)
{
	const struct sensor_values *values = args;

	if (!(isp_skip_flags & NO_SENSOR_WRITE))
		DrvSensorSetUs(values->vif, values->shutter);
}

static void sensor_gain_work(void *args)
{
	const struct sensor_values *values = args;

	if (!(isp_skip_flags & NO_SENSOR_WRITE))
		DrvSensorSetGain(values->vif, values->gain);
}

static int queue_exposure(struct isp_channel *ch, u64 frame, u32 vif, const struct isp_exposure *exp,
			  u32 shutter, u32 gain, const char *sh_name, const char *gain_name)
{
	union {
		u32 words[FRAME_WORK_BYTES / sizeof(u32)];
		struct sensor_values sensor;
	} args = { .sensor = { .vif = vif, .shutter = exp->shutter, .gain = exp->sensor_gain } };
	u32 replay = isp_mid_is_frame_mode(ch->inout.mode);
	void *queue = &ch->work;
	int first, second;

	first = isp_frame_enqueue_work(queue, frame + shutter, sensor_shutter_work,
			      WORK_SENSOR, &args, sh_name, replay | (shutter << 16));
	second = isp_frame_enqueue_work(queue, frame + gain, sensor_gain_work,
			       WORK_SENSOR, &args, gain_name, replay | (gain << 16));
	return first || second ? -1 : 0;
}

int isp_frame_queue_sensor_exposure(u8 vif, struct isp_channel *ch, u64 frame, u32 shutter, u32 gain)
{
	struct isp_ae_out *ae;
	int status = 0;

	if (!frame_channel_open(ch))
		return -1;
	ae = &ch->ae_out;
	if (!isp_mid_uses_hdr_pipe(ch->mode))
		return queue_exposure(ch, frame, vif, &ae->long_exp, shutter, gain, "Shutter", "Gain");

	if (ch->imi && ch->frame < 11) {
		u32 shutter_info[4] = {};
		u32 limit;

		DrvSensorGetShutterInfo(vif, shutter_info);
		limit = shutter_info[1] / 2180;
		if (limit < ae->short_exp.shutter) {
			ae->short_exp.shutter = limit;
			ae->long_exp.shutter = min(ae->long_exp.shutter, limit * 10);
		}
	}
	status = queue_exposure(ch, frame, vif, &ae->short_exp, shutter, gain, "ShutterS", "GainS");
	vif += DrvIsp_Vif_GetHdrChOffset();
	status |= queue_exposure(ch, frame, vif, &ae->long_exp, shutter, gain, "ShutterL", "GainL");
	return status;
}

void isp_frame_notify_sensor_ae(u32 vif, struct isp_channel *ch, u32 status)
{
	if (!frame_channel_open(ch) || (isp_skip_flags & NO_SENSOR_WRITE))
		return;
	if (isp_mid_uses_hdr_pipe(ch->mode) && !(vif & ~0xc)) {
		DrvSensorAeNotify(vif, status);
		vif += DrvIsp_Vif_GetHdrChOffset();
	}
	DrvSensorAeNotify(vif, status);
}

struct dgain_work {
	u32 channel, main_gain, second_gain, post_gain;
	struct isp_wbg_cfg wb;
};

static void dgain_work_apply(void *args)
{
	struct dgain_work *work = args;
	struct isp_channel *ch = frame_channel(&g_tIspMidHandler, work->channel);
	void *isp = DrvIsp_GetHandle();
	u32 mode, i;
	bool post;

	if (!isp || !frame_channel_open(ch))
		return;

	ch->dgain_applied = 0;
	mode = ch->mode;
	post = isp_mid_uses_post_nr3d(mode, ch->inout.hdr);
	work->wb.unity = !!isp_mid_uses_hdr_pipe(mode);
	if (ch->inout.simple_bayer) {
		for (i = 0; i < ARRAY_SIZE(work->wb.ch); i++)
			work->wb.ch[i].gain = 1024;
		DrvIsp_ApplyDGain(isp, (u16 *)&work->wb, 1024, 1024, 1024, 1024);
		return;
	}
	DrvIsp_ApplyDGain(isp, (u16 *)&work->wb, post ? 0 : work->main_gain,
			 post ? work->main_gain : 0, work->second_gain, work->post_gain);
}

int isp_frame_queue_digital_gain(u32 id, struct isp_channel *ch, u64 frame, u32 delay)
{
	union {
		u32 words[FRAME_WORK_BYTES / sizeof(u32)];
		struct dgain_work work;
	} args = { .work.channel = id };
	struct isp_channel_iq *slot;
	u32 flags;

	if (!frame_channel_open(ch))
		return -1;
	if (ch->debug_freeze == IQ_FROZEN)
		return 0;

	slot = &ch->iq[ch->iq_slot];
	args.work.wb = slot->wb;
	args.work.main_gain = slot->main_gain;
	args.work.second_gain = slot->second_gain;
	args.work.post_gain = slot->post_gain;
	flags = isp_mid_is_frame_mode(ch->inout.mode) | (delay << 16);
	return isp_frame_enqueue_work(&ch->work, frame + delay, dgain_work_apply,
			     WORK_ISP, &args, "DGain", flags);
}

void isp_frame_apply_digital_gain(u32 mode)
{
	struct isp_wbg_cfg wb = {};
	u32 value = mode ? 1024 : 0;
	void *isp = DrvIsp_GetHandle();
	u32 i;

	if (!isp)
		return;
	for (i = 0; i < ARRAY_SIZE(wb.ch); i++)
		wb.ch[i].gain = value;
	DrvIsp_ApplyDGain(isp, (u16 *)&wb, value, value, value, value);
}

void isp_frame_update_rate(struct isp_channel *ch)
{
	u32 now = isp_mid_time_now(1);
	u32 start = ch->fps_start;
	u32 base = ch->fps_base;
	u32 frames = ++ch->fps_frames;

	ch->frame_time = now - ch->start_time;
	ch->start_time = now;
	if (!start) {
		ch->fps_start = now;
		ch->fps_base = 0;
		return;
	}
	if (now >= start && frames >= base) {
		if (now < start + 1000)
			return;
		ch->fps = (frames - base) * 1000 / (now - start);
	}
	ch->fps_start = now;
	ch->fps_base = frames;
}

void isp_frame_reset_3a_counts(struct isp_channel *ch, u32 id)
{
	u32 delay, shutter, gain;

	if (!ch)
		return;

	gain = ch->plane.gain_delay;
	shutter = ch->plane.shutter_delay;
	delay = max(gain, shutter);
	ch->shutter_offset = delay - shutter;
	ch->gain_offset = delay - gain;
	ch->dgain_offset = delay ? delay - 1 : 1;
	ch->shadow_offset = 1;
	ch->algo_period = 3;		/* a cycle of three frames: AE and AWB at each, IQ at the first */
	ch->ae_phases = 7;
	ch->awb_phases = 7;
	ch->awb_settled = 3;
	ch->iq_phases = 1;
	ch->vif_snap = ch->meta_frame = ch->meta_done = 0;
	ch->fps_base = ch->fps_frames = 0;
	ch->iq_fs_count = ch->iq_fs_lost = ch->iq_fe_count = ch->iq_fe_lost = 0;
	ch->mload_ok = ch->mload_lost = 0;
}

void isp_frame_sensor_done(struct isp_mid_abi *mid, u32 sensor, u32 event)
{
	u32 id;

	mutex_lock(&mid->process_lock.lock);
	for (id = 0; id < ARRAY_SIZE(mid->channel); id++) {
		struct isp_channel *ch = mid->channel[id];
		u64 frame;
		u32 mode;
		u8 vif;

		if (!frame_channel_open(ch) || ch->sensor != sensor)
			continue;

		vif = isp_mid_sensor_to_vif(sensor);
		mode = ch->mode;
		if (!isp_mid_is_frame_mode(mode))
			continue;
		if (isp_mid_uses_hdr_pipe(mode) && event + vif == DrvIsp_Vif_GetHdrChOffset())
			continue;

		if (ch->ctrl & ISP_CTRL_AE) {
			frame = DrvVif_GetSensorFrmCnt64(isp_mid_channel_to_vif(ch));
			ch->vif_frame = frame;
			isp_frame_run_work(&ch->work, 0, frame, WORK_SENSOR, true);
			isp_frame_notify_sensor_ae(vif, ch, 1);
		}
		break;
	}
	mutex_unlock(&mid->process_lock.lock);
}

static bool wait_for_previous_batch(void *isp)
{
	u16 done = DrvIsp_GetDebugFenceID(isp, BATCH_FENCE);

	if (done >= isp_frame_batch_fence) {
		isp_frame_fence_misses = 0;
		return true;
	}

	if (isp_frame_fence_misses < NO_FENCE)
		isp_frame_fence_misses++;
	else {
		isp_frame_batch_fence = done;
		isp_frame_fence_misses = 0;
		isp_cmdq_reset_buffer();
	}
	return false;
}

void isp_frame_start(void *data, u32 event)
{
	struct isp_mid_abi *mid = data;
	struct isp_channel *ch;
	void *isp, *queue;
	u64 frame;
	u32 id, mode, vif, ctrl, cus3a;
	bool batch, ready = true;

	/* Only isp_mid_close_channel closes a channel, and it takes this lock first. */
	mutex_lock(&mid->process_lock.lock);
	id = mid->active_channel;
	ch = frame_channel(mid, id);
	if (!frame_channel_open(ch))
		goto unlock;
	isp = DrvIsp_GetHandle();
	mode = ch->mode;
	if (!isp || isp_mid_is_frame_mode(mode))
		goto unlock;

	frame = ++ch->frame;
	if (frame < FIRST_ACTIVE_FRAME || (isp_skip_flags & SKIP_FRAME))
		goto unlock;

	vif = isp_mid_sensor_to_vif(ch->sensor);
	batch = !!mid->batch_mode;
	if (batch) {
		ready = wait_for_previous_batch(isp);
		if (isp_cmdq_next_buffer(ch))
			goto unlock;
		if (ready)
			isp_frame_mask_isp_input(mode, isp_mid_yuv_pipe(ch), true);
	}
	queue = &ch->work;
	ctrl = ch->ctrl;
	if (ctrl & ISP_CTRL_AE)
		isp_frame_run_work(queue, 0, frame, WORK_SENSOR, false);
	isp_frame_run_work(queue, 0, frame, WORK_ISP, false);
	if (!ready)
		goto unlock;

	isp_stats_route_hdr_awb(id, ch);
	DrvIsp_HDRReadDynamicAlign(isp, 0, ch->hdr_align);
	if ((ctrl & 1) && ch->stats.region[STAT_NE])
		DrvIsp_DNRReadIQNoiseEst(isp, 0, ch->ne_out,
					 (const u16 *)ch->stats.region[STAT_NE]);

	cus3a = ch->cus3a;
	if ((ctrl & (ISP_CTRL_AE | ISP_CTRL_AWB | ISP_CTRL_AF)) && (cus3a & (CUS_AE | CUS_AWB | CUS_AF)))
		isp_stats_signal_frame(id, 0);

	isp_frame_update_iq(ch, ch->stats.region, frame);

	if ((ctrl & ISP_CTRL_AE) && !(cus3a & CUS_AE) && ch->ae_out.change &&
	    ch->algo_period && (ch->ae_phases & BIT((u32)frame % ch->algo_period)))
		isp_frame_queue_sensor_exposure(vif, ch, frame,
						       ch->shutter_offset, ch->gain_offset);
	if ((ctrl & ISP_CTRL_IQ) && ch->debug_freeze != IQ_FROZEN) {
		isp_frame_queue_digital_gain(id, ch, frame, ch->dgain_offset);
		isp_frame_queue_iq_shadow(id, ch, frame - !!(cus3a & (CUS_AE | CUS_AWB)),
					       ch->shadow_offset, 0);
	}
	if ((ctrl & ISP_CTRL_AE) && !(cus3a & CUS_AE)) {
		isp_frame_run_work(queue, 0, frame, WORK_SENSOR, false);
		isp_frame_notify_sensor_ae(vif, ch, 1);
	}
	isp_frame_run_work(queue, 0, frame, WORK_ISP, false);
	isp_frame_shadow_apply(id, 1, ch->iq_slot, ch->iq_history);
	if (isp_skip_flags & BYPASS) {
		DrvIsp_ApplyIspBypassMode(isp);
		isp_frame_apply_digital_gain(1);
	}
	if (batch) {
		isp_frame_mask_isp_input(mode, isp_mid_yuv_pipe(ch), false);
		isp_cmdq_end_batch(ch);
	}

unlock:
	mutex_unlock(&mid->process_lock.lock);
}

void isp_frame_output_done(void *data, u32 event)
{
	struct isp_mid_abi *mid = data;
	struct isp_channel *ch;
	void *isp, *stats;

	mutex_lock(&mid->process_lock.lock);
	ch = frame_channel(mid, mid->active_channel);
	if (!frame_channel_open(ch))
		goto unlock;

	if (isp_mid_is_frame_mode(ch->mode)) {
		isp_fmode_frame_done(ch, event);
		goto unlock;
	}
	if (isp_skip_flags & SKIP_FRAME)
		goto unlock;

	isp = DrvIsp_GetHandle();
	if (isp) {
		stats = ch->stats.hardware;
		if (stats) {
			DrvIsp_CopyStatisBufInfo(isp, ch->stats.region);
			mid->memory.flush(stats, DrvIsp_HWBufferAllocSize());
		}
		ch->done++;
	}
unlock:
	mutex_unlock(&mid->process_lock.lock);
}
