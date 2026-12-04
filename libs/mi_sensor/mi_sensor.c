/* SPDX-License-Identifier: MIT-0 */
/*
 * libmi_sensor: user-space MI sensor library over /dev/mi_sensor, a drop-in for libmi_sensor.so
 * on SigmaStar SSC8836 / Mercury6.
 *
 * Each exported function packs its arguments into the /dev/mi_sensor ioctl payload and calls the
 * kernel through the 16-byte MI wrapper (mi_dev.h). Specification: docs/firmware/components/mi-capture.md
 * §2.2, §2.7 and mi-user-abi.md §2–§4, §10.
 *
 * ABI details kept for existing callers:
 * - Get* calls copy outputs back to the caller only when the ioctl returns 0.
 * - SetAnadecSrcAttr uses _IOWR (0xc01c6907) as the ABI command word.
 * - InitDev opens /dev/mi_sensor and returns bare 0x1f on failure (0 on success); DeInitDev closes
 *   the descriptor unconditionally and returns close()'s result (0 or -1).
 * - Failed ioctls and open/close errors print to stdout (mi_dev.h).
 *
 * Where ours differs:
 * - A call given a NULL pointer it must write or read answers MI_ERR_SNR_NULL_PTR before anything is sent.
 * - Every Get* call sends the kernel a zeroed payload past its ids, as GetCurRes does: the caller's buffer is
 *   not read.
 * - A closed descriptor's slot leaves the descriptor table whatever the order of the closes (mi_dev.h).
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>

#include "mi_dev.h"

#define PUB __attribute__((visibility("default")))

#define SNR_NULL_PTR ((int32_t)0xA01B2006) /* MI_ERR_SNR_NULL_PTR */

#define SNR_W(nr, sz)  _IOC(_IOC_WRITE, 'i', (nr), (sz))
#define SNR_WR(nr, sz) _IOC(_IOC_READ | _IOC_WRITE, 'i', (nr), (sz))

/* /dev/mi_sensor ioctl numbers (type 'i'). */
enum {
	SNR_NR_ENABLE           = 0x00,
	SNR_NR_DISABLE          = 0x01,
	SNR_NR_GET_PAD_INFO     = 0x02,
	SNR_NR_GET_PLANE_INFO   = 0x03,
	SNR_NR_GET_FPS          = 0x04,
	SNR_NR_SET_FPS          = 0x05,
	SNR_NR_GET_ANADEC_ATTR  = 0x06,
	SNR_NR_SET_ANADEC_ATTR  = 0x07,
	SNR_NR_QUERY_RES_COUNT  = 0x08,
	SNR_NR_GET_RES          = 0x09,
	SNR_NR_GET_CUR_RES      = 0x0a,
	SNR_NR_SET_RES          = 0x0b,
	SNR_NR_SET_ORIEN        = 0x0c,
	SNR_NR_GET_ORIEN        = 0x0d,
	SNR_NR_SET_PLANE_MODE   = 0x0e,
	SNR_NR_GET_PLANE_MODE   = 0x0f,
	SNR_NR_CUST_FUNCTION    = 0x10,
};

/* Byte sizes of caller structs carried in ioctl payloads. */
enum {
	SNR_SZ_PAD_INFO   = 0x34, /* MI_SNR_PADInfo_t */
	SNR_SZ_PLANE_INFO = 0x48, /* MI_SNR_PlaneInfo_t */
	SNR_SZ_ANADEC     = 0x14, /* MI_SNR_Anadec_SrcAttr_t */
	SNR_SZ_RES        = 0x34, /* MI_SNR_Res_t */
};

/* Wire payloads for /dev/mi_sensor ioctls. */
struct snr_pad_info_msg {
	uint32_t pad;
	uint8_t info[SNR_SZ_PAD_INFO];
};

struct snr_plane_info_msg {
	uint32_t pad;
	uint32_t plane;
	uint8_t info[SNR_SZ_PLANE_INFO];
};

struct snr_anadec_msg {
	uint32_t pad;
	uint32_t plane;
	uint8_t attr[SNR_SZ_ANADEC];
};

struct snr_res_msg {
	uint32_t pad;
	uint8_t idx;
	uint8_t zero[3];
	uint8_t res[SNR_SZ_RES];
};

struct snr_u8_msg {
	uint32_t pad;
	uint8_t val;
	uint8_t zero[3];
};

struct snr_orien_msg {
	uint32_t pad;
	uint8_t mirror;
	uint8_t flip;
	uint8_t zero[2];
};

struct snr_cust_msg {
	uint32_t pad;
	uint32_t cmd_id;
	uint32_t data_size;
	uint32_t data_ptr;
	uint32_t dir;
};

_Static_assert(sizeof(struct snr_pad_info_msg) == 0x38, "snr_pad_info_msg size");
_Static_assert(offsetof(struct snr_pad_info_msg, info) == 0x04, "snr_pad_info_msg info offset");
_Static_assert(sizeof(struct snr_plane_info_msg) == 0x50, "snr_plane_info_msg size");
_Static_assert(offsetof(struct snr_plane_info_msg, info) == 0x08, "snr_plane_info_msg info offset");
_Static_assert(sizeof(struct snr_anadec_msg) == 0x1c, "snr_anadec_msg size");
_Static_assert(offsetof(struct snr_anadec_msg, attr) == 0x08, "snr_anadec_msg attr offset");
_Static_assert(sizeof(struct snr_res_msg) == 0x3c, "snr_res_msg size");
_Static_assert(offsetof(struct snr_res_msg, idx) == 0x04, "snr_res_msg idx offset");
_Static_assert(offsetof(struct snr_res_msg, res) == 0x08, "snr_res_msg res offset");
_Static_assert(sizeof(struct snr_u8_msg) == 0x08, "snr_u8_msg size");
_Static_assert(sizeof(struct snr_orien_msg) == 0x08, "snr_orien_msg size");
_Static_assert(sizeof(struct snr_cust_msg) == 0x14, "snr_cust_msg size");

PUB __attribute__((weak)) const char sstar_mi_so_version_string[] =
	"OpenMicroCam libmi_sensor";

static struct mi_dev snr_dev = MI_DEV("sensor");

/* ---- Internal dispatch helpers ---- */

static int32_t send_u32(const char *fn, unsigned nr, uint32_t pad)
{
	return mi_dev_call(&snr_dev, fn, SNR_W(nr, sizeof(pad)), &pad);
}

static int32_t send_u8(const char *fn, unsigned nr, uint32_t pad, uint8_t val)
{
	struct snr_u8_msg msg = { .pad = pad, .val = val };

	return mi_dev_call(&snr_dev, fn, SNR_W(nr, sizeof(msg)), &msg);
}

static int32_t query_u32(const char *fn, unsigned nr, uint32_t pad, uint32_t *out)
{
	uint32_t msg[2] = { pad, 0 };
	int32_t rc;

	if (!out)
		return SNR_NULL_PTR;
	rc = mi_dev_call(&snr_dev, fn, SNR_WR(nr, sizeof(msg)), msg);
	if (rc == 0)
		*out = msg[1];
	return rc;
}

/* ---- Enable / disable and device descriptor ---- */

PUB int32_t MI_SNR_Enable(uint32_t pad)
{
	return send_u32(__func__, SNR_NR_ENABLE, pad);
}

PUB int32_t MI_SNR_Disable(uint32_t pad)
{
	return send_u32(__func__, SNR_NR_DISABLE, pad);
}

PUB int32_t MI_SNR_InitDev(void)
{
	return mi_dev_fd(&snr_dev) < 0 ? 0x1f : 0;
}

PUB int32_t MI_SNR_DeInitDev(void)
{
	return mi_dev_close(&snr_dev);
}

/* ---- Pad, plane and analog-decoder attributes ---- */

PUB int32_t MI_SNR_GetPadInfo(uint32_t pad, void *info)
{
	struct snr_pad_info_msg msg = { .pad = pad };
	int32_t rc;

	if (!info)
		return SNR_NULL_PTR;
	rc = mi_dev_call(&snr_dev, __func__, SNR_WR(SNR_NR_GET_PAD_INFO, sizeof(msg)), &msg);
	if (rc == 0)
		memcpy(info, msg.info, sizeof(msg.info));
	return rc;
}

PUB int32_t MI_SNR_GetPlaneInfo(uint32_t pad, uint32_t plane, void *info)
{
	struct snr_plane_info_msg msg = { .pad = pad, .plane = plane };
	int32_t rc;

	if (!info)
		return SNR_NULL_PTR;
	rc = mi_dev_call(&snr_dev, __func__, SNR_WR(SNR_NR_GET_PLANE_INFO, sizeof(msg)), &msg);
	if (rc == 0)
		memcpy(info, msg.info, sizeof(msg.info));
	return rc;
}

PUB int32_t MI_SNR_GetAnadecSrcAttr(uint32_t pad, uint32_t plane, void *attr)
{
	struct snr_anadec_msg msg = { .pad = pad, .plane = plane };
	int32_t rc;

	if (!attr)
		return SNR_NULL_PTR;
	rc = mi_dev_call(&snr_dev, __func__, SNR_WR(SNR_NR_GET_ANADEC_ATTR, sizeof(msg)), &msg);
	if (rc == 0)
		memcpy(attr, msg.attr, sizeof(msg.attr));
	return rc;
}

PUB int32_t MI_SNR_SetAnadecSrcAttr(uint32_t pad, uint32_t plane, const void *attr)
{
	struct snr_anadec_msg msg = { .pad = pad, .plane = plane };

	if (!attr)
		return SNR_NULL_PTR;
	memcpy(msg.attr, attr, sizeof(msg.attr));
	return mi_dev_call(&snr_dev, __func__, SNR_WR(SNR_NR_SET_ANADEC_ATTR, sizeof(msg)), &msg);
}

/* ---- Frame rate and resolutions ---- */

PUB int32_t MI_SNR_GetFps(uint32_t pad, uint32_t *fps)
{
	return query_u32(__func__, SNR_NR_GET_FPS, pad, fps);
}

PUB int32_t MI_SNR_SetFps(uint32_t pad, uint32_t fps)
{
	uint32_t msg[2] = { pad, fps };

	return mi_dev_call(&snr_dev, __func__, SNR_W(SNR_NR_SET_FPS, sizeof(msg)), msg);
}

PUB int32_t MI_SNR_QueryResCount(uint32_t pad, uint32_t *count)
{
	return query_u32(__func__, SNR_NR_QUERY_RES_COUNT, pad, count);
}

PUB int32_t MI_SNR_GetRes(uint32_t pad, uint8_t idx, void *res)
{
	struct snr_res_msg msg = { .pad = pad, .idx = idx };
	int32_t rc;

	if (!res)
		return SNR_NULL_PTR;
	rc = mi_dev_call(&snr_dev, __func__, SNR_WR(SNR_NR_GET_RES, sizeof(msg)), &msg);
	if (rc == 0)
		memcpy(res, msg.res, sizeof(msg.res));
	return rc;
}

PUB int32_t MI_SNR_GetCurRes(uint32_t pad, uint8_t *idx, void *res)
{
	struct snr_res_msg msg = { .pad = pad };
	int32_t rc;

	if (!idx || !res)
		return SNR_NULL_PTR;
	rc = mi_dev_call(&snr_dev, __func__, SNR_WR(SNR_NR_GET_CUR_RES, sizeof(msg)), &msg);
	if (rc == 0) {
		memcpy(res, msg.res, sizeof(msg.res));
		*idx = msg.idx;
	}
	return rc;
}

PUB int32_t MI_SNR_SetRes(uint32_t pad, uint8_t idx)
{
	return send_u8(__func__, SNR_NR_SET_RES, pad, idx);
}

/* ---- Orientation, HDR plane mode and custom driver calls ---- */

PUB int32_t MI_SNR_SetOrien(uint32_t pad, uint8_t mirror, uint8_t flip)
{
	struct snr_orien_msg msg = { .pad = pad, .mirror = mirror, .flip = flip };

	return mi_dev_call(&snr_dev, __func__, SNR_W(SNR_NR_SET_ORIEN, sizeof(msg)), &msg);
}

PUB int32_t MI_SNR_GetOrien(uint32_t pad, uint8_t *mirror, uint8_t *flip)
{
	struct snr_orien_msg msg = { .pad = pad };
	int32_t rc;

	if (!mirror || !flip)
		return SNR_NULL_PTR;
	rc = mi_dev_call(&snr_dev, __func__, SNR_WR(SNR_NR_GET_ORIEN, sizeof(msg)), &msg);
	if (rc == 0) {
		*mirror = msg.mirror;
		*flip = msg.flip;
	}
	return rc;
}

PUB int32_t MI_SNR_SetPlaneMode(uint32_t pad, uint8_t enable)
{
	return send_u8(__func__, SNR_NR_SET_PLANE_MODE, pad, enable);
}

PUB int32_t MI_SNR_GetPlaneMode(uint32_t pad, uint8_t *enable)
{
	struct snr_u8_msg msg = { .pad = pad };
	int32_t rc;

	if (!enable)
		return SNR_NULL_PTR;
	rc = mi_dev_call(&snr_dev, __func__, SNR_WR(SNR_NR_GET_PLANE_MODE, sizeof(msg)), &msg);
	if (rc == 0)
		*enable = msg.val;
	return rc;
}

PUB int32_t MI_SNR_CustFunction(uint32_t pad, uint32_t cmd_id, uint32_t data_size, void *data, uint32_t dir)
{
	struct snr_cust_msg msg = {
		.pad = pad,
		.cmd_id = cmd_id,
		.data_size = data_size,
		.data_ptr = (uint32_t)(uintptr_t)data,
		.dir = dir,
	};

	return mi_dev_call(&snr_dev, __func__, SNR_WR(SNR_NR_CUST_FUNCTION, sizeof(msg)), &msg);
}
