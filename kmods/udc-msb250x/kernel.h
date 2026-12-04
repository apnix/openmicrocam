/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The kernel interfaces this driver uses that differ between the camera's 4.9.227 and our 7.3: each difference is
 * written here once, in the current kernel's terms, and the rest of the driver uses only those.
 */
#ifndef UDC_KERNEL_H
#define UDC_KERNEL_H

#include <linux/version.h>
#include <linux/usb/ch9.h>

#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 15, 0)
/* the USB-IF test selectors of SET_FEATURE(TEST_MODE), named without the USB_ prefix before 4.15 */
#define USB_TEST_J		TEST_J
#define USB_TEST_K		TEST_K
#define USB_TEST_SE0_NAK	TEST_SE0_NAK
#define USB_TEST_PACKET		TEST_PACKET
#endif

#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 0, 0)
/* the data of a request the controller will read reaches the DRAM: the 4.9 kernel's own cache clean of the
 * buffer, then its drain of the MIU write pipe */
extern void Chip_Flush_Cache_Range(unsigned long start, unsigned long size);
extern void Chip_Flush_MIU_Pipe(void);
#define flush_for_device(buf, len) \
	do { Chip_Flush_Cache_Range((unsigned long)(buf), (len)); Chip_Flush_MIU_Pipe(); } while (0)
#else
/* usb_gadget_map_request has cleaned the buffer from the cache; the heavy barrier drains the MIU write pipe (the
 * platform's soc_mb, mach-mstar) */
#define flush_for_device(buf, len) mb()
#endif

#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 0, 0)
/* the 4.9 kernel's DMA API gives a request's physical address; the controller wants its MIU address */
#define UDC_DMA_TRANSLATE	1
#else
/* the bus's dma-ranges (our device tree) give the MIU address */
#define UDC_DMA_TRANSLATE	0
#endif

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 11, 0)
/* a platform driver's remove returned an int, which the driver core never read */
#define udc_remove_t	int
#define UDC_REMOVED		0
#else
#define udc_remove_t	void
#define UDC_REMOVED
#endif

#endif
