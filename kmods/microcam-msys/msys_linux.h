// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_msys — the border with Linux: what differs between the stock 4.9.227 kernel and the current one (7.3)
 * for msys alone is said here, what our modules share in microcam_linux.h.
 */
#ifndef MICROCAM_MSYS_LINUX_H
#define MICROCAM_MSYS_LINUX_H

#include <linux/version.h>
#include <linux/mm.h>
#include <linux/device.h>
#include <linux/dmaengine.h>
#include <microcam_linux.h>

/* the page behind a user address, held for the caller (the stock kernel keeps it held) */
static inline long msys_user_page(unsigned long addr, struct page **page)
{
	long n;

#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 8, 0)
	down_read(&current->mm->mmap_sem);
	n = get_user_pages(addr, 1, FOLL_WRITE, page, NULL);
	up_read(&current->mm->mmap_sem);
#else
	mmap_read_lock(current->mm);
	n = get_user_pages(addr, 1, FOLL_WRITE, page);
	mmap_read_unlock(current->mm);
#endif
	return n;
}

/* the boot time stamps are the platform's: the stock kernel exports only the stamp, its printer is found by name */
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 0, 0)
#include <linux/kallsyms.h>
void recode_timestamp(int line, const char *name);
static inline void recode_show(void)
{
	void (*show)(void) = (void (*)(void))kallsyms_lookup_name("recode_show");

	if (show)
		show();
}
#else
#include <soc/mstar/mercury6-boottime.h>
#endif

/* the 32-bit fill is mercury6-bdma's, ours: the stock kernel has no such provider */
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 0, 0)
static inline struct dma_async_tx_descriptor *mercury6_bdma_prep_fill(struct dma_chan *c, dma_addr_t dst, u32 pattern,
								     size_t len, unsigned long flags)
{
	return NULL;
}
#else
#include <linux/dma/mercury6-bdma.h>
#endif

#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 10, 0)
static inline struct dma_async_tx_descriptor *dmaengine_prep_dma_memcpy(struct dma_chan *ch, dma_addr_t dst,
									dma_addr_t src, size_t len, unsigned long flags)
{
	return ch->device->device_prep_dma_memcpy(ch, dst, src, len, flags);
}
#endif

#endif
