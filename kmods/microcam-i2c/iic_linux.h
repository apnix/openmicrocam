// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_i2c — the border with Linux: what differs between the stock 4.9.227 kernel and the
 * current one (7.3) is said here and nowhere else.
 */
#ifndef MICROCAM_IIC_LINUX_H
#define MICROCAM_IIC_LINUX_H

#include <linux/version.h>
#include <linux/platform_device.h>
#include <microcam_linux.h>

#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 0, 0)

/* 4.9: the stock padmux driver may own the I2C pads. */
#define IIC_XFER		master_xfer
#define IIC_REMOVE_RET		int
#define IIC_REMOVE_OK		0

int mdrv_padmux_active(void);
int mdrv_padmux_getpad(int mode);

/* The stock padmux driver set this port's pads itself (its mode id 0x60000 + port << 8). */
static inline bool iic_pads_taken(unsigned int port)
{
	return mdrv_padmux_active() && mdrv_padmux_getpad(0x60000 + (port << 8)) != 0xffff;
}

#else

/* The current kernel: the pads are the pin controller's, set from the device's pinctrl states before probe. */
#define IIC_XFER		xfer
#define IIC_REMOVE_RET		void
#define IIC_REMOVE_OK

static inline bool iic_pads_taken(unsigned int port)
{
	return true;
}

#endif

#endif
