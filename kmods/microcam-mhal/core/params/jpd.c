// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/* JPD block module parameters (mhal-core.md §5). */
#include <linux/module.h>
#include <mhal/params.h>

unsigned int mhal_param_jpd_prog_max_height = 1080U;
MHAL_PARAM_PREFIXED("mdrv_jpd", progressive_max_height,
		    mhal_param_jpd_prog_max_height, uint, 0644);

unsigned int mhal_param_jpd_prog_max_width = 1920U;
MHAL_PARAM_PREFIXED("mdrv_jpd", progressive_max_width,
		    mhal_param_jpd_prog_max_width, uint, 0644);

unsigned int mhal_param_jpd_prog_support;
MHAL_PARAM_PREFIXED("mdrv_jpd", progressive_support,
		    mhal_param_jpd_prog_support, uint, 0644);
