/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <linux/module.h>
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <microcam_linux.h>
#include "awb.h"

void awb_update_light_gains(struct isp_awb *awb, const struct awb_area *areas)
{
	unsigned int i;

	for (i = 0; i < AWB_LIGHTS; ++i) {
		s32 x = areas[i].upper_left.x + areas[i].upper_right.x;
		s32 y = areas[i].upper_left.y + areas[i].lower_left.y;

		awb->light[i].red = x ? 2 * AWB_COORD_SCALE / x : 0;
		awb->light[i].blue = y ? 2 * AWB_COORD_SCALE / y : 0;
	}
}

struct awb_iq_item {
	u16 id, offset;
};

int awb_read_iq(struct isp_awb *awb)
{
#define AWB_IQ(id, field) { id, offsetof(struct isp_awb, field) }
	static const struct awb_iq_item items[] = {
		AWB_IQ(0xd8, golden),
		AWB_IQ(0xda, light_weight),
		AWB_IQ(0xdb, daylight),
		AWB_IQ(0xdc, prefer_red),
		AWB_IQ(0xdd, prefer_blue),
		AWB_IQ(0xe0, first_light),
		AWB_IQ(0xe1, last_light),
		AWB_IQ(0xe2, lum_max),
		AWB_IQ(0xe3, lum_min),
		AWB_IQ(0xe4, min_blocks),
		AWB_IQ(0xe5, speed),
		AWB_IQ(0xe6, settle_threshold),
		AWB_IQ(0xe7, release_threshold),
		AWB_IQ(0xea, third_threshold),
		AWB_IQ(0xeb, low_lux),
		AWB_IQ(0xec, sample_low[0]),
		AWB_IQ(0xed, sample_low[1]),
	};
#undef AWB_IQ
	u16 ct[AWB_LIGHTS] = {};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(items); ++i)
		iq_item_read(awb->cfg, items[i].id, (u8 *)awb + items[i].offset);
	iq_item_read(awb->cfg, 0xd9, ct);
	for (i = 0; i < AWB_LIGHTS; ++i)
		awb->light[i].ct = ct[i];

	awb->areas = awb->golden;
	awb_update_fine_areas(awb);
	memcpy(awb->active, awb->golden, sizeof(awb->active));
	awb_update_light_gains(awb, awb->golden);
	return 0;
}

void awb_init_gain(struct isp_awb *awb)
{
	struct awb_pair gain = { awb->initial[AWB_RED], awb->initial[AWB_BLUE] };
	u32 green = awb->initial[AWB_GREEN_RED];
	unsigned int i;

	if (gain.red == AWB_ONE && gain.blue == AWB_ONE && green == AWB_ONE &&
	    awb->initial[AWB_GREEN_BLUE] == AWB_ONE) {
		gain.red = awb->light[4].red;
		gain.blue = awb->light[4].blue;
	}
	awb->reference_white = 3;
	awb->smooth[AWB_RED] = gain.red;
	awb->smooth[AWB_GREEN_RED] = green;
	awb->smooth[AWB_GREEN_BLUE] = green;
	awb->smooth[AWB_BLUE] = gain.blue;
	memcpy(awb->output, awb->smooth, sizeof(awb->output));
	awb->target_gain = gain;
	for (i = 0; i < ARRAY_SIZE(awb->history); ++i)
		awb->history[i] = (struct awb_history){ .gain = gain };
	awb_check_gain(awb);
	awb_apply_gain(awb);
}

int awb_defaults(struct isp_awb *awb)
{
	static const u16 reference[][9] = {
		{ 512, 384, 128, 0, 1024, 0, 52, 102, 870 },
		{ 870, 102, 52, 0, 1024, 0, 128, 384, 512 },
	};
	static const u16 weight[AWB_LIGHTS] = { 10, 20, 100, 200, 100, 20, 10, 10, 10, 10 };
	unsigned int i, row, col;

	/* The IQ first: the starting colour temperature is its middle light's. */
	awb_read_iq(awb);

	awb->algorithm = AWB_NORMAL;
	awb->strength_red = 128;
	awb->strength_blue = 128;
	awb->limits[0] = (struct awb_limits){ AWB_MAX_GAIN, 256 };
	awb->limits[1] = awb->limits[0];
	for (i = 0; i < AWB_CHANNELS; ++i)
		awb->manual[i] = AWB_ONE;
	awb->manual_ct = 5000;
	for (i = 0; i < AWB_LIGHTS; ++i)
		awb->white_weight[i] = 100;
	for (row = 0; row < AWB_WINDOW_SIDE; ++row)
		for (col = 0; col < AWB_WINDOW_SIDE; ++col)
			awb->window[row][col] = 8;
	for (i = 0; i < AWB_EXTRA_LIGHTS; ++i) {
		awb->extra.light[i] = (struct awb_extra){
			.red = AWB_ONE, .blue = AWB_ONE, .size = 1, .exclude = 1,
		};
		awb->extra_area[i] = (struct awb_area){ {1, 1}, {1, 1}, {1, 1}, {1, 1} };
	}
	awb->detection.dark_bv = -30000;
	awb->detection.score_threshold = 600;
	awb->stabilizer = (struct awb_stabilizer){ .gray_delta = 64, .frames = 2, .gain_delta = 150 };
	awb->col_step = 2;
	awb->row_step = 1;

	/* The white points before the calibration that reads them. */
	for (i = 0; i < ARRAY_SIZE(awb->white_points); ++i) {
		awb->white_points[i].golden = (struct awb_pair){ AWB_ONE, AWB_ONE };
		awb->white_points[i].unit = awb->white_points[i].golden;
	}
	awb_init_calibration(awb);

	awb->multi_sensitivity = 5;
	awb->multi_strength = 100;
	memcpy(awb->reference_ccm, reference, sizeof(reference));
	memcpy(awb->dynamic_weight, weight, sizeof(weight));
	memcpy(awb->target_weight, weight, sizeof(weight));
	awb->out->ccm_update = 0;
	for (i = 0; i < ARRAY_SIZE(awb->out->ccm); ++i)
		awb->out->ccm[i] = i % 4 == 0 ? AWB_ONE : 0;

	awb->first_frame = 1;
	awb->lv = 100;
	awb->ct = awb->light[4].ct;
	awb->jump = 1;
	awb->jump_frames = 1;
	awb->reference_gray = (struct awb_pair){ AWB_MAX_GAIN, AWB_MAX_GAIN };
	/* The gains last: they start from the lights the IQ gave. */
	awb_init_gain(awb);
	return 0;
}

struct isp_awb *AwbInit(struct iq_cfg *cfg, const struct isp_awb_in *in, struct isp_awb_out *out)
{
	struct isp_awb *awb;

	isp_3a_abi_check();
	awb = kvcalloc(1, sizeof(*awb), GFP_KERNEL);
	if (!awb)
		return NULL;

	awb->cfg = cfg;
	awb->in = in;
	awb->out = out;
	awb->initial[AWB_RED] = in->initial_gain[0];
	awb->initial[AWB_GREEN_RED] = in->initial_gain[1];
	awb->initial[AWB_GREEN_BLUE] = in->initial_gain[1];
	awb->initial[AWB_BLUE] = in->initial_gain[2];
	awb_defaults(awb);
	return awb;
}
EXPORT_SYMBOL(AwbInit);

int AwbRelease(struct isp_awb *awb)
{
	if (awb)
		kvfree(awb);
	return 0;
}
EXPORT_SYMBOL(AwbRelease);
