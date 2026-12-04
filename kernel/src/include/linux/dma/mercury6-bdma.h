/* SPDX-License-Identifier: GPL-2.0 */
/* The Mercury6 BDMA's fill with a whole 32-bit pattern, beside dmaengine's memset of a byte. */
#ifndef _LINUX_DMA_MERCURY6_BDMA_H
#define _LINUX_DMA_MERCURY6_BDMA_H

#include <linux/dmaengine.h>

/* PATTERN repeated over LEN bytes at DST, its low byte first in memory; C is a channel of mercury6-bdma */
struct dma_async_tx_descriptor *mercury6_bdma_prep_fill(struct dma_chan *c, dma_addr_t dst, u32 pattern, size_t len,
							 unsigned long flags);

#endif
