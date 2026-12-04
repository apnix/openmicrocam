/* SPDX-License-Identifier: MIT-0 */
/*
 * libmi_scl: user-space MI scaler library over /dev/mi_scl, a drop-in for the vendor's libmi_scl.so
 * on SigmaStar SSC8836 / Mercury6.
 *
 * Each exported function packs its arguments into the /dev/mi_scl ioctl payload and calls the kernel
 * through the 16-byte MI wrapper (mi_dev.h). Specification: docs/firmware/components/mi-capture.md §6.3, §6.13
 * and mi-user-abi.md §2–§4.
 *
 * Where ours differs from the vendor's:
 * - A NULL pointer argument is answered MI_ERR_SCL_NULL_PTR.
 * - The Get* calls copy the answer to the caller only when the kernel answered 0.
 * - CreateDevice / DestroyDev keep a process-local count of devices, under a lock, reset in a forked child;
 *   DestroyDevice answers the kernel's answer and closes /dev/mi_scl only when a positive count comes down to 0.
 */
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>

#include "mi_dev.h"

#define PUB __attribute__((visibility("default")))

#define SCL_W(nr, sz)  _IOC(_IOC_WRITE, 'i', (nr), (sz))
#define SCL_WR(nr, sz) _IOC(_IOC_READ | _IOC_WRITE, 'i', (nr), (sz))

/* /dev/mi_scl ioctl numbers (type 'i'). */
enum {
	SCL_NR_CREATE_DEV     = 0x00,
	SCL_NR_DESTROY_DEV    = 0x01,
	SCL_NR_CREATE_CHN     = 0x02,
	SCL_NR_DESTROY_CHN    = 0x03,
	SCL_NR_SET_IN_CROP    = 0x04,
	SCL_NR_GET_IN_CROP    = 0x05,
	SCL_NR_SET_CHN_PARAM  = 0x06,
	SCL_NR_GET_CHN_PARAM  = 0x07,
	SCL_NR_START_CHN      = 0x08,
	SCL_NR_STOP_CHN       = 0x09,
	SCL_NR_SET_OUT_PARAM  = 0x0a,
	SCL_NR_GET_OUT_PARAM  = 0x0b,
	SCL_NR_ENABLE_PORT    = 0x0c,
	SCL_NR_DISABLE_PORT   = 0x0d,
	SCL_NR_STRETCH_BUF    = 0x0e,
};

/* Byte sizes of caller structs carried in ioctl payloads. */
enum {
	SCL_SZ_RECT        = 0x08, /* MI_SYS_WindowRect_t */
	SCL_SZ_OUT_PARAM   = 0x18, /* MI_SCL_OutPortParam_t */
	SCL_SZ_DIRECT_BUF  = 0x30, /* MI_SCL_DirectBuf_t */
};

/* Wire payloads for variable-layout ioctls. */
struct scl_crop_msg {
	uint32_t dev;
	uint32_t chn;
	uint8_t rect[SCL_SZ_RECT];
};

struct scl_port_msg {
	uint32_t dev;
	uint32_t chn;
	uint32_t port;
	uint8_t param[SCL_SZ_OUT_PARAM];
};

struct scl_stretch_msg {
	uint8_t src[SCL_SZ_DIRECT_BUF];
	uint8_t crop[SCL_SZ_RECT];
	uint8_t dst[SCL_SZ_DIRECT_BUF];
	uint32_t filter;
	uint32_t reserved;
};

_Static_assert(sizeof(struct scl_crop_msg) == 0x10, "scl_crop_msg size");
_Static_assert(offsetof(struct scl_crop_msg, rect) == 0x08, "scl_crop_msg rect offset");
_Static_assert(sizeof(struct scl_port_msg) == 0x24, "scl_port_msg size");
_Static_assert(offsetof(struct scl_port_msg, param) == 0x0c, "scl_port_msg param offset");
_Static_assert(sizeof(struct scl_stretch_msg) == 0x70, "scl_stretch_msg size");
_Static_assert(offsetof(struct scl_stretch_msg, crop) == 0x30, "scl_stretch_msg crop offset");
_Static_assert(offsetof(struct scl_stretch_msg, dst) == 0x38, "scl_stretch_msg dst offset");
_Static_assert(offsetof(struct scl_stretch_msg, filter) == 0x68, "scl_stretch_msg filter offset");
_Static_assert(offsetof(struct scl_stretch_msg, reserved) == 0x6c, "scl_stretch_msg reserved offset");

PUB __attribute__((weak)) const char sstar_mi_so_version_string[] =
	"OpenMicroCam libmi_scl";

#define SCL_ERR_NULL_PTR ((int32_t)0xA0222006u)

static struct mi_dev scl_dev = MI_DEV("scl");
static pthread_mutex_t scl_dev_lock = PTHREAD_MUTEX_INITIALIZER;
static uint16_t scl_dev_count;  /* CreateDevice's successes less DestroyDevice's of this process */

/* The lock is held across fork() so that the child does not meet it taken; the child has no devices of its own. */
static void count_lock(void) { pthread_mutex_lock(&scl_dev_lock); }
static void count_unlock(void) { pthread_mutex_unlock(&scl_dev_lock); }
static void count_reset(void)
{
	scl_dev_count = 0;
	pthread_mutex_unlock(&scl_dev_lock);
}

__attribute__((constructor)) static void count_atfork(void)
{
	pthread_atfork(count_lock, count_unlock, count_reset);
}

/* ---- Internal dispatch helpers ---- */

static int32_t send_words2(const char *fn, unsigned nr, uint32_t a, uint32_t b)
{
	uint32_t msg[2] = { a, b };

	return mi_dev_call(&scl_dev, fn, SCL_W(nr, sizeof(msg)), msg);
}

static int32_t send_words3(const char *fn, unsigned nr, uint32_t a, uint32_t b, uint32_t c)
{
	uint32_t msg[3] = { a, b, c };

	return mi_dev_call(&scl_dev, fn, SCL_W(nr, sizeof(msg)), msg);
}

static uint32_t load_u32(const void *p)
{
	uint32_t v;

	memcpy(&v, p, sizeof(v));
	return v;
}

/* ---- Device lifecycle ---- */

PUB int32_t MI_SCL_CreateDevice(uint32_t dev, const void *attr)
{
	if (!attr)
		return SCL_ERR_NULL_PTR;

	int32_t rc = send_words2(__func__, SCL_NR_CREATE_DEV, dev, load_u32(attr));

	if (rc == 0) {
		pthread_mutex_lock(&scl_dev_lock);
		scl_dev_count++;
		pthread_mutex_unlock(&scl_dev_lock);
	}
	return rc;
}

PUB int32_t MI_SCL_DestroyDevice(uint32_t dev)
{
	uint32_t msg = dev;
	int32_t rc = mi_dev_call(&scl_dev, __func__, SCL_W(SCL_NR_DESTROY_DEV, sizeof(msg)), &msg);

	if (rc == 0) {
		pthread_mutex_lock(&scl_dev_lock);
		if (scl_dev_count > 0 && --scl_dev_count == 0)
			mi_dev_close(&scl_dev);
		pthread_mutex_unlock(&scl_dev_lock);
	}
	return rc;
}

/* ---- Channels ---- */

PUB int32_t MI_SCL_CreateChannel(uint32_t dev, uint32_t chn, const void *attr)
{
	if (!attr)
		return SCL_ERR_NULL_PTR;
	return send_words3(__func__, SCL_NR_CREATE_CHN, dev, chn, load_u32(attr));
}

PUB int32_t MI_SCL_DestroyChannel(uint32_t dev, uint32_t chn)
{
	return send_words2(__func__, SCL_NR_DESTROY_CHN, dev, chn);
}

PUB int32_t MI_SCL_SetInputPortCrop(uint32_t dev, uint32_t chn, const void *rect)
{
	struct scl_crop_msg msg = { .dev = dev, .chn = chn };

	if (!rect)
		return SCL_ERR_NULL_PTR;
	memcpy(msg.rect, rect, sizeof(msg.rect));
	return mi_dev_call(&scl_dev, __func__, SCL_W(SCL_NR_SET_IN_CROP, sizeof(msg)), &msg);
}

PUB int32_t MI_SCL_GetInputPortCrop(uint32_t dev, uint32_t chn, void *rect)
{
	struct scl_crop_msg msg = { .dev = dev, .chn = chn };
	int32_t rc;

	if (!rect)
		return SCL_ERR_NULL_PTR;
	rc = mi_dev_call(&scl_dev, __func__, SCL_WR(SCL_NR_GET_IN_CROP, sizeof(msg)), &msg);
	if (rc == 0)
		memcpy(rect, msg.rect, sizeof(msg.rect));
	return rc;
}

PUB int32_t MI_SCL_SetChnParam(uint32_t dev, uint32_t chn, const void *param)
{
	if (!param)
		return SCL_ERR_NULL_PTR;
	return send_words3(__func__, SCL_NR_SET_CHN_PARAM, dev, chn, load_u32(param));
}

PUB int32_t MI_SCL_GetChnParam(uint32_t dev, uint32_t chn, void *param)
{
	uint32_t msg[3] = { dev, chn, 0 };
	int32_t rc;

	if (!param)
		return SCL_ERR_NULL_PTR;
	rc = mi_dev_call(&scl_dev, __func__, SCL_WR(SCL_NR_GET_CHN_PARAM, sizeof(msg)), msg);
	if (rc == 0)
		memcpy(param, &msg[2], sizeof(msg[2]));
	return rc;
}

PUB int32_t MI_SCL_StartChannel(uint32_t dev, uint32_t chn)
{
	return send_words2(__func__, SCL_NR_START_CHN, dev, chn);
}

PUB int32_t MI_SCL_StopChannel(uint32_t dev, uint32_t chn)
{
	return send_words2(__func__, SCL_NR_STOP_CHN, dev, chn);
}

/* ---- Output ports ---- */

PUB int32_t MI_SCL_SetOutputPortParam(uint32_t dev, uint32_t chn, uint32_t port, const void *param)
{
	struct scl_port_msg msg = { .dev = dev, .chn = chn, .port = port };

	if (!param)
		return SCL_ERR_NULL_PTR;
	memcpy(msg.param, param, sizeof(msg.param));
	return mi_dev_call(&scl_dev, __func__, SCL_W(SCL_NR_SET_OUT_PARAM, sizeof(msg)), &msg);
}

PUB int32_t MI_SCL_GetOutputPortParam(uint32_t dev, uint32_t chn, uint32_t port, void *param)
{
	struct scl_port_msg msg = { .dev = dev, .chn = chn, .port = port };
	int32_t rc;

	if (!param)
		return SCL_ERR_NULL_PTR;
	rc = mi_dev_call(&scl_dev, __func__, SCL_WR(SCL_NR_GET_OUT_PARAM, sizeof(msg)), &msg);
	if (rc == 0)
		memcpy(param, msg.param, sizeof(msg.param));
	return rc;
}

PUB int32_t MI_SCL_EnableOutputPort(uint32_t dev, uint32_t chn, uint32_t port)
{
	return send_words3(__func__, SCL_NR_ENABLE_PORT, dev, chn, port);
}

PUB int32_t MI_SCL_DisableOutputPort(uint32_t dev, uint32_t chn, uint32_t port)
{
	return send_words3(__func__, SCL_NR_DISABLE_PORT, dev, chn, port);
}

/* ---- Direct memory-to-memory scale ---- */

PUB int32_t MI_SCL_StretchBuf(const void *src, const void *crop, const void *dst, uint32_t filter)
{
	struct scl_stretch_msg msg = { .filter = filter, .reserved = 0 };

	if (!src || !crop || !dst)
		return SCL_ERR_NULL_PTR;
	memcpy(msg.src, src, sizeof(msg.src));
	memcpy(msg.crop, crop, sizeof(msg.crop));
	memcpy(msg.dst, dst, sizeof(msg.dst));
	return mi_dev_call(&scl_dev, __func__, SCL_W(SCL_NR_STRETCH_BUF, sizeof(msg)), &msg);
}
