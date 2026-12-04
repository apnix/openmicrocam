/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/* Questions the parts ask about an open: its mode, its input, where its sensor enters the VIF. */
#include "mid.h"

/* Open modes 2, 3 (Bayer) and 5 (YUV) are frame mode; 0 and 1 are realtime. */
int isp_mid_is_frame_mode(u32 mode)
{
	return mode == ISP_OPEN_BAYER || mode == ISP_OPEN_BAYER_HDR || mode == ISP_OPEN_YUV;
}

/* HDR types 1 and 3 run the second pipe. */
int isp_mid_uses_hdr_pipe(u32 hdr)
{
	return (hdr | 2) == 3;
}

int isp_mid_is_rgbir(u32 bayer)
{
	return bayer <= 7;
}

static bool nr3d_on(u32 nr3d)
{
	return nr3d >= 1 && nr3d <= 4;
}

int isp_mid_uses_post_nr3d(u32 hdr, u32 nr3d)
{
	return DrvIsp_IsHwPost3DNR() || isp_mid_uses_hdr_pipe(hdr) || nr3d_on(nr3d);
}

int isp_mid_uses_gamma_16_to_12(u32 hdr, u32 nr3d, u32 input)
{
	return isp_mid_uses_hdr_pipe(hdr) || nr3d_on(nr3d) || input == 3;
}

/* Pixel formats 4 and 5 are YUV whatever the channel; otherwise the channel says. */
int isp_mid_uses_yuv(u32 pixel, const struct isp_channel *ch)
{
	if (pixel == 4 || pixel == 5)
		return 1;
	if (!ch)
		return 0;
	return ch->inout.yuv || ch->mode == ISP_OPEN_YUV;
}

int isp_mid_sensor_is_bound(u32 sensor)
{
	return sensor < 4 && DrvSensorExist(sensor) == 0;
}

u32 isp_mid_count_open_channels(void)
{
	u32 i, n = 0;

	for (i = 0; i < ARRAY_SIZE(g_tIspMidHandler.channel); i++)
		if (g_tIspMidHandler.channel[i] && g_tIspMidHandler.channel[i]->opened)
			n++;
	return n;
}

/* Sensor pad -> VIF group -> VIF device -> VIF channel; -1 without a sensor. */
u32 isp_mid_sensor_to_vif(u32 sensor)
{
	u8 group = 0, dev = 0, vif = 0;

	if (isp_skip_flags & 1)
		return 0;
	if (!isp_mid_sensor_is_bound(sensor))
		return (u32)-1;
	DrvVif_SNRPad2GroupID((u8)sensor, &group, NULL);
	DrvVif_Group2DevID(group, &dev);
	DrvVif_Dev2ChnID(dev, &vif);
	return vif;
}

s32 isp_mid_channel_to_vif(const struct isp_channel *ch)
{
	s32 vif;

	if (!ch)
		return -1;
	vif = ch->vif;
	return vif == -1 ? (s32)isp_mid_sensor_to_vif(ch->sensor) : vif;
}

u32 isp_mid_ext_wdma_is_420(void)
{
	return DrvIsp_IsExtWdma420();
}

/* MHAL pixel formats: 0x2a-0x35 are the twelve Bayer orders; 14-16 the YUV orders. */
#define PIXEL_BAYER	0x2a

int isp_mid_bits_per_pixel(u32 pixel, u32 precision, u32 input, u32 fbc)
{
	static const s8 bayer_bpp[] = { 1, 2, 3, 3 };	/* precision 1..4 */
	int bpp;

	if (pixel <= 0x10)
		bpp = pixel == 0 || pixel >= 14 ? 4 : pixel == 11 ? 5 : -1;
	else if (pixel - PIXEL_BAYER < 12)
		bpp = precision - 1 < ARRAY_SIZE(bayer_bpp) ? bayer_bpp[precision - 1] : 0;
	else
		bpp = -1;
	if (fbc && input == ISP_INPUT_BAYER && (bpp == 1 || bpp == 2))
		bpp = 6;
	return bpp;
}

u32 isp_mid_bayer_order(u32 pixel)
{
	return pixel - PIXEL_BAYER < 12 ? pixel - PIXEL_BAYER : (u32)-1;
}

u32 isp_mid_yuv_order(u32 pixel)
{
	return pixel >= 14 && pixel <= 16 ? pixel - 13 : 0;
}
