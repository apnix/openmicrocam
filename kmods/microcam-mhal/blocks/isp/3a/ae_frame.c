// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * One AE frame: take the applied exposure from the caller, apply the API blocks staged since the last frame,
 * detect flicker, meter, run the state machine and report the exposure for the sensor.
 */
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/string.h>
#include <linux/math64.h>
#include <microcam_linux.h>

#include "ae.h"

/* The channel's AE control block: the processing switch and the debug bits. */
struct ae_control {
	u32 run;
	u16 flags;
};

#define AE_DEBUG_FRAME 0x40
#define AE_DEBUG_FLICKER 0x100

/* Statistics that fail metering are skipped this many frames in a row at most. */
#define AE_UNRELIABLE_SKIPS 3


/* Copy the API blocks the setters staged into the live state. */
int ae_take_api(struct isp_ae *ae)
{
	struct ae_pending *api = &ae->api;
	struct ae_strategy *strategy = &ae->strategy;

	if (api->pending != 1)
		return 0;

	ae->mode = api->mode;
	ae->manual = api->manual_apex;
	ae->manual_short = api->manual_apex_short;
	ae->ev_comp = api->ev_comp;
	ae->ev_grad = api->ev_grad;
	ae->stable_in = api->stable_in;
	ae->stable_out = api->stable_out;
	ae->speed_curve = api->speed;
	ae->metering = api->metering;
	memcpy(ae->weights, api->weights, sizeof(ae->weights));

	*strategy = api->strategy;
	ae->bright.strength = strategy->tone[0][0];
	ae->bright.sensitivity = strategy->tone[0][1];
	ae->dark.strength = strategy->tone[1][0];
	ae->dark.sensitivity = strategy->tone[1][1];
	ae->auto_strength = strategy->tone[2][0];
	ae->auto_sensitivity = strategy->tone[2][1];
	ae->strategy_ex = api->strategy_ex;

	ae->flicker_ex = api->flicker_ex;
	ae->flicker_ex.amplitude = 100 - api->flicker_ex.amplitude;
	if (api->flicker_ex.enable == 1) {
		/* The run-time detector owns the flicker setting. */
		ae->flicker = ae->flicker_ex.type != 1;
		ae->flicker_mode = 2;
		ae->detect_armed = 0;
		ae->detect_fps = 0;
	} else {
		ae->flicker = api->flicker;
		ae->flicker_mode = api->flicker_mode;
	}

	ae->rgbir = ae->rgbir_live = api->rgbir;
	if (ae->rgbir)
		ae->rgbir_latched = 0;
	ae->ir_max_y = api->rgbir_max_y;
	ae->ir_min_comp = api->rgbir_min_comp;

	ae->stabilizer = api->stabilizer;
	ae->stabilizer_diff = api->stabilizer_diff;
	ae->stabilizer_percent = api->stabilizer_percent;
	if (api->stabilizer == 1) {
		ae->motion_state = 2;
		ae->motion_blocks = 0;
	}

	ae->day_night = api->day_night[0];
	ae->day_night_bv = api->day_night[1];
	api->pending = 0;
	ae->update = 1;
	return 0;
}

/* The caller's applied exposure becomes this frame's working exposure. */
static void take_exposure(struct ae_exposure *exp, const struct isp_exposure *applied, u16 aperture)
{
	exp->gain = applied->sensor_gain;
	exp->isp_gain = applied->isp_gain;
	exp->shutter = applied->shutter;
	exp->aperture = aperture;
	exp->exposure = div64_u64((u64)applied->sensor_gain * applied->isp_gain * applied->shutter, (u32)aperture * aperture);
}

/* Statistics on another grid than 32 x 32 blocks: lay both metering windows out again. */
static void meter_again(struct isp_ae *ae)
{
	struct ae_cells whole = { ae->grid[0].cols, ae->grid[0].rows };
	struct ae_cells centre = { ae->grid[1].cols, ae->grid[1].rows };

	ae_lay_grid(ae, 0, 1024, 1024, 0, 0, whole);
	if (ae->rgbir)
		ae_lay_grid(ae, 1, 1024, 1024, 0, 0, whole);
	else
		ae_lay_grid(ae, 1, 409, 409, 0, 0, centre);
}

/* The highest de-banding rate (fps x 1000) below the sensor's. */
static u32 deband_rate(u32 fps)
{
	static const u32 rates[] = { 55000, 27500, 13750 };
	int i;

	for (i = 0; i < ARRAY_SIZE(rates); i++)
		if (fps > rates[i])
			return rates[i];
	return 0;
}

static void detect_flicker(struct isp_ae *ae, u16 flags)
{
	if (ae->flicker_ex.enable) {
		ae->detect_debug = !!(flags & AE_DEBUG_FLICKER);
		ae_detect_mains_running(ae);
	} else {
		if (!ae->flicker_mode)
			ae->flicker_strict = 1;
		if (ae->flicker_strict) {
			if (!ae->deband_fps) {
				if (flags & AE_DEBUG_FRAME)
					printk("ae: frame %u at %u mfps, de-banding off\n", ae->frame, ae->fps);
				ae->deband_fps = deband_rate(ae->fps);
			}
			ae_detect_mains_startup(ae);
		}
		ae->detect_effective = 0;
		ae->detect_score = 50;
	}
	ae->deband_fps = 0;
}

static void run_state(struct isp_ae *ae, u32 run)
{
	switch (ae->state) {
	case AE_RUN:
		if (run == 1)
			ae_run_frame(ae);
		break;
	case AE_START:
		ae_start_bv(ae);
		ae->stable = 0;
		ae->at_boundary = 0;
		ae_apply(ae, &ae->cur, &ae->exp);
		fallthrough;
	case AE_RESUME:
		ae->state = AE_RUN;
		break;
	}
}

static void report(struct isp_ae *ae, struct isp_ae_out *out)
{
	const struct ae_exposure *exp = &ae->exp, *exp_short = &ae->exp_short;
	int i;

	out->change = ae_converged(ae) ? ae->update != 0 : 1;
	out->long_exp = (struct isp_exposure){ exp->shutter, exp->gain, exp->isp_gain };
	out->short_exp = (struct isp_exposure){ exp_short->shutter, exp_short->gain, exp_short->isp_gain };
	out->bv = ae->bv;
	out->current_y = ae->cur_y[ae->set];
	out->avg_y = ae->avg_y;
	out->weight_y_short = ae->cur_y[3];
	out->avg_y_short = ae->avg_y_short;
	out->target_y = ae->target_smooth;
	out->stable = ae->stable;
	out->limit = ae->at_boundary;
	out->hdr_count = ae->hdr_ratio.points;
	for (i = 0; i < ARRAY_SIZE(out->hdr_ratio); i++)
		out->hdr_ratio[i] = ae->hdr_ratio.x[i];
	out->deband_fps = ae->deband_fps;
	out->aperture = exp->aperture;
	out->hist_max = ae->hist_max;
	out->gamma_weight = ae->strategy_ex_info[AE_EX_BLEND] + 1;
}

static void trace(const struct isp_ae *ae, const struct isp_ae_out *out, bool hdr)
{
	printk("ae: y %u (short %u) for %u at bv %d, %s: next %u us x %u x %u, %u ns a line\n", out->current_y, out->weight_y_short, out->target_y, out->bv, out->change ? "new" : "held", out->long_exp.shutter, out->long_exp.sensor_gain, out->long_exp.isp_gain, ae->exp.shutter_step);
	if (hdr)
		printk("ae: next short frame %u us x %u x %u, %u ns a line\n", out->short_exp.shutter, out->short_exp.sensor_gain, out->short_exp.isp_gain, ae->exp_short.shutter_step);
}

int DoAe(struct isp_ae *ae, const struct isp_ae_in *in, struct isp_ae_out *out)
{
	const struct ae_control *control;
	int unreliable;

	ae->in = in;
	ae->out = out;
	if (in->blocks_x != 32 || in->blocks_y != 32)
		meter_again(ae);
	take_exposure(&ae->exp, &in->long_exp, in->aperture);
	take_exposure(&ae->exp_short, &in->short_exp, in->aperture);
	ae->fps = in->fps < 3000 ? in->fps * 1000 : in->fps;
	control = in->debug;
	ae->debug = control->flags;

	ae_take_api(ae);
	detect_flicker(ae, ae->debug);

	unreliable = ae_meter(ae);
	ae->bv = ae_scene_bv(ae);
	ae->target = ae_curve_at(ae->target_curve, ae->bv);
	ae->stable = ae_stable_now(ae);
	ae_detect_motion(ae);

	if (unreliable && ae->state == AE_RUN && ae->unreliable_frames < AE_UNRELIABLE_SKIPS) {
		ae->unreliable_frames++;
		printk("ae: frame %u: statistics unreliable, skipped\n", ae->frame);
		return -1;
	}
	ae->unreliable_frames = 0;
	run_state(ae, control->run);
	ae->frame++;

	/* Without HDR the short frame follows the long one. */
	if (!in->hdr) {
		ae->exp_short.gain = ae->exp.gain;
		ae->exp_short.isp_gain = ae->exp.isp_gain;
		ae->exp_short.shutter = ae->exp.shutter;
	}
	report(ae, out);
	if (ae->debug & AE_DEBUG_FRAME)
		trace(ae, out, in->hdr);
	ae->update = 0;
	return 0;
}
EXPORT_SYMBOL(DoAe);
