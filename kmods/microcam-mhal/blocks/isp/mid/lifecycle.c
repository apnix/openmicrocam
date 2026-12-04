/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/* Opening and closing channel 0 with defaults, for the debug interface. */
#include <linux/module.h>
#include "mid.h"

/* Open channel 0 in @mode; the pixel format and the Bayer order are left to the sensor (-1). */
int CameraOpen(u32 mode)
{
	struct isp_open_attr attr = {
		.pixel = ~0u,
		.bayer = ~0u,
		.mode = mode,
	};

	return MhalCameraOpen(&attr);
}
EXPORT_SYMBOL(CameraOpen);

int CameraClose(void)
{
	return isp_mid_close_channel(0);
}
EXPORT_SYMBOL(CameraClose);
