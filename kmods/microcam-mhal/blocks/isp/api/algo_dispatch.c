/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/* The lower API: an algorithm id goes to its block (IQ, AE, AWB, AF, calibration) by its high byte. */
#include <linux/module.h>
#include "api.h"

struct ae_api_row {
	u16 id, size;
	int (*set)(struct isp_ae *, void *);
	int (*get)(struct isp_ae *, void *);
};

struct awb_api_row {
	u16 id, size;
	int (*set)(struct isp_awb *, void *);
	int (*get)(struct isp_awb *, void *);
};

/* AF ids reach the AF object's own methods, at these offsets in it. */
struct af_dispatch_row {
	u32 id;
	u32 size;
	u16 set_off;
	u16 get_off;
};

typedef int (*af_method_fn)(void *, void *);

static int ae_set_flicker(struct isp_ae *ae, void *data)
{
	return DrvAlgo_IF_AE_SetFlicker(ae, data);
}

static const struct ae_api_row ae_rows[] = {
	{ 0x1401, 520, NULL, ae_api_get_weighted_luma },
	{ 0x1402, 572, NULL, ae_api_read_exposure },
	{ 0x1403, 8, ae_api_set_ev_bias, ae_api_get_ev_bias },
	{ 0x1404, 4, ae_api_set_mode, ae_api_get_mode },
	{ 0x1405, 16, ae_api_set_manual_long, ae_api_get_manual_long },
	{ 0x1406, 4, ae_api_set_run_state, ae_api_get_run_state },
	{ 0x1407, 132, ae_api_set_target, ae_api_get_target },
	{ 0x1408, 40, ae_api_set_convergence, ae_api_get_convergence },
	{ 0x1409, 32, ae_api_set_limits, ae_api_get_limits },
	{ 0x140a, 260, ae_api_set_exposure_table, ae_api_get_exposure_table },
	{ 0x140b, 260, ae_api_set_short_exposure_table, ae_api_get_short_exposure_table },
	{ 0x140c, 4, ae_api_set_weight_mode, ae_api_get_weight_mode },
	{ 0x140d, 3076, ae_api_set_weights, ae_api_get_weights },
	{ 0x140e, 4, ae_set_flicker, ae_api_get_flicker_mode },
	{ 0x140f, 296, ae_api_set_strategy, ae_api_get_strategy },
	{ 0x1410, 8, ae_api_set_rgbir, ae_api_get_rgbir },
	{ 0x1411, 132, ae_api_set_hdr, ae_api_get_hdr },
	{ 0x1412, 16, ae_api_set_manual_short, ae_api_get_manual_short },
	{ 0x1413, 16, ae_api_set_flicker_ranges, ae_api_get_flicker_ranges },
	{ 0x1414, 12, NULL, ae_api_get_flicker_state },
	{ 0x1415, 8, ae_api_set_stabilizer, ae_api_get_stabilizer },
	{ 0x1416, 660, ae_api_set_strategy_extra, ae_api_get_strategy_extra },
	{ 0x1417, 14, NULL, ae_api_get_strategy_state },
	{ 0x1418, 12, ae_api_set_day_night, ae_api_get_day_night },
};

static const struct awb_api_row awb_rows[] = {
	{ 0x1801, 24, NULL, awb_api_read_state },
	{ 0x1802, 1464, awb_api_set_attributes, awb_api_get_attributes },
	{ 0x1803, 52, awb_api_set_extra_lights, awb_api_get_extra_lights },
	{ 0x1804, 44, awb_api_set_multi_light, awb_api_get_multi_light },
	{ 0x1806, 4, awb_api_set_manual_ct, awb_api_get_manual_ct },
	{ 0x1807, 12, awb_api_set_day_night, awb_api_get_day_night },
	{ 0x1809, 12, awb_api_set_stabilizer, awb_api_get_stabilizer },
	{ 0x2c03, 84, awb_api_set_golden_area, awb_api_get_golden_area },
	{ 0x2c04, 23044, NULL, awb_api_get_ct_grid },
	{ 0x2c05, 34560, NULL, awb_api_get_sensor_grid },
	{ 0x2c06, 80, NULL, awb_api_get_light_areas },
};

#define AF_NONE 0xffff
static const struct af_dispatch_row af_rows[] = {
	{ 0x1c01, 8, 0x0c, 0x10 },
	{ 0x1c02, 128, 0x14, 0x18 },
	{ 0x1c03, 84, 0x1c, 0x20 },
	{ 0x1c04, 52, 0x24, 0x28 },
	{ 0x1c05, 3, 0x2c, 0x30 },
	{ 0x1c06, 4, 0x34, 0x38 },
	{ 0x1c07, 12, 0x3c, 0x40 },
	{ 0x1c08, 28, 0x44, 0x48 },
	{ 0x1c09, 40, 0x4c, 0x50 },
	{ 0x1c29, 16, 0x54, 0x58 },
	{ 0x1c2a, 8, 0x5c, 0x60 },
	{ 0x1c2b, 272, 0x64, 0x68 },
	{ 0x1c2c, 8, 0x6c, 0x70 },
	{ 0x1c2d, 24, 0x74, 0x78 },
	{ 0x1c2e, 8, 0x7c, 0x80 },
	{ 0x1c2f, 6, 0x84, 0x88 },
	{ 0x1c30, 8, AF_NONE, 0x00 },
};

static int dispatch_af(u32 id, void *af, u32 size, void *data, bool is_get)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(af_rows); i++) {
		u16 off = is_get ? af_rows[i].get_off : af_rows[i].set_off;
		af_method_fn fn;

		if (af_rows[i].id != id)
			continue;
		if (off == AF_NONE)
			return ISP_API_UNKNOWN;
		if (size != af_rows[i].size)
			return ISP_API_BAD_SIZE;
		if (!af) {
			memset(data, 0, size);
			return ISP_API_NO_HANDLE;
		}
		fn = *(const af_method_fn *)((const u8 *)af + off);
		return fn(af, data);
	}
	return ISP_API_UNKNOWN;
}

static int ae_call(u32 id, struct isp_ae *ae, u32 size, void *data, bool get)
{
	unsigned int i;

	if (get && id == 0x1419) {	/* the day/night result: read only with an AE */
		if (size != 12)
			return ISP_API_BAD_SIZE;
		return ae ? ae_api_get_day_night_state(ae, data) : ISP_API_NO_HANDLE;
	}
	for (i = 0; i < ARRAY_SIZE(ae_rows); i++) {
		int (*fn)(struct isp_ae *, void *) = get ? ae_rows[i].get : ae_rows[i].set;

		if (ae_rows[i].id != id || !fn)
			continue;
		return size == ae_rows[i].size ? fn(ae, data) : ISP_API_BAD_SIZE;
	}
	return ISP_API_UNKNOWN;
}

static int awb_call(u32 id, struct isp_awb *awb, u32 size, void *data, bool get)
{
	unsigned int i;

	if (get && id == 0x1808) {	/* the same for AWB */
		if (size != 12)
			return ISP_API_BAD_SIZE;
		return awb ? awb_api_get_day_night_state(awb, data) : ISP_API_NO_HANDLE;
	}
	for (i = 0; i < ARRAY_SIZE(awb_rows); i++) {
		int (*fn)(struct isp_awb *, void *) = get ? awb_rows[i].get : awb_rows[i].set;

		if (awb_rows[i].id != id || !fn)
			continue;
		return size == awb_rows[i].size ? fn(awb, data) : ISP_API_BAD_SIZE;
	}
	return ISP_API_UNKNOWN;
}

static int algo_call(u32 id, struct isp_ae *ae, struct isp_awb *awb, void *af, struct iq_ctx *iq,
		     u32 size, void *data, bool get)
{
	switch (id & 0xff00) {
	case 0x1000:
	case 0x2800:
		return iq_api_call(id, iq, size, data, get);
	case 0x1400:
		return ae_call(id, ae, size, data, get);
	case 0x1800:
	case 0x2c00:
		return awb_call(id, awb, size, data, get);
	case 0x1c00:
		return dispatch_af(id, af, size, data, get);
	case 0x2400:
		if (get)
			return ISP_API_UNKNOWN;
		/* calibrations take any size; 0x240f is AWB's, the others the IQ's */
		return id == 0x240f ? awb_apply_calibration(awb, data) : iq_calibrate(id, iq, data);
	default:
		return ISP_API_UNKNOWN;
	}
}

int DrvAlgo_IF_ApiSet(u32 id, struct isp_ae *ae, struct isp_awb *awb, void *af, struct iq_ctx *iq,
		      u32 size, void *data)
{
	return algo_call(id, ae, awb, af, iq, size, data, false);
}
EXPORT_SYMBOL(DrvAlgo_IF_ApiSet);

int DrvAlgo_IF_ApiGet(u32 id, struct isp_ae *ae, struct isp_awb *awb, void *af, struct iq_ctx *iq,
		      u32 size, void *data)
{
	return algo_call(id, ae, awb, af, iq, size, data, true);
}
EXPORT_SYMBOL(DrvAlgo_IF_ApiGet);
