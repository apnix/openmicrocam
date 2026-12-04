// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Detectors that look at the statistics blocks from frame to frame: the mains frequency behind banding, once at start
 * and continuously while FlickerEx is on, and scene motion for the stabilizer (isp-5-3a.md §2.6, §2.12).
 */
#include <linux/kernel.h>
#include <linux/string.h>

#include "ae.h"

/* Debug bits: trace the start-up detector; restart its measurement on a frame without any change. */
#define AE_DEBUG_DETECT 0x4000
#define AE_DETECT_RESTART_ON_STILL 0x2000

/* Frames the start-up detector waits once, and the residual a measurement starts from. */
#define AE_DETECT_WAIT 10
#define AE_NO_RESIDUAL 99999

/* Statistics rows and strips the detectors keep. */
#define AE_DETECT_ROWS 32
#define AE_STRIPS 8

/*
 * The start-up detector's progress, one for the whole module and shared by every AE object: the steps de-band
 * at 60 Hz, wait, de-band at 50 Hz, then measure the residual banding over four frames and keep the smaller one.
 */
static struct {
	u32 step, wait, residual_60, residual_50;
} startup = { .step = 1, .wait = 1, .residual_60 = AE_NO_RESIDUAL, .residual_50 = AE_NO_RESIDUAL };

static u32 block_rows(const struct isp_ae_in *in)
{
	return min_t(u32, in->blocks_y, AE_DETECT_ROWS);
}

/* How strongly the change between two frames' row profiles follows square waves of every whole period. */
static u32 banding_energy(struct isp_ae *ae)
{
	const struct isp_ae_in *in = ae->in;
	u32 rows = block_rows(in), waves = rows / 2, energy = 0, r, c, k;

	for (r = 0; r < rows; r++) {
		u32 sum = 0;

		for (c = 0; c < in->blocks_x; c++)
			sum += in->avg[r * in->blocks_x + c].y;
		ae->flicker_rows[r] = sum;
	}
	memset(ae->flicker_fit, 0, waves * sizeof(ae->flicker_fit[0]));
	for (r = 0; r < rows; r++) {
		s32 change = ae->flicker_rows[r] - ae->flicker_rows_prev[r];

		for (k = 1; k <= waves; k++) {
			if (r >= rows / (2 * k) * (2 * k))
				continue;
			ae->flicker_fit[k - 1] += (r / k) & 1 ? -change : change;
		}
	}
	for (k = 0; k < waves; k++)
		energy += abs(ae->flicker_fit[k]);
	return energy;
}

void ae_detect_mains_startup(struct isp_ae *ae)
{
	u32 step = startup.step, energy;
	bool hz60;

	if (ae->debug & AE_DEBUG_DETECT)
		printk("ae: flicker detect wait %u step %u at %u mfps, de-banding %u\n", startup.wait, step, ae->fps, ae->deband_fps);
	if (startup.wait < AE_DETECT_WAIT) {
		startup.wait++;
		return;
	}
	if (step < 4) {
		if (step != 2) {
			ae->flicker = step == 1;
			ae->update = 1;
		}
		startup.step++;
		return;
	}

	energy = banding_energy(ae);
	if (step == 5 || step == 7) {
		u32 *residual = step == 5 ? &startup.residual_60 : &startup.residual_50;

		if (!energy && (ae->debug & AE_DETECT_RESTART_ON_STILL)) {
			*residual = AE_NO_RESIDUAL;
			startup.step = step - 4;
			return;
		}
		*residual = min(*residual, energy);
	}
	memcpy(ae->flicker_rows_prev, ae->flicker_rows, block_rows(ae->in) * sizeof(ae->flicker_rows[0]));
	if (ae->debug & AE_DEBUG_DETECT)
		printk("ae: flicker detect energy %u, residual 60 Hz %u, 50 Hz %u\n", energy, startup.residual_60, startup.residual_50);
	if (step != 7) {
		startup.step++;
		return;
	}

	hz60 = startup.residual_60 < startup.residual_50;
	ae->flicker = hz60;
	ae->flicker_mode = 2;
	ae->flicker_strict = 0;
	ae->api.flicker = hz60;
	ae->api.flicker_mode = 2;
	ae->update = 1;
	printk("ae: flicker detected at %u Hz\n", hz60 ? 60 : 50);
	startup.step = 1;
	startup.residual_60 = AE_NO_RESIDUAL;
	startup.residual_50 = AE_NO_RESIDUAL;
}

/* Frames after which the other mains frequency's banding is back on the same rows: 1…30. */
static u8 cycle_frames(u32 flicker, u32 fps)
{
	u32 rate = flicker == 1 ? 100 : 120;
	u8 k;

	for (k = 1; k < 30; k++)
		if (fps && !(rate * k % fps))
			break;
	return k;
}

/* Per strip of four block columns, how much its row profile moved from the reference frame. */
static void strip_energy(struct isp_ae *ae, u32 energy[AE_STRIPS])
{
	const struct isp_ae_in *in = ae->in;
	u32 rows = block_rows(in), cols = min_t(u32, in->blocks_x, 4 * AE_STRIPS), r, c, s;

	for (r = 0; r < rows; r++) {
		for (c = 0; c < cols; c++) {
			if (!(c % 4))
				ae->strip_rows[c / 4][r] = 0;
			ae->strip_rows[c / 4][r] += in->avg[r * in->blocks_x + c].y;
		}
		for (s = 0; s < AE_STRIPS; s++) {
			s32 moved = abs((s32)(ae->strip_rows[s][r] - ae->strip_rows_ref[s][r])) - 2;

			if (moved > 0)
				energy[s] += moved;
		}
	}
}

static void switch_frequency(struct isp_ae *ae)
{
	bool hz60 = ae->flicker_ex.type == 1;

	ae->flicker = hz60;
	ae->flicker_ex.type = !hz60;
	ae->api.flicker_ex.type = !hz60;
	ae->detect_armed = 0;
	ae->detect_effective = 0;
	ae->detect_score = 100;
	ae->detect_low = 0;
	ae->detect_fps = 0;
	ae->update = 1;
	if (ae->detect_debug)
		printk("ae: flicker detector switches to %u Hz\n", hz60 ? 60 : 50);
}

/* The end of a scoring round: the share of strip tests that found the other frequency's banding. */
static void score(struct isp_ae *ae)
{
	ae->detect_effective = 1;
	ae->detect_score = 100 - (ae->detect_hits * 100 / 8) / ae->detect_cycles;
	if (ae->detect_debug)
		printk("ae: flicker detector %u hits, score %u\n", ae->detect_hits, ae->detect_score);
	if (!ae->flicker_ex.op_type) {
		if (ae->detect_score > ae->flicker_ex.score)
			ae->detect_low = 0;
		else if (++ae->detect_low >= ae->flicker_ex.valid)
			switch_frequency(ae);
	}
	ae->detect_hits = 0;
	ae->detect_cycles = 0;
}

void ae_detect_mains_running(struct isp_ae *ae)
{
	const struct isp_ae_in *in = ae->in;
	u32 energy[AE_STRIPS] = { 0 }, s;

	if (ae->stable != 1) {
		ae->detect_armed = 0;
		ae->detect_effective = 0;
		ae->detect_phase = 0;
		return;
	}
	if (in->fps != ae->detect_fps) {
		ae->detect_period = cycle_frames(ae->flicker, in->fps);
		ae->detect_armed = 0;
		ae->detect_effective = 0;
		ae->detect_phase = 0;
		ae->detect_fps = in->fps;
	}
	if (ae->detect_period == 1) {
		ae->detect_effective = 0;
		return;
	}
	strip_energy(ae, energy);

	if (!ae->detect_armed) {
		if (++ae->detect_phase > 2) {
			ae->detect_armed = 1;
			ae->detect_effective = 0;
			ae->detect_phase = 0;
			ae->detect_cycles = 0;
			ae->detect_hits = 0;
			ae->detect_low = 0;
		}
		return;
	}
	if (!ae->detect_phase) {
		for (s = 0; s < AE_STRIPS; s++) {
			memcpy(ae->strip_rows_ref[s], ae->strip_rows[s], block_rows(in) * sizeof(u32));
			ae->detect_max[s] = 0;
			ae->detect_min[s] = 0x10000;
		}
		ae->detect_phase++;
		return;
	}
	if (ae->detect_phase % ae->detect_period) {
		if (ae->detect_period < 3 || ae->detect_phase != 1)
			for (s = 0; s < AE_STRIPS; s++) {
				ae->detect_max[s] = max(ae->detect_max[s], energy[s]);
				ae->detect_min[s] = min(ae->detect_min[s], energy[s]);
			}
		ae->detect_phase++;
		return;
	}

	ae->detect_cycles++;
	for (s = 0; s < AE_STRIPS; s++)
		if (energy[s] < ae->detect_min[s] && ae->detect_max[s] - energy[s] > ae->flicker_ex.amplitude)
			ae->detect_hits++;
	if (ae->detect_cycles == ae->flicker_ex.refresh)
		score(ae);
	ae->detect_phase = 0;
}

void ae_detect_motion(struct isp_ae *ae)
{
	const struct isp_ae_block *block = ae->in->avg;
	u32 y = ae->cur_y[ae->set], i;
	u16 high, low;

	if (ae->stabilizer != 1)
		return;
	ae->motion_blocks = 0;
	for (i = 0; i < ARRAY_SIZE(ae->motion_prev); i++)
		if (abs(block[i].y - ae->motion_prev[i].y) > ae->stabilizer_diff)
			ae->motion_blocks++;
	if (ae->motion_blocks > ae->stabilizer_percent * 1024 / 100) {
		ae->motion_state = 1;
		return;
	}

	/* Now and then a converged exposure whose luminance left the stable band counts as a scene change. */
	ae->motion_state = 0;
	if (ae->settled_frames % ae->motion_period)
		return;
	high = min(ae->target_final + ae->stable_out, 2550u);
	low = max(ae->target_final - ae->stable_out, 10u);
	if (y > high || y < low)
		ae->motion_state = 2;
}
