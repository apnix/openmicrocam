// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * MHal_SNR_*: the sensor interface as mi_sensor and mi_isp call it, by pad, in the structures MI reads.
 * Specification: docs/firmware/components/mhal-csi-snr.md §3.3, §3.4, §3.5, §3.12, §3.14.
 */
#include <linux/export.h>
#include <linux/kernel.h>
#include <linux/string.h>

#include "snr.h"

#define NO_PLANE 0xff

int MHal_SNR_SensorEnable(u32 pad)
{
	return snr_pad_ok(pad) ? DrvSensorInit(pad) : -1;
}
EXPORT_SYMBOL(MHal_SNR_SensorEnable);

int MHal_SNR_SensorDisable(u32 pad)
{
	return snr_pad_ok(pad) ? DrvSensorDeInit(pad) : -1;
}
EXPORT_SYMBOL(MHal_SNR_SensorDisable);

/* ---- the pad's interface ---- */

/* the bus as MI numbers it: BT656 0, DIG_CAM 1, BT1120 2, MIPI 4 */
static const u32 mi_intf[] = { 1, 4, 0, 0, 2 };

struct snr_pad_info {
	u32 intf;
	u32 hdr_mode;
	u32 planes;
	u32 attr[9];
	u8 early;
	u8 unused31;
	u16 crop_x, crop_y, crop_w, crop_h;
	u16 unused3a;
	u32 min_frame_lines;
	u32 height;
	u32 row_time;
	u32 fps;
	u32 w988;
};

/* the driver's HDR mode → MI's numbering; a mode MI has no number for is 6 */
static u32 mi_hdr(u32 mode)
{
	static const u8 hdr[] = { 0, 2, 1, 3, 3, 3, 3, 3, 4 };

	return mode < ARRAY_SIZE(hdr) ? hdr[mode] : 6;
}

/* The rate goes to MI × 1000; a driver that answers below 1000 gave it in frames per second. */
int MHal_SNR_GetInfo(u32 pad, struct snr_pad_info *out)
{
	struct snr_sensor *s;
	struct snr_mode *mode;
	u32 fps = 0, bus;

	if (!snr_pad_ok(pad))
		return -1;
	s = snr_info_sensor(pad);
	if (!s || DrvSensorGetFPS(pad, &fps))
		return -1;
	mode = snr_cur_mode(pad);
	if (!mode)
		return -1;
	bus = snr_known_bus(s);
	out->intf = mi_intf[bus];
	out->hdr_mode = mi_hdr(snr_hdr_mode(pad));
	out->planes = snr_plane_count(pad);
	switch (bus) {
	case 0:
		out->attr[0] = s->vsync_pol;
		out->attr[1] = s->hsync_pol;
		out->attr[2] = s->pclk_pol;
		break;
	case 1:
		out->attr[0] = s->intf_attr[0];		/* lanes */
		out->attr[1] = s->intf_attr[1];		/* data format */
		out->attr[2] = s->intf_attr[3];		/* hsync mode */
		out->attr[3] = s->intf_attr[4];		/* sampling delay */
		out->attr[5] = s->intf_attr[6];		/* virtual channels */
		break;
	case 2:
		out->attr[7] = 0;
		break;
	default:
		out->attr[7] = s->intf_attr[10];
		break;
	}
	out->early = 0;
	out->fps = fps < 1000 ? fps * 1000 : fps;
	out->crop_x = mode->crop_x;
	out->crop_y = mode->crop_y;
	out->crop_w = mode->crop_w;
	out->crop_h = mode->crop_h;
	out->min_frame_lines = mode->min_frame_lines;
	out->height = mode->crop_h;
	out->row_time = mode->row_time;
	out->w988 = s->w988;
	return 0;
}
EXPORT_SYMBOL(MHal_SNR_GetInfo);

struct snr_mi_plane {
	u16 x, y, w, h;
	u32 pixfmt;
	u32 precision;
	u32 plane;
	u32 hdr_src;
	char name[32];
	u32 shutter;
	u32 gain;
	u32 comp_gain;
};

/* the driver's precision (8, 10, 16, 12, 14 bits) → MI's (8, 10, 12, 14, 16 bits) */
static const u8 mi_precision[] = { 0, 1, 4, 2, 3 };

#define PIX_BAYER	0x2a	/* + Bayer phase RG GR BG GB */
#define PIX_RGBIR	0x2e	/* + RGB-IR pattern 0 … 7 */

/* MI's pixel format of a plane, or -1 when its pattern names none: RAW by pattern, else YUV by the order. */
static int mi_pixfmt(const struct snr_plane_info *p)
{
	static const u8 yuv[] = { 0, 0x0f, 0x0e, 0x10 };

	if (p->data_format != 1)
		return p->yuv_order < ARRAY_SIZE(yuv) ? yuv[p->yuv_order] : 0;
	if (p->rgbir < 8)
		return PIX_RGBIR + p->rgbir;
	if (p->rgbir == 8 && p->bayer < 4)
		return PIX_BAYER + p->bayer;
	return -1;
}

/* A field the plane names no MI value for is left as it was. */
int MHal_SNR_GetPlaneInfo(u32 pad, u32 plane, struct snr_mi_plane *out)
{
	struct snr_plane_info p;
	int pixfmt;

	if (!snr_pad_ok(pad))
		return -1;
	memset(&p, 0, sizeof(p));
	if (DrvSensorGetPlaneInfo(pad, plane, &p))
		return -1;
	out->x = p.crop_x;
	out->y = p.crop_y;
	out->w = p.crop_w;
	out->h = p.crop_h;
	pixfmt = mi_pixfmt(&p);
	if (pixfmt >= 0)
		out->pixfmt = pixfmt;
	if (p.precision < ARRAY_SIZE(mi_precision))
		out->precision = mi_precision[p.precision];
	out->plane = 0;
	out->hdr_src = p.vc_count;
	memcpy(out->name, p.name, strnlen(p.name, sizeof(p.name) - 1) + 1);
	out->shutter = p.shutter;
	out->gain = p.gain;
	out->comp_gain = p.comp_gain;
	return 0;
}
EXPORT_SYMBOL(MHal_SNR_GetPlaneInfo);

/*
 * The pad's mode is set first; then VIF learns which plane each of the pad's devices carries: MIPI in plane mode
 * the first two (plane 1, plane 0), BT656 / BT1120 four devices with none, parallel one with none. BT601 and a bus
 * SNR does not know leave VIF's map as it is.
 */
int MHal_SNR_SetPlaneMode(u32 pad, u32 on)
{
	struct snr_sensor *s;
	u8 dev, group = 0;
	u32 i;

	if (!snr_pad_ok(pad))
		return -1;
	s = snr_info_sensor(pad);
	if (!s || snr_set_plane_mode(pad, on))
		return -1;
	dev = DrvVif_GetDevIDBySNRPadID(pad, on);
	if (dev == 0xff || DrvVif_Dev2GroupID(dev, &group))
		return -1;
	switch (s->bus) {
	case 0:
		DrvVif_SetDev2SNRPadMap(group, dev, pad, NO_PLANE);
		break;
	case 1:
		if (on) {
			DrvVif_SetDev2SNRPadMap(group, dev, pad, 1);
			DrvVif_SetDev2SNRPadMap(group, dev + 1, pad, 0);
		} else {
			DrvVif_SetDev2SNRPadMap(group, dev, pad, NO_PLANE);
		}
		break;
	case 3:
	case 4:
		for (i = 0; i < 4; i++)
			DrvVif_SetDev2SNRPadMap(group, (u8)(dev + i), pad, NO_PLANE);
		break;
	default:
		break;
	}
	return 0;
}
EXPORT_SYMBOL(MHal_SNR_SetPlaneMode);

/* ---- frame rate, modes, orientation ---- */

int MHal_SNR_GetFPS(u32 pad, u32 *fps)
{
	if (!snr_pad_ok(pad))
		return -1;
	return DrvSensorGetFPS(pad, fps);
}
EXPORT_SYMBOL(MHal_SNR_GetFPS);

int MHal_SNR_GetFPS_x1000(u32 pad, u32 *fps)
{
	return MHal_SNR_GetFPS(pad, fps);
}
EXPORT_SYMBOL(MHal_SNR_GetFPS_x1000);

int MHal_SNR_SetFPS(u32 pad, u32 fps)
{
	if (!snr_pad_ok(pad))
		return -1;
	return DrvSensorSetFPS(pad, fps) ? -1 : 0;
}
EXPORT_SYMBOL(MHal_SNR_SetFPS);

int MHal_SNR_SetFPS_x1000(u32 pad, u32 fps)
{
	if (!snr_pad_ok(pad) || fps < 1000)
		return -1;
	return DrvSensorSetFPS(pad, fps) ? -1 : 0;
}
EXPORT_SYMBOL(MHal_SNR_SetFPS_x1000);

int MHal_SNR_QueryResCount(u32 pad, u32 *n)
{
	if (!snr_pad_ok(pad))
		return -1;
	return snr_get_mode_count(pad, n) ? -1 : 0;
}
EXPORT_SYMBOL(MHal_SNR_QueryResCount);

int MHal_SNR_GetRes(u32 pad, u8 idx, void *out)
{
	if (!snr_pad_ok(pad))
		return -1;
	return snr_get_mode(pad, idx, out) ? -1 : 0;
}
EXPORT_SYMBOL(MHal_SNR_GetRes);

int MHal_SNR_GetCurRes(u32 pad, u8 *idx, void *out)
{
	u32 cur = 0;

	if (!snr_pad_ok(pad))
		return -1;
	if (snr_get_cur_mode(pad, &cur, out))
		return -1;
	*idx = cur;
	return 0;
}
EXPORT_SYMBOL(MHal_SNR_GetCurRes);

int MHal_SNR_SetRes(u32 pad, u8 idx)
{
	if (!snr_pad_ok(pad))
		return -1;
	return snr_set_mode(pad, idx) ? -1 : 0;
}
EXPORT_SYMBOL(MHal_SNR_SetRes);

/* the driver's orientation: bit 0 mirror, bit 1 flip */
int MHal_SNR_GetOrien(u32 pad, u8 *mirror, u8 *flip)
{
	u32 o = 0;

	if (!snr_pad_ok(pad))
		return -1;
	if (!DrvSensorGetOrien(pad, &o) && o <= 3) {
		*mirror = o & 1;
		*flip = o >> 1;
	}
	return 0;
}
EXPORT_SYMBOL(MHal_SNR_GetOrien);

int MHal_SNR_SetOrien(u32 pad, u8 mirror, u8 flip)
{
	if (!snr_pad_ok(pad))
		return -1;
	DrvSensorSetOrien(pad, (mirror ? 1 : 0) | (flip ? 2 : 0));	/* a refusal is not passed on */
	return 0;
}
EXPORT_SYMBOL(MHal_SNR_SetOrien);

int MHal_SNR_CustFunction(u32 pad, u32 cmd, void *buf)
{
	if (!snr_pad_ok(pad))
		return -1;
	return snr_custom(pad, cmd, buf) ? -1 : 0;
}
EXPORT_SYMBOL(MHal_SNR_CustFunction);

/* ---- analog decoders, the time-multiplexed sensor switch ---- */

int MHal_SNR_GetAnadecSrcAttr(u32 pad, u32 plane, u32 *attr)
{
	if (!snr_pad_ok(pad))
		return -1;
	return snr_get_src_attr(pad, plane, attr);
}
EXPORT_SYMBOL(MHal_SNR_GetAnadecSrcAttr);

/* MI's format beyond 0 / 1 comes back as 2 and goes to the driver as 0. */
int MHal_SNR_SetAnadecSrcAttr(u32 pad, u32 plane, u32 *attr)
{
	u32 rec[6];

	if (!snr_pad_ok(pad))
		return -1;
	memcpy(rec, attr, sizeof(rec));
	if (attr[2] > 1) {
		attr[2] = 2;
		rec[2] = 0;
	}
	return snr_set_src_attr(pad, plane, rec);
}
EXPORT_SYMBOL(MHal_SNR_SetAnadecSrcAttr);

int MHal_SNR_GetSwitchSensorId(u32 pad, u32 *id)
{
	if (!snr_pad_ok(pad))
		return -1;
	return snr_get_switch_id(pad, id);
}
EXPORT_SYMBOL(MHal_SNR_GetSwitchSensorId);

int MHal_SNR_SwitchSensor(u32 pad, u32 id)
{
	if (!snr_pad_ok(pad))
		return -1;
	return snr_switch_id(pad, id);
}
EXPORT_SYMBOL(MHal_SNR_SwitchSensor);

/* ---- early init: off, so the record says so ---- */

int MHal_SNR_GetEarlyInitSnrInfo(u32 pad, u32 *out)
{
	if (!snr_pad_ok(pad))
		return 0;
	out[0] = 0x2a;		/* RAW8: precision 0 of an empty record */
	out[1] = 0;
	out[2] = 0;
	out[3] = 0;
	out[4] = 0;
	out[5] = 0;
	out[6] = 0;
	out[10] = 1;
	return 0;
}
EXPORT_SYMBOL(MHal_SNR_GetEarlyInitSnrInfo);
