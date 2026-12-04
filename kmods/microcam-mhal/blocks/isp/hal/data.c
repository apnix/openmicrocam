/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/* hal's state that other ISP parts and dbg also read (hal.h). */
#include "hal.h"

struct isp_hal *isp_hal_current;
struct isp_irq_info isp_irq_state;
u32 isp_irq_line_history[ISP_IRQ_IDS][16];
u32 isp_irq_reset_flags;

u32 isp_irq_line;
struct isp_drv *isp_drv_current;
