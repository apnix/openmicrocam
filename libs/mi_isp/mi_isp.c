/* SPDX-License-Identifier: MIT-0 */
/*
 * libmi_isp.so: ours in place of the vendor's, for the vendor's callers unchanged.
 *
 * Two parts. The ISP device and its channels: each call is one ioctl on /dev/mi_isp. The ISP API: a get or a set of
 * one parameter block (IQ, AE, AWB, AF, the user 3A's statistics) by control id, isp_api.def. A block is offered first
 * to the agent registered for its channel — libcus3a's user-space 3A, which channel creation registers — and goes to
 * the kernel when the agent answers "not mine". Over the API: the IQ tool's entry by id (isp_all.def), the IQ file
 * loader (isp_bin.def) and the calibration loader.
 * The interface it keeps: docs/firmware/components/mi-capture.md §5; the device: mi-user-abi.md §2–§4.
 *
 * Where ours differs from the vendor's:
 * - DestoryDevice answers the kernel's answer; the descriptor closes when a device this process made is gone.
 * - A channel's user 3A follows the kernel's answer: made when CreateChannel succeeded, stopped when DestroyChannel did.
 * - A getter writes the caller's data only when the call succeeded.
 * - A device or channel no agent table holds is not routed to an agent; RegisterIspApiAgent refuses it.
 * - IQ_SetDayNightDetection and IQ_QueryDayNightInfo ask both parts and answer the first failure.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mi_dev.h"

typedef int32_t MI_S32;
typedef uint32_t u32;

#define ISP_NOT_MINE ((MI_S32)0xA0078008) /* an agent's answer for an id it does not serve */
#define ISP_NO_SUCH  ((MI_S32)0xA0078008) /* the kernel's for a device or channel that is not there */
#define ISP_KERNEL_ONLY ((MI_S32)0xA0078012)

__attribute__((weak)) const char sstar_mi_so_version_string[] = "OpenMicroCam libmi_isp";

static struct mi_dev isp = MI_DEV("isp");
static uint16_t isp_devices; /* devices this process created; the last destroyed closes the descriptor */

#define CALL(cmd, p) mi_dev_call(&isp, __func__, cmd, p)
#define SET(nr, p) CALL(_IOC(_IOC_WRITE, 'i', nr, sizeof(p)), &(p))
#define GET(nr, p) CALL(_IOC(_IOC_READ | _IOC_WRITE, 'i', nr, sizeof(p)), &(p))

/* ---- the device and its channels ---- */

MI_S32 MI_ISP_EnableUserspace3A(u32 dev, u32 chn);
MI_S32 MI_ISP_DisableUserspace3A(u32 dev, u32 chn);

MI_S32 MI_ISP_CreateDevice(u32 dev, const u32 *attr)
{
	u32 p[2] = { dev, *attr };
	MI_S32 rc = SET(0, p);

	if (rc == 0)
		isp_devices++;
	return rc;
}

MI_S32 MI_ISP_DestoryDevice(u32 dev)
{
	u32 p[1] = { dev };
	MI_S32 rc = SET(1, p);

	if (rc == 0 && isp_devices > 0 && --isp_devices == 0)
		mi_dev_close(&isp);
	return rc;
}

MI_S32 MI_ISP_CreateChannel(u32 dev, u32 chn, const void *attr)
{
	struct { u32 dev, chn; uint8_t attr[0x50]; } p = { dev, chn };
	MI_S32 rc;

	memcpy(p.attr, attr, sizeof p.attr);
	rc = SET(2, p);
	if (rc == 0)
		MI_ISP_EnableUserspace3A(dev, chn);
	return rc;
}

MI_S32 MI_ISP_DestroyChannel(u32 dev, u32 chn)
{
	u32 p[2] = { dev, chn };
	MI_S32 rc = SET(3, p);

	if (rc == 0)
		MI_ISP_DisableUserspace3A(dev, chn);
	return rc;
}

MI_S32 MI_ISP_SetInputPortCrop(u32 dev, u32 chn, const u32 *rect)
{
	u32 p[4] = { dev, chn, rect[0], rect[1] };

	return SET(4, p);
}

/* The getters write the caller's data only when the call succeeded. */
MI_S32 MI_ISP_GetInputPortCrop(u32 dev, u32 chn, u32 *rect)
{
	u32 p[4] = { dev, chn };
	MI_S32 rc = GET(5, p);

	if (rc == 0)
		memcpy(rect, p + 2, 8);
	return rc;
}

MI_S32 MI_ISP_SetChnParam(u32 dev, u32 chn, const u32 *para)
{
	u32 p[6] = { dev, chn };

	memcpy(p + 2, para, 16);
	return SET(6, p);
}

MI_S32 MI_ISP_GetChnParam(u32 dev, u32 chn, u32 *para)
{
	u32 p[6] = { dev, chn };
	MI_S32 rc = GET(7, p);

	if (rc == 0)
		memcpy(para, p + 2, 16);
	return rc;
}

MI_S32 MI_ISP_StartChannel(u32 dev, u32 chn)
{
	u32 p[2] = { dev, chn };

	return SET(8, p);
}

MI_S32 MI_ISP_StopChannel(u32 dev, u32 chn)
{
	u32 p[2] = { dev, chn };

	return SET(9, p);
}

MI_S32 MI_ISP_SetOutputPortParam(u32 dev, u32 chn, u32 port, const u32 *param)
{
	u32 p[6] = { dev, chn, port };

	memcpy(p + 3, param, 12);
	return SET(10, p);
}

MI_S32 MI_ISP_GetOutputPortParam(u32 dev, u32 chn, u32 port, u32 *param)
{
	u32 p[6] = { dev, chn, port };
	MI_S32 rc = GET(11, p);

	if (rc == 0)
		memcpy(param, p + 3, 12);
	return rc;
}

MI_S32 MI_ISP_EnableOutputPort(u32 dev, u32 chn, u32 port)
{
	u32 p[3] = { dev, chn, port };

	return SET(12, p);
}

MI_S32 MI_ISP_DisableOutputPort(u32 dev, u32 chn, u32 port)
{
	u32 p[3] = { dev, chn, port };

	return SET(13, p);
}

/* A buffer the kernel maps into this process for the API data: given by its address here, the kernel reads it in place. */
MI_S32 MI_ISP_Alloc_IQDataBuf(u32 size, u32 *addr)
{
	u32 p[2] = { size, 0 };
	MI_S32 rc = GET(14, p);

	if (rc == 0)
		*addr = p[1];
	return rc;
}

MI_S32 MI_ISP_Free_IQDataBuf(u32 addr)
{
	u32 p[2] = { addr, 0 };

	return SET(15, p);
}

MI_S32 MI_ISP_SkipFrame(u32 dev, u32 chn, u32 frames)
{
	u32 p[3] = { dev, chn, frames };

	return SET(0x14, p);
}

/* The zoom table: its two words (entries, count) as the kernel takes them, mi-capture.md §4.8. */
MI_S32 MI_ISP_LoadPortZoomTable(u32 dev, u32 chn, const u32 *table)
{
	u32 p[4] = { dev, chn, table[0], table[1] };

	return SET(0x15, p);
}

MI_S32 MI_ISP_StartPortZoom(u32 dev, u32 chn, const u32 *attr)
{
	u32 p[5] = { dev, chn, attr[0], attr[1], attr[2] };

	return SET(0x16, p);
}

MI_S32 MI_ISP_StopPortZoom(u32 dev, u32 chn)
{
	u32 p[2] = { dev, chn };

	return SET(0x17, p);
}

MI_S32 MI_ISP_GetPortCurZoomAttr(u32 dev, u32 chn, u32 *attr)
{
	u32 p[5] = { dev, chn };
	MI_S32 rc = GET(0x18, p);

	if (rc == 0)
		memcpy(attr, p + 2, 12);
	return rc;
}

/* Frame callbacks are for kernel code only. */
MI_S32 MI_ISP_CallBackTask_Register(u32 dev, u32 chn, void *param)
{
	printf("[%s] kernel mode only\n", __func__);
	return ISP_KERNEL_ONLY;
}

MI_S32 MI_ISP_CallBackTask_Unregister(u32 dev, u32 chn, void *param)
{
	printf("[%s] kernel mode only\n", __func__);
	return ISP_KERNEL_ONLY;
}

/* ---- the ISP API: routing ---- */

struct isp_api_hdr {
	u32 head;   /* the header's own size */
	u32 len;    /* the data's */
	u32 id;
	u32 chn;
	u32 dev;
	u32 zero;
};

typedef MI_S32 (*isp_agent)(struct isp_api_hdr *h, void *data);

/* The agents: one set and one get per channel, 16 channels of each of two devices. */
#define ISP_AGENTS 32
isp_agent fpSetIspApiData[ISP_AGENTS];
isp_agent fpGetIspApiData[ISP_AGENTS];

/* The kernel's half: the header and the data's address; the kernel moves the data itself. */
MI_S32 MI_ISP_SetIQApiData(const struct isp_api_hdr *h, void *data)
{
	struct { struct isp_api_hdr h; u32 data; } p = { *h, (u32)(uintptr_t)data };

	return SET(0x10, p);
}

MI_S32 MI_ISP_GetIQApiData(const struct isp_api_hdr *h, void *data)
{
	struct { struct isp_api_hdr h; u32 data; } p = { *h, (u32)(uintptr_t)data };

	return SET(0x11, p);
}

/* The agent at dev · 16 + chn; a device or channel the tables do not hold has none, and its call goes to the kernel. */
static isp_agent isp_agent_of(isp_agent *agents, const struct isp_api_hdr *h)
{
	return h->dev < ISP_AGENTS / 16 && h->chn < 16 ? agents[h->dev * 16 + h->chn] : NULL;
}

MI_S32 _MI_ISP_SetIspApiData(struct isp_api_hdr *h, void *data)
{
	isp_agent a = isp_agent_of(fpSetIspApiData, h);
	MI_S32 rc;

	if (a && (rc = a(h, data)) != ISP_NOT_MINE)
		return rc;
	return MI_ISP_SetIQApiData(h, data);
}

MI_S32 _MI_ISP_GetIspApiData(struct isp_api_hdr *h, void *data)
{
	isp_agent a = isp_agent_of(fpGetIspApiData, h);
	MI_S32 rc;

	if (a && (rc = a(h, data)) != ISP_NOT_MINE)
		return rc;
	return MI_ISP_GetIQApiData(h, data);
}

MI_S32 MI_ISP_RegisterIspApiAgent(u32 dev, u32 chn, isp_agent set, isp_agent get)
{
	if (chn >= 16) {
		printf("[%s] channel %u: only 0..15 take an agent\n", __func__, chn);
		return 6;
	}
	if (dev >= ISP_AGENTS / 16) {
		printf("[%s] device %u: only 0..%u take an agent\n", __func__, dev, ISP_AGENTS / 16 - 1);
		return ISP_NO_SUCH;
	}
	fpSetIspApiData[dev * 16 + chn] = set;
	fpGetIspApiData[dev * 16 + chn] = get;
	return 0;
}

/* The user-space 3A: libcus3a, which the process that links this library also links. */
int CUS3A_Init(u32 dev);
int CUS3A_Release(u32 dev);
int CUS3A_EnableUserspaceAE(u32 dev, u32 chn, int on);
int CUS3A_EnableUserspaceAWB(u32 dev, u32 chn, int on);
int CUS3A_EnableUserspaceAF(u32 dev, u32 chn, int on);
MI_S32 Cus3A_SetIspApiData(struct isp_api_hdr *h, void *data);
MI_S32 Cus3A_GetIspApiData(struct isp_api_hdr *h, void *data);

MI_S32 MI_ISP_EnableUserspace3A(u32 dev, u32 chn)
{
	CUS3A_Init(dev);
	CUS3A_EnableUserspaceAE(dev, chn, 1);
	CUS3A_EnableUserspaceAWB(dev, chn, 1);
	CUS3A_EnableUserspaceAF(dev, chn, 1);
	MI_ISP_RegisterIspApiAgent(dev, chn, Cus3A_SetIspApiData, Cus3A_GetIspApiData);
	return 0;
}

MI_S32 MI_ISP_DisableUserspace3A(u32 dev, u32 chn)
{
	CUS3A_EnableUserspaceAE(dev, chn, 0);
	CUS3A_EnableUserspaceAWB(dev, chn, 0);
	CUS3A_EnableUserspaceAF(dev, chn, 0);
	MI_ISP_RegisterIspApiAgent(dev, chn, NULL, NULL);
	CUS3A_Release(dev);
	return 0;
}

/* ---- the ISP API: the calls ---- */

static MI_S32 isp_api(int set, u32 id, u32 len, u32 dev, u32 chn, void *data)
{
	struct isp_api_hdr h = { sizeof h, len, id, chn, dev, 0 };

	return set ? _MI_ISP_SetIspApiData(&h, data) : _MI_ISP_GetIspApiData(&h, data);
}

enum { GET, SET };

#define API(dir, id, len, name) \
	MI_S32 MI_ISP_##name(u32 dev, u32 chn, void *data) { return isp_api(dir, id, len, dev, chn, data); }
#include "isp_api.def"
#undef API

/* Each call's data length and control id by its name, for the tables below. */
#define API(dir, id, len, name) LEN_##name = len, ID_##dir##_##name = id,
enum {
#include "isp_api.def"
	LEN_IQ_SetDayNightDetection = 0xc, ID_SET_IQ_SetDayNightDetection = 0x103a,
};
#undef API

MI_S32 MI_ISP_CUS3A_Enable(u32 dev, u32 chn, uint8_t *on)
{
	printf("[%s] AE %u, AWB %u, AF %u\n", __func__, on[0], on[1], on[2]);
	return isp_api(SET, 0x2e08, 3, dev, chn, on);
}

/* Day and night detection is kept twice, by AE and by AWB: both set, both asked; the first failure is the answer. */
MI_S32 MI_ISP_IQ_SetDayNightDetection(u32 dev, u32 chn, void *data)
{
	MI_S32 ae = MI_ISP_AE_SetDayNightDetection(dev, chn, data);
	MI_S32 awb = MI_ISP_AWB_SetDayNightDetection(dev, chn, data);

	return ae ? ae : awb;
}

MI_S32 MI_ISP_IQ_QueryDayNightInfo(u32 dev, u32 chn, void *data)
{
	MI_S32 ae = MI_ISP_AE_QueryDayNightInfo(dev, chn, data);
	MI_S32 awb = MI_ISP_AWB_QueryDayNightInfo(dev, chn, data);

	return ae ? ae : awb;
}

/* The AWB statistics without their 8-byte block count. */
MI_S32 MI_ISP_AWB_GetHWStats(u32 dev, u32 chn, void *stats)
{
	uint8_t *all = calloc(LEN_AWB_GetHWStats_Cus, 1);
	MI_S32 rc = MI_ISP_AWB_GetHWStats_Cus(dev, chn, all);

	memcpy(stats, all + 8, LEN_AWB_GetHWStats_Cus - 8);
	free(all);
	return rc;
}

/* The AF filter in its first 0x54 bytes; the rest of the block, its geometry, left zero. */
#define AF_FILTER 0x54

MI_S32 MI_ISP_CUS3A_SetAFFilter(u32 dev, u32 chn, const void *filter)
{
	uint8_t geo[LEN_CUS3A_SetAFFilter_Geo] = { 0 };

	memcpy(geo, filter, AF_FILTER);
	return MI_ISP_CUS3A_SetAFFilter_Geo(dev, chn, geo);
}

MI_S32 MI_ISP_CUS3A_GetAFFilter(u32 dev, u32 chn, void *filter)
{
	uint8_t geo[LEN_CUS3A_GetAFFilter_Geo] = { 0 };
	MI_S32 rc = MI_ISP_CUS3A_GetAFFilter_Geo(dev, chn, geo);

	memcpy(filter, geo, AF_FILTER);
	return rc;
}

/* ---- the IQ tool's entry by id ---- */

MI_S32 MI_ISP_ALGO_API_CmdLoadCaliData(u32 dev, u32 chn, u32 *cali, u32 len, u32 item);

typedef MI_S32 (*isp_call)(u32 dev, u32 chn, void *data);

enum { ALGO, OUTER };

static const struct isp_by_id {
	uint16_t id;
	uint8_t set, outer;
	u32 len;
	isp_call call;
} isp_by_id[] = {
#define ALL(dir, who, id, len, name) { id, dir, who, len, (isp_call)MI_ISP_##name },
#include "isp_all.def"
#undef ALL
};

/* The calibration items, by item number, and the control id of each. */
static const uint16_t isp_cali_id[] = { 0x240f, 0x2410, 0x2414, 0x2415, 0x2417 };

static const struct isp_by_id *isp_find(int set, int outer, u32 id)
{
	for (size_t i = 0; i < sizeof isp_by_id / sizeof *isp_by_id; i++) {
		const struct isp_by_id *e = &isp_by_id[i];

		if (e->id == id && e->set == set && (outer || e->outer == ALGO))
			return e;
	}
	return NULL;
}

static int isp_algo_range(u32 id)
{
	return (id >= 0x1000 && id < 0x2000) || (id >= 0x2400 && id < 0x2e00);
}

static MI_S32 isp_set_by_id(const struct isp_by_id *e, u32 dev, u32 chn, u32 size, void *data)
{
	if (!e)
		return -1;
	if (size != e->len) {
		printf("[%s] id 0x%x: %u bytes, takes %u\n", __func__, e->id, size, e->len);
		return -1;
	}
	return e->call(dev, chn, data);
}

MI_S32 MI_ISP_ALGO_SET_ALL(u32 dev, u32 chn, u32 id, u32 size, void *data)
{
	for (u32 item = 0; item < sizeof isp_cali_id / sizeof *isp_cali_id; item++)
		if (isp_cali_id[item] == id)
			return MI_ISP_ALGO_API_CmdLoadCaliData(dev, chn, data, size, item);
	return isp_set_by_id(isp_find(SET, ALGO, id), dev, chn, size, data);
}

MI_S32 MI_ISP_SET_ALL(u32 dev, u32 chn, u32 id, u32 size, void *data)
{
	if (isp_algo_range(id))
		return MI_ISP_ALGO_SET_ALL(dev, chn, id, size, data);
	return isp_set_by_id(isp_find(SET, OUTER, id), dev, chn, size, data);
}

static MI_S32 isp_get_by_id(const struct isp_by_id *e, u32 dev, u32 chn, u32 *size, void *data)
{
	if (!e)
		return -1;
	*size = e->len;
	return e->call(dev, chn, data);
}

MI_S32 MI_ISP_ALGO_GET_ALL(u32 dev, u32 chn, u32 id, u32 *size, void *data)
{
	return isp_get_by_id(isp_find(GET, ALGO, id), dev, chn, size, data);
}

MI_S32 MI_ISP_GET_ALL(u32 dev, u32 chn, u32 id, u32 *size, void *data)
{
	if (isp_algo_range(id))
		return MI_ISP_ALGO_GET_ALL(dev, chn, id, size, data);
	return isp_get_by_id(isp_find(GET, OUTER, id), dev, chn, size, data);
}

/* Each parameter set back to all zero, by item number. */
MI_S32 MI_ISP_API_Reset(u32 dev, u32 chn, u32 item)
{
	static const struct { uint8_t item; u32 len; isp_call call; } reset[] = {
#define R(item, name) { item, LEN_##name, MI_ISP_##name }
		R(0x01, IQ_SetFPN), R(0x02, IQ_SetRGBMatrix), R(0x03, IQ_SetSaturation), R(0x04, IQ_SetOBC),
		R(0x05, IQ_SetOBC_P1), R(0x06, IQ_SetFalseColor), R(0x07, IQ_SetCrossTalk), R(0x08, IQ_SetNRDeSpike),
		R(0x09, IQ_SetSharpness), R(0x0a, IQ_SetNR3D), R(0x0b, IQ_SetBrightness), R(0x0c, IQ_SetLightness),
		R(0x0d, IQ_SetContrast), R(0x0e, IQ_SetRGBGamma), R(0x0f, IQ_SetColorToGray), R(0x10, IQ_SetNRLuma),
		R(0x11, IQ_SetDefog), R(0x13, IQ_SetDynamicDP), R(0x14, IQ_SetHSV), R(0x15, IQ_SetWDR),
		R(0x16, IQ_SetRGBIR), R(0x17, IQ_SetYUVGamma), R(0x19, IQ_SetCOLORTRANS), R(0x1a, IQ_SetHDR),
		R(0x1b, IQ_SetEffect), R(0x1c, IQ_SetPFC), R(0x1d, IQ_SetNRChroma), R(0x1e, IQ_SetDEMOSAIC),
		R(0x1f, IQ_SetNR3D_P1), R(0x20, IQ_SetWDRCurveAdv), R(0x23, IQ_SetLSC), R(0x24, IQ_SetLSC_CTRL),
		R(0x26, IQ_SetALSC_CTRL),
#undef R
	};

	for (size_t i = 0; i < sizeof reset / sizeof *reset; i++) {
		if (reset[i].item == item) {
			void *zero = calloc(1, reset[i].len);
			MI_S32 rc = reset[i].call(dev, chn, zero);

			free(zero);
			return rc;
		}
	}
	return -1;
}

/* ---- the IQ file ---- */

/* The files' checksum: the sum of their bytes. */
u32 MI_ISP_API_CRC32(const uint8_t *data, u32 len)
{
	u32 sum = 0;

	while (len--)
		sum += *data++;
	return sum;
}

void MI_ISP_API_DUMP_PARAM(void)
{
}

MI_S32 MI_ISP_ALGO_API_DisableAllApi(void)
{
	return 0;
}

/* One command's helper: the call with its data copied from the command. */
static MI_S32 isp_copy_call(u32 dev, u32 chn, const void *from, u32 len, isp_call call)
{
	void *data = calloc(1, len);
	MI_S32 rc;

	memcpy(data, from, len);
	rc = call(dev, chn, data);
	free(data);
	return rc;
}

#define BIN(helper, name) \
	MI_S32 call_MI_ISP_##helper(u32 dev, u32 chn, void **in, u32 n) \
	{ return isp_copy_call(dev, chn, in[0], LEN_##name, MI_ISP_##name); }
#include "isp_bin.def"
#undef BIN

#define ISP_CLASS_SET 5 /* the commands' API class: a set call */

static const struct { uint16_t id; MI_S32 (*helper)(u32, u32, void **, u32); } isp_commands[] = {
#define BIN(helper, name) { ID_SET_##name, call_MI_ISP_##helper },
#include "isp_bin.def"
#undef BIN
};

/* A command: {u16 op; u16 n; u32 offset[n]; data}; argument i lies at offset[i] past the offsets. An op no call
 * takes is passed over with 0. */
MI_S32 MI_ISP_API_EXCUTE_CMD(u32 dev, u32 chn, u32 class, const uint16_t *cmd)
{
	u32 n = cmd[1];
	const u32 *offset = (const u32 *)(cmd + 2);

	for (size_t i = 0; class == ISP_CLASS_SET && i < sizeof isp_commands / sizeof *isp_commands; i++) {
		if (isp_commands[i].id == cmd[0]) {
			void *arg = (uint8_t *)cmd + 4 + 4 * n + (n ? offset[0] : 0);
			MI_S32 rc = n ? isp_commands[i].helper(dev, chn, &arg, n) : -1;

			if (rc == -1)
				printf("[%s] command 0x%x failed\n", __func__, cmd[0]);
			return rc;
		}
	}
	return 0;
}

/*
 * The IQ file in memory: a 0x20-byte head {?, version (major << 16 | minor), data length, checksum, key, ?,
 * checksum on (low byte), ?}, then records {key, class, length, command}. The major version must be the kernel's IQ
 * version; key 0 takes any file. Every record is applied; the answer is the first command that failed, else 0.
 */
MI_S32 MI_ISP_ALGO_API_CmdLoadBinFile(u32 dev, u32 chn, const u32 *file, u32 key)
{
	u32 version = file[1], left = file[2], sum = file[3], file_key = file[4];
	const uint8_t *rec = (const uint8_t *)(file + 8);
	u32 iq[3] = { 0 }; /* the kernel's: {?, major, minor} */
	MI_S32 rc, first = 0;

	if ((file[6] & 0xff) && MI_ISP_API_CRC32(rec, left) != sum) {
		printf("IQ file: checksum 0x%08x, the data sums to 0x%08x\n", sum, MI_ISP_API_CRC32(rec, left));
		return -1;
	}
	rc = MI_ISP_IQ_GetVersionInfo(dev, chn, iq);
	printf("IQ file: version %u.%u, the ISP's %u.%u\n", version >> 16, version & 0xffff, iq[1], iq[2]);
	if (version >> 16 != iq[1]) {
		printf("IQ file: the major version differs, not loaded\n");
		rc = -1;
	}
	if (key != 0 && file_key != key) {
		printf("IQ file: key %u, asked %u\n", file_key, key);
		return -1;
	}
	if (rc != 0)
		return rc;
	while (left != 0) {
		const u32 *r = (const u32 *)rec;

		if (left < 12 || r[2] > left - 12 || r[0] != file_key) {
			printf("IQ file: a record that does not fit (key %u, %u bytes)\n", r[0], left);
			return -1;
		}
		rc = MI_ISP_API_EXCUTE_CMD(dev, chn, r[1], (const uint16_t *)(r + 3));
		if (rc != 0 && first == 0)
			first = rc;
		left -= 12 + r[2];
		rec += 12 + r[2];
	}
	return first;
}

/* A whole file read into memory: its length, or -1. */
static long isp_read_file(const char *path, void **data)
{
	FILE *f = fopen(path, "rb");
	long len;

	if (!f) {
		printf("cannot open %s\n", path);
		return -1;
	}
	fseek(f, 0, SEEK_END);
	len = ftell(f);
	fseek(f, 0, SEEK_SET);
	*data = calloc(len + 0x20, 1); /* the head at least, zero past the end */
	fread(*data, 1, len, f);
	fclose(f);
	return len;
}

MI_S32 MI_ISP_API_CmdLoadBinFile(u32 dev, u32 chn, const char *path, u32 key)
{
	void *file;
	MI_S32 rc;

	if (isp_read_file(path, &file) < 0)
		return -1;
	MI_ISP_ALGO_API_DisableAllApi();
	rc = MI_ISP_ALGO_API_CmdLoadBinFile(dev, chn, file, key);
	printf(rc == 0 ? "IQ file %s loaded\n" : "IQ file %s: %d\n", path, rc);
	free(file);
	return rc;
}

/*
 * A calibration file: a head {version, data length, checksum, ?, ?}; a checksum is kept when the version's second
 * byte is set. The whole file goes to the item's control id.
 */
MI_S32 MI_ISP_ALGO_API_CmdLoadCaliData(u32 dev, u32 chn, u32 *cali, u32 len, u32 item)
{
	u32 size = cali[1];

	if ((cali[0] & 0xff00) && (size < 0x14 || size > len ||
				   MI_ISP_API_CRC32((const uint8_t *)(cali + 5), size - 0x14) != cali[2])) {
		printf("calibration: checksum 0x%08x does not match\n", cali[2]);
		return -1;
	}
	if (item >= sizeof isp_cali_id / sizeof *isp_cali_id) {
		printf("calibration: no item %u\n", item);
		return -1;
	}
	struct isp_api_hdr h = { sizeof h, len, isp_cali_id[item], chn, dev, 0 };

	return _MI_ISP_SetIspApiData(&h, cali);
}

MI_S32 MI_ISP_API_CmdLoadCaliData(u32 dev, u32 chn, u32 item, const char *path)
{
	void *cali;
	long len = isp_read_file(path, &cali);
	MI_S32 rc;

	if (len < 0)
		return -1;
	rc = MI_ISP_ALGO_API_CmdLoadCaliData(dev, chn, cali, len, item);
	printf(rc == 0 ? "calibration %s loaded\n" : "calibration %s: %d\n", path, rc);
	free(cali);
	return rc;
}
