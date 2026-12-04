// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/* VCODEC block module parameters (mhal-core.md §5). */
#include <linux/module.h>
#include <mhal/params.h>

char mhal_param_codec_fw_path[128];
MHAL_PARAM_STRING_PREFIXED("drv_codec40_common", fw_load_path,
			   mhal_param_codec_fw_path,
			   sizeof(mhal_param_codec_fw_path), 0644);

unsigned short mhal_param_vde_miu_pchn = 8;
module_param_named(VdeMiuPChn, mhal_param_vde_miu_pchn, ushort, 0644);

unsigned short mhal_param_ven_miu_pchn = 8;
module_param_named(VenMiuPChn, mhal_param_ven_miu_pchn, ushort, 0644);
