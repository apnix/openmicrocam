/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#include <linux/errno.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include "stats.h"

struct stats_region_desc { u32 offset, size; };

#define REGION(member) { offsetof(struct isp_stats_area, member), \
			 sizeof(((struct isp_stats_area *)0)->member) }

static const struct stats_region_desc stats_regions[] = {
	[STAT_AE] = REGION(ae),
	[STAT_AE1] = { 0, 0 },
	[STAT_AWB] = REGION(awb),
	[STAT_HIST0] = REGION(histogram[0]),
	[STAT_HIST1] = REGION(histogram[1]),
	[STAT_AF] = REGION(af),
	[STAT_AWB_SHORT] = REGION(awb_short),
	[STAT_HIST_SHORT] = REGION(histogram_short),
	[STAT_RGBIR] = REGION(rgbir),
	[STAT_NE] = REGION(ne),
};

static void stats_address(struct isp_hal *hal, u32 bank, u32 reg, u32 miu, u16 high_mask)
{
	u16 *base = hal->bank[bank];

	isp_hal_write_mask(base, reg, (miu >> 4) & 0xffff, 0xffff);
	isp_hal_write_mask(base, reg + 2, (miu & 0x7fffffff) >> 20, high_mask);
}

static int isp_stats_hw_set_ae_address(struct isp_hal *hal, u32 miu)
{
	stats_address(hal, ISP_SLOT_131B, 0x10, miu, 0xfff);
	return 0;
}

static int isp_stats_hw_set_awb_address(struct isp_hal *hal, u32 miu)
{
	stats_address(hal, ISP_SLOT_131B, 0x14, miu, 0xfff);
	return 0;
}

static int isp_stats_hw_set_histogram_address(struct isp_hal *hal, u32 miu)
{
	stats_address(hal, ISP_SLOT_131B, 0x18, miu, 0xfff);
	return 0;
}

static int isp_stats_hw_set_af_address(struct isp_hal *hal, u32 miu)
{
	stats_address(hal, 9, 0xc2, miu, 0xfff);
	return 0;
}

static int isp_stats_hw_set_rgbir_address(struct isp_hal *hal, u32 miu)
{
	stats_address(hal, 7, 0x50, miu, 0xffff);
	return 0;
}

static u32 isp_stats_hw_memory_size(void)
{
	return sizeof(struct isp_stats_area);
}

static void isp_stats_hw_assign_memory(struct isp_hal *hal, u32 va, u32 miu)
{
	if (!va || !miu)
		return;

	hal->stats_va = va;
	isp_stats_hw_set_ae_address(hal, miu + stats_regions[STAT_AE].offset);
	isp_stats_hw_set_awb_address(hal, miu + stats_regions[STAT_AWB].offset);
	isp_stats_hw_set_histogram_address(hal, miu + stats_regions[STAT_HIST0].offset);
	isp_stats_hw_set_af_address(hal, miu + stats_regions[STAT_AF].offset);
	isp_stats_hw_set_rgbir_address(hal, miu + stats_regions[STAT_RGBIR].offset);
	isp_dma_set_noise_stats_address(hal, miu + stats_regions[STAT_NE].offset);
}

static u32 region_address(u32 base, enum stats_region region)
{
	return base && stats_regions[region].size ? base + stats_regions[region].offset : 0;
}

static u32 hal_region(const struct isp_hal *hal, enum stats_region region)
{
	return region_address(hal ? hal->stats_va : 0, region);
}

static enum stats_region histogram_region(u32 slot)
{
	switch (slot) {
	case 1:
		return STAT_HIST1;
	case 2:
		return STAT_HIST_SHORT;
	default:
		return STAT_HIST0;
	}
}

u32 isp_stats_hw_ae_offset(u32 slot)
{
	return stats_regions[STAT_AE].offset;
}

static u32 isp_stats_hw_awb_offset(u32 slot)
{
	return stats_regions[slot == 1 ? STAT_AWB_SHORT : STAT_AWB].offset;
}

static u32 isp_stats_hw_histogram_offset(u32 slot)
{
	return stats_regions[histogram_region(slot)].offset;
}

u32 isp_stats_hw_ae_size(void)
{
	return stats_regions[STAT_AE].size;
}

u32 isp_stats_hw_ae_buffer(const struct isp_hal *hal, u32 slot)
{
	return hal_region(hal, slot == 1 ? STAT_AE1 : STAT_AE);
}

u32 isp_stats_hw_awb_size(void)
{
	return stats_regions[STAT_AWB].size;
}

u32 isp_stats_hw_awb_buffer(const struct isp_hal *hal, u32 slot)
{
	return hal_region(hal, slot == 1 ? STAT_AWB_SHORT : STAT_AWB);
}

u32 isp_stats_hw_histogram_size(void)
{
	return stats_regions[STAT_HIST0].size;
}

u32 isp_stats_hw_histogram_buffer(const struct isp_hal *hal, u32 slot)
{
	return hal_region(hal, histogram_region(slot));
}

u32 isp_stats_hw_af_size(void)
{
	return stats_regions[STAT_AF].size;
}

u32 isp_stats_hw_af_offset(void)
{
	return stats_regions[STAT_AF].offset;
}

u32 isp_stats_hw_af_buffer(const struct isp_hal *hal)
{
	return hal_region(hal, STAT_AF);
}

u32 isp_stats_hw_rgbir_size(void)
{
	return stats_regions[STAT_RGBIR].size;
}

u32 isp_stats_hw_rgbir_offset(void)
{
	return stats_regions[STAT_RGBIR].offset;
}

u32 isp_stats_hw_rgbir_buffer(const struct isp_hal *hal)
{
	return hal_region(hal, STAT_RGBIR);
}

u32 isp_stats_hw_noise_size(void)
{
	return stats_regions[STAT_NE].size;
}

u32 isp_stats_hw_noise_offset(void)
{
	return stats_regions[STAT_NE].offset;
}

u32 isp_stats_hw_noise_buffer(const struct isp_hal *hal)
{
	return hal_region(hal, STAT_NE);
}

u32 DrvIsp_HWBufferAllocSize(void)
{
	return isp_stats_hw_memory_size();
}
EXPORT_SYMBOL(DrvIsp_HWBufferAllocSize);

u32 DrvIsp_HWBufferAssign(void *isp, u32 miu, void *va)
{
	struct isp_drv *drv = isp;

	drv->stats_miu = ALIGN(miu, 16);
	drv->stats_va = ALIGN((u32)va, 16);
	isp_stats_hw_assign_memory(drv->hal, drv->stats_va, drv->stats_miu);
	return 0;
}
EXPORT_SYMBOL(DrvIsp_HWBufferAssign);

u32 DrvIsp_AWB_SwitchHwBuffForHdrPipe(void *isp, int long_frame)
{
	struct isp_drv *drv = isp;

	if (!drv->stats_va)
		return -1;

	isp_stats_hw_set_awb_address(drv->hal, drv->stats_miu + isp_stats_hw_awb_offset(!long_frame));
	return 0;
}
EXPORT_SYMBOL(DrvIsp_AWB_SwitchHwBuffForHdrPipe);

u32 DrvIsp_GetStatisBufInfo(void *isp, void *out)
{
	struct isp_drv *drv = isp;
	u32 *addresses = out;
	unsigned int i;

	if (!drv || !addresses)
		return -1;

	for (i = 0; i < ARRAY_SIZE(stats_regions); i++)
		addresses[i] = hal_region(drv->hal, i);
	return 0;
}
EXPORT_SYMBOL(DrvIsp_GetStatisBufInfo);

u32 DrvIsp_BufferPtrAssign(void *isp, int base, int *out, u32 unused)
{
	struct isp_drv *drv = isp;
	unsigned int i;

	if (!out)
		return -1;

	for (i = 0; i < ARRAY_SIZE(stats_regions); i++)
		out[i] = hal_region(drv->hal, i) ? ALIGN((u32)base, 16) + stats_regions[i].offset : 0;
	return 0;
}
EXPORT_SYMBOL(DrvIsp_BufferPtrAssign);

u32 DrvIsp_CopyStatisBufInfo(void *isp, void **out)
{
	struct isp_drv *drv = isp;
	u32 region;

	if (!drv || !out)
		return -1;
	for (region = 0; region < STAT_COUNT; region++) {
		u32 source = hal_region(drv->hal, region);

		if (source && out[region])
			memcpy(out[region], (const void *)source, stats_regions[region].size);
	}
	return 0;
}
EXPORT_SYMBOL(DrvIsp_CopyStatisBufInfo);

/* This revision has no software-selectable statistics MIU route. */
int isp_stats_hw_select_mload_miu(void)
{
	return 0;
}

int isp_stats_hw_select_miu(void)
{
	return 0;
}

void DrvIsp_StatisticsMloadMiuSel(void *isp)
{
}
EXPORT_SYMBOL(DrvIsp_StatisticsMloadMiuSel);

void DrvIsp_Statistics1MiuSel(void *isp, u32 miu)
{
}
EXPORT_SYMBOL(DrvIsp_Statistics1MiuSel);

int isp_mid_is_frame_mode(u32 mode);
int isp_mid_alloc_dma(u32 owner, const void *ops, const char *tag, u32 size,
			 u32 *phys, void **va, u32 *miu, u8 cached);
int isp_mid_free_dma(u32 owner, u32 miu, void *va, u32 size);
void *isp_pool_create(u32 slots, u32 size, u32 phys, void *va, u32 miu);
void isp_pool_destroy(void *pool);
void *isp_pool_take(void *pool);
u32 isp_pool_buffer_miu(void *buffer);
void *isp_pool_buffer_cpu(void *buffer);
int isp_stats_alloc(const struct isp_open_attr *attr, struct isp_channel *channel)
{
	struct isp_drv *drv = DrvIsp_GetHandle();
	struct stats_dma *dma;
	u32 size = sizeof(struct isp_stats_area);
	u32 slots;
	void *first;

	if (!attr || !channel || !drv)
		return -1;

	dma = stats_dma(channel);
	if (dma->miu || dma->pool)
		return -1;

	memset(dma, 0, sizeof(*dma));
	slots = isp_mid_is_frame_mode(attr->mode) ? 8 : 2;
	dma->size = slots * size;
	if (isp_mid_alloc_dma(channel->owner, attr->memory, "ISP_STATIS",
				 dma->size, &dma->phys, (void **)&dma->hardware, &dma->miu,
				 attr->memory != NULL)) {
		memset(dma, 0, sizeof(*dma));
		panic("CameraIsp_StatisticsAllocateBuffer: DMA allocation failed");
		return -1;
	}

	memset(dma->hardware, 0, dma->size);
	dma->pool = isp_pool_create(slots, size, dma->phys, dma->hardware, dma->miu);
	if (!dma->pool) {
		isp_stats_free(channel);
		panic("CameraIsp_StatisticsAllocateBuffer: DMA pool creation failed");
		return -1;
	}

	if (slots == 2) {
		first = isp_pool_take(dma->pool);
		DrvIsp_HWBufferAssign(drv, isp_pool_buffer_miu(first), isp_pool_buffer_cpu(first));
		dma->completed = isp_pool_take(dma->pool);
		DrvIsp_BufferPtrAssign(drv, (int)isp_pool_buffer_cpu(dma->completed), (int *)dma->region, 0);
	}
	return 0;
}

int isp_stats_free(struct isp_channel *channel)
{
	struct stats_dma *dma;

	if (!channel)
		return -1;

	dma = stats_dma(channel);
	if (dma->pool)
		isp_pool_destroy(dma->pool);
	if (dma->hardware)
		isp_mid_free_dma(channel->owner, dma->miu, dma->hardware, dma->size);
	memset(dma, 0, sizeof(*dma));
	return 0;
}

u32 DrvIsp_Histo_SwitchHwBuffForHdrPipe(void *isp, u32 long_frame)
{
	struct isp_drv *drv = isp;

	if (!drv->stats_va)
		return -1;

	isp_stats_hw_set_histogram_address(drv->hal, drv->stats_miu + isp_stats_hw_histogram_offset(long_frame ? 0 : 2));
	return 0;
}
EXPORT_SYMBOL(DrvIsp_Histo_SwitchHwBuffForHdrPipe);
