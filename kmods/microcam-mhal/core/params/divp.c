// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/* DIVP block module parameter (mhal-core.md §5). */
#include <linux/module.h>
#include <mhal/params.h>

unsigned long mhal_param_divp_clk = 432000000UL;
MHAL_PARAM_PREFIXED("drv_divp_os", gDivpClk, mhal_param_divp_clk, ulong, 0644);
