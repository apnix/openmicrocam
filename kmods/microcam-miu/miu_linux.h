// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_miu — the border with Linux: what differs between the stock 4.9.227 kernel and the current one (7.3)
 * is said here and nowhere else.
 */
#ifndef MICROCAM_MIU_LINUX_H
#define MICROCAM_MIU_LINUX_H

#include <linux/version.h>
#include <linux/platform_device.h>

#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 1, 0)
static inline void __iomem *miu_map(struct platform_device *pdev, unsigned int n)
{
	return devm_ioremap_resource(&pdev->dev, platform_get_resource(pdev, IORESOURCE_MEM, n));
}
#else
#define miu_map			devm_platform_ioremap_resource
#endif

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 11, 0)
#define MIU_REMOVE_RET		int
#define MIU_REMOVE_OK		0
#else
#define MIU_REMOVE_RET		void
#define MIU_REMOVE_OK
#endif

#endif
