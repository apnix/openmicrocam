// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/* RGN block module parameters (mhal-core.md §5). */
#include <linux/module.h>
#include <mhal/params.h>

unsigned long mhal_param_rgn_gop_dma_thd;
MHAL_PARAM_PREFIXED("drv_rgn_os", gGopDmaThd,
		    mhal_param_rgn_gop_dma_thd, ulong, 0644);

unsigned long mhal_param_rgn_gop_osd_flag = 0xF5FUL;
MHAL_PARAM_PREFIXED("rgn_module", geGopOsdFlag,
		    mhal_param_rgn_gop_osd_flag, ulong, 0644);
