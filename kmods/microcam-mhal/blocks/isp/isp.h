/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#ifndef MICROCAM_MHAL_ISP_H
#define MICROCAM_MHAL_ISP_H

#include <mhal/isrcb.h>
#include <mhal/vif_if.h>

#include "isp_abi.h"
#include "iq.h"

struct platform_device;
struct isp_ae;
struct isp_awb;

/* [R] isp-5-3a.md §§2.2 and 3.1. The channel owns these for the life of the handles. */
struct isp_ae_init {
	u8 sensor_id[32];
	u16 aperture, shutter_min, gain_min, short_shutter_min, short_gain_min, reserved;
	u32 size, fps, shutter, shutter_step, short_shutter_step;
	u32 gain, digital_gain, digital_gain_max, shutter_max, gain_max;
	u32 short_shutter_max, short_gain_max;
};

struct isp_ae_in {
	u32 size;
	const u16 *histogram, *histogram1, *rgbir;
	u32 blocks_x, blocks_y;
	const struct isp_ae_block *avg, *avg_short;
	u16 aperture, reserved0;
	struct isp_exposure long_exp, short_exp;
	u32 previous_y, previous_avg;
	u8 reserved1[8], hdr, reserved2[3];
	const void *debug;
	u32 fps;
};

struct isp_awb_in {
	u32 size, frame;
	s32 bv;
	u32 y;
	u16 reserved0;
	u8 hdr, reserved1;
	u16 initial_gain[4];
	u32 crop[4];
	u16 blocks_x, blocks_y, sample[2], sample_low[2];
	u32 reserved2;
	const struct isp_awb_block *avg, *avg_short;
	const void *debug;
};

struct isp_ae_out {
	u32 size, change;
	struct isp_exposure long_exp, short_exp;
	s32 bv;
	u32 current_y, avg_y, weight_y_short, avg_y_short, target_y, stable, limit;
	u16 hdr_count, reserved;
	u32 hdr_ratio[16], deband_fps;
	u16 aperture;
	u8 hist_max, reserved2;
	u16 gamma_weight, reserved3;
};

struct isp_awb_out {
	u32 size, crop[4];
	u16 blocks_x, blocks_y;
	u16 sample[2], sample_low[2];
	u8 sample_ratio, reserved0;
	u16 gains[4], ct;
	u32 ccm_update;
	u16 ccm[9], reserved;
};

/* What the algorithms read: filled by mid at a channel's open, by frame at each frame. */
struct isp_algo_input {
	struct isp_ae_in ae;
	struct isp_awb_in awb;
	struct iq_input iq;
};
extern struct isp_algo_input isp_algo_in;

static inline void isp_3a_abi_check(void)
{
	BUILD_BUG_ON(sizeof(struct isp_ae_init) != 0x5c);
	BUILD_BUG_ON(sizeof(struct isp_ae_in) != 0x58);
	BUILD_BUG_ON(sizeof(struct isp_ae_out) != 0x90);
	BUILD_BUG_ON(offsetof(struct isp_ae_out, gamma_weight) != 0x8c);
	BUILD_BUG_ON(sizeof(struct isp_awb_in) != 0x48);
	BUILD_BUG_ON(sizeof(struct isp_awb_out) != 0x44);
	BUILD_BUG_ON(offsetof(struct isp_awb_out, sample_ratio) != 0x20);
	BUILD_BUG_ON(offsetof(struct isp_awb_out, gains) != 0x22);
	BUILD_BUG_ON(offsetof(struct isp_awb_out, ccm) != 0x30);
}

/* A window the statistics count over: its corner, then its height and width. */
struct isp_window { u32 x, y, height, width; };

/* The AE grid: a block's size in pixels (0: a 32nd of the window), the blocks across and down. */
struct isp_ae_grid { s16 block_w, block_h; u16 blocks_x, blocks_y; };

/* The AWB grid: the blocks across and down, the sample summed in each, and the scale of the sums. */
struct isp_awb_grid { u16 blocks_x, blocks_y, sample[2], sample_low[2]; u8 ratio; };

/* The 16 AF windows in a 1024 x 1024 space, over a frame of width x height; their ROI mode and rows. */
struct isp_af_windows {
	u32 width, height;
	u16 mode, rows;
	struct { u32 left, top, right, bottom; } window[16];
};

/* A channel's input and output mode: what isp_mid_build_mode builds, hal programs and stats counts by. */
struct isp_attr {
	u32 mode, hdr, rotation;
	u8 frame_mode, hdr_pipe, post_3dnr, yuv, ack_tie, gamma_16to12;

	/* The input. */
	u16 plane_w, plane_h;		/* the sensor's frame */
	u16 crop_w, crop_h;		/* the crop as the output sees it: turned by a 90 or 270 degree rotation */
	struct isp_window in;		/* the crop of the input */
	u32 bayer_phase, bayer_order, yuv_order, depth, simple_bayer;

	/* Where AE and AWB count, and the frame each must fit in; empty bounds: the whole frame. */
	u8 ae_on, awb_on;
	struct isp_window ae_window, ae_bounds;
	struct isp_ae_grid ae;
	struct isp_window awb_window, awb_bounds;
	struct isp_awb_grid awb;

	/* AF: its windows, filters and source. */
	u8 af_dirty, af_source;
	struct isp_af_windows af;
	u16 af_filter[42];
	struct isp_cus_af_filter_sq af_filter_sq;
	struct isp_cus_af_y af_y;
	struct isp_cus_af_prefilter af_prefilter;
	struct isp_cus_af_y_map af_y_map;
	struct isp_cus_af_ldg af_ldg;
};

enum isp_ctrl {
	ISP_CTRL_IQ = 3, ISP_CTRL_MLOAD = 0xc, ISP_CTRL_AE = 0x10,
	ISP_CTRL_AWB = 0x20, ISP_CTRL_AF = 0x40,
};

struct isp_field { u16 reg, mask, value, offset; };

/* Owned by hal; bit 15 turns isp_hal_irq_handler off (dbg's isp_isr_toggle). */
extern u32 isp_irq_line;

struct isp_hal;
int isp_gamma16to12_enable(struct isp_hal *hal, u32 on);
int isp_rgbir_format(struct isp_hal *hal, u32 format);

/* [R isp-1-hal.md §10.2] The white-balance record of an IQ slot, which the HAL applies. */
struct isp_wbg_cfg {
	u16 mode, reserved0;
	u32 select;			/* 0: the set at 1312.40, else the set at 1312.30 */
	struct { s32 gain, offset; } ch[4];
	u8 unity, reserved1[3];		/* gains 1.0 here, the real ones to HDR */
};

#endif
