/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * The MHAL front end mi_isp calls: instances, IRQ, capabilities and the power
 * switch, each a thin call into the camera entries below them. The MHAL entries
 * answer 1 for success and 0 for failure.
 */
#include <linux/module.h>
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <microcam_linux.h>
#include "mid.h"

#define ISP_CAPS	0x1b00

int CameraIspEnableIrq(u32 mode, u32 on)
{
	return DrvIsp_EnableIrq(DrvIsp_GetHandle(), mode, on);
}
EXPORT_SYMBOL(CameraIspEnableIrq);

int CameraIspCheckIrq(u32 mode, u32 *status)
{
	return DrvIsp_CheckIrq(DrvIsp_GetHandle(), mode, status);
}
EXPORT_SYMBOL(CameraIspCheckIrq);

int CameraIsp_GetIrqNum(u32 *irq)
{
	*irq = DrvIsp_GetIrqNum();
	return 0;
}
EXPORT_SYMBOL(CameraIsp_GetIrqNum);

u32 isp_mid_suspend_hw(void)
{
	return DrvIsp_Suspend();
}

int CameraIspConfigAckTie1(u32 channel, u32 on)
{
	void *isp = DrvIsp_GetHandle();
	struct isp_channel *ch = channel < ARRAY_SIZE(g_tIspMidHandler.channel) ? g_tIspMidHandler.channel[channel] : NULL;
	int rc = -1;

	mutex_lock(&g_tIspMidHandler.process_lock.lock);
	if (ch) {
		ch->inout.ack_tie = on != 0;
		DrvIsp_ConfigAckTie1(isp, on != 0);
		rc = 0;
	} else {
		mid_log(2, "isp: ack tie on channel %u, which is not open\n", channel);
	}
	mutex_unlock(&g_tIspMidHandler.process_lock.lock);
	return rc;
}
EXPORT_SYMBOL(CameraIspConfigAckTie1);

/* Power on with the command queue service, and back. */
int CameraInit(void)
{
	DrvIsp_Resume();
	return isp_cmdq_acquire();
}
EXPORT_SYMBOL(CameraInit);

u32 CameraDeInit(void)
{
	isp_cmdq_release();
	return isp_mid_suspend_hw();
}
EXPORT_SYMBOL(CameraDeInit);

int MHalVpeCreateIspInstance(const struct isp_mem_ops *ops, const struct isp_instance_id *id,
			     struct isp_instance **instance)
{
	struct isp_instance *inst = kvzalloc(sizeof(*inst), GFP_KERNEL);

	*instance = inst;
	*inst = (struct isp_instance){ .dev = id->dev, .memory = *ops, .channel = id->channel };
	if (!isp_mid_riu)
		isp_mid_riu = isp_mid_riu_base();
	isp_vpe_users++;
	return 1;
}
EXPORT_SYMBOL(MHalVpeCreateIspInstance);

int MHalVpeDestroyIspInstance(struct isp_instance *instance)
{
	isp_mid_close_channel(instance->channel);
	kvfree(instance);
	if (isp_vpe_users)
		isp_vpe_users--;
	return 1;
}
EXPORT_SYMBOL(MHalVpeDestroyIspInstance);

int MHalVpeIspDbgLevel(const u8 *level)
{
	isp_mid_log_flags = *level;
	return 1;
}
EXPORT_SYMBOL(MHalVpeIspDbgLevel);

int MHalVpeIspRotationConfig(struct isp_instance *instance, const u32 *rotation)
{
	if (!instance || !rotation) {
		mid_log(2, "isp: rotation without an instance or a value\n");
		return 0;
	}
	instance->rotation = *rotation;
	mid_log(8, "isp: rotation %u\n", instance->rotation);
	return 1;
}
EXPORT_SYMBOL(MHalVpeIspRotationConfig);

int MHalVpeIspGetIrqNum(u32 dev, u32 *irq)
{
	int ok;

	mutex_lock(&isp_mid_mutex);
	ok = CameraIsp_GetIrqNum(irq) == 0;
	mutex_unlock(&isp_mid_mutex);
	mid_log(8, "isp: IRQ %u\n", *irq);
	return ok;
}
EXPORT_SYMBOL(MHalVpeIspGetIrqNum);

int MHalVpeIspEnableIrq(u32 context, u32 mode, u32 on)
{
	int ok;

	mutex_lock(&isp_mid_mutex);
	ok = CameraIspEnableIrq(mode, on) == 0;
	mutex_unlock(&isp_mid_mutex);
	mid_log(8, "isp: IRQ mode %x %s\n", mode, on ? "on" : "off");
	return ok;
}
EXPORT_SYMBOL(MHalVpeIspEnableIrq);

/* The IRQ is acknowledged in CheckIrq; here nothing is left to clear. */
int MHalVpeIspClearIrq(u32 context, u32 mode)
{
	return 1;
}
EXPORT_SYMBOL(MHalVpeIspClearIrq);

u32 MHalVpeIspCheckIrq(u32 context, u32 mode)
{
	u32 status = 0;

	if (CameraIspCheckIrq(mode, &status))
		mid_log(2, "isp: IRQ check mode %x failed\n", mode);
	return status;
}
EXPORT_SYMBOL(MHalVpeIspCheckIrq);

/*
 * Open the instance's channel for its input: YUV, Bayer from memory, or realtime
 * from the VIF; the HDR mode picks the HDR variant. Answers 1 when the open succeeds.
 */
static int _MHalIspInit(struct isp_instance *instance, u32 input, u32 pixel, u32 precision,
			u32 width, u32 height)
{
	struct isp_open_attr attr = {
		.dev = instance->dev,
		.width = width,
		.height = height,
		.bayer = isp_mid_bayer_order(pixel),
		.pixel = isp_mid_bits_per_pixel(pixel, precision, input, instance->fbc),
		.yuv_order = isp_mid_yuv_order(pixel),
		.hdr = instance->hdr,
		.memory = &instance->memory,
		.channel = instance->channel,
		/* The full frame in both size pairs; the words between stay 0. */
		.crop_x = width,
		.crop_y = height,
		.out_w = width,
		.out_h = height,
		.sensor = instance->sensor,
		.wdma = instance->wdma,
		.nr3d = instance->nr3d,
		.rotation = instance->rotation,
		.ack_tie = instance->ack_tie,
		.early = instance->early,
	};
	bool hdr = instance->hdr != 0 && instance->hdr != 3;
	int ok = 0;

	if (attr.pixel == (u32)-1) {
		mid_log(2, "isp: pixel format %u cannot be opened\n", pixel);
		return 0;
	}
	mutex_lock(&isp_mid_mutex);
	switch (input) {
	case ISP_INPUT_YUV:
		attr.mode = ISP_OPEN_YUV;
		break;
	case ISP_INPUT_BAYER:
		attr.mode = hdr ? ISP_OPEN_BAYER_HDR : ISP_OPEN_BAYER;
		break;
	case ISP_INPUT_VIF:
		if (instance->hdr > 4) {
			mid_log(2, "isp: HDR mode %u is not supported\n", instance->hdr);
			goto out;
		}
		attr.mode = hdr ? ISP_OPEN_REALTIME_HDR : ISP_OPEN_REALTIME;
		if (hdr)
			attr.open_imi = instance->imi;
		break;
	default:
		goto out;
	}
	ok = MhalCameraOpen(&attr) == 0;
out:
	mutex_unlock(&isp_mid_mutex);
	return ok;
}

/*
 * Take the input's settings into the instance and open its channel. The MHAL numbers
 * of the sensor and the WDMA start at 1 (0: none); the instance keeps them from 0.
 */
int MHalVpeIspInputConfig(struct isp_instance *instance, const struct isp_input_cfg *cfg)
{
	if (!instance) {
		mid_log(2, "isp: input config without an instance\n");
		return 0;
	}
	if (!cfg->input) {
		mid_log(2, "isp: input config without an input type\n");
		return 0;
	}
	instance->x = 0;
	instance->y = 0;
	instance->width = cfg->width;
	instance->height = cfg->height;
	instance->input = cfg->input;
	instance->pixel = cfg->pixel;
	instance->precision = cfg->precision;
	instance->hdr = cfg->hdr;
	instance->nr3d = cfg->nr3d;
	/* Sensors and WDMAs are numbered from 1; 0 is none, a sensor past 8 the first. */
	if (!cfg->sensor)
		instance->sensor = -1;
	else
		instance->sensor = cfg->sensor <= 8 ? (s32)cfg->sensor - 1 : 0;
	instance->wdma = cfg->wdma >= 1 && cfg->wdma <= 16 ? (s32)cfg->wdma - 1 : -1;
	instance->ack_tie = cfg->ack_tie;
	instance->fbc = cfg->fbc;
	instance->imi = cfg->imi;
	mid_log(8, "isp: input %ux%u, type %u\n", instance->width, instance->height, instance->input);
	if (instance->input > ISP_INPUT_VIF)
		return 1;
	return _MHalIspInit(instance, instance->input, instance->pixel, instance->precision,
			    instance->width, instance->height);
}
EXPORT_SYMBOL(MHalVpeIspInputConfig);

int MHalVpeIspInputClose(struct isp_instance *instance)
{
	mutex_lock(&isp_mid_mutex);
	isp_mid_close_channel(instance->channel);
	mutex_unlock(&isp_mid_mutex);
	return 0;
}
EXPORT_SYMBOL(MHalVpeIspInputClose);

bool MHalVpeIspConfigAckTie1(struct isp_instance *instance, u8 ack_tie)
{
	instance->ack_tie = ack_tie != 0;
	return CameraIspConfigAckTie1(instance->channel, ack_tie) == 0;
}
EXPORT_SYMBOL(MHalVpeIspConfigAckTie1);

int MHalVpeIspGetCaps(struct isp_instance *instance, u32 *caps)
{
	if (!instance)
		return 0;
	*caps = ISP_CAPS;
	return 1;
}
EXPORT_SYMBOL(MHalVpeIspGetCaps);

/* A sensor's early parameters with a size are kept for open; one without clears them. */
int MHalVpeIspSnrEarlyInitParam(struct isp_instance *instance, const struct isp_early_attr *attr)
{
	if (!instance)
		return 0;
	if (attr->size) {
		instance->early = *attr;
		return 1;
	}
	memset(&instance->early, 0, sizeof(instance->early));
	return 0;
}
EXPORT_SYMBOL(MHalVpeIspSnrEarlyInitParam);

int MHalVpeIspInit(void)
{
	int ok;

	if (isp_vpe_up)
		return 1;
	ok = CameraInit() == 0;
	if (!ok)
		mid_log(2, "isp: power on failed\n");
	isp_vpe_up = 1;
	return ok;
}
EXPORT_SYMBOL(MHalVpeIspInit);

int MHalVpeIspDeInit(void)
{
	if (isp_vpe_up) {
		CameraDeInit();
		isp_vpe_up = 0;
	}
	return 1;
}
EXPORT_SYMBOL(MHalVpeIspDeInit);
