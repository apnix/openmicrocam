/* SPDX-License-Identifier: MIT-0 */
/*
 * libmi_mipitx: user-space MI MIPI CSI-2 transmitter library over /dev/mi_mipitx
 * for SigmaStar SSC8836 / Mercury6.
 *
 * Each exported function marshals its arguments into the /dev/mi_mipitx ioctl payload and calls
 * the kernel through the 16-byte MI wrapper (mi_dev.h). Specification:
 * docs/firmware/components/panel-mipitx.md §5 and mi-user-abi.md §2–§4.
 *
 * ABI details preserved for binary-compatible callers:
 * - No NULL-pointer checks in user space.
 * - MI_MipiTx_GetChannelAttr and MI_MipiTx_GetTimingConfig copy the answer to the caller only when the
 *   call succeeded; on a failure the caller's struct stays as it was.
 * - MI_MipiTx_InitDev opens the device and returns 0 or 0x1F; MI_MipiTx_DeInitDev closes it.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>

#include "mi_dev.h"

#define PUB __attribute__((visibility("default")))

#define MTX_W(nr, sz)  _IOC(_IOC_WRITE, 'i', (nr), (sz))
#define MTX_WR(nr, sz) _IOC(_IOC_READ | _IOC_WRITE, 'i', (nr), (sz))

enum {
	MTX_NR_CREATE_CHN   = 0x00,
	MTX_NR_DESTROY_CHN  = 0x01,
	MTX_NR_GET_ATTR     = 0x02,
	MTX_NR_START_CHN    = 0x03,
	MTX_NR_STOP_CHN     = 0x04,
	MTX_NR_GET_TIMING   = 0x05,
	MTX_NR_SET_TIMING   = 0x06,
};

enum {
	MTX_SZ_ATTR   = 0x1c,
	MTX_SZ_TIMING = 0x09,
};

struct mtx_attr_msg {
	uint32_t chn;
	uint8_t attr[MTX_SZ_ATTR];
};

struct mtx_timing_msg {
	uint32_t chn;
	uint8_t cfg[MTX_SZ_TIMING];
	uint8_t pad[3];
};

_Static_assert(sizeof(struct mtx_attr_msg) == 0x20, "mtx_attr_msg size");
_Static_assert(sizeof(struct mtx_timing_msg) == 0x10, "mtx_timing_msg size");

PUB __attribute__((weak)) const char sstar_mi_so_version_string[] =
	"OpenMicroCam libmi_mipitx";

static struct mi_dev mtx_dev = MI_DEV("mipitx");

static int32_t send_chn(const char *fn, unsigned nr, uint32_t chn)
{
	uint32_t msg = chn;

	return mi_dev_call(&mtx_dev, fn, MTX_W(nr, sizeof(msg)), &msg);
}

/* ---- Device lifecycle ---- */

PUB int32_t MI_MipiTx_InitDev(void)
{
	return mi_dev_fd(&mtx_dev) < 0 ? 0x1f : 0;
}

PUB int32_t MI_MipiTx_DeInitDev(void)
{
	return mi_dev_close(&mtx_dev);
}

/* ---- Channel control ---- */

PUB int32_t MI_MipiTx_CreateChannel(uint32_t chn, const void *attr)
{
	struct mtx_attr_msg msg = { .chn = chn };

	memcpy(msg.attr, attr, sizeof(msg.attr));
	return mi_dev_call(&mtx_dev, __func__, MTX_W(MTX_NR_CREATE_CHN, sizeof(msg)), &msg);
}

PUB int32_t MI_MipiTx_DestroyChannel(uint32_t chn)
{
	return send_chn(__func__, MTX_NR_DESTROY_CHN, chn);
}

PUB int32_t MI_MipiTx_GetChannelAttr(uint32_t chn, void *attr)
{
	struct mtx_attr_msg msg = { .chn = chn };
	int32_t rc = mi_dev_call(&mtx_dev, __func__, MTX_WR(MTX_NR_GET_ATTR, sizeof(msg)), &msg);

	if (rc == 0)
		memcpy(attr, msg.attr, sizeof(msg.attr));
	return rc;
}

PUB int32_t MI_MipiTx_StartChannel(uint32_t chn)
{
	return send_chn(__func__, MTX_NR_START_CHN, chn);
}

PUB int32_t MI_MipiTx_StopChannel(uint32_t chn)
{
	return send_chn(__func__, MTX_NR_STOP_CHN, chn);
}

/* ---- D-PHY timing ---- */

PUB int32_t MI_MipiTx_SetTimingConfig(uint32_t chn, const void *cfg)
{
	struct mtx_timing_msg msg = { .chn = chn };

	memcpy(msg.cfg, cfg, sizeof(msg.cfg));
	return mi_dev_call(&mtx_dev, __func__, MTX_W(MTX_NR_SET_TIMING, sizeof(msg)), &msg);
}

PUB int32_t MI_MipiTx_GetTimingConfig(uint32_t chn, void *cfg)
{
	struct mtx_timing_msg msg = { .chn = chn };
	int32_t rc = mi_dev_call(&mtx_dev, __func__, MTX_WR(MTX_NR_GET_TIMING, sizeof(msg)), &msg);

	if (rc == 0)
		memcpy(cfg, msg.cfg, sizeof(msg.cfg));
	return rc;
}
