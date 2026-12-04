// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Applying the next exposure: the user's limits, the mains period against banding and the sensor's shutter step,
 * each keeping the product of the shutter and the gains, then the APEX record again from the plain values.
 */
#include <linux/kernel.h>
#include <linux/math64.h>

#include "ae.h"

/* The mains periods in µs. */
#define AE_PERIOD_60HZ 8333
#define AE_PERIOD_50HZ 10000

static bool tracing(const struct isp_ae *ae)
{
	return ae->frame && (ae->debug & AE_DEBUG_FLOW);
}

static u32 total_gain(u32 gain, u32 isp_gain)
{
	return gain * isp_gain >> 10;
}

/* An exposure over the product of two of its factors. */
static u32 share(u64 exposure, u32 a, u32 b)
{
	return div64_u64(exposure, (u64)a * b);
}

static u32 limit(u32 value, u32 low, u32 high)
{
	if (value < low)
		return low;
	return min(value, high);
}

/* What the interpolation variant interpolates in: shutter times gains over the F-number squared. */
static u64 linear_exposure(u32 shutter, u32 gain, u32 isp_gain, u16 f_number)
{
	return div64_u64((u64)shutter * gain * isp_gain, (u64)f_number * f_number);
}

static void apex_gains(struct isp_apex_exposure *apex, u32 gain, u32 isp_gain)
{
	apex->sensor_sv = isp_apex_gain_to_sv(gain);
	apex->digital_sv = isp_apex_gain_to_sv(total_gain(gain, isp_gain)) - apex->sensor_sv;
}

static bool rgbir_gain(const struct isp_ae *ae)
{
	return ae->rgbir && ae->rgbir_live && ae->mode != 4;
}

/*
 * Bring the exposure within the user's limits and keep its product: the shutter takes what the gains cannot, then
 * the sensor gain, then the ISP gain. A manual exposure is left alone.
 */
int ae_limit(struct isp_ae *ae, struct isp_apex_exposure *apex, struct ae_exposure *exp)
{
	u32 gain = exp->gain, isp_gain = exp->isp_gain, shutter = exp->shutter;
	/* x1024, so the quotients below keep the gains' unit. */
	u64 exposure = (u64)total_gain(gain, isp_gain) * shutter << 10;
	u32 isp_kept = limit(isp_gain, exp->isp_gain_min, exp->isp_gain_max);

	switch (ae->mode) {
	case 0:
	case 1:
		gain = limit(gain, exp->gain_min, exp->gain_max);
		shutter = limit(share(exposure, gain, isp_kept), exp->shutter_min, exp->shutter_max);
		gain = limit(share(exposure, isp_kept, shutter), exp->gain_min, exp->gain_max);
		isp_gain = limit(share(exposure, shutter, gain), exp->isp_gain_min, exp->isp_gain_max);
		break;
	case 2:
		/* Gain priority: only the shutter moves. */
		shutter = limit(share(exposure, gain, isp_gain), exp->shutter_min, exp->shutter_max);
		break;
	case 3:
		/* Shutter priority: the sensor gain, then the ISP gain. */
		gain = limit(share(exposure, shutter, isp_kept), exp->gain_min, exp->gain_max);
		isp_gain = limit(share(exposure, shutter, gain), exp->isp_gain_min, exp->isp_gain_max);
		break;
	case 4:
		return 0;
	default:
		gain = isp_gain = shutter = 0;
	}

	exp->at_limit = gain == exp->gain_min || gain == exp->gain_max || isp_gain == exp->isp_gain_min ||
			isp_gain == exp->isp_gain_max || shutter == exp->shutter_min || shutter == exp->shutter_max;
	if (!exp->at_limit)
		return 0;
	exp->shutter = shutter;
	exp->gain = gain;
	exp->isp_gain = isp_gain;
	ae->exp.next_exposure = linear_exposure(shutter, gain, isp_gain, exp->aperture);
	apex->tv = isp_apex_usec_to_tv(shutter);
	apex_gains(apex, gain, isp_gain);
	apex->bv = ae_bv(apex);
	if (tracing(ae))
		printk("ae: limited to %u us x %u x %u (tv %d sv %d+%d)\n", shutter, gain, isp_gain, apex->tv, apex->sensor_sv, apex->digital_sv);
	return 0;
}

/* Strict flicker handling avoids these numbers of mains periods. */
static u32 strict_periods(u32 periods, bool hz60)
{
	if (hz60) {
		if (periods == 5 || periods == 11)
			return periods - 1;
		if (periods == 6 || periods == 12)
			return periods + 1;
		return periods;
	}
	return periods == 5 || periods == 10 || periods == 15 ? periods - 1 : periods;
}

/*
 * Against banding a shutter of one mains period or more becomes a whole number of periods, and the gains take the
 * difference: the sensor gain while it stays under its maximum, else the ISP gain (always in gain priority). In
 * strict mode a shorter shutter is lengthened to one period.
 */
int ae_deband(struct isp_ae *ae, struct isp_apex_exposure *apex, struct ae_exposure *exp)
{
	u32 period = ae->flicker == 1 ? AE_PERIOD_60HZ : AE_PERIOD_50HZ;
	u32 gain = exp->gain, isp_gain = exp->isp_gain, shutter = exp->shutter;
	u32 gain_max = exp->sensor_gain_max, isp_gain_max = exp->isp_gain_limit;
	u32 was_gain = gain, was_isp_gain = isp_gain, banded, ratio = 1024, scaled;
	bool strict = ae->flicker_strict, shorter = shutter < period;

	ae->deband_to_isp = ae->mode == 2;
	if (ae->flicker_mode == 1 || ae->mode == 3 || ae->mode == 4)
		return 0;

	if (shorter) {
		banded = strict ? period : shutter;
	} else {
		u32 periods = shutter / period;

		if (strict)
			periods = strict_periods(periods, ae->flicker == 1);
		banded = max(periods * period, 1u);
		ratio = (shutter << 10) / banded;
	}

	scaled = gain * ratio >> 10;
	if (!ae->deband_to_isp && scaled < gain_max)
		gain = scaled;
	else
		isp_gain = isp_gain * ratio >> 10;

	if (shorter && strict) {
		isp_gain = shutter * isp_gain / banded;
		if (isp_gain < 1024) {
			gain = max(shutter * was_gain * was_isp_gain / banded, (u32)exp->sensor_gain_min);
			isp_gain = 1024;
		}
	}

	if ((u64)gain_max * isp_gain_max < gain * isp_gain) {
		if (ae->debug & AE_DEBUG_FLOW)
			printk("ae: de-banding: gains %u x %u past the limits %u x %u\n", gain, isp_gain, gain_max, isp_gain_max);
		gain = gain_max;
		isp_gain = isp_gain_max;
	} else {
		if (gain > gain_max) {
			isp_gain = gain * isp_gain / gain_max;
			gain = gain_max;
		}
		if (isp_gain > isp_gain_max) {
			gain = isp_gain * gain / isp_gain_max;
			isp_gain = isp_gain_max;
		}
	}

	if (tracing(ae))
		printk("ae: de-banded %u us x %u x %u to %u us x %u x %u\n", shutter, was_gain, was_isp_gain, banded, gain, isp_gain);
	exp->shutter = banded;
	exp->gain = gain;
	exp->isp_gain = isp_gain;
	if (ae->debug & AE_DEBUG_LINEAR)
		ae->exp.next_exposure = linear_exposure(banded, gain, isp_gain, exp->aperture);
	if (banded != shutter)
		apex->tv = isp_apex_usec_to_tv(banded);
	apex_gains(apex, gain, isp_gain);
	return 0;
}

/*
 * The last step: the shutter in whole sensor steps, the total gain corrected by the rounding (into the sensor gain
 * when the IQ file asks for it, else into the ISP gain), the gains within their limits, and the APEX record from
 * the result. When the ISP gain cannot take the correction the shutter is not rounded.
 */
int ae_apply(struct isp_ae *ae, struct isp_apex_exposure *apex, struct ae_exposure *exp)
{
	u32 step = max(exp->shutter_step, 1u);
	u32 gain = exp->gain, shutter = exp->shutter;
	u32 product = gain * exp->isp_gain;
	u32 total = product >> 10, gain_floor = max(gain, 1024u);
	u32 applied, steps, corrected, isp_gain;

	/* The step is in ns; the rounded shutter in µs, at least 1. */
	applied = max(((1000 * shutter / step) * step + 999) / 1000, 1u);
	steps = step > applied * 1000 ? 1 : applied * 1000 / step;
	exp->quantum = div64_u64((u64)shutter * 1024000, steps * step);

	corrected = (exp->quantum * total + 512) & ~0x3ffu;

	if (ae->shutter_comp == 1 && ae->in->hdr != 2) {
		isp_gain = max((u32)div64_u64(product & ~0x3ffu, gain_floor), 1024u);
		gain = (corrected + isp_gain / 2) / isp_gain;
	} else {
		isp_gain = (corrected + gain / 2) / gain_floor;
	}
	if (rgbir_gain(ae))
		isp_gain = ae_ir_isp_gain(ae, isp_gain);

	if (ae->flicker_strict || gain > exp->gain_max || gain < exp->gain_min) {
		gain = limit(gain, exp->gain_min, exp->gain_max);
		isp_gain = (corrected + gain / 2) / max(gain, 1024u);
	}

	if (isp_gain > exp->isp_gain_limit || isp_gain < 1024) {
		if (ae->debug & 1)
			printk("ae: ISP gain %u cannot take the shutter rounding %u -> %u us\n", isp_gain, shutter, applied);
		isp_gain = ((product & ~0x3ffu) + gain / 2) / max(gain, 1024u);
		isp_gain = min(max(isp_gain, 1024u), exp->isp_gain_limit);
		if (rgbir_gain(ae))
			isp_gain = ae_ir_isp_gain(ae, isp_gain);
		applied = shutter;
	}

	exp->gain = gain;
	exp->isp_gain = isp_gain;
	exp->shutter = applied;
	exp->total_gain = total_gain(gain, isp_gain);
	if (applied != shutter)
		apex->tv = isp_apex_usec_to_tv(applied);
	apex_gains(apex, gain, isp_gain);
	apex->bv = ae_bv(apex);

	/* RGB-IR: the IR ratio is taken over on every other frame. */
	if (ae->rgbir) {
		if (ae->rgbir_live) {
			ae->ir_ratio_latched = ae->ir_ratio;
			ae->rgbir_live = 0;
			ae->rgbir_latched = 0;
			ae->next.digital_sv = isp_apex_gain_to_sv(exp->total_gain) - ae->next.sensor_sv;
		} else if (ae->rgbir_latched & 1) {
			ae->rgbir_live = 1;
		} else {
			ae->rgbir_latched++;
		}
	}
	if (ae->debug & 1)
		printk("ae: set %u us x %u x %u\n", applied, gain, isp_gain);
	return 0;
}
