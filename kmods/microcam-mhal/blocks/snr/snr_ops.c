// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * SNR's calls into a registered sensor driver: by pad (MI, the debug surface) or by VIF channel (the ISP), on the
 * pad's sensor or, in plane mode, on its plane sensors. A missing callback is no error: the call answers 0.
 * Specification: docs/firmware/components/mhal-csi-snr.md §3.2, §3.4–§3.6, §3.9, §3.12, §3.13.
 */
#include <linux/export.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/mutex.h>

#include <mhal/isrcb.h>

#include "snr.h"

/* The sensors a setter goes to: the pad's one, or every plane sensor in plane mode. */
#define for_each_target(s, p, i)						\
	for ((i) = (p)->planes ? 1 : 0; (i) < ((p)->planes ? SNR_SLOTS : 1); (i)++)	\
		if (((s) = (p)->sensor[i]) != NULL)

/* The sensor a getter asks: the pad's one, or the first plane sensor that has the callback. */
#define first_with(p, cb)							\
	({									\
		struct snr_pad_state *__p = (p);				\
		struct snr_sensor *__s = NULL;					\
		u32 __i;							\
		if (!__p->planes)						\
			__s = __p->sensor[0];					\
		else								\
			for (__i = 1; __i < SNR_SLOTS && !__s; __i++)		\
				if (__p->sensor[__i] && __p->sensor[__i]->cb)	\
					__s = __p->sensor[__i];			\
		__s;								\
	})

/* A driver call under the pad's lock. */
#define locked_call(p, call)							\
	({									\
		int __rc;							\
		mutex_lock(&(p)->lock);						\
		__rc = (call);							\
		mutex_unlock(&(p)->lock);					\
		__rc;								\
	})

/*
 * The sensor behind a VIF channel. The pad comes from VIF's device map; the plane counts only in plane mode.
 * Gives NULL with *pad set when the pad has no sensor there, NULL with *pad ≥ 4 when VIF knows no pad.
 */
static struct snr_sensor *sensor_of_chn(u32 chn, u32 *pad)
{
	u32 dev = DrvVif_ChnID2DevID(chn);
	u8 p = 0xff, plane = 0xff;

	DrvVif_GetDev2SNRPadID(dev / 4, dev, &p, &plane);
	*pad = p;
	if (p >= SNR_PADS)
		return NULL;
	if (!snr_pad[p].planes)
		return snr_pad[p].sensor[0];
	return plane < SNR_PLANES ? snr_pad[p].sensor[1 + plane] : NULL;
}

#define CHN_SENSOR(chn, pad, s, who)						\
	do {									\
		(s) = sensor_of_chn(chn, &(pad));				\
		if ((pad) >= SNR_PADS) {					\
			snr_err(who ": channel %u has no pad\n", chn);		\
			return -1;						\
		}								\
	} while (0)

/* ---- by pad ---- */

int snr_set_plane_mode(u32 pad, u8 on)
{
	if (!snr_pad_ok(pad))
		return -1;
	snr_pad[pad].planes = on;
	return 0;
}

int DrvSensorGetPlaneMode(u32 pad, u32 *mode)
{
	if (!snr_pad_ok(pad))
		return -1;
	*mode = snr_pad[pad].planes;
	return 0;
}
EXPORT_SYMBOL(DrvSensorGetPlaneMode);

int DrvSensorExist(u32 pad)
{
	if (snr_pad_ok(pad) && (snr_pad[pad].sensor[0] || snr_pad[pad].sensor[1]))
		return 0;
	snr_err("pad %u: no sensor\n", pad);
	return -1;
}
EXPORT_SYMBOL(DrvSensorExist);

int DrvSensorSetOrien(u32 pad, u32 orient)
{
	struct snr_pad_state *p;
	struct snr_sensor *s;
	u32 i;

	if (!snr_pad_ok(pad))
		return -1;
	p = &snr_pad[pad];
	for_each_target(s, p, i) {
		if (s->set_orient && locked_call(p, s->set_orient(s, orient))) {
			snr_err("pad %u: orientation not set\n", pad);
			return -1;
		}
	}
	return 0;
}
EXPORT_SYMBOL(DrvSensorSetOrien);

int DrvSensorGetOrien(u32 pad, u32 *orient)
{
	struct snr_sensor *s;
	u32 v = 0;

	if (!snr_pad_ok(pad))
		return -1;
	s = first_with(&snr_pad[pad], get_orient);
	if (s && s->get_orient && s->get_orient(s, &v)) {
		snr_err("pad %u: orientation not read\n", pad);
		return -1;
	}
	*orient = v;		/* 0 from a sensor that cannot tell */
	return 0;
}
EXPORT_SYMBOL(DrvSensorGetOrien);

int DrvSensorSetFPS(u32 pad, u32 fps)
{
	struct snr_pad_state *p;
	struct snr_sensor *s;
	u32 i;

	if (!snr_pad_ok(pad))
		return -1;
	p = &snr_pad[pad];
	for_each_target(s, p, i) {
		if (s->set_fps && locked_call(p, s->set_fps(s, fps))) {
			snr_err("pad %u: frame rate %u not set\n", pad, fps);
			return -1;
		}
	}
	return 0;
}
EXPORT_SYMBOL(DrvSensorSetFPS);

bool snr_read_fps(u32 pad, u32 *fps)
{
	struct snr_sensor *s = first_with(&snr_pad[pad], get_fps);

	if (!s || !s->get_fps)
		return false;
	*fps = s->get_fps(s);
	return true;
}

int DrvSensorGetFPS(u32 pad, u32 *fps)
{
	if (!snr_pad_ok(pad))
		return -1;
	snr_read_fps(pad, fps);
	return 0;
}
EXPORT_SYMBOL(DrvSensorGetFPS);

int snr_set_mode(u32 pad, u32 idx)
{
	struct snr_pad_state *p;
	struct snr_sensor *s;
	u32 i;

	if (!snr_pad_ok(pad))
		return -1;
	p = &snr_pad[pad];
	for_each_target(s, p, i) {
		if (s->set_mode && s->set_mode(s, idx)) {
			snr_err("pad %u: mode %u not set\n", pad, idx);
			return -1;
		}
	}
	return 0;
}

int snr_get_mode_count(u32 pad, u32 *n)
{
	struct snr_sensor *s;
	u32 v;

	if (!snr_pad_ok(pad))
		return -1;
	s = first_with(&snr_pad[pad], get_mode_count);
	v = 0;
	if (s && s->get_mode_count && s->get_mode_count(s, &v))
		return -1;
	*n = v;
	return 0;
}

/* Copies what MI sees of the driver's mode record: geometry, rates and the name up to its end. */
static void copy_mode(void *out, const struct snr_mode *m)
{
	memcpy(out, m, offsetof(struct snr_mode, desc));
	strcpy((char *)out + offsetof(struct snr_mode, desc), m->desc);
}

int snr_get_mode(u32 pad, u32 idx, void *out)
{
	struct snr_sensor *s;
	struct snr_mode *m = NULL;

	if (!snr_pad_ok(pad))
		return -1;
	s = first_with(&snr_pad[pad], get_mode);
	if (!s || !s->get_mode)
		return -1;
	if (s->get_mode(s, idx, &m) || !m)
		return -1;
	copy_mode(out, m);
	return 0;
}

/* The driver's current mode record, or NULL. */
struct snr_mode *snr_cur_mode(u32 pad)
{
	struct snr_sensor *s = first_with(&snr_pad[pad], get_cur_mode);
	struct snr_mode *m = NULL;
	u32 idx;

	if (s && s->get_cur_mode && s->get_cur_mode(s, &idx, &m))
		return NULL;
	return m;
}

int snr_get_cur_mode(u32 pad, u32 *idx, void *out)
{
	struct snr_sensor *s;
	struct snr_mode *m = NULL;

	if (!snr_pad_ok(pad))
		return -1;
	s = first_with(&snr_pad[pad], get_cur_mode);
	if (!s || !s->get_cur_mode)
		return -1;
	if (s->get_cur_mode(s, idx, &m) || !m)
		return -1;
	copy_mode(out, m);
	return 0;
}

int snr_custom(u32 pad, u32 cmd, void *buf)
{
	struct snr_pad_state *p;
	struct snr_sensor *s;
	u32 i;

	if (!snr_pad_ok(pad))
		return -1;
	p = &snr_pad[pad];
	for_each_target(s, p, i) {
		if (s->custom && s->custom(s, cmd, buf)) {
			snr_err("pad %u: custom command %u failed\n", pad, cmd);
			return -1;
		}
	}
	return 0;
}

/* The sensor of a plane: the pad's own outside plane mode, whatever the plane. */
struct snr_sensor *snr_plane_sensor(u32 pad, u32 plane)
{
	struct snr_pad_state *p = &snr_pad[pad];

	if (!p->planes)
		return p->sensor[0];
	return plane < SNR_PLANES ? p->sensor[1 + plane] : NULL;
}

/*
 * An analog decoder's source: {status 0 … 2, transfer format 0 … 3, format 0 … 1, three words}. What the driver
 * reports is clipped to one past each range; a setting goes to the driver with its status left 0.
 */
enum { SRC_STATUS, SRC_XFER, SRC_FMT, SRC_WORDS = 6 };

static u32 clip(u32 v, u32 top)
{
	return v < top ? v : top;
}

int snr_get_src_attr(u32 pad, u32 plane, u32 *attr)
{
	u32 rec[SRC_WORDS] = { 0 };
	struct snr_sensor *s;

	if (!snr_pad_ok(pad))
		return -1;
	s = snr_plane_sensor(pad, plane);
	if (s && s->get_src_attr && s->get_src_attr(s, plane, rec))
		return -1;
	if (rec[SRC_STATUS] > 2)
		snr_err("pad %u: decoder source status %u\n", pad, rec[SRC_STATUS]);
	rec[SRC_STATUS] = clip(rec[SRC_STATUS], 3);
	rec[SRC_XFER] = clip(rec[SRC_XFER], 4);
	rec[SRC_FMT] = clip(rec[SRC_FMT], 2);
	memcpy(attr, rec, sizeof(rec));
	return 0;
}

int snr_set_src_attr(u32 pad, u32 plane, const u32 *attr)
{
	u32 rec[SRC_WORDS];
	struct snr_sensor *s;

	if (!snr_pad_ok(pad))
		return -1;
	memcpy(rec, attr, sizeof(rec));
	rec[SRC_STATUS] = 0;
	rec[SRC_XFER] = clip(rec[SRC_XFER], 4);
	rec[SRC_FMT] = clip(rec[SRC_FMT], 2);
	s = snr_plane_sensor(pad, plane);
	if (s && s->set_src_attr && s->set_src_attr(s, plane, rec))
		return -1;
	return 0;
}

int snr_switch_id(u32 pad, u32 id)
{
	struct snr_pad_state *p;
	struct snr_sensor *s;
	u32 i;

	if (!snr_pad_ok(pad))
		return -1;
	p = &snr_pad[pad];
	for_each_target(s, p, i)
		if (s->switch_id && locked_call(p, s->switch_id(s, id)))
			return -1;
	return 0;
}

int snr_get_switch_id(u32 pad, u32 *id)
{
	struct snr_pad_state *p;
	struct snr_sensor *s;
	u32 i;

	if (!snr_pad_ok(pad))
		return -1;
	p = &snr_pad[pad];
	for_each_target(s, p, i)
		if (s->get_switch_id && locked_call(p, s->get_switch_id(s, id)))
			return -1;
	return 0;
}

int DrvSensorGetID(u32 pad, u32 *id)
{
	struct snr_pad_state *p;
	struct snr_sensor *s;
	u32 i;

	if (!snr_pad_ok(pad))
		return -1;
	p = &snr_pad[pad];
	if (p->planes) {
		/* the plane sensors are asked in turn until one gives its ID */
		for_each_target(s, p, i)
			if (s->get_id && !s->get_id(s, id))
				break;
		return 0;
	}
	s = p->sensor[0];
	if (!s)
		return -1;
	if (!s->get_id)
		return -2;
	s->get_id(s, id);		/* the driver's answer is not looked at */
	return 0;
}
EXPORT_SYMBOL(DrvSensorGetID);

/* ---- what a pad's sensor is: the bus, its timing attributes, polarities ---- */

/* The driver's bus; one SNR does not know reads as parallel. */
u32 snr_known_bus(const struct snr_sensor *s)
{
	if (s->bus <= 4)
		return s->bus;
	snr_err("pad %u: bus %u unknown\n", s->pad, s->bus);
	return 0;
}

/* The sensor that describes a pad: its first registered slot, the pad's own before the planes. */
struct snr_sensor *snr_info_sensor(u32 pad)
{
	u32 i;

	for (i = 0; i < SNR_SLOTS; i++)
		if (snr_pad[pad].sensor[i])
			return snr_pad[pad].sensor[i];
	return NULL;
}

/* The planes registered from plane 0 on, up to the first one missing. */
u32 snr_plane_count(u32 pad)
{
	u32 n = 0;

	while (n < SNR_PLANES && snr_pad[pad].sensor[1 + n])
		n++;
	return n;
}

/* The pad's HDR mode is plane 0's; a pad without planes has none. */
u32 snr_hdr_mode(u32 pad)
{
	const struct snr_sensor *s = snr_pad[pad].sensor[1];

	return s ? s->intf_attr[5] : 0;
}

/* DrvSensorGetInfo's record */
struct snr_bus_info {
	u32 bus;
	u32 mipi[5];		/* lanes, data format, YUV order, hsync mode, sampling delay */
	u32 unused18[3];
	u32 bt_attr;
	u32 pwdn_pol, reset_pol, vsync_pol, hsync_pol, pclk_pol;
	u32 hdr_mode;
	u32 unused40;
	u32 planes;
	u8 mclk;
	u8 unused49[3];
	u32 w988;
};

int DrvSensorGetInfo(u32 pad, struct snr_bus_info *info)
{
	struct snr_sensor *s;

	if (!snr_pad_ok(pad))
		return -1;
	s = snr_info_sensor(pad);
	if (!s)
		return -1;
	if (s->bus > 4)		/* an unknown bus leaves the caller's word */
		snr_err("pad %u: bus %u unknown\n", pad, s->bus);
	else
		info->bus = s->bus;
	if (s->bus == 1)
		memcpy(info->mipi, s->intf_attr, sizeof(info->mipi));
	if (s->bus == 3 || s->bus == 4)
		info->bt_attr = s->intf_attr[10];
	info->pwdn_pol = s->pwdn_pol;
	info->reset_pol = s->reset_pol;
	info->vsync_pol = s->vsync_pol;
	info->hsync_pol = s->hsync_pol;
	info->pclk_pol = s->pclk_pol;
	info->hdr_mode = snr_hdr_mode(pad);
	info->planes = snr_plane_count(pad);
	info->mclk = s->mclk;
	info->w988 = s->w988;
	return 0;
}
EXPORT_SYMBOL(DrvSensorGetInfo);

/* The YUV order and data format of the plane info, by bus. */
static void plane_format(const struct snr_sensor *s, struct snr_plane_info *info)
{
	u32 order = s->intf_attr[2];

	if (s->bus != 1) {
		info->vc_count = 0;
		info->yuv_order = 2;
		info->data_format = s->bus == 0 && info->bayer < 4;
		return;
	}
	if (order > 1)
		snr_err("pad %u: YUV order %u unknown\n", info->pad, order);
	info->yuv_order = order == 0 ? 2 : 0;
	info->data_format = s->intf_attr[1];
	info->vc_count = s->intf_attr[6];
}

int DrvSensorGetPlaneInfo(u32 pad, u32 plane, struct snr_plane_info *info)
{
	struct snr_sensor *s;
	struct snr_mode *m;
	int rc = 0;

	if (!snr_pad_ok(pad))
		return -1;
	s = snr_plane_sensor(pad, plane);
	if (!s)
		return -2;
	info->pad = pad;
	m = &s->modes[s->mode_cur % ARRAY_SIZE(s->modes)];
	{
		info->crop_w = m->crop_w;
		info->crop_h = m->crop_h;
		info->fps_max = m->fps_max;
		info->fps_min = m->fps_min;
		info->crop_x = m->crop_x;
		info->crop_y = m->crop_y;
	}
	if (s->bayer < 4)
		info->bayer = s->bayer;
	if (s->rgbir == 0)
		info->rgbir = 8;
	else if (s->rgbir <= 8)
		info->rgbir = s->rgbir - 1;
	if (s->precision <= 4)
		info->precision = s->precision;
	else
		snr_err("pad %u: precision %u unknown\n", pad, s->precision);
	info->gain_delay = s->gain_delay;
	info->shutter_delay = s->shutter_delay;
	info->gain_ctrl_num = s->gain_ctrl_num;
	info->shutter_ctrl_num = s->shutter_ctrl_num;
	memcpy(info->name, s->name, strnlen(s->name, sizeof(s->name) - 1) + 1);
	if (s->get_shutter) {
		s->get_shutter(s, &info->shutter);
	} else {
		info->shutter = 0;
		rc = -2;
	}
	if (s->get_gain) {
		s->get_gain(s, &info->gain);
	} else {
		info->gain = 1024;		/* unity */
		rc = -2;
	}
	info->comp_gain = 1024;
	plane_format(s, info);
	return rc;
}
EXPORT_SYMBOL(DrvSensorGetPlaneInfo);

int DrvSensorGetPlaneInfoByChn(u32 chn, struct snr_plane_info *out)
{
	u32 dev = DrvVif_ChnID2DevID(chn);
	u8 pad = 0xff, plane = 0xff;

	DrvVif_GetDev2SNRPadID(dev / 4, dev, &pad, &plane);
	if (pad >= SNR_PADS) {
		snr_err("plane info: channel %u has no pad\n", chn);
		return -1;
	}
	return DrvSensorGetPlaneInfo(pad, plane, out);
}
EXPORT_SYMBOL(DrvSensorGetPlaneInfoByChn);

/* ---- by VIF channel (the ISP) ---- */

int DrvSensorSetUs(u32 chn, u32 us)
{
	struct snr_sensor *s;
	u32 pad;
	int rc = 0;

	CHN_SENSOR(chn, pad, s, "shutter");
	mutex_lock(&snr_pad[pad].lock);
	if (s && s->set_shutter && s->set_shutter(s, us))
		rc = -1;
	mutex_unlock(&snr_pad[pad].lock);
	return rc;
}
EXPORT_SYMBOL(DrvSensorSetUs);

int DrvSensorSetGain(u32 chn, u32 gain)
{
	struct snr_sensor *s;
	u32 pad;
	int rc = 0;

	CHN_SENSOR(chn, pad, s, "gain");
	mutex_lock(&snr_pad[pad].lock);
	if (s && s->set_gain && s->set_gain(s, gain))
		rc = -1;
	mutex_unlock(&snr_pad[pad].lock);
	return rc;
}
EXPORT_SYMBOL(DrvSensorSetGain);

/* A driver without its own try gets what was asked: the sensor can do it. */
int DrvSensorTryShutter(u32 chn, u32 us)
{
	struct snr_sensor *s;
	u32 pad;

	CHN_SENSOR(chn, pad, s, "shutter try");
	return s && s->try_shutter ? locked_call(&snr_pad[pad], s->try_shutter(s, us)) : us;
}
EXPORT_SYMBOL(DrvSensorTryShutter);

int DrvSensorTryGain(u32 chn, u32 gain)
{
	struct snr_sensor *s;
	u32 pad;

	CHN_SENSOR(chn, pad, s, "gain try");
	return s && s->try_gain ? locked_call(&snr_pad[pad], s->try_gain(s, gain)) : gain;
}
EXPORT_SYMBOL(DrvSensorTryGain);

int DrvSensorGetShutterInfo(u32 chn, void *info)
{
	struct snr_sensor *s;
	u32 pad;

	u32 rec[4] = { 0 };		/* the driver's 16-byte record: words 1..3 the longest, shortest and step */

	CHN_SENSOR(chn, pad, s, "shutter info");
	if (s && s->get_shutter_info && s->get_shutter_info(s, rec))
		return -1;
	memcpy(info, rec, sizeof(rec));
	return 0;
}
EXPORT_SYMBOL(DrvSensorGetShutterInfo);

int DrvSensorGetAEMinMaxGain(u32 chn, u32 *min, u32 *max)
{
	struct snr_sensor *s;
	u32 pad;

	u32 lo = 0, hi = 0;

	CHN_SENSOR(chn, pad, s, "gain range");
	if (s && s->get_gain_range && s->get_gain_range(s, &lo, &hi))
		return -1;
	*min = lo;
	*max = hi;
	return 0;
}
EXPORT_SYMBOL(DrvSensorGetAEMinMaxGain);

/*
 * The frame event: the driver may now send what it queued for the next frame. The pad goes into the handle first.
 * A channel whose plane has no sensor has nobody to tell.
 */
int DrvSensorAeNotify(u32 chn, u32 status)
{
	struct snr_sensor *s;
	u32 pad;

	CHN_SENSOR(chn, pad, s, "frame notify");
	if (!s)
		return 0;
	s->pad = pad;
	if (s->ae_notify && locked_call(&snr_pad[pad], s->ae_notify(s, status)) < 0)
		return -1;
	return 0;
}
EXPORT_SYMBOL(DrvSensorAeNotify);

/* ---- the lens motor, by VIF channel ---- */

static struct snr_vcm *vcm_of_chn(u32 chn, u32 *pad)
{
	sensor_of_chn(chn, pad);
	return *pad < SNR_PADS ? snr_pad[*pad].vcm : NULL;
}

int DrvVcmSetPos(u32 chn, u32 pos)
{
	struct snr_vcm *v;
	u32 pad;

	v = vcm_of_chn(chn, &pad);
	if (pad >= SNR_PADS)
		return -1;
	return v && v->set_pos && v->set_pos(v, pos) ? -1 : 0;
}
EXPORT_SYMBOL(DrvVcmSetPos);

int DrvVcmGetCurPos(u32 chn, u32 *pos)
{
	struct snr_vcm *v;
	u32 pad, at = 0;

	v = vcm_of_chn(chn, &pad);
	if (pad >= SNR_PADS)
		return -1;
	if (v && v->get_pos && v->get_pos(v, &at))
		return -1;
	*pos = at;		/* 0 from a motor that cannot tell */
	return 0;
}
EXPORT_SYMBOL(DrvVcmGetCurPos);

int DrvVcmGetMinMaxPos(u32 chn, u32 *min, u32 *max)
{
	struct snr_vcm *v;
	u32 pad, lo = 0, hi = 0;

	v = vcm_of_chn(chn, &pad);
	if (pad >= SNR_PADS)
		return -1;
	if (v && v->get_range && v->get_range(v, &lo, &hi))
		return -1;
	*min = lo;
	*max = hi;
	return 0;
}
EXPORT_SYMBOL(DrvVcmGetMinMaxPos);

/* ---- bring-up and shutdown ---- */

/* ISRCB ids of the frame events (VIF line count 0) of a pad's channels, by bus */
static const u8 frame_ids_mipi[SNR_PADS] = { 0x18, 0x20, 0x1c, 0x24 };

/* One registration per channel: a restart of a running pad keeps the ones it has. */
static void hook_frames(u32 pad, u32 bus)
{
	struct snr_pad_state *p = &snr_pad[pad];
	u32 i, n = 0, first = 0;

	if (bus == 1) {
		first = frame_ids_mipi[pad];
		n = 4;
	} else if (bus == 0 && pad < 2) {
		first = pad ? 0x20 : 0x18;
		n = 1;
	}
	for (i = 0; i < n; i++) {
		if (!p->frame_cb[i])
			p->frame_cb[i] = ISRCB_RegisterCallback(first + i, snr_frame_event,
				(void *)(unsigned long)(first + i - MHAL_IRQ_VIF_CH0_FRAME_END));
	}
}

/* One sensor's bring-up holds the pad's lock; between two plane sensors a caller may come in. */
static int start_sensor(u32 pad, struct snr_sensor *s)
{
	int rc = 0;

	mutex_lock(&snr_pad[pad].lock);
	if (s->power_on)
		s->power_on(s, pad);
	if (s->init && s->init(s) < 0) {
		snr_err("pad %u: sensor init failed\n", pad);
		rc = -1;
	} else if (s->post_init) {
		s->post_init(s, pad);
	}
	mutex_unlock(&snr_pad[pad].lock);
	return rc;
}

int DrvSensorInit(u32 pad)
{
	struct snr_pad_state *p;
	struct snr_sensor *s;
	u32 i;

	if (!snr_pad_ok(pad))
		return -1;
	p = &snr_pad[pad];
	s = snr_info_sensor(pad);
	if (!s)
		return -1;
	hook_frames(pad, snr_known_bus(s));
	for_each_target(s, p, i)
		if (start_sensor(pad, s))
			return -1;
	if (p->vcm) {
		if (p->vcm->power_on)
			p->vcm->power_on(p->vcm, pad);
		if (p->vcm->init)
			p->vcm->init(p->vcm);
	}
	/* the bus as the started sensor gives it now: the watch is for parallel and MIPI */
	if (snr_known_bus(snr_info_sensor(pad)) < 2)
		snr_monitor(pad, true);
	return 0;
}
EXPORT_SYMBOL(DrvSensorInit);

int DrvSensorDeInit(u32 pad)
{
	struct snr_pad_state *p;
	struct snr_sensor *s;
	u32 i;

	if (!snr_pad_ok(pad))
		return -1;
	p = &snr_pad[pad];
	snr_monitor(pad, false);
	for_each_target(s, p, i)
		if (s->power_off)
			s->power_off(s, pad);
	for (i = 0; i < ARRAY_SIZE(p->frame_cb); i++) {
		if (p->frame_cb[i])
			ISRCB_UnRegisterCallback(p->frame_cb[i]);
		p->frame_cb[i] = NULL;
	}
	return 0;
}
EXPORT_SYMBOL(DrvSensorDeInit);
