/* SPDX-License-Identifier: MIT-0 */
/*
 * libmi_disp: user-space MI display library over /dev/mi_disp.
 *
 * Thin wrapper over /dev/mi_disp using the 16-byte MI ioctl envelope (mi_dev.h).
 * Specification: docs/firmware/components/mi_disp-mi_hdmi.md §5 and mi-user-abi.md §2-§4.
 *
 * Output buffers are updated only when the kernel call returns 0. A NULL pointer argument is answered
 * MI_ERR_DISP_NULL_PTR (ours; the vendor's ends the process).
 */
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>

#include "mi_dev.h"

#define PUB __attribute__((visibility("default")))

/* Module error returned by unsupported screen-capture entry points. */
#define DISP_ERR_NOT_SUPP ((int32_t)0xA00F8012u)
#define DISP_ERR_NULL_PTR ((int32_t)0xA00F8006u)

/* Bare failure returned by InitDev when /dev/mi_disp cannot be opened. */
#define DISP_OPEN_FAIL 0x1F

/* Screen-frame size caps enforced by mi_disp_AdjustScreenFrameSize. */
#define CAP_MAX_W 1280u
#define CAP_MAX_H 720u

/* User-defined output timing enum value. */
#define TIMING_USER 40u

/* Payload sizes (bytes) of structures carried inside /dev/mi_disp ioctls. */
enum {
	SZ_PUB_ATTR    = 0x34,
	SZ_LAYER_ATTR  = 0x14,
	SZ_PORT_ATTR   = 0x0c,
	SZ_POS         = 0x04,
	SZ_PORT_STAT   = 0x08,
	SZ_RECT        = 0x08,
	SZ_VGA_PARAM   = 0x1c,
	SZ_HDMI_PARAM  = 0x1c,
	SZ_LCD_PARAM   = 0x18,
	SZ_COLOR_TEMP  = 0x0c,
	SZ_GAMMA_PARAM = 0x10,
	SZ_WBC_SOURCE  = 0x08,
	SZ_WBC_ATTR    = 0x0c,
	SZ_TIMING_OUT  = 0x30,
};

/* /dev/mi_disp ioctl numbers (type 'i'). */
enum {
	NR_ENABLE           = 0x00,
	NR_DISABLE          = 0x01,
	NR_SET_PUB          = 0x02,
	NR_GET_PUB          = 0x03,
	NR_ATTACH           = 0x04,
	NR_DETACH           = 0x05,
	NR_ENABLE_LAYER     = 0x06,
	NR_DISABLE_LAYER    = 0x07,
	NR_SET_LAYER        = 0x08,
	NR_GET_LAYER        = 0x09,
	NR_BIND_LAYER       = 0x0a,
	NR_UNBIND_LAYER     = 0x0b,
	NR_SET_TOLERATION   = 0x0d,
	NR_GET_TOLERATION   = 0x0e,
	NR_GET_TIMING       = 0x0f,
	NR_LAYER_BEGIN      = 0x12,
	NR_LAYER_END        = 0x13,
	NR_SET_PORT         = 0x14,
	NR_GET_PORT         = 0x15,
	NR_ENABLE_PORT      = 0x16,
	NR_DISABLE_PORT     = 0x17,
	NR_SET_POS          = 0x18,
	NR_GET_POS          = 0x19,
	NR_PAUSE_PORT       = 0x1a,
	NR_RESUME_PORT      = 0x1b,
	NR_STEP_PORT        = 0x1c,
	NR_SHOW_PORT        = 0x1d,
	NR_HIDE_PORT        = 0x1e,
	NR_SET_SYNC         = 0x1f,
	NR_QUERY_PORT       = 0x20,
	NR_SET_ZOOM         = 0x21,
	NR_GET_VGA          = 0x22,
	NR_SET_VGA          = 0x23,
	NR_GET_HDMI         = 0x24,
	NR_SET_HDMI         = 0x25,
	NR_GET_LCD          = 0x26,
	NR_SET_LCD          = 0x27,
	NR_GET_CVBS         = 0x28,
	NR_SET_CVBS         = 0x29,
	NR_CLEAR_PORT       = 0x2a,
	NR_SET_ROTATE       = 0x2b,
	NR_SET_COLOR_TEMP   = 0x2c,
	NR_GET_COLOR_TEMP   = 0x2d,
	NR_SET_GAMMA        = 0x2e,
	NR_SET_WBC_SOURCE   = 0x2f,
	NR_GET_WBC_SOURCE   = 0x30,
	NR_SET_WBC_ATTR     = 0x31,
	NR_GET_WBC_ATTR     = 0x32,
	NR_ENABLE_WBC       = 0x33,
	NR_DISABLE_WBC      = 0x34,
};

PUB __attribute__((weak)) const char sstar_mi_so_version_string[] =
	"OpenMicroCam libmi_disp";

static struct mi_dev disp_dev = MI_DEV("disp");

/* ---- Generic ioctl dispatch helpers ---- */

static int32_t send_u32_1(const char *fn, unsigned nr, uint32_t a)
{
	uint32_t msg = a;
	return mi_dev_call(&disp_dev, fn, _IOC(_IOC_WRITE, 'i', nr, sizeof(msg)), &msg);
}

static int32_t send_u32_2(const char *fn, unsigned nr, uint32_t a, uint32_t b)
{
	uint32_t msg[2] = { a, b };
	return mi_dev_call(&disp_dev, fn, _IOC(_IOC_WRITE, 'i', nr, sizeof(msg)), msg);
}

static int32_t send_u32_3(const char *fn, unsigned nr, uint32_t a, uint32_t b, uint32_t c)
{
	uint32_t msg[3] = { a, b, c };
	return mi_dev_call(&disp_dev, fn, _IOC(_IOC_WRITE, 'i', nr, sizeof(msg)), msg);
}

static int32_t send_id_blob(const char *fn, unsigned nr, uint32_t id, const void *src, size_t len)
{
	uint8_t buf[4 + SZ_PUB_ATTR];

	if (!src)
		return DISP_ERR_NULL_PTR;
	memcpy(buf, &id, 4);
	memcpy(buf + 4, src, len);
	return mi_dev_call(&disp_dev, fn, _IOC(_IOC_WRITE, 'i', nr, 4 + len), buf);
}

static int32_t query_id_blob(const char *fn, unsigned nr, uint32_t id, void *dst, size_t len)
{
	uint8_t buf[4 + SZ_PUB_ATTR];
	int32_t rc;

	if (!dst)
		return DISP_ERR_NULL_PTR;
	memset(buf, 0, 4 + len);
	memcpy(buf, &id, 4);
	rc = mi_dev_call(&disp_dev, fn, _IOC(_IOC_READ | _IOC_WRITE, 'i', nr, 4 + len), buf);
	if (rc == 0)
		memcpy(dst, buf + 4, len);
	return rc;
}

static int32_t send_pair_blob(const char *fn, unsigned nr, uint32_t a, uint32_t b, const void *src, size_t len)
{
	uint8_t buf[8 + SZ_PORT_ATTR];

	if (!src)
		return DISP_ERR_NULL_PTR;
	memcpy(buf, &a, 4);
	memcpy(buf + 4, &b, 4);
	memcpy(buf + 8, src, len);
	return mi_dev_call(&disp_dev, fn, _IOC(_IOC_WRITE, 'i', nr, 8 + len), buf);
}

static int32_t query_pair_blob(const char *fn, unsigned nr, uint32_t a, uint32_t b, void *dst, size_t len)
{
	uint8_t buf[8 + SZ_PORT_ATTR];
	int32_t rc;

	if (!dst)
		return DISP_ERR_NULL_PTR;
	memset(buf, 0, 8 + len);
	memcpy(buf, &a, 4);
	memcpy(buf + 4, &b, 4);
	rc = mi_dev_call(&disp_dev, fn, _IOC(_IOC_READ | _IOC_WRITE, 'i', nr, 8 + len), buf);
	if (rc == 0)
		memcpy(dst, buf + 8, len);
	return rc;
}

/* ---- Device lifecycle ---- */

PUB int32_t MI_DISP_InitDev(const void *init_param)
{
	(void)init_param;
	return mi_dev_fd(&disp_dev) < 0 ? DISP_OPEN_FAIL : 0;
}

PUB int32_t MI_DISP_DeInitDev(void)
{
	return mi_dev_close(&disp_dev);
}

/* ---- Display devices ---- */

PUB int32_t MI_DISP_Enable(uint32_t dev)
{
	return send_u32_1(__func__, NR_ENABLE, dev);
}

PUB int32_t MI_DISP_Disable(uint32_t dev)
{
	return send_u32_1(__func__, NR_DISABLE, dev);
}

PUB int32_t MI_DISP_SetPubAttr(uint32_t dev, const void *attr)
{
	return send_id_blob(__func__, NR_SET_PUB, dev, attr, SZ_PUB_ATTR);
}

PUB int32_t MI_DISP_GetPubAttr(uint32_t dev, void *attr)
{
	return query_id_blob(__func__, NR_GET_PUB, dev, attr, SZ_PUB_ATTR);
}

PUB int32_t MI_DISP_DeviceAttach(uint32_t src_dev, uint32_t dst_dev, const uint32_t *attach_attr)
{
	if (!attach_attr)
		return DISP_ERR_NULL_PTR;
	return send_u32_3(__func__, NR_ATTACH, src_dev, dst_dev, *attach_attr);
}

PUB int32_t MI_DISP_DeviceDetach(uint32_t src_dev, uint32_t dst_dev)
{
	return send_u32_2(__func__, NR_DETACH, src_dev, dst_dev);
}

/* ---- Video layers ---- */

PUB int32_t MI_DISP_EnableVideoLayer(uint32_t layer)
{
	return send_u32_1(__func__, NR_ENABLE_LAYER, layer);
}

PUB int32_t MI_DISP_DisableVideoLayer(uint32_t layer)
{
	return send_u32_1(__func__, NR_DISABLE_LAYER, layer);
}

PUB int32_t MI_DISP_SetVideoLayerAttr(uint32_t layer, const void *attr)
{
	return send_id_blob(__func__, NR_SET_LAYER, layer, attr, SZ_LAYER_ATTR);
}

PUB int32_t MI_DISP_GetVideoLayerAttr(uint32_t layer, void *attr)
{
	return query_id_blob(__func__, NR_GET_LAYER, layer, attr, SZ_LAYER_ATTR);
}

PUB int32_t MI_DISP_BindVideoLayer(uint32_t layer, uint32_t dev)
{
	return send_u32_2(__func__, NR_BIND_LAYER, layer, dev);
}

PUB int32_t MI_DISP_UnBindVideoLayer(uint32_t layer, uint32_t dev)
{
	return send_u32_2(__func__, NR_UNBIND_LAYER, layer, dev);
}

PUB int32_t MI_DISP_SetPlayToleration(uint32_t layer, uint32_t toleration)
{
	return send_u32_2(__func__, NR_SET_TOLERATION, layer, toleration);
}

PUB int32_t MI_DISP_GetPlayToleration(uint32_t layer, uint32_t *toleration)
{
	return query_id_blob(__func__, NR_GET_TOLERATION, layer, toleration, sizeof(*toleration));
}

PUB int32_t MI_DISP_SetVideoLayerAttrBegin(uint32_t layer)
{
	return send_u32_1(__func__, NR_LAYER_BEGIN, layer);
}

PUB int32_t MI_DISP_SetVideoLayerAttrEnd(uint32_t layer)
{
	return send_u32_1(__func__, NR_LAYER_END, layer);
}

PUB int32_t MI_DISP_SetVideoLayerRotateMode(uint32_t layer, const uint32_t *cfg)
{
	if (!cfg)
		return DISP_ERR_NULL_PTR;
	return send_u32_2(__func__, NR_SET_ROTATE, layer, *cfg);
}

/* ---- Input ports ---- */

PUB int32_t MI_DISP_SetInputPortAttr(uint32_t layer, uint32_t port, const void *attr)
{
	return send_pair_blob(__func__, NR_SET_PORT, layer, port, attr, SZ_PORT_ATTR);
}

PUB int32_t MI_DISP_GetInputPortAttr(uint32_t layer, uint32_t port, void *attr)
{
	return query_pair_blob(__func__, NR_GET_PORT, layer, port, attr, SZ_PORT_ATTR);
}

PUB int32_t MI_DISP_EnableInputPort(uint32_t layer, uint32_t port)
{
	return send_u32_2(__func__, NR_ENABLE_PORT, layer, port);
}

PUB int32_t MI_DISP_DisableInputPort(uint32_t layer, uint32_t port)
{
	return send_u32_2(__func__, NR_DISABLE_PORT, layer, port);
}

PUB int32_t MI_DISP_SetInputPortDispPos(uint32_t layer, uint32_t port, const void *pos)
{
	return send_pair_blob(__func__, NR_SET_POS, layer, port, pos, SZ_POS);
}

PUB int32_t MI_DISP_GetInputPortDispPos(uint32_t layer, uint32_t port, void *pos)
{
	return query_pair_blob(__func__, NR_GET_POS, layer, port, pos, SZ_POS);
}

PUB int32_t MI_DISP_PauseInputPort(uint32_t layer, uint32_t port)
{
	return send_u32_2(__func__, NR_PAUSE_PORT, layer, port);
}

PUB int32_t MI_DISP_ResumeInputPort(uint32_t layer, uint32_t port)
{
	return send_u32_2(__func__, NR_RESUME_PORT, layer, port);
}

PUB int32_t MI_DISP_StepInputPort(uint32_t layer, uint32_t port)
{
	return send_u32_2(__func__, NR_STEP_PORT, layer, port);
}

PUB int32_t MI_DISP_ShowInputPort(uint32_t layer, uint32_t port)
{
	return send_u32_2(__func__, NR_SHOW_PORT, layer, port);
}

PUB int32_t MI_DISP_HideInputPort(uint32_t layer, uint32_t port)
{
	return send_u32_2(__func__, NR_HIDE_PORT, layer, port);
}

PUB int32_t MI_DISP_SetInputPortSyncMode(uint32_t layer, uint32_t port, uint32_t mode)
{
	return send_u32_3(__func__, NR_SET_SYNC, layer, port, mode);
}

PUB int32_t MI_DISP_QueryInputPortStat(uint32_t layer, uint32_t port, void *stat)
{
	return query_pair_blob(__func__, NR_QUERY_PORT, layer, port, stat, SZ_PORT_STAT);
}

PUB int32_t MI_DISP_SetZoomInWindow(uint32_t layer, uint32_t port, const void *rect)
{
	return send_pair_blob(__func__, NR_SET_ZOOM, layer, port, rect, SZ_RECT);
}

PUB int32_t MI_DISP_ClearInputPortBuffer(uint32_t layer, uint32_t port, uint8_t clr_all)
{
	return send_u32_3(__func__, NR_CLEAR_PORT, layer, port, (uint32_t)clr_all);
}

/* ---- Interface picture, colour temperature and gamma parameters ---- */

PUB int32_t MI_DISP_GetVgaParam(uint32_t dev, void *param)
{
	return query_id_blob(__func__, NR_GET_VGA, dev, param, SZ_VGA_PARAM);
}

PUB int32_t MI_DISP_SetVgaParam(uint32_t dev, const void *param)
{
	return send_id_blob(__func__, NR_SET_VGA, dev, param, SZ_VGA_PARAM);
}

PUB int32_t MI_DISP_GetHdmiParam(uint32_t dev, void *param)
{
	return query_id_blob(__func__, NR_GET_HDMI, dev, param, SZ_HDMI_PARAM);
}

PUB int32_t MI_DISP_SetHdmiParam(uint32_t dev, const void *param)
{
	return send_id_blob(__func__, NR_SET_HDMI, dev, param, SZ_HDMI_PARAM);
}

PUB int32_t MI_DISP_GetLcdParam(uint32_t dev, void *param)
{
	return query_id_blob(__func__, NR_GET_LCD, dev, param, SZ_LCD_PARAM);
}

PUB int32_t MI_DISP_SetLcdParam(uint32_t dev, const void *param)
{
	return send_id_blob(__func__, NR_SET_LCD, dev, param, SZ_LCD_PARAM);
}

PUB int32_t MI_DISP_GetCvbsParam(uint32_t dev, uint8_t *enable)
{
	uint32_t msg[2] = { dev, 0 };
	int32_t rc;

	if (!enable)
		return DISP_ERR_NULL_PTR;
	rc = mi_dev_call(&disp_dev, __func__, _IOC(_IOC_READ | _IOC_WRITE, 'i', NR_GET_CVBS, sizeof(msg)), msg);

	if (rc == 0)
		*enable = (uint8_t)(msg[1] & 0xffu);
	return rc;
}

PUB int32_t MI_DISP_SetCvbsParam(uint32_t dev, const uint8_t *enable)
{
	if (!enable)
		return DISP_ERR_NULL_PTR;
	return send_u32_2(__func__, NR_SET_CVBS, dev, (uint32_t)(*enable));
}

PUB int32_t MI_DISP_DeviceSetColorTempeture(uint32_t dev, const void *temp)
{
	return send_id_blob(__func__, NR_SET_COLOR_TEMP, dev, temp, SZ_COLOR_TEMP);
}

PUB int32_t MI_DISP_DeviceGetColorTempeture(uint32_t dev, void *temp)
{
	return query_id_blob(__func__, NR_GET_COLOR_TEMP, dev, temp, SZ_COLOR_TEMP);
}

PUB int32_t MI_DISP_DeviceSetGammaParam(uint32_t dev, const void *gamma)
{
	return send_id_blob(__func__, NR_SET_GAMMA, dev, gamma, SZ_GAMMA_PARAM);
}

/* ---- Write-back capture (WBC) ---- */

PUB int32_t MI_DISP_SetWBCSource(uint32_t wbc, const void *src)
{
	return send_id_blob(__func__, NR_SET_WBC_SOURCE, wbc, src, SZ_WBC_SOURCE);
}

PUB int32_t MI_DISP_GetWBCSource(uint32_t wbc, void *src)
{
	return query_id_blob(__func__, NR_GET_WBC_SOURCE, wbc, src, SZ_WBC_SOURCE);
}

PUB int32_t MI_DISP_SetWBCAttr(uint32_t wbc, const void *attr)
{
	return send_id_blob(__func__, NR_SET_WBC_ATTR, wbc, attr, SZ_WBC_ATTR);
}

PUB int32_t MI_DISP_GetWBCAttr(uint32_t wbc, void *attr)
{
	return query_id_blob(__func__, NR_GET_WBC_ATTR, wbc, attr, SZ_WBC_ATTR);
}

PUB int32_t MI_DISP_EnableWBC(uint32_t wbc)
{
	return send_u32_1(__func__, NR_ENABLE_WBC, wbc);
}

PUB int32_t MI_DISP_DisableWBC(uint32_t wbc)
{
	return send_u32_1(__func__, NR_DISABLE_WBC, wbc);
}

/* ---- Screen frame helpers and unsupported capture stubs ---- */

/* Dimensions for MI_DISP_OutputTiming_e 0..39. */
static const struct {
	uint16_t w;
	uint16_t h;
} timing_dims[TIMING_USER] = {
	[0]  = {  720,  576 }, /* PAL */
	[1]  = {  720,  480 }, /* NTSC */
	[2]  = {  960,  576 }, /* 960H PAL */
	[3]  = {  960,  480 }, /* 960H NTSC */
	[4]  = {  720,  480 }, /* 480i60 */
	[5]  = {  720,  576 }, /* 576i50 */
	[6]  = {  720,  480 }, /* 480p60 */
	[7]  = {  720,  576 }, /* 576p50 */
	[8]  = { 1280,  720 }, /* 720p50 */
	[9]  = { 1280,  720 }, /* 720p60 */
	[10] = { 1920, 1080 }, /* 1080p24 */
	[11] = { 1920, 1080 }, /* 1080p25 */
	[12] = { 1920, 1080 }, /* 1080p30 */
	[13] = { 1920, 1080 }, /* 1080i50 */
	[14] = { 1920, 1080 }, /* 1080i60 */
	[15] = { 1920, 1080 }, /* 1080p50 */
	[16] = { 1920, 1080 }, /* 1080p60 */
	[17] = {  640,  480 },
	[18] = {  800,  600 },
	[19] = { 1024,  768 },
	[20] = { 1280, 1024 },
	[21] = { 1366,  768 },
	[22] = { 1440,  900 },
	[23] = { 1280,  800 },
	[24] = { 1680, 1050 },
	[25] = { 1920, 2160 },
	[26] = { 1600, 1200 },
	[27] = { 1920, 1200 },
	[28] = { 2560, 1440 }, /* 1440p30 */
	[29] = { 2560, 1440 }, /* 1440p50 */
	[30] = { 2560, 1440 }, /* 1440p60 */
	[31] = { 2560, 1600 },
	[32] = { 3840, 2160 }, /* 2160p25 */
	[33] = { 3840, 2160 }, /* 2160p30 */
	[34] = { 3840, 2160 }, /* 2160p60 */
	[35] = { 1920, 1080 }, /* 1080p59.94 */
	[36] = { 1920, 1080 }, /* 1080p29.97 */
	[37] = { 1280,  720 }, /* 720p59.94 */
	[38] = { 1280,  720 }, /* 720p29.97 */
	[39] = { 3840, 2160 }, /* 2160p29.97 */
};

PUB int32_t mi_disp_GetOutputResolution(const void *timing_payload, uint32_t *width, uint32_t *height)
{
	const uint8_t *raw = (const uint8_t *)timing_payload;
	uint32_t timing;
	uint32_t w = 0, h = 0;

	if (!timing_payload || !width || !height)
		return DISP_ERR_NULL_PTR;
	memcpy(&timing, raw + 4, sizeof(timing));
	if (timing < TIMING_USER) {
		w = timing_dims[timing].w;
		h = timing_dims[timing].h;
	} else if (timing == TIMING_USER) {
		uint16_t uw, uh;

		/* The sync info's u16Hact and u16Vact, at +0x16 / +0x0e in the 0x30-byte timing record. */
		memcpy(&uw, raw + 0x16, sizeof(uw));
		memcpy(&uh, raw + 0x0e, sizeof(uh));
		w = uw;
		h = uh;
	}
	*width = w;
	*height = h;
	return 0;
}

PUB int32_t mi_disp_AdjustScreenFrameSize(uint32_t *width, uint32_t *height)
{
	if (!width || !height)
		return DISP_ERR_NULL_PTR;
	if (*width > CAP_MAX_W)
		*width = CAP_MAX_W;
	if (*height > CAP_MAX_H)
		*height = CAP_MAX_H;
	return 0;
}

PUB int32_t mi_disp_GetScreenFrameSize(uint32_t *size, uint32_t *width, uint32_t *height, uint32_t *stride)
{
	uint8_t msg[SZ_TIMING_OUT];
	int32_t rc;

	if (!size || !width || !height || !stride)
		return DISP_ERR_NULL_PTR;
	memset(msg, 0, sizeof(msg));
	rc = mi_dev_call(&disp_dev, __func__, _IOC(_IOC_READ | _IOC_WRITE, 'i', NR_GET_TIMING, sizeof(msg)), msg);
	if (rc == 0) {
		uint32_t w = 0, h = 0;

		mi_disp_GetOutputResolution(msg, &w, &h);
		mi_disp_AdjustScreenFrameSize(&w, &h);
		*width = w;
		*height = h;
		*stride = w * 2u;
		*size = (w * h * 2u + 31u) & ~31u;
	}
	return rc;
}

PUB int32_t _mi_disp_GetScreenFrame(void)
{
	return DISP_ERR_NOT_SUPP;
}

PUB int32_t _mi_disp_ReleaseScreenFrame(void)
{
	return DISP_ERR_NOT_SUPP;
}

PUB int32_t MI_DISP_GetScreenFrame(uint32_t layer, void *frame)
{
	(void)layer;
	(void)frame;
	return _mi_disp_GetScreenFrame();
}

PUB int32_t MI_DISP_ReleaseScreenFrame(uint32_t layer, void *frame)
{
	(void)layer;
	(void)frame;
	return _mi_disp_ReleaseScreenFrame();
}
