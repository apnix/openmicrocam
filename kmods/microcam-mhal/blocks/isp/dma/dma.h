/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#ifndef MICROCAM_MHAL_ISP_DMA_H
#define MICROCAM_MHAL_ISP_DMA_H

#include "../hal/hal.h"

/*
 * [R isp-1-hal.md §7, §8] The DMA engines, 3DNR, rotation, motion, NE and WDR helpers.
 * Registers are named as in the specification; dma_set() turns register r into
 * element 2 r of the bank, the unit hal's isp_hal_write_mask takes.
 */
enum {
	DMA_SLOT_RDMA0 = 42, DMA_SLOT_RDMA1 = 43,
	DMA_SLOT_132B = 23, DMA_SLOT_132C = 24, DMA_SLOT_132D = 25,
	DMA_SLOT_ENGINES = 65,		/* rotation, motion and NE */
};

static inline void dma_set(u16 *bank, u32 reg, u32 value, u32 mask)
{
	isp_hal_write_mask(bank, 2 * reg, value, mask);
}

/* Bits 4..23 of a DMA address and bits 20..31, the two registers every engine takes. */
static inline void dma_set_addr(u16 *bank, u32 reg, u32 addr)
{
	dma_set(bank, reg, (addr & 0xfffff) >> 4, 0xffff);
	dma_set(bank, reg + 1, addr >> 20, 0xfff);
}

/* A driver node names a DMA (1–15, else 0) and, for 1–3, the pipe [R isp-1-hal.md §7.1]. */
static inline void dma_node(u32 node, u32 *dma, u32 *pipe)
{
	*dma = node >= 1 && node <= 15 ? node : 0;
	*pipe = node >= 1 && node <= 3 ? node : 0;
}

static inline struct isp_hal *dma_hal(void *isp)
{
	return ((struct isp_drv *)isp)->hal;
}

static inline u32 dma_min(u32 value, u32 limit)
{
	return value < limit ? value : limit;
}

static inline s32 dma_smin(s32 value, s32 limit)
{
	return value < limit ? value : limit;
}

u16 *dma_wdma(struct isp_hal *hal, u32 wdma);
u16 *dma_rdma(struct isp_hal *hal, u32 rdma);

/* the WDMA and RDMA engines (engine.c) */
void wdma_enable(struct isp_hal *hal, u32 wdma, u32 on, u32 direct);
void wdma_reset(struct isp_hal *hal, u32 wdma);
void wdma_layout(struct isp_hal *hal, u32 wdma, u32 format, s32 width, u32 height);
int wdma_address(struct isp_hal *hal, u32 wdma, u32 addr);
int wdma_address_ex(struct isp_hal *hal, u32 wdma, u32 addr, u32 index);
void wdma_requests(struct isp_hal *hal, u32 wdma, u32 high, u32 threshold, u32 high_threshold, u32 burst);
void wdma_auto(struct isp_hal *hal, u32 wdma, u32 on);
void wdma_status_clear(struct isp_hal *hal, u32 wdma);
void wdma_trigger(struct isp_hal *hal, u32 wdma);
void wdma_line_count(struct isp_hal *hal, u32 wdma, u32 line);
void wdma_dummy(struct isp_hal *hal, u32 wdma, u32 value);
void wdma_index_mode(struct isp_hal *hal, u32 wdma, u32 on);
void wdma_msb_pack(struct isp_hal *hal, u32 wdma, u32 on);
void wdma_store_mode(struct isp_hal *hal, u32 wdma, bool on);
int wdma_fbc(struct isp_hal *hal, u32 wdma, u32 on);
void rdma_auto(struct isp_hal *hal, u32 rdma, u32 on);
void rdma_layout(struct isp_hal *hal, u32 rdma, u32 format, s32 width, u32 height, u32 pitch, u32 start);
int rdma_address(struct isp_hal *hal, u32 rdma, u32 addr);
int rdma_address_ex(struct isp_hal *hal, u32 rdma, u32 addr, u32 index);
void rdma_ring(struct isp_hal *hal, u32 rdma, u32 on);
void rdma_ring_lines(struct isp_hal *hal, u32 rdma, s32 lines);

int isp_dma_read_trigger_source(struct isp_hal *hal, u32 rdma, u32 mode);

/* stats's: the RGB-IR monitor the borrowed WDMA's mode 8 turns on */
int isp_stats_hw_enable_rgbir_monitor(struct isp_hal *hal);

/* 3DNR, rotation, motion and NE (engines.c) */
int dnr_arrangement(struct isp_hal *hal, u32 mode);
void rot_ring(struct isp_hal *hal, u32 on, s32 count);
void rot_engine(struct isp_hal *hal, u32 on);
void ne_enable(struct isp_hal *hal, u32 on);
u32 isp_dma_nr3d_slot(struct isp_hal *hal);
u32 isp_dma_rotator_base(struct isp_hal *hal);

/* engines.c */
struct isp_hal;
int isp_dma_set_noise_stats_address(struct isp_hal *hal, u32 addr);

#endif
