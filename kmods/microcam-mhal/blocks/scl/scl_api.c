// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * The SCL block's exports mi_scl calls (MHalVpeScl*): the scaler's start and stop, instances, port
 * configuration, frames and interrupts. Each returns 1 on success, 0 on failure.
 * Specification: mhal-scl-jpe-cmdq.md §3.2–§3.15.
 */
#include <linux/export.h>
#include <linux/kernel.h>
#include <linux/string.h>

#include "scl_inst.h"

static bool scl_started;

int MHalVpeSclInit(const struct scl_alloc_ops *ops, u32 unused)
{
	if (scl_started)
		return 1;
	memcpy(&scl_ops, ops, sizeof(scl_ops));
	scl_ops_kept = true;
	scl_irq_reset();
	scl_insts_reset();
	scl_stats_clear();
	scl_hw_irq_init();
	scl_clk_init();
	if (mhal_param_scl_clk_rate) {
		scl_clk_set_rate(mhal_param_scl_clk_rate);
	} else if (mhal_param_scl_clk_idx != -1) {
		scl_clk_set_index(mhal_param_scl_clk_idx);
	} else {
		pr_info("scl: fclk1 at its default %u Hz\n", scl_default_rate());
		scl_clk_set_rate(scl_default_rate());
	}
	scl_hw_init();
	scl_lpf_init();
	reg_set_queueing(true);
	scl_started = true;
	return 1;
}
EXPORT_SYMBOL(MHalVpeSclInit);

int MHalVpeSclDeInit(void)
{
	if (!scl_started)
		return 1;
	reg_set_queueing(false);
	reg_queue_drop();
	scl_hw_deinit();
	scl_hw_irq_exit();
	scl_clk_release();
	memset(&scl_ops, 0, sizeof(scl_ops));
	scl_ops_kept = false;
	scl_started = false;
	return 1;
}
EXPORT_SYMBOL(MHalVpeSclDeInit);
