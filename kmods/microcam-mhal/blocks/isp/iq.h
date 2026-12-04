/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#ifndef MICROCAM_MHAL_IQ_H
#define MICROCAM_MHAL_IQ_H

#include "isp_abi.h"

/* [R] isp-4-iq-engine.md §§2, 4.3 and 10.3. */
enum iq_ip {
	IQ_DECOMP, IQ_BNR, IQ_NR3D, IQ_NR3D_P1, IQ_FPN, IQ_FPN_P1, IQ_OBC,
	IQ_OBC_P1, IQ_GAMMA_16_TO_16, IQ_GAMMA_C2C_P1, IQ_LSC, IQ_LSC_P1,
	IQ_ALSC, IQ_ALSC_P1, IQ_HDR, IQ_GAMMA_16_TO_12, IQ_DPC, IQ_GE,
	IQ_ANTICT, IQ_RGBIR, IQ_WDR_LOCAL, IQ_SPIKE_NR, IQ_SDC, IQ_DM,
	IQ_CCM, IQ_HSV, IQ_GAMMA_RGB, IQ_R2Y, IQ_NLM, IQ_XNR, IQ_YEE,
	IQ_SIIR, IQ_ACLUT, IQ_PFC, IQ_GNR, IQ_UVM, IQ_WDR_GLOBAL, IQ_ADJUV,
	IQ_MXNR, IQ_GAMMA_YUV, IQ_YCUVM10, IQ_COLORTRANS, IQ_EFFECT = 48,
	IQ_DUMMY, IQ_IP_COUNT,
};

enum iq_shadow_id {
	IQ_SH_DECOMP, IQ_SH_NR3D, IQ_SH_NR3D_P1, IQ_SH_FPN, IQ_SH_FPN_P1,
	IQ_SH_OBC, IQ_SH_OBC_P1, IQ_SH_GAMMA_16_TO_16, IQ_SH_GAMMA_C2C_P1,
	IQ_SH_LSC, IQ_SH_LSC_P1, IQ_SH_ALSC, IQ_SH_ALSC_P1, IQ_SH_HDR,
	IQ_SH_DPC, IQ_SH_GE, IQ_SH_ANTICT, IQ_SH_RGBIR, IQ_SH_WDR_LOCAL,
	IQ_SH_SPIKE_NR, IQ_SH_SDC, IQ_SH_DM, IQ_SH_CCM, IQ_SH_HSV,
	IQ_SH_GAMMA_RGB, IQ_SH_R2Y, IQ_SH_WDR_TABLE, IQ_SH_NR3D_NE, IQ_SH_NR3D_NE_P1,
	IQ_SH_NLM, IQ_SH_XNR, IQ_SH_YEE, IQ_SH_SIIR, IQ_SH_ACLUT, IQ_SH_PFC,
	IQ_SH_WDR_GLOBAL, IQ_SH_ADJUV, IQ_SH_MXNR, IQ_SH_GAMMA_YUV, IQ_SH_CCR,
	IQ_SH_COLORTRANS, IQ_SH_RESERVED, IQ_SH_GAMMA_16_TO_12, IQ_SH_BNR,
	IQ_SH_GNR, IQ_SH_UVM, IQ_SH_COUNT,
};

/* The ISP banks the IQ engine writes, RIU bank 0x1300 + code, in RIU order; 1312 and 1313 apart. */
#define IQ_BANK_CODES(X) \
	X(02) X(11) X(16) X(17) X(18) X(19) X(1a) X(1b) X(1c) X(1d) X(1e) X(20) X(21) \
	X(22) X(25) X(26) X(27) X(28) X(29) X(2a) X(2b) X(2c) X(2d) X(30) X(31) X(33) \
	X(34) X(35) X(38) X(39) X(3a) X(3d) X(3e)
#define IQ_BANK_ID(code) IQ_BANK_##code,
enum iq_bank_id { IQ_BANK_CODES(IQ_BANK_ID) IQ_BANKS };
#undef IQ_BANK_ID

/* A bank's register image, spaced as the RIU spaces it: register r at reg[2 * r]. */
struct iq_bank {
	u16 reg[0x100];
};

/*
 * One IQ slot's pending hardware state. black_level: banks 1312 and 1313, which the gain
 * history keeps per frame. dirty: the applies due (the apply clears them); changed: what the
 * last IQ run set, merged when frame mode moves to the next slot.
 */
struct iq_shadow {
	struct iq_bank bank[IQ_BANKS];
	struct iq_bank black_level[2];
	struct iq_mload_shadow mload;
	u8 mload_changed[IQ_ML_COUNT];
	u8 dirty[IQ_SH_COUNT];
	u8 changed[IQ_SH_COUNT];
	u8 wdr_enabled, hdr_enabled;
	u16 hdr_ratio;
	u32 flags;
	u32 debug[0x26];
};

struct iq_cfg;
struct iq_ctx;

/* Each invocation borrows this input and binds its own shadow and debug views. */
struct iq_input {
	u32 size, frame;
	s32 bv;
	u32 digital_gain, digital_gain_short, total_gain, shutter;
	u32 sensor_temp, isp_temp, ct, r, g, b, ir_gain;
	u16 ir_block, reserved0;
	u32 width, height, cell_width, cell_height;
	u16 reserved1, gamma_weight;
	u32 pipe;
	const struct isp_ae_block *ae;
	const u32 *debug;
	u32 reserved2, ccm_update;
	u16 ccm[9], reserved3;
	const void *ne, *hdr_state, *hdr_alignment;
};

struct iq_slot {
	struct iq_ctx *ctx;
	struct iq_shadow shadow;
};

enum iq_api_slot {
	IQ_API_BYPASS, IQ_API_FPN, IQ_API_CCM, IQ_API_SATURATION, IQ_API_OBC,
	IQ_API_OBC_P1, IQ_API_FALSE_COLOR, IQ_API_CROSSTALK, IQ_API_DESPIKE,
	IQ_API_SHARPNESS, IQ_API_NR3D, IQ_API_BRIGHTNESS, IQ_API_LIGHTNESS,
	IQ_API_CONTRAST, IQ_API_GAMMA, IQ_API_GRAY, IQ_API_NR_LUMA, IQ_API_DEFOG,
	IQ_API_DPC = 19, IQ_API_HSV, IQ_API_WDR, IQ_API_RGBIR, IQ_API_GAMMA_YUV,
	IQ_API_COLORTRANS = 25, IQ_API_HDR, IQ_API_EFFECT, IQ_API_PFC, IQ_API_NR_CHROMA_ADV,
	IQ_API_DEMOSAIC, IQ_API_NR3D_P1, IQ_API_WDR_ADV, IQ_API_NR_CHROMA, IQ_API_R2Y,
	IQ_API_LSC, IQ_API_LSC_CTRL, IQ_API_ALSC, IQ_API_ALSC_CTRL, IQ_API_DPC_CLUSTER,
	IQ_API_PFC_EX, IQ_API_HDR_EX, IQ_API_SHARPNESS_EX, IQ_API_NR3D_EX, IQ_API_NR_LUMA_ADV,
	IQ_API_DUMMY, IQ_API_DUMMY_EX, IQ_API_WDR_FULL,
	IQ_API_NR_CHROMA_PRE = 49, IQ_API_TEMP, IQ_API_ALSC_ADJ = 52, IQ_API_SLOTS,
};
#define IQ_ISO_ROWS 16
/* The ALSC grid at most: the gain tables of its rows and output block hold this many nodes. */
#define IQ_ALSC_COLUMNS 27
#define IQ_ALSC_ROWS 17

/* The IQ file and AE API share this curve layout. */
struct ae_curve {
	u16 points, reserved;
	s32 y[16], x[16];
};

s32 iq_lerp(s32 x0, s32 x1, s32 y0, s32 y1, s32 x);
u64 iq_lerp_u64(u64 x0, u64 x1, u64 y0, u64 y1, u64 x);
s32 ae_curve_at(struct ae_curve lut, s32 x);
s32 iq_param_blend(u32 debug, u32 interpolate, u32 x, u32 x0, u32 x1, s32 y0, s32 y1);
u32 iq_ipow(u32 base, u32 exponent);
s64 iq_round_shift(s64 value, u32 shift);
s32 iq_sign_extend_10(u32 value, s32 range);
s32 iq_to_signed_field(s32 value, u32 biased, u32 bias_bits, u32 bits);
s32 iq_from_signed_field(u32 value, u32 biased, u32 bias_bits, u32 bits);
s32 iq_to_s13(s32 value);
void **iq_grid_alloc(u32 rows, u32 columns, u32 element_size);
void iq_grid_free(void **rows);

/* The metadata record used by the register and table readers. */
struct iq_item_info {
	u32 offset, type, rows, columns;
};

u32 iq_item_width(u32 type);
u32 iq_item_count(u32 item);
int iq_item_lookup(const struct iq_cfg *cfg, u32 item, struct iq_item_info *info);
int iq_item_data(const struct iq_cfg *cfg, u32 item, void **value);
int iq_item_read(const struct iq_cfg *cfg, u32 item, void *value);
void iq_item_copy(const struct iq_cfg *cfg, u32 item, void *destination, u32 stride);

struct iq_api_level {
	u32 enable, mode;
	u32 automatic[IQ_ISO_ROWS], manual;
};

struct iq_gamma_row { u16 r[256], g[256], b[256]; };
struct iq_api_gamma {
	u32 enable, mode;
	struct iq_gamma_row automatic[IQ_ISO_ROWS], manual;
};

/*
 * [R] The stored API parameter blocks, isp-3-iq-api.md §3.3, in API id order (FPN 0x101a, NR3D_P1 0x1025 and
 * WDRCurveAdv 0x1026 have handlers but no ioctl id). Each block keeps the API's byte layout.
 */
struct iq_api_payloads {
	u32 colortogray;			/* 0x1004 */
	struct iq_api_level contrast;
	struct iq_api_level brightness;
	struct iq_api_level lightness;
	struct iq_api_gamma gamma;
	u8 yuvgamma[17416];
	u8 saturation[416];			/* 0x100a */
	u8 defog[28];
	u8 ccm[488];
	u8 antifalsecolor[144];
	u8 nr3d[2116];
	u8 nrdespike[588];
	u8 nrluma[588];				/* 0x1010 */
	u8 nrchroma[280];
	u8 sharpness[4904];
	u8 crosstalk[348];
	u8 blacklevel[144];
	u8 blacklevel_p1[144];
	u8 wdr[1640];
	u8 dynamicdp[756];
	u8 hsv[4940];
	u8 rgbir[756];
	u32 fpn;				/* 0x101a */
	u8 pfc[400];
	u8 demosaic[416];
	u8 colortrans[28];
	u8 hdr[960];
	u8 effect[12];
	u8 lsc[592];				/* 0x1021 */
	u32 nr3d_p1;				/* 0x1025 */
	u32 wdrcurveadv;
	u8 r2y[24];
	u8 alsc[8336];
	u8 lsc_ctrl[148];
	u8 alsc_ctrl[148];			/* 0x102a */
	u8 dynamicdp_cluster[1164];
	u8 nrluma_adv[2492];			/* 0x102d */
	u8 nrchroma_adv[776];
	u8 pfc_ex[32];
	u8 hdr_ex[28];				/* 0x1030 */
	u8 sharpness_ex[1572];
	u8 nr3d_ex[36];
	u8 dummy[26192];
	u8 dummy_ex[1548];
	u8 wdrcurvefull[3900];
	u8 adaptivegamma[1028];
	u8 nrchroma_pre[416];
	u8 temperature[264];			/* 0x1038 */
	u8 alsc_adj[152];			/* 0x103c */
};

/*
 * Each table-driven IP's parameters, by member name: its rows (one per ISO
 * step, per CT step for LSC and ALSC, CCM and HSV by CT, one for the copied IPs),
 * the same type from the IQ file and from the API; the blended block the register
 * writer takes, its interpolation record from the IQ file and its per-parameter
 * flags.
 */
struct iq_rows {
	u8 decomp[1][0x24];
	u8 bnr[16][0x38];
	u8 nr3d[16][0x2fa];
	u8 obc[16][0x16];
	u8 obc_p1[16][0x16];
	u8 lsc[3][0xd2];
	u8 alsc[3][0xb0e];
	u8 hdr[16][0xee];
	u8 gamma_16_to_12[1][0xa0];
	u8 dpc[16][0xb0];
	u8 antict[16][0x20];
	u8 rgbir[16][0x3c];
	u8 wdr_local[16][0x202];
	u8 spike_nr[16][0x48];
	u8 sdc[1][0x40e];
	u8 dm[16][0x6c];
	u8 ccm[16][0x3c];
	u8 hsv[16][0x34];
	u8 gamma_rgb[16][0x608];
	u8 r2y[1][0x18];
	u8 xnr[16][0x26];
	u8 yee[16][0x290];
	u8 siir[16][0x60];
	u8 pfc[16][0x66];
	u8 gnr[16][0xc0];
	u8 uvm[16][0x16];
	u8 adjuv[16][0x50];
	u8 mxnr[16][0x1a];
	u8 gamma_yuv[16][0x40e];
	u8 ycuvm10[16][0xe];
	u8 colortrans[1][0x20];
};
struct iq_outputs {
	u8 decomp[0x24];
	u8 bnr[0x38];
	u8 nr3d[0x2fa];
	u8 obc[0x16];
	u8 obc_p1[0x16];
	u8 lsc[0xd2];
	u8 alsc[0xb0e];
	u8 hdr[0xee];
	u8 gamma_16_to_12[0xa0];
	u8 dpc[0xb0];
	u8 antict[0x20];
	u8 rgbir[0x3c];
	u8 wdr_local[0x202];
	u8 spike_nr[0x48];
	u8 sdc[0x40e];
	u8 dm[0x6c];
	u8 ccm[0x3c];
	u8 hsv[0x34];
	u8 gamma_rgb[0x608];
	u8 r2y[0x18];
	u8 xnr[0x26];
	u8 yee[0x290];
	u8 siir[0x60];
	u8 pfc[0x66];
	u8 gnr[0xc0];
	u8 uvm[0x16];
	u8 adjuv[0x50];
	u8 mxnr[0x1a];
	u8 gamma_yuv[0x40e];
	u8 ycuvm10[0xe];
	u8 colortrans[0x20];

};
struct iq_itp_records {
	u8 decomp[0x12];
	u8 bnr[0xc];
	u8 nr3d[0x4a];
	u8 obc[0xc];
	u8 obc_p1[0xc];
	u8 lsc[0xc];
	u8 alsc[0x12];
	u8 hdr[0x46];
	u8 gamma_16_to_12[0x6];
	u8 dpc[0x2a];
	u8 antict[0xa];
	u8 rgbir[0xe];
	u8 wdr_local[0x2c];
	u8 spike_nr[0x10];
	u8 sdc[0x8];
	u8 dm[0x22];
	u8 ccm[0x8];
	u8 hsv[0x4];
	u8 gamma_rgb[0x8];
	u8 r2y[0x4];
	u8 yee[0x5a];
	u8 xnr[0x14];
	u8 siir[0x14];
	u8 pfc[0x20];
	u8 gnr[0x18];
	u8 uvm[0x4];
	u8 adjuv[0x12];
	u8 mxnr[0x8];
	u8 gamma_yuv[0xa];
	u8 ycuvm10[0x6];
	u8 colortrans[0xa];
};
struct iq_itp_flags {
	u32 decomp[17];
	u32 bnr[10];
	u32 nr3d[72];
	u32 obc[10];
	u32 obc_p1[10];
	u32 lsc[11];
	u32 alsc[16];
	u32 hdr[68];
	u32 gamma_16_to_12[5];
	u32 dpc[40];
	u32 antict[8];
	u32 rgbir[12];
	u32 wdr_local[42];
	u32 spike_nr[15];
	u32 sdc[7];
	u32 dm[33];
	u32 ccm[6];
	u32 hsv[3];
	u32 gamma_rgb[6];
	u32 r2y[3];
	u32 xnr[18];
	u32 yee[89];
	u32 siir[18];
	u32 pfc[31];
	u32 gnr[22];
	u32 uvm[3];
	u32 adjuv[17];
	u32 mxnr[7];
	u32 gamma_yuv[9];
	u32 ycuvm10[5];
	u32 colortrans[7];
};

struct iq_index_state {
	u32 mode, init, first_run;
	u8 fast, debug_ip;

	/* The ISO index from the gain, or the IR table when IR is on. */
	const u8 (*ir_table)[IQ_ISO_ROWS];
	const u32 *gain_table;
	u16 ir;
	u32 ir_block;
	u32 gain, total_gain, last_trigger_gain, gain_delta_threshold;
	u32 index, previous_index, plain_index, remapped_index;
	u8 forced_iso, force_index, force_pending;

	/* The colour temperature and what follows it: the CCM, ALSC. */
	u32 ct, raw_ct, last_ct, target_ct, ct_index;
	u32 ct_threshold[IQ_ISO_ROWS];
	u8 ct_copy, ct_copied;
	u32 identity[IQ_ISO_ROWS];
	s32 ccm_history[32];
	u32 alsc_ct[3], alsc_previous, alsc_target;

	/* The blend between two rows. */
	struct iq_itp_records itp;
	u32 interpolating_ips;
};

struct iq_methods {
	/* Running the IPs. */
	int (*trigger)(struct iq_ctx *, u32, u32);
	int (*set_mirror_flip)(struct iq_ctx *, u32);
	int (*get_mode)(struct iq_ctx *, u32 *);
	int (*set_mode)(struct iq_ctx *, const u32 *);
	int (*get_fast)(struct iq_ctx *, u8 *);
	int (*set_fast)(struct iq_ctx *, const u8 *);

	/* State and version. */
	int (*get_init_status)(struct iq_ctx *, u8 *);
	int (*get_iso_index)(struct iq_ctx *, u32 *);
	int (*get_version)(struct iq_ctx *, u32 *, u32 *, u32 *);
	int (*set_version)(struct iq_ctx *, const u32 *);

	/* Calibration data. */
	int (*calibrate_alsc)(struct iq_ctx *, void *);
	int (*calibrate_lsc)(struct iq_ctx *, void *);
	int (*calibrate_obc)(struct iq_ctx *, void *);
	int (*calibrate_sdc)(struct iq_ctx *, void *);
};

struct iq_nr3d_params {
	u16 dimensions[4];
	u8 thresholds[3][0x48];
	u8 profile[2][0xc0];
};

/* The ALSC_ADJ state machine (isp-4 §9.3). */
struct shading_state {
	u32 phase;
	u8 started, pause;
	u16 gain[2], previous[2];
	u8 direction[2];
	u8 window, retries, converged, failed;
};

/* The sensor temperature of the last frame (TemperatureInfo) and the Temperature API's rows around it. */
struct iq_temperature {
	u8 now, previous, upper, lower;
};

struct iq_runtime {
	struct iq_methods methods;
	u32 init_status, version;
	u32 conv_state;		/* CONV_STATE_BLOCKED stops the API converters */

	/* The frame: the sensor's picture and exposure, the pipe's modes. */
	u32 frame;
	u16 width, height;
	u32 mirror, flip;
	u32 exposure_gain, exposure_shutter;
	struct iq_temperature temperature;
	u8 *wdr_enable, *hdr_enable;
	u32 bayer_path;

	/* Which IPs run this frame, and how. */
	u32 present[IQ_IP_COUNT], api_enabled[IQ_API_SLOTS];
	u32 mode[IQ_IP_COUNT], forced[IQ_IP_COUNT];
	u32 trigger[IQ_IP_COUNT], trigger_class[IQ_IP_COUNT], last_run[IQ_IP_COUNT];
	u8 trigger_list[3][IQ_IP_COUNT], trigger_count[3];
	u8 ran[IQ_IP_COUNT];
	struct iq_itp_flags itp_flags;

	/* Work tables of single IPs. */
	struct iq_nr3d_params nr3d;
	u16 contrast_high[256], contrast_low[256];
	u8 alsc_width, alsc_height;
	u16 alsc_lines[4][0x400];
	struct shading_state alsc_adj;
	u8 defog_source[0x200], defog_work[0x200];

	/* The debug console's state. */
	u8 debug_trigger, debug_override, debug_selected_ip, debug_reset;
	u16 print_mode, last_command;
};

/*
 * A channel's IQ state: what the IQ file gave at init, what the API set, the
 * blend, the frame's bindings and the run state. Use it under the ispmid
 * process lock.
 */
struct iq_ctx {
	u16 chip;
	u8 ir_iso[IQ_ISO_ROWS][IQ_ISO_ROWS];
	u32 gain_table[2][IQ_ISO_ROWS];
	u8 extend_iso, iso;
	u8 init[0x13c];
	struct iq_rows file;

	struct iq_rows api;
	struct iq_api_payloads api_payloads;
	u32 api_dirty[IQ_API_SLOTS], api_bypass[IQ_API_SLOTS];
	u8 color_to_gray;	/* ColorToGray: 1 turns the picture grey */
	u8 ccm_percent[IQ_ISO_ROWS];
	u8 hsv_neutral[IQ_ISO_ROWS][0x34];
	u32 gamma_levels[3][IQ_ISO_ROWS];	/* brightness, lightness, contrast */

	u32 row_gain;
	struct iq_outputs out;
	struct iq_index_state index;

	const struct iq_input *input;
	struct iq_shadow *shadow;
	u32 *shadow_flags;
	struct iq_mload_shadow *mload;
	struct iq_cfg *cfg;
	struct iq_runtime run;
};

static inline void iq_abi_check(void)
{
	BUILD_BUG_ON(sizeof(struct iq_input) != 0x84);
	BUILD_BUG_ON(offsetof(struct iq_input, gamma_weight) != 0x4e);
	BUILD_BUG_ON(offsetof(struct iq_input, ccm) != 0x64);
	BUILD_BUG_ON(sizeof(struct iq_api_level) != 76);
	BUILD_BUG_ON(sizeof(struct iq_api_gamma) != 26120);
}

int iq_trigger(struct iq_ctx *ctx, u32 mode, u32 ip);
int iq_set_initial(struct iq_ctx *ctx);
int iq_run_ip(struct iq_ctx *ctx, u32 ip, u32 iso, u32 mode);
int iq_init_yuv2bayer(struct iq_ctx *ctx);
int iq_init_yuv(struct iq_ctx *ctx);
int iq_temperature_step(struct iq_ctx *ctx, u8 *mode);
int iq_nr3d_ae_rerun(struct iq_ctx *ctx);
int iq_apply_style(struct iq_ctx *ctx, u32 ip);
int iq_set_ccm(struct iq_ctx *ctx, u32 iso, u32 ct, u32 mode);
int iq_set_hsv(struct iq_ctx *ctx, u32 iso, u32 ct, u32 mode);
int iq_gamma_effect_lut(struct iq_ctx *ctx, void *output, const void *reference,
			void *work, u32 contrast, u32 brightness, u32 lightness);
int iq_adjust_ycuvm10(struct iq_ctx *ctx);
int iq_calibrate_obc(struct iq_ctx *ctx, void *data);
int iq_calibrate_alsc(struct iq_ctx *ctx, void *data);
int iq_calibrate_lsc(struct iq_ctx *ctx, void *data);
int iq_calibrate_sdc(struct iq_ctx *ctx, void *data);
void iq_api_bind_setters(struct iq_api_payloads *payloads);
int iq_api_defaults(struct iq_ctx *ctx, struct iq_api_payloads *payloads);
int iq_api_modes(struct iq_ctx *ctx);
int iq_api_triggers(struct iq_ctx *ctx);
int iq_api_apply(struct iq_ctx *ctx, u32 slot, u32 iso);
int iq_api_set_obc(struct iq_ctx *ctx, u32 iso);
int iq_api_set_lsc(struct iq_ctx *ctx, u32 iso);
int iq_api_set_alsc(struct iq_ctx *ctx, u32 iso);

#define IQ_REGISTER_PORTS(X) \
	X(adjuv) X(alsc) X(antict) X(bnr) X(ccm) X(colortrans) X(decomp) X(dm) X(dpc) X(gamma_16_to_12) \
	X(gamma_rgb) X(gamma_yuv) X(gnr) X(hdr) X(hsv) X(lsc) X(mxnr) X(nr3d) X(obc) X(obc_p1) X(pfc) \
	X(r2y) X(rgbir) X(sdc) X(siir) X(spike_nr) X(uvm) X(wdr_local) X(xnr) X(ycuvm10) X(yee)

#define IQ_DECLARE_REGISTER(name) int iq_write_##name(struct iq_ctx *ctx, const void *output);
IQ_REGISTER_PORTS(IQ_DECLARE_REGISTER)
#undef IQ_DECLARE_REGISTER
int iq_write_initial(struct iq_ctx *ctx);

/* The IPs with a patch between their blend and their register writer. */
#define IQ_PATCHED_IPS(X) \
	X(alsc) X(antict) X(bnr) X(dpc) X(lsc) X(nr3d) X(obc) \
	X(obc_p1) X(rgbir) X(spike_nr) X(wdr_local) X(yee)

#define IQ_DECLARE_PATCH(name) int iq_adjust_##name(struct iq_ctx *ctx);
IQ_PATCHED_IPS(IQ_DECLARE_PATCH)
#undef IQ_DECLARE_PATCH
int iq_bypass_all(struct iq_ctx *ctx, int verbose, u32 ip);

#endif
