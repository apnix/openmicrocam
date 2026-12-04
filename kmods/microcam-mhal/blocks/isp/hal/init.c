/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * The ISP's state after a power-up [R isp-1-hal.md §5.1]: pipes, IQ enables and DMA sources
 * to their idle values, then the defaults of the top, the statistics and the DMAs. No CMDQ
 * interface exists yet; every write is direct.
 */
#include <linux/bitops.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include "hal.h"

#define ISP_SLOT_132C	24
#define RW(hal, slot, reg, value, mask) isp_hal_write_mask((hal)->bank[slot], 2 * (reg), value, mask)

/* The IQ blocks that start off; the rest keep their reset state. */
static const u8 iq_off[] = { 0, 4, 5, 7, 8, 9, 10, 11, 13, 14, 17, 19, 20, 21, 22 };

int isp_hal_init_registers(struct isp_hal *hal)
{
	RW(hal, ISP_SLOT_1302, 0x16, 1, BIT(0));	/* pipe 0 ACK tie */
	RW(hal, ISP_SLOT_1302, 0x16, 1, BIT(4));	/* pipe 2 async off */
	RW(hal, ISP_SLOT_1302, 0x16, 1, BIT(1));
	RW(hal, ISP_SLOT_131B, 0x03, 2, GENMASK(3, 0));
	RW(hal, ISP_SLOT_131B, 0x04, 2, GENMASK(3, 0));
	RW(hal, ISP_SLOT_131B, 0x00, 1, BIT(0));
	RW(hal, ISP_SLOT_131B, 0x00, 1, BIT(4));
	isp_hal_set_input_mask(hal, 0, 1);
	isp_hal_set_input_mask(hal, 1, 1);
	RW(hal, ISP_SLOT_1302, 0x09, 0, BIT(12));	/* active-low reset, pulsed */
	RW(hal, ISP_SLOT_1302, 0x09, 1, BIT(12));
	RW(hal, ISP_SLOT_1302, 0x05, 1, BIT(12));
	RW(hal, ISP_SLOT_1302, 0x04, 1, BIT(7));
	RW(hal, ISP_SLOT_1302, 0x7a, 0x5a5a, 0xffff);	/* debug fence 10: no reset running */
	RW(hal, ISP_SLOT_1308_78, 0x00, 0, BIT(8));
	isp_dma_fbd_enable(hal, 1, 0);
	isp_dma_fbc_vsync_source(hal, 3);
	isp_hal_init_iq(hal);
	RW(hal, ISP_SLOT_132C, 0x64, 0x16, GENMASK(7, 0));
	RW(hal, ISP_SLOT_132C, 0x65, 0x13, GENMASK(7, 0));
	isp_dma_read_request_gap(hal, 0, 0x3f);
	isp_dma_read_request_threshold(hal, 0, 0x7f);
	isp_dma_read_burst_length(hal, 0, 0x20);
	RW(hal, ISP_SLOT_1328, 0x12, 2, GENMASK(7, 0));	/* 3DNR DMA */
	RW(hal, ISP_SLOT_1328, 0x11, 7, GENMASK(6, 0));
	RW(hal, ISP_SLOT_1328, 0x11, 2, GENMASK(13, 7));
	return 0;
}

/* The gated clocks and the RDMA sources are empty in this build and not called. */
u32 DrvIsp_InitHw(void *isp, u32 arg2, u32 arg3, u32 arg4)
{
	struct isp_hal *hal = ((struct isp_drv *)isp)->hal;
	u32 pipe, i;

	isp_hal_set_latch_mode(hal, 0);
	for (pipe = 0; pipe < 3; pipe++) {
		isp_hal_reset_pipe(hal, pipe, 1);
		isp_hal_reset_pipe(hal, pipe, 0);
		isp_hal_enable_pipe(hal, pipe, 0);
	}
	isp_dma_rotator_reset(hal, 1);
	isp_dma_rotator_reset(hal, 0);
	isp_hal_set_double_buffering(hal, 0, 0);
	isp_hal_set_double_buffering(hal, 1, 0);
	isp_hal_set_input_conversion(hal, 7);
	for (i = 0; i < ARRAY_SIZE(iq_off); i++)
		isp_hal_enable_iq_block(hal, iq_off[i], 0);
	isp_dma_read_enable(hal, 0, 0);
	isp_dma_read_enable(hal, 1, 0);
	isp_hal_select_write_mux(hal, 0, 1);
	isp_hal_select_write_mux(hal, 1, 1);
	isp_hal_init_registers(hal);
	return 0;
}
EXPORT_SYMBOL(DrvIsp_InitHw);
