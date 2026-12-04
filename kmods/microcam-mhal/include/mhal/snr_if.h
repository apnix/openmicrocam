/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#ifndef MHAL_SNR_IF_H
#define MHAL_SNR_IF_H

#include <linux/types.h>

/*
 * One plane of a sensor pad as SNR reports it to the ISP, to MI and to its sysfs [R mhal-csi-snr.md §3.7]. MI takes it
 * through the exported DrvSensorGetPlaneInfo, so its layout is the interface's.
 */
struct snr_plane_info {
	u32 pad;
	u32 crop_w, crop_h;		/* the sensor's output */
	u32 fps_max, fps_min;
	u32 crop_x, crop_y;
	u32 bayer;			/* phase RG GR BG GB */
	u32 rgbir;			/* pattern 0 … 7, 8 none */
	u32 precision;			/* the driver's data precision */
	u32 vc_count;			/* MIPI: the HDR virtual channels; 0 on other buses */
	u32 gain_delay, shutter_delay;	/* frames the sensor takes to apply a gain, a shutter */
	u32 gain_ctrl_num, shutter_ctrl_num;
	char name[32];
	u32 shutter;			/* µs */
	u32 gain, comp_gain;		/* × 1024 */
	u32 yuv_order;			/* MIPI: 2 for the driver's YUV order 0, 0 for 1; 2 on other buses */
	u8 data_format;			/* MIPI: the driver's data format (1 RAW); parallel: 1 for Bayer; else 0 */
};

int DrvSensorGetPlaneInfo(u32 pad, u32 plane, struct snr_plane_info *out);
int DrvSensorGetPlaneInfoByChn(u32 chn, struct snr_plane_info *out);

#endif
