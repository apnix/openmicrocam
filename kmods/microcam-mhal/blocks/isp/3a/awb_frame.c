/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <linux/module.h>
#include <linux/string.h>
#include "awb.h"

void awb_block_size(struct isp_awb *awb)
{
	const struct isp_awb_in *in = awb->in;
	struct isp_awb_out *out = awb->out;
	const u16 *sample = awb->lv > awb->low_lux ? in->sample : in->sample_low;

	memcpy(awb->sample, sample, sizeof(awb->sample));
	out->size = in->size;
	memcpy(out->crop, in->crop, sizeof(out->crop));
	out->blocks_x = in->blocks_x;
	out->blocks_y = in->blocks_y;
	memcpy(out->sample, awb->sample, sizeof(out->sample));
	memcpy(out->sample_low, in->sample_low, sizeof(out->sample_low));
	out->sample_ratio = clamp(300 / max_t(s32, in->y, 1), 1, 20);
}

void awb_log_frame(struct isp_awb *awb)
{
	unsigned int i;

	if (awb->debug_level == 1) {
		pr_info("ISP AWB: frame %u, LV %u, CT %u, white %u, stable %u, top lights %u/%u/%u\n",
			awb->frame, awb->lv, awb->ct, awb->reference_white, awb->converged,
			awb->best[0], awb->best[1], awb->best[2]);
		pr_info("ISP AWB R/B gains: requested %u/%u, smoothed %u/%u, applied %u/%u\n",
			awb->target_gain.red, awb->target_gain.blue, awb->smooth[AWB_RED],
			awb->smooth[AWB_BLUE], awb->applied[AWB_RED], awb->applied[AWB_BLUE]);
		for (i = 0; i < AWB_LIGHTS; ++i)
			pr_info("ISP AWB light %u: blocks %u, window %u, weight %u, white score %u/%u, dynamic %u\n",
				i, awb->scan.meter[i].blocks, awb->scan.meter[i].window_sum, awb->scan.meter[i].weight,
				awb->white_score[i], awb->white_weight[i], awb->dynamic_weight[i]);
	} else if (awb->debug_level == 2) {
		const struct awb_area *tables[] = { awb->golden, awb->active, awb->areas };
		const char * const labels[] = { "golden", "calibrated", "selected" };
		unsigned int table;

		for (table = 0; table < ARRAY_SIZE(tables); ++table)
			for (i = 0; i < AWB_LIGHTS; ++i) {
				const struct awb_area *a = &tables[table][i];

				pr_info("ISP AWB %s area %u: [%d,%d] [%d,%d] [%d,%d] [%d,%d]\n",
					labels[table], i, a->upper_left.x, a->upper_left.y,
					a->lower_left.x, a->lower_left.y, a->lower_right.x,
					a->lower_right.y, a->upper_right.x, a->upper_right.y);
			}
	}
}

void awb_log_api(struct isp_awb *awb)
{
	unsigned int i, lv;

	if (awb->debug_level != 1)
		return;
	pr_info("ISP AWB settings: state %u, mode %u, algorithm %u/%u, speed %u, threshold %u/%u, extra %u\n",
		awb->api_state, awb->api_mode, awb->algorithm, awb->advanced, awb->speed,
		awb->settle_threshold, awb->release_threshold, awb->extra.enabled);
	pr_info("ISP AWB manual gains: %u/%u/%u/%u. Auto R range %u-%u, B range %u-%u. Strength R/B %u/%u\n",
		awb->manual[AWB_RED], awb->manual[AWB_GREEN_RED], awb->manual[AWB_GREEN_BLUE],
		awb->manual[AWB_BLUE], awb->limits[0].low, awb->limits[0].high,
		awb->limits[1].low, awb->limits[1].high, awb->strength_red, awb->strength_blue);
	for (i = 0; i < AWB_EXTRA_LIGHTS; ++i) {
		const struct awb_extra *light = &awb->extra.light[i];

		pr_info("ISP AWB extra area %u: gains %u/%u, size %u, exclude %u\n",
			i, light->red, light->blue, light->size, light->exclude);
	}
	for (i = 0; i < AWB_LIGHTS; ++i)
		for (lv = 0; lv < AWB_LV_POINTS; ++lv)
			pr_info("ISP AWB light %u at LV step %u: weight %u\n",
				i, lv, awb->light_weight[i][lv]);
}

void awb_process(struct isp_awb *awb)
{
	if (awb->algorithm == AWB_MULTI) {
		awb_check_reference_white(awb);
		awb_multi_check(awb);
	}
	awb_find_lights(awb);
	awb_find_user_lights(awb);
	awb_target_gain(awb);
	awb_apply_strength(awb);
	awb_check_gain(awb);
	awb_apply_gain(awb);
	awb_log_frame(awb);
}

int DoAwb(struct isp_awb *awb, const struct isp_awb_in *in, struct isp_awb_out *out)
{
	const struct awb_debug *debug = in->debug;
	s32 lv = (s32)((u32)in->bv * 10 + 8192);

	awb->in = in;
	awb->out = out;
	awb->debug_level = debug ? debug->level : 0;
	awb->frame = in->frame;
	if (awb->first_frame == 1) {
		awb->start_frame = awb->frame;
		awb->first_frame = 0;
	}
	awb->lv = clamp(lv / 16384 + 50, 0, 200);
	awb_block_size(awb);

	switch (awb->mode) {
	case AWB_AUTO:
		if (debug && debug->run == 1) {
			awb_meter_frame(awb);
			awb_process(awb);
		}
		break;
	case AWB_MANUAL_GAIN:
		awb_manual_gain(awb);
		awb->mode = AWB_HOLD;
		break;
	case AWB_MANUAL_CT:
		awb_manual_ct_gain(awb);
		awb->mode = AWB_HOLD;
		break;
	case AWB_RESUME:
		awb->mode = AWB_AUTO;
		break;
	}

	awb_log_api(awb);
	return 0;
}
EXPORT_SYMBOL(DoAwb);
