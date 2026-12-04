/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <linux/kernel.h>
#include <linux/math64.h>

#include "apex.h"

enum {
	APEX_EV = 16384,
	APEX_LOG_10 = 54426,
	APEX_LOG_100 = 108853,
	APEX_LOG_1000 = 163279,
	APEX_LOG_10000 = 217706,
	APEX_LOG_100000 = 272132,
	APEX_LOG_1000000 = 326559,
	APEX_LOG_10000000 = 380985,
	APEX_LOG_100000000 = 435412,
	APEX_LOG_ISO_BASE = 26933,
	APEX_DIRECT_MAX = 1000,
};

static const u32 apex_log[] = {
#include "apex_log.inc"
};

static const struct apex_band {
	u32 reciprocal;
	s32 reciprocal_log;
} apex_bands[] = {
	{ 1000000, APEX_LOG_1000000 },
	{ 10000000, APEX_LOG_10000000 },
	{ 100000000, APEX_LOG_100000000 },
};

s32 isp_apex_log2(u32 index)
{
	return apex_log[index];
}

static s32 direct_log(u32 index)
{
	return isp_apex_log2(min(index, (u32)APEX_DIRECT_MAX));
}

static s32 log_reciprocal(u32 value, u32 numerator)
{
	return direct_log((numerator + value / 2) / value);
}

u32 isp_apex_exp2(u32 log_value)
{
	u32 lower = 1;
	u32 upper = APEX_DIRECT_MAX;

	/* Find the first entry above the input, with the search limited to the direct range. */
	while (lower < upper) {
		u32 middle = (lower + upper) / 2;

		if (apex_log[middle] > log_value)
			upper = middle;
		else
			lower = middle + 1;
	}

	/* Compare unsigned distances. Keep the upper index on a tie. */
	return upper - (log_value - apex_log[upper - 1] < apex_log[upper] - log_value);
}

s32 isp_apex_aperture(u16 f_number_x10)
{
	return 2 * (direct_log(f_number_x10) - APEX_LOG_10);
}

u16 isp_apex_fnumber_x10(u32 av)
{
	return isp_apex_exp2(APEX_LOG_10 + av / 2);
}

s32 isp_apex_usec_to_tv(u32 shutter_us)
{
	unsigned int band;

	if (shutter_us < APEX_DIRECT_MAX)
		return APEX_LOG_1000000 - isp_apex_log2(shutter_us);

	band = (shutter_us >= 10000) + (shutter_us >= 100000);
	return log_reciprocal(shutter_us, apex_bands[band].reciprocal) +
	       APEX_LOG_1000000 - apex_bands[band].reciprocal_log;
}

u32 isp_apex_tv_to_usec(u32 tv)
{
	const struct apex_band *band;
	u32 divisor;

	if (tv > APEX_LOG_1000)
		return isp_apex_exp2(APEX_LOG_1000000 - tv);

	band = &apex_bands[(tv <= APEX_LOG_100) + (tv <= APEX_LOG_10)];
	divisor = isp_apex_exp2(tv + band->reciprocal_log - APEX_LOG_1000000);
	return (band->reciprocal + divisor / 2) / divisor;
}

static s32 reciprocal_iso_to_sv(u32 iso, unsigned int band)
{
	return apex_bands[band].reciprocal_log - APEX_LOG_ISO_BASE -
	       log_reciprocal(iso, apex_bands[band].reciprocal);
}

s32 isp_apex_iso_to_sv(u32 iso)
{
	if (iso <= APEX_DIRECT_MAX)
		return isp_apex_log2(iso) - APEX_LOG_ISO_BASE;

	return reciprocal_iso_to_sv(iso, (iso > 10000) + (iso > 100000));
}

s32 isp_apex_gain_to_sv(u32 gain)
{
	return isp_apex_iso_to_sv((gain * 100 + 512) / 1024);
}

u32 isp_apex_sv_to_gain(u32 sv)
{
	const struct apex_band *band;
	u32 log_iso = sv + APEX_LOG_ISO_BASE;

	if (sv <= APEX_LOG_1000 - APEX_LOG_ISO_BASE)
		return (isp_apex_exp2(log_iso) * 1024 + 50) / 100;

	band = &apex_bands[(sv > APEX_LOG_10000 - APEX_LOG_ISO_BASE) +
			   (sv > APEX_LOG_100000 - APEX_LOG_ISO_BASE)];
	return (band->reciprocal / 100 * 1024) /
	       isp_apex_exp2(band->reciprocal_log - log_iso);
}

void isp_apex_from_plain(struct isp_plain_to_apex *values)
{
	struct isp_apex_exposure *exposure = &values->exposure;

	*exposure = (struct isp_apex_exposure) {
		.tv = isp_apex_usec_to_tv(values->shutter_us),
		.sensor_sv = isp_apex_iso_to_sv(values->iso),
		.av = isp_apex_aperture(values->f_number_x10),
		.bv = (s32)((values->lv_x10 * APEX_EV + 5) / 10) - 5 * APEX_EV,
	};
}

int ae_grid_cell_compare(const void *left, const void *right)
{
	s32 a = *(const s32 *)left;
	s32 b = *(const s32 *)right;

	return (a > b) - (a < b);
}
