// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/* JPE block module parameters (mhal-core.md §5). */
#include <linux/module.h>
#include <mhal/params.h>

unsigned short mhal_param_jpe_parallel_chn_inq = 1;
MHAL_PARAM_PREFIXED("mhal_jpe", g_parallel_chn_inq,
		    mhal_param_jpe_parallel_chn_inq, ushort, 0644);

int mhal_param_jpe_perctx_fire_num = 2;
MHAL_PARAM_PREFIXED("mhal_jpe", g_perctx_fire_num,
		    mhal_param_jpe_perctx_fire_num, int, 0644);
