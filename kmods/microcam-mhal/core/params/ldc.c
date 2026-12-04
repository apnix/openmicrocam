// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/* LDC block module parameters (mhal-core.md §5). */
#include <linux/module.h>
#include <mhal/params.h>

int mhal_param_ldc_clk_idx = -1;
MHAL_PARAM_PREFIXED("drv_ldc_module", m_s32PreSetLdcClkIdx,
		    mhal_param_ldc_clk_idx, int, 0644);

int mhal_param_ldc_mask_tbl_en;
MHAL_PARAM_PREFIXED("drv_ldc_module", m_u32LdcMaskTblEn,
		    mhal_param_ldc_mask_tbl_en, int, 0644);

int mhal_param_ldc_clk_rate;
MHAL_PARAM_PREFIXED("drv_ldc_module", m_u32PreSetLdcClkRate,
		    mhal_param_ldc_clk_rate, int, 0644);

int mhal_param_ldc_idle_clk_div;
MHAL_PARAM_PREFIXED("drv_ldc_sysfs", m_u32LdcIdleClockDiv,
		    mhal_param_ldc_idle_clk_div, int, 0644);

int mhal_param_ldc_work_clk_div;
MHAL_PARAM_PREFIXED("drv_ldc_sysfs", m_u32LdcWorkClockDiv,
		    mhal_param_ldc_work_clk_div, int, 0644);
