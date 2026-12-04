/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * MIPI CSI-2 transmitter (MIPITX) hardware abstraction block for the YIZHAN 4K
 * microscope camera (SigmaStar SSC8836 / Mercury6).
 * Specification: docs/firmware/components/panel-mipitx.md §7.
 */
#ifndef MHAL_MIPITX_H
#define MHAL_MIPITX_H

#include <linux/types.h>

/* 0x34-byte channel parameter descriptor passed by mi_mipitx. */
struct mipitx_param_abi {
	u32 width;
	u32 height;
	u32 data_type;
	u32 lanes;
	u8 dclk_delay;
	u8 pad0[3];
	u32 dclk;
	u32 lane_map[5];
	u8 polarity[5];
	u8 pad1[3];
};

/* 9-byte D-PHY timing parameter block (Lpx through HsTrail). */
struct mipitx_timing_abi {
	u8 values[9];
};

/* 0x10-byte single-frame transfer descriptor passed to MhalMipiTxCsiProcess. */
struct mipitx_frame_abi {
	u8 trigger;
	u8 pad[3];
	u32 pixel_count;
	u32 miu_addr;
	u32 data_type;
};

/* Exported MIPITX interface (12 symbols, ABI-compatible with mhal.ko). */
void _DrvMipiTxCsiModuleInit(void);
u8 MhalMipiTxCsiCreateInstance(void **ctx_out);
u8 MhalMipiTxCsiDestroyInstance(void *ctx);
u8 MhalMipiTxCsiSetParamConfig(void *ctx, const struct mipitx_param_abi *cfg);
u8 MhalMipiTxCsiGetParamConfig(void *ctx, struct mipitx_param_abi *cfg);
u8 MhalMipiTxCsiSetMipiTimingConfig(void *ctx,
				    const struct mipitx_timing_abi *timing);
u8 MhalMipiTxCsiGetMipiTimingConfig(void *ctx,
				    struct mipitx_timing_abi *timing);
u8 MhalMipiTxCsiProcess(void *ctx, const struct mipitx_frame_abi *frame);
u8 MHalMipiTxCsiGetIrqNum(u32 *irq_out);
u8 MHalMipiTxCsiEnableIrq(u8 enable);
u8 MHalMipiTxCsiCheckIrq(void);
u8 MhalMipiTxCsiSetDebugLevel(const u32 *level);

#endif /* MHAL_MIPITX_H */
