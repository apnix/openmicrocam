/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/* mid's storage, and the switches every part reads (channel.h). */
#include <linux/module.h>
#include <linux/mutex.h>
#include "mid.h"

struct isp_mid_abi g_tIspMidHandler;
EXPORT_SYMBOL(g_tIspMidHandler);
u32 isp_skip_flags;
u32 isp_cus3a_bypass;
u32 isp_log_mask = 3;
u16 isp_mid_lock_on;
u32 isp_vpe_users;
u32 isp_vpe_up;
char isp_root_path[0x80];
u32 isp_mid_scaler_ttl;
void *isp_mid_riu;
u8 isp_mid_log_flags;
DEFINE_MUTEX(isp_mid_mutex);
struct isp_mid_chip isp_mid_chip;
struct isp_algo_input isp_algo_in;
