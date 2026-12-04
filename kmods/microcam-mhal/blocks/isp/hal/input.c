/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * What reaches the ISP from VIF [R isp-1-hal.md §5.4, §6.2]: the ISP input mask of pipes 0
 * and 1, the VIF channels' sensor mask, and the source of each ISP pipe.
 */
#include <linux/kernel.h>
#include <linux/module.h>
#include "hal.h"

#define LOG_HAL_ERR	BIT(3)

/* 1302.0E (pipe 0) / .0F (pipe 1): [0] masks the input, [8] tells whether it is masked. */
static volatile u8 *input_mask_state(struct isp_hal *hal, u32 pipe)
{
	return (volatile u8 *)&hal->bank[ISP_SLOT_1302][2 * (0x0e + pipe)] + 1;
}

static bool input_pipe_ok(u32 pipe)
{
	if (pipe <= 1)
		return true;
	if (isp_mid_log_mask() & LOG_HAL_ERR)
		printk("isp: no input mask for pipe %u\n", pipe);
	return false;
}

u8 isp_hal_read_input_mask(struct isp_hal *hal, u32 pipe)
{
	if (!input_pipe_ok(pipe))
		return 0;
	return *input_mask_state(hal, pipe) & 1;
}

/* Answers the state before the change. */
u8 isp_hal_set_input_mask(struct isp_hal *hal, u32 pipe, u32 masked)
{
	u8 was;

	if (!input_pipe_ok(pipe))
		return 0;
	was = *input_mask_state(hal, pipe) & 1;
	isp_hal_write_mask(hal->bank[ISP_SLOT_1302], 2 * (0x0e + pipe), masked != 0, BIT(0));
	return was;
}

u32 DrvIsp_GetIspInputMask(void *isp, u32 pipe)
{
	return isp_hal_read_input_mask(((struct isp_drv *)isp)->hal, pipe);
}
EXPORT_SYMBOL(DrvIsp_GetIspInputMask);

u8 DrvIsp_SetIspInputMask(void *isp, u32 pipe, u8 mask)
{
	return isp_hal_set_input_mask(((struct isp_drv *)isp)->hal, pipe, mask);
}
EXPORT_SYMBOL(DrvIsp_SetIspInputMask);

/*
 * The sensor mask of VIF channel 0..3 is register 0x08 + channel of each VIF group bank
 * 1304..1307 (mhal-vif.md §3.3), reached by bank address.
 */
#define VIF_GROUPS	4
#define VIF_CHANNELS	4

static u32 vif_mask_address(u32 group, u32 channel)
{
	return (0x1304 + group) << 8 | 2 * (0x08 + channel);
}

/* Sets one channel's mask in every group; answers its old mask in the last group. */
u8 isp_hal_set_vif_mask(void *unused, u32 channel, u8 mask)
{
	u32 group;
	u8 was;

	if (channel >= VIF_CHANNELS) {
		if (isp_mid_log_mask() & LOG_HAL_ERR)
			printk("isp: no VIF channel %u\n", channel);
		return 0;
	}
	was = isp_hal_read_riu(vif_mask_address(VIF_GROUPS - 1, channel));
	for (group = 0; group < VIF_GROUPS; group++)
		isp_hal_write_riu(vif_mask_address(group, channel), mask);
	return was;
}

/* Bit 4 * group + channel is set when that channel's mask is not 0. */
u32 isp_hal_read_vif_mask(void)
{
	u32 group, channel, masked = 0;

	for (group = 0; group < VIF_GROUPS; group++)
		for (channel = 0; channel < VIF_CHANNELS; channel++)
			if (isp_hal_read_riu(vif_mask_address(group, channel)))
				masked |= BIT(4 * group + channel);
	return masked;
}

u8 DrvIsp_Vif_InputMask(void *isp, u32 channel, u8 mask)
{
	return isp_hal_set_vif_mask(((struct isp_drv *)isp)->hal, channel, mask);
}
EXPORT_SYMBOL(DrvIsp_Vif_InputMask);

u32 DrvIsp_Vif_GetInputMask(void *isp)
{
	return isp_hal_read_vif_mask();
}
EXPORT_SYMBOL(DrvIsp_Vif_GetInputMask);

/*
 * ISP pipe 0..7 takes VIF group "source" (4 and above: none) and its channel (3 and above:
 * channel 3): 1303.10 + pipe, [2:0] and [9:8].
 */
int isp_hal_select_pipe_source(struct isp_hal *hal, u32 pipe, u32 source, u32 channel)
{
	u16 *top2 = hal->bank[ISP_SLOT_1303];

	if (pipe > 7)
		return 0;
	isp_hal_write_mask(top2, 2 * (0x10 + pipe), min_t(u32, source, 4), GENMASK(2, 0));
	isp_hal_write_mask(top2, 2 * (0x10 + pipe), min_t(u32, channel, 3), GENMASK(9, 8));
	return 0;
}

int DrvIsp_ConfigIspPipeSrcMux(void *isp, u32 pipe, u32 source, u32 channel)
{
	isp_hal_select_pipe_source(((struct isp_drv *)isp)->hal, pipe, source, channel);
	return 0;
}
EXPORT_SYMBOL(DrvIsp_ConfigIspPipeSrcMux);
