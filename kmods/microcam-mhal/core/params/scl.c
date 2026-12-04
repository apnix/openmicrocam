// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/* SCL block module parameters (mhal-core.md §5). */
#include <linux/module.h>
#include <mhal/params.h>

unsigned short mhal_param_scl_hist_ints = 1;
MHAL_PARAM_PREFIXED("drv_scl_module", gbHistints,
		    mhal_param_scl_hist_ints, ushort, 0644);

unsigned short mhal_param_scl_hvsp_lpf;
MHAL_PARAM_PREFIXED("drv_scl_module", gbHvspLpfSetting,
		    mhal_param_scl_hvsp_lpf, ushort, 0644);

int mhal_param_scl_clk_idx = -1;
MHAL_PARAM_PREFIXED("drv_scl_module", m_s32PreSetClkIdx,
		    mhal_param_scl_clk_idx, int, 0644);

unsigned int mhal_param_scl_od_level;
MHAL_PARAM_PREFIXED("drv_scl_module", m_u32IsODLevel,
		    mhal_param_scl_od_level, uint, 0644);

unsigned int mhal_param_scl_clk_rate;
MHAL_PARAM_PREFIXED("drv_scl_module", m_u32PreSetClkRate,
		    mhal_param_scl_clk_rate, uint, 0644);
