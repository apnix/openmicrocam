/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/* The IQ's part of the API: the parameter blocks the runner applies, the IQ's own values, calibration. */
#include <linux/module.h>
#include "api.h"

/* Values the IQ computes, read in place. */
enum {
	IQ_OFF_CCM_OUT = offsetof(struct iq_ctx, out.ccm) + 6,
	IQ_OFF_OBC_MANUAL = offsetof(struct iq_ctx, api_payloads.blacklevel) + 8 + IQ_ISO_ROWS * 8,
};

/*
 * A parameter block: the user's copy is kept in api_payloads, and a set marks the block's slot so that the
 * runner converts it at the next frame. The id's size is the block's size.
 */
struct iq_param {
	u16 id;
	u8 slot;
	u16 size;
	u32 offset;
};

#define PAYLOAD_SIZE(field)	sizeof(((struct iq_api_payloads *)0)->field)
#define PARAM(id, field, slot)	{ id, slot, PAYLOAD_SIZE(field), offsetof(struct iq_api_payloads, field) }

static const struct iq_param iq_params[] = {
	PARAM(0x1004, colortogray, IQ_API_GRAY),
	PARAM(0x1005, contrast, IQ_API_CONTRAST),
	PARAM(0x1006, brightness, IQ_API_BRIGHTNESS),
	PARAM(0x1007, lightness, IQ_API_LIGHTNESS),
	PARAM(0x1008, gamma, IQ_API_GAMMA),
	PARAM(0x1009, yuvgamma, IQ_API_GAMMA_YUV),
	PARAM(0x100a, saturation, IQ_API_SATURATION),
	PARAM(0x100b, defog, IQ_API_DEFOG),
	PARAM(0x100c, ccm, IQ_API_CCM),
	PARAM(0x100d, antifalsecolor, IQ_API_FALSE_COLOR),
	PARAM(0x100e, nr3d, IQ_API_NR3D),
	PARAM(0x100f, nrdespike, IQ_API_DESPIKE),
	PARAM(0x1010, nrluma, IQ_API_NR_LUMA),
	PARAM(0x1011, nrchroma, IQ_API_NR_CHROMA),
	PARAM(0x1012, sharpness, IQ_API_SHARPNESS),
	PARAM(0x1013, crosstalk, IQ_API_CROSSTALK),
	PARAM(0x1014, blacklevel, IQ_API_OBC),
	PARAM(0x1015, blacklevel_p1, IQ_API_OBC_P1),
	PARAM(0x1016, wdr, IQ_API_WDR),
	PARAM(0x1017, dynamicdp, IQ_API_DPC),
	PARAM(0x1018, hsv, IQ_API_HSV),
	PARAM(0x1019, rgbir, IQ_API_RGBIR),
	PARAM(0x101b, pfc, IQ_API_PFC),
	PARAM(0x101c, demosaic, IQ_API_DEMOSAIC),
	PARAM(0x101d, colortrans, IQ_API_COLORTRANS),
	PARAM(0x101e, hdr, IQ_API_HDR),
	PARAM(0x101f, effect, IQ_API_EFFECT),
	PARAM(0x1021, lsc, IQ_API_LSC),
	PARAM(0x1027, r2y, IQ_API_R2Y),
	PARAM(0x1028, alsc, IQ_API_ALSC),
	PARAM(0x1029, lsc_ctrl, IQ_API_LSC_CTRL),
	PARAM(0x102a, alsc_ctrl, IQ_API_ALSC_CTRL),
	PARAM(0x102b, dynamicdp_cluster, IQ_API_DPC_CLUSTER),
	PARAM(0x102d, nrluma_adv, IQ_API_NR_LUMA_ADV),
	PARAM(0x102e, nrchroma_adv, IQ_API_NR_CHROMA_ADV),
	PARAM(0x102f, pfc_ex, IQ_API_PFC_EX),
	PARAM(0x1030, hdr_ex, IQ_API_HDR_EX),
	PARAM(0x1031, sharpness_ex, IQ_API_SHARPNESS_EX),
	PARAM(0x1032, nr3d_ex, IQ_API_NR3D_EX),
	PARAM(0x1033, dummy, IQ_API_DUMMY),
	PARAM(0x1034, dummy_ex, IQ_API_DUMMY_EX),
	PARAM(0x1035, wdrcurvefull, IQ_API_WDR_FULL),
	PARAM(0x1036, adaptivegamma, IQ_API_GAMMA),
	PARAM(0x1037, nrchroma_pre, IQ_API_NR_CHROMA_PRE),
	PARAM(0x1038, temperature, IQ_API_TEMP),
	PARAM(0x103c, alsc_adj, IQ_API_ALSC_ADJ),
};

/* The IQ's own values, through its methods or read where it keeps them. */
typedef int (*iq_value_fn)(struct iq_ctx *iq, void *data);

struct iq_value {
	u16 id, size;
	iq_value_fn set, get;
};

struct iq_bypass_req {
	u32 mode, slot;
};

struct iq_ccm_report {
	u16 matrix[3][4];	/* each row's three coefficients, then their sum */
	u16 ct;
} __packed;

static int version_set(struct iq_ctx *iq, void *data)
{
	return iq->run.methods.set_version(iq, data);
}

static int version_get(struct iq_ctx *iq, void *data)
{
	u32 *word = data;

	return iq->run.methods.get_version(iq, word, word + 1, word + 2);
}

static int ready_get(struct iq_ctx *iq, void *data)
{
	u8 ready = 0;
	int status = iq->run.methods.get_init_status(iq, &ready);

	*(u32 *)data = ready;
	return status;
}

static int fast_set(struct iq_ctx *iq, void *data)
{
	u8 fast = *(const u32 *)data;

	return iq->run.methods.set_fast(iq, &fast);
}

static int fast_get(struct iq_ctx *iq, void *data)
{
	u8 fast = 0;
	int status = iq->run.methods.get_fast(iq, &fast);

	*(u32 *)data = fast;
	return status;
}

static int mode_set(struct iq_ctx *iq, void *data)
{
	return iq->run.methods.set_mode(iq, data);
}

static int mode_get(struct iq_ctx *iq, void *data)
{
	return iq->run.methods.get_mode(iq, data);
}

static int iso_index_get(struct iq_ctx *iq, void *data)
{
	return iq->run.methods.get_iso_index(iq, data);
}

static int black_level_get(struct iq_ctx *iq, void *data)
{
	memcpy(data, (const u8 *)iq + IQ_OFF_OBC_MANUAL, 8);
	return ISP_API_OK;
}

static int temperature_state_get(struct iq_ctx *iq, void *data)
{
	*(u8 *)data = iq->run.temperature.now;
	return ISP_API_OK;
}

/* The colour matrix in use: coefficients from 0x1000 up are negative, each row closed by its sum. */
static int color_matrix_get(struct iq_ctx *iq, void *data)
{
	const u16 *coef = (const u16 *)((const u8 *)iq + IQ_OFF_CCM_OUT);
	struct iq_ccm_report *out = data;
	unsigned int r, c;

	out->ct = (u16)iq->index.target_ct;
	for (r = 0; r < 3; r++) {
		s32 sum = 0;

		for (c = 0; c < 3; c++) {
			u16 v = *coef++;

			out->matrix[r][c] = v;
			sum += v >= 0x1000 ? (s32)v - 0x2000 : (s32)v;
		}
		out->matrix[r][3] = (u16)sum;
	}
	return ISP_API_OK;
}

static bool bypass_slot_ok(const struct iq_bypass_req *req)
{
	if (req->slot < IQ_API_SLOTS)
		return true;
	printk("isp api: bypass of IQ slot %u, the last is %u\n", req->slot, IQ_API_SLOTS - 1);
	return false;
}

static int bypass_set(struct iq_ctx *iq, void *data)
{
	const struct iq_bypass_req *req = data;

	if (!bypass_slot_ok(req))
		return -1;
	iq->api_bypass[req->slot] = req->mode;
	iq->api_dirty[req->slot] = 1;
	return ISP_API_OK;
}

static int bypass_get(struct iq_ctx *iq, void *data)
{
	struct iq_bypass_req *req = data;

	if (!bypass_slot_ok(req))
		return -1;
	req->mode = iq->api_bypass[req->slot];
	return ISP_API_OK;
}

static const struct iq_value iq_values[] = {
	{ 0x1001, 12, version_set, version_get },
	{ 0x1002, 4, NULL, ready_get },
	{ 0x1003, 4, fast_set, fast_get },
	{ 0x1022, 4, mode_set, mode_get },
	{ 0x1024, 8, NULL, black_level_get },
	{ 0x102c, sizeof(struct iq_ccm_report), NULL, color_matrix_get },
	{ 0x1039, 1, NULL, temperature_state_get },
	{ 0x2802, 4, NULL, iso_index_get },
	{ 0x2803, sizeof(struct iq_bypass_req), bypass_set, bypass_get },
};

static int param_call(const struct iq_param *p, struct iq_ctx *iq, void *data, bool get)
{
	u8 *block;

	if (!iq)
		return ISP_API_NO_HANDLE;
	block = (u8 *)&iq->api_payloads + p->offset;
	if (get) {
		memcpy(data, block, p->size);
	} else {
		memcpy(block, data, p->size);
		iq->api_dirty[p->slot] = 1;
	}
	return ISP_API_OK;
}

int iq_api_call(u32 id, struct iq_ctx *iq, u32 size, void *data, bool get)
{
	unsigned int i;

	switch (id) {
	case 0x101a: case 0x1020: case 0x1025: case 0x1026:	/* accepted, nothing kept */
		return ISP_API_OK;
	case 0x1023:						/* the shading table: not served */
		if (!get)
			return ISP_API_UNKNOWN;
		return size == 1536 ? ISP_API_FAILED : ISP_API_BAD_SIZE;
	}

	for (i = 0; i < ARRAY_SIZE(iq_params); i++) {
		if (iq_params[i].id != id)
			continue;
		if (size != iq_params[i].size)
			return ISP_API_BAD_SIZE;
		return param_call(&iq_params[i], iq, data, get);
	}

	for (i = 0; i < ARRAY_SIZE(iq_values); i++) {
		iq_value_fn fn = get ? iq_values[i].get : iq_values[i].set;

		if (iq_values[i].id != id || !fn)
			continue;
		if (size != iq_values[i].size)
			return ISP_API_BAD_SIZE;
		return iq ? fn(iq, data) : ISP_API_NO_HANDLE;
	}
	return ISP_API_UNKNOWN;
}

/* The IQ's calibrations: each takes its data from the user and writes the result into the IQ. */
int iq_calibrate(u32 id, struct iq_ctx *iq, void *data)
{
	size_t method;
	int (*run)(struct iq_ctx *, void *);

	switch (id) {
	case 0x2410:
		method = offsetof(struct iq_methods, calibrate_obc);
		break;
	case 0x2414:
		method = offsetof(struct iq_methods, calibrate_sdc);
		break;
	case 0x2415:
		method = offsetof(struct iq_methods, calibrate_alsc);
		break;
	case 0x2416:			/* the colour calibration: not served */
		return ISP_API_FAILED;
	case 0x2417:
		method = offsetof(struct iq_methods, calibrate_lsc);
		break;
	default:
		return ISP_API_UNKNOWN;
	}
	if (!iq || !data) {
		printk("isp api: calibration %#x without %s\n", id, iq ? "data" : "IQ");
		return ISP_API_BAD_ARG;
	}
	run = *(int (**)(struct iq_ctx *, void *))((u8 *)&iq->run.methods + method);
	return run(iq, data);
}

int DrvAlgo_IF_IQ_ForceTrigIQ(struct iq_ctx *iq, u32 mode, u32 ip)
{
	return iq ? iq->run.methods.trigger(iq, mode, ip) : ISP_API_NO_HANDLE;
}
EXPORT_SYMBOL(DrvAlgo_IF_IQ_ForceTrigIQ);

int DrvAlgo_IF_IQ_SetMirrorFlip(struct iq_ctx *iq, const u32 *rotation)
{
	return iq ? iq->run.methods.set_mirror_flip(iq, *rotation) : ISP_API_NO_HANDLE;
}
EXPORT_SYMBOL(DrvAlgo_IF_IQ_SetMirrorFlip);
