/*
 * Mercury6 (SSC8836) EHCI platform definitions and core integration hooks.
 * Written for OpenMicroCam from hardware/ABI facts (GPL-2.0).
 */
#ifndef _OMC_M6_EHCI_H
#define _OMC_M6_EHCI_H

#include <linux/io.h>
#include <linux/string.h>
#include <linux/types.h>
#include "m6_usb.h"
#include <linux/platform_device.h>
#include <linux/dma-mapping.h>
#include <linux/dmapool.h>

/* The camera kernel exports memset but not __memzero (removed in its asm/string.h) */
#undef memset

/* Platform exports provided by the Mercury6 kernel and usbcore.ko */
extern void Chip_Flush_MIU_Pipe(void);
extern int Get_USB_VBUS_Pin(struct device_node *np);
extern void usb_bc_enable(struct usb_hcd *hcd, bool enable);

/* Convert a 32-bit EHCI register address inside a UHC bank to its RIU low-word address */
static inline void __iomem *m6_uhc_riu_addr(void __iomem *reg)
{
	unsigned long a = (unsigned long)reg;

	return (void __iomem *)((a & ~0xffUL) | ((a & 0xffUL) << 1));
}

/* The UHC addresses DRAM as MIU0 sees it: the CPU's bus address less MIU0's base on the bus. */
#define M6_MIU0_ON_BUS		0x20000000UL

static inline dma_addr_t m6_ehci_bus_to_miu(dma_addr_t bus)
{
	return bus - M6_MIU0_ON_BUS;
}

static inline dma_addr_t m6_ehci_miu_to_bus(dma_addr_t miu)
{
	return miu + M6_MIU0_ON_BUS;
}

/*
 * The kernel's DMA allocators give and take back bus addresses: EHCI's descriptors and frame list are allocated
 * through these, which hand out the MIU address the UHC is given and take that back.
 */
static inline void *m6_pool_alloc(struct dma_pool *pool, gfp_t flags, dma_addr_t *miu)
{
	void *mem = dma_pool_alloc(pool, flags, miu);

	if (mem)
		*miu = m6_ehci_bus_to_miu(*miu);
	return mem;
}

static inline void m6_pool_free(struct dma_pool *pool, void *mem, dma_addr_t miu)
{
	dma_pool_free(pool, mem, m6_ehci_miu_to_bus(miu));
}

static inline void *m6_coherent_alloc(struct device *dev, size_t size, dma_addr_t *miu, gfp_t flags)
{
	void *mem = dma_alloc_coherent(dev, size, miu, flags);

	if (mem)
		*miu = m6_ehci_bus_to_miu(*miu);
	return mem;
}

static inline void m6_coherent_free(struct device *dev, size_t size, void *mem, dma_addr_t miu)
{
	dma_free_coherent(dev, size, mem, m6_ehci_miu_to_bus(miu));
}

/* UHC interrupt bit for SOF/RXACTIVE hardware lockup condition */
#define M6_STS_ERR_RXACTIVE	BIT(6)

/* The device in the root hub's one port, above udev or udev itself; the root hub has no parent. */
static inline struct usb_device *m6_ehci_root_device(struct usb_device *udev)
{
	for (; udev->parent && udev->parent->parent; udev = udev->parent)
		;
	return udev;
}

/* Prototypes implemented in m6_ehci.c (included in ehci-hcd.c translation unit) */
static void m6_ehci_notify_rxactive(struct usb_hcd *hcd);
static int m6_ehci_monitor_start(void);
static void m6_ehci_monitor_stop(void);
int m6_ehci_register_drivers(void);
void m6_ehci_unregister_drivers(void);

#endif /* _OMC_M6_EHCI_H */
