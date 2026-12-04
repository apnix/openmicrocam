/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * The driver layer's power and close [R isp-1-hal.md §5.1]: pipes 0-2 through a reset into
 * their enable, the top's clocks, and back.
 */
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <microcam_linux.h>
#include <mhal/clocks.h>
#include "hal.h"

#define ISP_PIPES	3
#define ISP_CLOCK_DEFAULT_INDEX	1
#define ISP_CLOCK_DEFAULT_HZ	432000000

static struct isp_hal *hal_of(void *isp)
{
	return ((struct isp_drv *)isp)->hal;
}

/* The one driver context: the handle and the event callbacks. */
static struct isp_drv isp_ctx;

#define LOG_DRV	0x8	/* isp_mid_log_mask bit */

void *isp_drv_acquire(void)
{
	memset(&isp_ctx, 0, sizeof(isp_ctx));
	if (isp_mid_log_mask() & LOG_DRV)
		printk("isp: open\n");
	isp_hal_alloc(&isp_ctx);
	DrvIsp_InitSwIfWdma(&isp_ctx);
	return &isp_ctx;
}

void *DrvIsp_GetHandle(void)
{
	return &isp_ctx;
}
EXPORT_SYMBOL(DrvIsp_GetHandle);

/* Power-up state again, then the interrupts. */
u32 DrvIsp_Resume(void)
{
	DrvIsp_InitHw(&isp_ctx, 0, 0, 0);
	isp_hal_unmask_default_irqs(isp_ctx.hal);
	if (isp_mid_log_mask() & LOG_DRV)
		printk("isp: resume\n");
	return 0;
}
EXPORT_SYMBOL(DrvIsp_Resume);

/* Nothing to save: resume writes the whole state again. */
u32 DrvIsp_Suspend(void)
{
	if (isp_ctx.hal && (isp_mid_log_mask() & LOG_DRV))
		printk("isp: suspend\n");
	return 0;
}
EXPORT_SYMBOL(DrvIsp_Suspend);

/* The top's ISP-to-SCL outputs and its clocks, in one direction. */
static void top_power(struct isp_hal *hal, u32 on)
{
	isp_hal_enable_scaler_link(hal, on);
	isp_hal_gate_bayer_clock(hal, on);
	isp_hal_gate_pixel_clock(hal, on);
	isp_hal_gate_dpc_clock(hal, on);
	isp_hal_gate_wdr_clock(hal, on);
}

int DrvIsp_PowerOn(void *isp, u32 frame_mode)
{
	struct isp_hal *hal = hal_of(isp);
	u32 pipe;

	for (pipe = 0; pipe < ISP_PIPES; pipe++) {
		isp_hal_reset_pipe(hal, pipe, 1);
		isp_hal_reset_pipe(hal, pipe, 0);
		isp_hal_enable_pipe(hal, pipe, 1);
	}
	top_power(hal, 1);
	isp_hal_clear_irq_counts();
	return 0;
}
EXPORT_SYMBOL(DrvIsp_PowerOn);

int DrvIsp_PowerOff(void *isp, u32 frame_mode)
{
	struct isp_hal *hal = hal_of(isp);
	u32 pipe;

	for (pipe = 0; pipe < ISP_PIPES; pipe++) {
		isp_hal_reset_pipe(hal, pipe, 1);
		isp_hal_reset_pipe(hal, pipe, 0);
	}
	top_power(hal, 0);
	for (pipe = 0; pipe < ISP_PIPES; pipe++)
		isp_hal_enable_pipe(hal, pipe, 0);
	isp_dma_read_reset(hal, 0);
	isp_dma_read_reset(hal, 1);
	return 0;
}
EXPORT_SYMBOL(DrvIsp_PowerOff);

u32 DrvIsp_PowerOffYuvPipe(void *isp)
{
	isp_hal_enable_pipe(hal_of(isp), 2, 0);
	return 0;
}
EXPORT_SYMBOL(DrvIsp_PowerOffYuvPipe);

int DrvIsp_ResetIp(void *isp, u32 flags)
{
	isp_hal_reset_blocks(hal_of(isp), flags);
	return 0;
}
EXPORT_SYMBOL(DrvIsp_ResetIp);

u32 DrvIsp_GetDbgInputLineCnt(void *isp)
{
	return isp_hal_input_lines(hal_of(isp));
}
EXPORT_SYMBOL(DrvIsp_GetDbgInputLineCnt);

/* The register handle was allocated at init. */
static int isp_hal_free(struct isp_hal *hal)
{
	kvfree(hal);
	return 0;
}

void isp_drv_release(void *isp)
{
	if (!isp)
		return;
	DrvIsp_DeinitSwIfWdma(isp);
	isp_hal_free(hal_of(isp));
}

/* Frame modes 2, 3 and 5 run the ISP from memory. */
bool isp_drv_is_frame_mode(u32 mode)
{
	return mode == 2 || mode == 3 || mode == 5;
}

/* [R isp-1-hal.md §3.3] Eight clock rates; index 1, 432 MHz, by default. */
u32 isp_hal_clock_count(void)
{
	return ISP_CLOCKS;
}

u32 isp_drv_clock_count(void)
{
	return isp_hal_clock_count();
}

u32 isp_hal_default_clock(u32 *index)
{
	*index = ISP_CLOCK_DEFAULT_INDEX;
	return ISP_CLOCK_DEFAULT_HZ;
}

u32 isp_drv_default_clock(u32 *index)
{
	return isp_hal_default_clock(index);
}

/*
 * The clock generator: the ISP's is clock 0, one RIU byte with the rate code in [4:2] and the
 * gate in [0]; clocks 1 and 2 are accepted and left alone.
 */
#define CLKGEN_ISP	0x207185
#define CLKGEN_GATE	BIT(0)

static const u32 isp_clock_khz[ISP_CLOCKS] = {
	480000, 432000, 384000, 320000, 240000, 216000, 172800, 72000,
};

int isp_clkgen_set(u32 clock, u8 code, u32 on)
{
	u8 *riu = isp_hal_riu_base();
	volatile u8 *gen = riu + CLKGEN_ISP;

	if (isp_mid_log_mask() & LOG_DRV)
		printk("isp: clock generator at %p\n", riu + (CLKGEN_ISP & ~0xfff));
	if (clock == 0) {
		/* where the generator is the clock framework's, the ISP's clock is its node's (clk.c) */
		if (mhal_clks_by_block())
			*gen = (*gen & 0xe0) | (on ? 0 : CLKGEN_GATE) | (code & 7) << 2;
		else
			pr_warn_once("isp: no device tree node, the clock is left alone\n");
		return 0;
	}
	return clock <= 2 ? 0 : -1;
}

/* The rate in whole MHz and whether the clock runs. */
int isp_clkgen_read(u32 clock, u32 *mhz, u8 *on)
{
	u8 b = *((volatile u8 *)isp_hal_riu_base() + CLKGEN_ISP);

	if (clock != 0)
		return -1;
	*on = !(b & CLKGEN_GATE);
	*mhz = isp_clock_khz[(b >> 2) & 7] / 1000;
	return 0;
}

/* 0 stops the clock; a rate not in the table runs it at code 0. */
void isp_hal_set_clock_rate(u32 hz)
{
	u8 code = 0;
	u32 i;

	for (i = 0; i < ISP_CLOCKS; i++)
		if (hz && hz == isp_clock_khz[i] * 1000)
			code = i;
	isp_clkgen_set(0, code, hz != 0);
}

void isp_drv_set_clock_rate(u32 hz)
{
	isp_hal_set_clock_rate(hz);
}
