/* SPDX-License-Identifier: MIT-0 */
/*
 * libmi_panel: user-space MI display-panel library over /dev/mi_panel for SigmaStar SSC8836 / Mercury6.
 *
 * Each exported function marshals its arguments into the /dev/mi_panel ioctl payload and sends it
 * through the 16-byte MI wrapper (mi_dev.h), except DeInit and DeInitDev which pass a NULL ioctl
 * argument. Specification: docs/firmware/components/panel-mipitx.md §2 and mi-user-abi.md §2–§4.
 *
 * ABI quirks preserved for binary-compatible callers:
 * - No NULL-pointer checks in user space.
 * - MI_PANEL_InitDev opens the device first (returning 0x1F on failure) and passes the caller's
 *   pointer straight as the 4-byte payload address for ioctl 0x00.
 * - MI_PANEL_DeInitDev sends DeInit (ignoring its status) and returns the device close result.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <sys/ioctl.h>

#include "mi_dev.h"

#define PUB __attribute__((visibility("default")))

#define PNL_NONE(nr)   _IO('i', (nr))
#define PNL_W(nr, sz)  _IOC(_IOC_WRITE, 'i', (nr), (sz))
#define PNL_WR(nr, sz) _IOC(_IOC_READ | _IOC_WRITE, 'i', (nr), (sz))

enum {
	PNL_NR_INIT           = 0x00,
	PNL_NR_DEINIT         = 0x01,
	PNL_NR_GET_TOTAL_NUM  = 0x02,
	PNL_NR_SET_POWER      = 0x03,
	PNL_NR_GET_POWER      = 0x04,
	PNL_NR_SET_BL         = 0x05,
	PNL_NR_GET_BL         = 0x06,
	PNL_NR_SET_BL_LEVEL   = 0x07,
	PNL_NR_GET_BL_LEVEL   = 0x08,
	PNL_NR_SET_SSC        = 0x09,
	PNL_NR_SET_MIPI_DSI   = 0x0a,
	PNL_NR_SET_TIMING     = 0x0b,
	PNL_NR_SET_DRV_CUR    = 0x0c,
	PNL_NR_SET_PATTERN    = 0x0d,
	PNL_NR_SET_PARAM      = 0x0e,
	PNL_NR_GET_PARAM      = 0x12,
};

enum {
	PNL_SZ_BL       = 0x06,
	PNL_SZ_SSC      = 0x06,
	PNL_SZ_PATTERN  = 0x08,
	PNL_SZ_TIMING   = 0x1a,
	PNL_SZ_MIPI_DSI = 0x4c,
	PNL_SZ_PARAM    = 0x90,
};

struct pnl_u8_msg {
	uint32_t intf;
	uint8_t val;
	uint8_t pad[3];
};

struct pnl_u32_msg {
	uint32_t intf;
	uint32_t val;
};

struct pnl_u16_msg {
	uint32_t intf;
	uint16_t val;
	uint16_t pad;
};

struct pnl_cfg6_msg {
	uint32_t intf;
	uint8_t cfg[6];
	uint16_t pad;
};

struct pnl_cfg8_msg {
	uint32_t intf;
	uint8_t cfg[8];
};

struct pnl_timing_msg {
	uint32_t intf;
	uint8_t cfg[PNL_SZ_TIMING];
	uint16_t pad;
};

struct pnl_dsi_msg {
	uint32_t intf;
	uint8_t cfg[PNL_SZ_MIPI_DSI];
};

struct pnl_param_msg {
	uint32_t intf;
	uint8_t cfg[PNL_SZ_PARAM];
};

_Static_assert(sizeof(struct pnl_u8_msg) == 0x08, "pnl_u8_msg size");
_Static_assert(sizeof(struct pnl_u32_msg) == 0x08, "pnl_u32_msg size");
_Static_assert(sizeof(struct pnl_u16_msg) == 0x08, "pnl_u16_msg size");
_Static_assert(sizeof(struct pnl_cfg6_msg) == 0x0c, "pnl_cfg6_msg size");
_Static_assert(sizeof(struct pnl_cfg8_msg) == 0x0c, "pnl_cfg8_msg size");
_Static_assert(sizeof(struct pnl_timing_msg) == 0x20, "pnl_timing_msg size");
_Static_assert(sizeof(struct pnl_dsi_msg) == 0x50, "pnl_dsi_msg size");
_Static_assert(sizeof(struct pnl_param_msg) == 0x94, "pnl_param_msg size");

PUB __attribute__((weak)) const char sstar_mi_so_version_string[] =
	"OpenMicroCam libmi_panel";

static struct mi_dev pnl_dev = MI_DEV("panel");

static int32_t send_deinit_bare(const char *fn)
{
	int32_t rc = ioctl(mi_dev_fd(&pnl_dev), PNL_NONE(PNL_NR_DEINIT), 0);

	if (rc == -1)
		printf("[%s] ioctl 0x%08lx: %s\n", fn, (unsigned long)PNL_NONE(PNL_NR_DEINIT), strerror(errno));
	return rc;
}

/* ---- Lifecycle ---- */

PUB int32_t MI_PANEL_Init(uint32_t intf)
{
	uint32_t msg = intf;

	return mi_dev_call(&pnl_dev, __func__, PNL_W(PNL_NR_INIT, sizeof(msg)), &msg);
}

PUB int32_t MI_PANEL_DeInit(void)
{
	return send_deinit_bare(__func__);
}

PUB int32_t MI_PANEL_InitDev(void *init_param)
{
	if (mi_dev_fd(&pnl_dev) < 0)
		return 0x1f;
	return mi_dev_call(&pnl_dev, __func__, PNL_W(PNL_NR_INIT, sizeof(uint32_t)), init_param);
}

PUB int32_t MI_PANEL_DeInitDev(void)
{
	(void)send_deinit_bare(__func__);
	return mi_dev_close(&pnl_dev);
}

/* ---- Query and power / backlight ---- */

PUB int32_t MI_PANEL_GetTotalNum(uint32_t *total)
{
	uint32_t val = 0;
	int32_t rc = mi_dev_call(&pnl_dev, __func__, PNL_WR(PNL_NR_GET_TOTAL_NUM, sizeof(val)), &val);

	if (rc == 0)
		*total = val;
	return rc;
}

PUB int32_t MI_PANEL_SetPowerOn(uint32_t intf, const uint8_t *cfg)
{
	struct pnl_u8_msg msg = { .intf = intf, .val = *cfg };

	return mi_dev_call(&pnl_dev, __func__, PNL_W(PNL_NR_SET_POWER, sizeof(msg)), &msg);
}

PUB int32_t MI_PANEL_GetPowerOn(uint32_t intf, uint8_t *cfg)
{
	struct pnl_u32_msg msg = { .intf = intf, .val = 0 };
	int32_t rc = mi_dev_call(&pnl_dev, __func__, PNL_WR(PNL_NR_GET_POWER, sizeof(msg)), &msg);

	if (rc == 0)
		*cfg = (uint8_t)msg.val;
	return rc;
}

PUB int32_t MI_PANEL_SetBackLight(uint32_t intf, const void *cfg)
{
	struct pnl_cfg6_msg msg = { .intf = intf };

	memcpy(msg.cfg, cfg, PNL_SZ_BL);
	return mi_dev_call(&pnl_dev, __func__, PNL_W(PNL_NR_SET_BL, sizeof(msg)), &msg);
}

PUB int32_t MI_PANEL_GetBackLight(uint32_t intf, void *cfg)
{
	struct pnl_cfg8_msg msg = { .intf = intf };
	int32_t rc = mi_dev_call(&pnl_dev, __func__, PNL_WR(PNL_NR_GET_BL, sizeof(msg)), &msg);

	if (rc == 0)
		memcpy(cfg, msg.cfg, PNL_SZ_BL);
	return rc;
}

PUB int32_t MI_PANEL_SetBackLightLevel(uint32_t intf, const void *cfg)
{
	struct pnl_cfg6_msg msg = { .intf = intf };

	memcpy(msg.cfg, cfg, PNL_SZ_BL);
	return mi_dev_call(&pnl_dev, __func__, PNL_W(PNL_NR_SET_BL_LEVEL, sizeof(msg)), &msg);
}

PUB int32_t MI_PANEL_GetBackLightLevel(uint32_t intf, void *cfg)
{
	struct pnl_cfg8_msg msg = { .intf = intf };
	int32_t rc = mi_dev_call(&pnl_dev, __func__, PNL_WR(PNL_NR_GET_BL_LEVEL, sizeof(msg)), &msg);

	if (rc == 0)
		memcpy(cfg, msg.cfg, PNL_SZ_BL);
	return rc;
}

/* ---- SSC, DSI, timing, drive current, pattern, parameters ---- */

PUB int32_t MI_PANEL_SetSscConfig(uint32_t intf, const void *cfg)
{
	struct pnl_cfg6_msg msg = { .intf = intf };

	memcpy(msg.cfg, cfg, PNL_SZ_SSC);
	return mi_dev_call(&pnl_dev, __func__, PNL_W(PNL_NR_SET_SSC, sizeof(msg)), &msg);
}

PUB int32_t MI_PANEL_SetMipiDsiConfig(uint32_t intf, const void *cfg)
{
	struct pnl_dsi_msg msg = { .intf = intf };

	memcpy(msg.cfg, cfg, sizeof(msg.cfg));
	return mi_dev_call(&pnl_dev, __func__, PNL_W(PNL_NR_SET_MIPI_DSI, sizeof(msg)), &msg);
}

PUB int32_t MI_PANEL_SetTimingConfig(uint32_t intf, const void *cfg)
{
	struct pnl_timing_msg msg = { .intf = intf };

	memcpy(msg.cfg, cfg, sizeof(msg.cfg));
	return mi_dev_call(&pnl_dev, __func__, PNL_W(PNL_NR_SET_TIMING, sizeof(msg)), &msg);
}

PUB int32_t MI_PANEL_SetDrvCurrentConfig(uint32_t intf, const uint16_t *cfg)
{
	struct pnl_u16_msg msg = { .intf = intf, .val = *cfg };

	return mi_dev_call(&pnl_dev, __func__, PNL_W(PNL_NR_SET_DRV_CUR, sizeof(msg)), &msg);
}

PUB int32_t MI_PANEL_SetOutputPattern(uint32_t intf, const void *cfg)
{
	struct pnl_cfg8_msg msg = { .intf = intf };

	memcpy(msg.cfg, cfg, PNL_SZ_PATTERN);
	return mi_dev_call(&pnl_dev, __func__, PNL_W(PNL_NR_SET_PATTERN, sizeof(msg)), &msg);
}

PUB int32_t MI_PANEL_SetPanelParam(uint32_t intf, const void *cfg)
{
	struct pnl_param_msg msg = { .intf = intf };

	memcpy(msg.cfg, cfg, sizeof(msg.cfg));
	return mi_dev_call(&pnl_dev, __func__, PNL_W(PNL_NR_SET_PARAM, sizeof(msg)), &msg);
}

PUB int32_t MI_PANEL_GetPanelParam(uint32_t intf, void *cfg)
{
	struct pnl_param_msg msg = { .intf = intf };
	int32_t rc = mi_dev_call(&pnl_dev, __func__, PNL_WR(PNL_NR_GET_PARAM, sizeof(msg)), &msg);

	if (rc == 0)
		memcpy(cfg, msg.cfg, sizeof(msg.cfg));
	return rc;
}
