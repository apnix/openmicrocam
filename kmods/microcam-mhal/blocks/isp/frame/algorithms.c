/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <linux/math64.h>
#include <linux/string.h>
#include "frame.h"

enum {
	UNITY = 1024,
};

static u32 isp_frame_original_fps;

int isp_fmode_exposure_hdr_mode(u32 gain_mode, u32 shutter_mode, u32 mode, u8 *out);
void isp_dbg_set_sensor_rate(u32 vif, u32 fps);

static struct isp_ae_out *ae_out(struct isp_channel *ch)
{
	return &ch->ae_out;
}

static struct isp_awb_out *awb_out(struct isp_channel *ch)
{
	return &ch->awb_out;
}

static struct isp_channel_iq *current_slot(struct isp_channel *ch)
{
	return &ch->iq[ch->iq_slot];
}

static void quantize_exposure(struct isp_exposure *exp, u32 gain, u32 shutter)
{
	u32 dg = exp->isp_gain;

	if ((gain != exp->sensor_gain || shutter != exp->shutter) && gain && shutter)
		dg = exp->shutter * (dg * exp->sensor_gain / gain) / shutter;

	exp->sensor_gain = gain;
	exp->shutter = shutter;
	exp->isp_gain = max_t(u32, dg, UNITY);
}

void isp_frame_compensate_sensor_exposure(u32 vif, struct isp_channel *ch)
{
	struct isp_ae_out *ae = ae_out(ch);
	u32 gain, shutter;

	if (isp_mid_uses_hdr_pipe(ch->mode)) {
		gain = DrvSensorTryGain(vif, ae->short_exp.sensor_gain);
		shutter = DrvSensorTryShutter(vif, ae->short_exp.shutter);
		quantize_exposure(&ae->short_exp, gain, shutter);
		vif += DrvIsp_Vif_GetHdrChOffset();
	} else {
		ae->short_exp.isp_gain = max_t(u32, ae->short_exp.isp_gain, UNITY);
	}
	gain = DrvSensorTryGain(vif, ae->long_exp.sensor_gain);
	shutter = DrvSensorTryShutter(vif, ae->long_exp.shutter);
	quantize_exposure(&ae->long_exp, gain, shutter);
}

static void algo_ae(void *isp, struct isp_channel *ch, const void *stats)
{
	struct isp_ae_in *in = &isp_algo_in.ae;
	struct isp_ae_out *out = ae_out(ch);
	s32 sensor = ch->sensor;
	u8 vif = isp_mid_sensor_to_vif(sensor);

	in->size = sizeof(*in);
	in->histogram = AT(stats, 12, const u16 *);
	in->histogram1 = NULL;
	in->rgbir = AT(stats, 32, const u16 *);
	in->blocks_x = ch->inout.ae.blocks_x;
	in->blocks_y = ch->inout.ae.blocks_y;
	in->avg = AT(stats, 0, const struct isp_ae_block *);
	in->avg_short = NULL;
	in->aperture = out->aperture;
	in->long_exp = out->long_exp;
	in->short_exp = out->short_exp;
	in->previous_y = out->current_y;
	in->previous_avg = out->avg_y;
	isp_fmode_exposure_hdr_mode(ch->plane.gain_ctrl_num, ch->plane.shutter_ctrl_num,
						   ((u8)ch->mode), &in->hdr);
	in->debug = ch->ae_debug;

	if ((ch->ctrl & ISP_CTRL_AE) && !(ch->cus3a & CUS_AE)) {
		DrvSensorGetFPS(sensor, &in->fps);
		DoAe(ch->ae, in, out);
		isp_frame_compensate_sensor_exposure(vif, ch);

		if (out->deband_fps && out->deband_fps != in->fps) {
			isp_frame_original_fps = in->fps;
			isp_dbg_set_sensor_rate(vif, out->deband_fps);
		} else if (!out->deband_fps && isp_frame_original_fps) {
			isp_dbg_set_sensor_rate(vif, isp_frame_original_fps);
			isp_frame_original_fps = 0;
		}
	}

	DrvIsp_SaveDebugValue(isp, (out->long_exp.sensor_gain & 0x3fffff) >> 6);
}

static void algo_awb(struct isp_channel *ch, const void *stats)
{
	struct isp_awb_in *in = &isp_algo_in.awb;

	if (!ch)
		return;

	in->size = sizeof(*in);
	in->frame = ((u32)ch->frame);
	in->bv = ae_out(ch)->bv;
	in->y = ae_out(ch)->current_y;
	in->reserved0 = current_slot(ch)->shadow.wdr_enabled | current_slot(ch)->shadow.hdr_enabled << 8;
	in->hdr = !!isp_mid_uses_hdr_pipe(ch->mode);
	/* The crop and sample values use the layout stored in the input block. */
	AT(in, 0x1c, u32) = 1;
	AT(in, 0x20, u32) = 1;
	AT(in, 0x24, u32) = ch->inout.crop_w;
	AT(in, 0x28, u32) = ch->inout.crop_h;
	in->blocks_x = ch->inout.awb.blocks_x;
	in->blocks_y = ch->inout.awb.blocks_y;
	AT(in, 0x30, u32) = 0x00020004;
	AT(in, 0x34, u32) = 0x0008000a;
	in->avg = AT(stats, 8, const struct isp_awb_block *);
	in->avg_short = in->hdr ? AT(stats, 24, const struct isp_awb_block *) : NULL;
	in->debug = ch->awb_debug;

	if ((ch->ctrl & ISP_CTRL_AWB) && !(ch->cus3a & CUS_AWB))
		DoAwb(ch->awb, in, awb_out(ch));
}

static void run_iq(struct isp_channel *ch, const void *stats, bool per_frame)
{
	static const u8 hw_gain_order[] = { 0, 1, 3, 2 };
	struct iq_input *in = &isp_algo_in.iq;
	const struct isp_ae_out *ae;
	const struct isp_awb_out *awb;
	struct isp_wbg_cfg *wb;
	struct iq_ctx *ctx;
	struct iq_shadow *shadow;
	struct isp_channel_iq *slot;
	u32 i;

	if (!ch)
		return;

	slot = current_slot(ch);
	ae = ae_out(ch);
	awb = awb_out(ch);
	wb = &slot->wb;
	*wb = (struct isp_wbg_cfg){ .unity = !!isp_mid_uses_hdr_pipe(ch->mode) };
	for (i = 0; i < ARRAY_SIZE(wb->ch); i++)
		wb->ch[i].gain = awb->gains[hw_gain_order[i]];

	in->size = sizeof(*in);
	in->frame = ((u32)ch->frame);
	in->bv = ae->bv;
	in->digital_gain = ae->long_exp.isp_gain;
	in->digital_gain_short = ae->short_exp.isp_gain;
	in->total_gain = (ae->long_exp.sensor_gain * ae->long_exp.isp_gain + UNITY / 2) / UNITY;
	in->shutter = ae->long_exp.shutter;
	in->sensor_temp = 36;
	in->isp_temp = 36;
	in->ct = awb->ct;
	in->r = awb->gains[0];
	in->g = awb->gains[1];
	in->b = awb->gains[3];
	in->ir_gain = UNITY;
	in->ir_block = 0;
	in->width = ch->inout.crop_w;
	in->height = ch->inout.crop_h;
	in->cell_width = in->cell_height = 16;
	in->reserved1 = 0;
	in->gamma_weight = ae->gamma_weight;
	in->pipe = isp_iq_pipe(ch);
	in->ae = stats ? AT(stats, 0, const struct isp_ae_block *) : NULL;
	in->debug = slot->shadow.debug;
	in->ccm_update = awb->ccm_update;
	memcpy(in->ccm, awb->ccm, sizeof(in->ccm));
	in->ne = ch->ne_out;
	in->hdr_state = ch->hdr_state;
	in->hdr_alignment = ch->hdr_align;

	if (!(ch->ctrl & ISP_CTRL_IQ))
		return;

	ctx = slot->ctx;
	shadow = &slot->shadow;
	if (per_frame)
		DoIqPerFrame(ctx, in, shadow);
	else
		DoIq(ctx, in, shadow);
}

void isp_frame_run_iq(struct isp_channel *ch, const void *stats)
{
	run_iq(ch, stats, false);
}

static void algo_iq_frame(struct isp_channel *ch, const void *stats)
{
	run_iq(ch, stats, true);
}

void isp_frame_refresh_iq_gains(struct isp_channel *ch)
{
	const struct isp_ae_out *ae;
	struct isp_channel_iq *slot;
	bool hdr;

	if (!ch)
		return;
	ae = ae_out(ch);
	slot = current_slot(ch);
	hdr = isp_mid_uses_hdr_pipe(ch->mode);

	slot->main_gain = hdr ? ae->short_exp.isp_gain : ae->long_exp.isp_gain;
	slot->second_gain = hdr ? ae->long_exp.isp_gain : UNITY;
	slot->post_gain = UNITY;
}

void isp_frame_update_iq(struct isp_channel *ch, const void *stats, u32 frame)
{
	const struct isp_awb_out *awb;
	const struct isp_ae_out *ae;
	u32 i, phase, history;
	void *isp = DrvIsp_GetHandle();
	struct isp_channel_iq *slot;

	if (!isp || !frame_channel_open(ch) || !stats || !ch->algo_period)
		return;
	phase = BIT(frame % ch->algo_period);
	if (frame >= ch->awb_settled)
		ch->awb_phases = BIT(2);

	if (isp_mid_is_frame_mode(ch->mode) == 1) {
		if (phase & ch->iq_phases)
			isp_frame_rotate_iq(ch);
		ch->iq_history = (ch->iq_history + 1) % 9;
	}

	if (phase & ch->ae_phases)
		algo_ae(isp, ch, stats);
	if (phase & ch->awb_phases)
		algo_awb(ch, stats);
	isp_frame_refresh_iq_gains(ch);

	slot = current_slot(ch);
	if (phase & ch->iq_phases) {
		isp_frame_run_iq(ch, stats);
		memcpy(slot->shadow.changed, slot->shadow.dirty, sizeof(slot->shadow.changed));
		memcpy(slot->shadow.mload_changed, slot->shadow.mload.dirty, sizeof(slot->shadow.mload_changed));
	}
	algo_iq_frame(ch, stats);
	history = ch->iq_history;
	memcpy(ch->black_level_history[history], slot->shadow.black_level, sizeof(ch->black_level_history[history]));

	awb = awb_out(ch);
	ae = ae_out(ch);
	for (i = 0; i < ARRAY_SIZE(awb->gains); i++)
		ch->awb_gains[i] = awb->gains[i];
	ch->fence = DrvIsp_GetVpeCmdqFenceId();
	history = frame % 6;
	ch->history_slot = history;
	ch->shutter_history[history] = ae->long_exp.shutter;
	ch->gain_history[history] = ae->long_exp.sensor_gain;
	ch->ct_history[history] = awb->ct;
	isp_frame_save_metadata(ch);
}
