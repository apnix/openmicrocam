// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/* ISP block module parameters (mhal-core.md §5). */
#include <linux/module.h>
#include <mhal/params.h>

int mhal_param_isp_clk_idx = -1;
MHAL_PARAM_PREFIXED("drv_isp_module", g_s32PreSetClkIdx,
		    mhal_param_isp_clk_idx, int, 0660);

int mhal_param_isp_clk_rate;
MHAL_PARAM_PREFIXED("drv_isp_module", g_u32PreSetClkRate,
		    mhal_param_isp_clk_rate, int, 0660);

int mhal_param_ispsclttl;
MHAL_PARAM_PREFIXED("libcamera_module", ispsclttl,
		    mhal_param_ispsclttl, int, 0660);
