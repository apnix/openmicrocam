/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * The module's clock [R isp-1-hal.md §3.3]: CLK_isp through the clock framework when the
 * device tree gives it, else the clock generator byte directly (drv.c). Its eight parents
 * are the eight rates; a rate is chosen by choosing its parent.
 */
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/err.h>
#include <linux/platform_device.h>
#include <linux/string.h>
#include "hal.h"

#define LOG_INFO	0x1	/* isp_mid_log_mask bits */
#define LOG_ERR	0x2
#define LOG_DRV	0x8

static struct {
	struct clk *clk;		/* CLK_isp, NULL without a device tree node */
	u32 count;			/* parents asked for */
	u32 known;			/* parents whose rate was read */
	u32 parent_hz[ISP_CLOCKS];
	u32 index, hz;			/* the last choice */
	u32 held;			/* the ISP holds CLK_isp running: started once, however often a rate is chosen */
	u32 resumed;			/* from probe or resume to suspend or remove */
} isp_clk;

static struct device_node *node_of(struct platform_device *pdev)
{
	return pdev ? pdev->dev.of_node : NULL;
}

static struct clk *parent_of(u32 index)
{
	struct clk_hw *hw = clk_hw_get_parent_by_index(__clk_get_hw(isp_clk.clk), index);

	return hw ? hw->clk : ERR_PTR(-ENOENT);
}

int isp_clock_acquire(struct platform_device *pdev, u32 count)
{
	struct clk *clk;

	isp_clk.index = 0;
	isp_clk.hz = 0;
	isp_clk.count = count;
	isp_clk.known = 0;
	if (!count)
		return 0;
	clk = of_clk_get(node_of(pdev), 0);
	if (IS_ERR(clk)) {
		if (isp_mid_log_mask() & LOG_ERR)
			printk("isp: no clock in the device tree\n");
		return 0;
	}
	isp_clk.clk = clk;
	for (; isp_clk.known < count; isp_clk.known++) {
		struct clk *parent = parent_of(isp_clk.known);

		if (IS_ERR(parent)) {
			if (isp_mid_log_mask() & LOG_ERR)
				printk("isp: no clock parent %u\n", isp_clk.known);
			return 0;
		}
		isp_clk.parent_hz[isp_clk.known] = clk_get_rate(parent);
		if (isp_mid_log_mask() & LOG_DRV)
			printk("isp: clock parent %u at %u Hz\n", isp_clk.known, isp_clk.parent_hz[isp_clk.known]);
	}
	return 0;
}

void isp_clock_release(struct platform_device *pdev)
{
	if (isp_clk.count && isp_clk.clk)
		clk_put(isp_clk.clk);
	memset(&isp_clk, 0, offsetof(typeof(isp_clk), resumed));
}

/* Run the clock from parent index; without a device tree node, through the generator byte. */
static void clk_choose(struct platform_device *pdev, u32 index)
{
	isp_clk.index = index;
	isp_clk.hz = isp_clk.parent_hz[index];
	if (!node_of(pdev)) {
		isp_drv_set_clock_rate(isp_clk.hz);
		return;
	}
	if (index >= isp_clk.known)
		return;
	if (isp_mid_log_mask() & LOG_DRV)
		printk("isp: clock %u Hz\n", isp_clk.hz);
	clk_set_parent(isp_clk.clk, parent_of(index));
	clk_set_rate(isp_clk.clk, isp_clk.hz);
	if (!isp_clk.held)
		isp_clk.held = !clk_prepare_enable(isp_clk.clk);
}

void isp_clock_apply_rate(struct platform_device *pdev, u32 hz)
{
	u32 i;

	for (i = 0; i < isp_clk.count; i++)
		if (isp_clk.parent_hz[i] == hz) {
			clk_choose(pdev, i);
			return;
		}
	if (isp_mid_log_mask() & LOG_ERR)
		printk("isp: no clock parent runs at %u Hz\n", hz);
}

void isp_clock_select_parent(struct platform_device *pdev, u32 index)
{
	if (!isp_clk.count)
		isp_clk.count = isp_drv_clock_count();
	if (index < isp_clk.count) {
		clk_choose(pdev, index);
		return;
	}
	if (isp_mid_log_mask() & LOG_ERR)
		printk("isp: clock index %u of %u\n", index, isp_clk.count);
}

/* Back to parent 0 and off; without a device tree node, the generator's gate. */
void isp_clock_disable(struct platform_device *pdev)
{
	if (!node_of(pdev)) {
		isp_drv_set_clock_rate(0);
		return;
	}
	if (!isp_clk.clk || isp_clk.index >= isp_clk.known)
		return;
	if (isp_mid_log_mask() & LOG_DRV)
		printk("isp: clock off\n");
	clk_set_parent(isp_clk.clk, parent_of(0));
	if (isp_clk.held)
		clk_disable_unprepare(isp_clk.clk);
	isp_clk.held = 0;
}

/*
 * The choice at probe and resume: the rate written to isp_clk, else the preset index, else
 * the default rate.
 */
void isp_clock_probe(void)
{
	struct platform_device *pdev = isp_pdev();
	u32 index;

	isp_clock_acquire(pdev, isp_drv_clock_count());
	if (mhal_param_isp_clk_rate) {
		isp_clock_apply_rate(pdev, mhal_param_isp_clk_rate);
	} else if (mhal_param_isp_clk_idx != -1) {
		isp_clock_select_parent(pdev, mhal_param_isp_clk_idx);
	} else {
		isp_clock_apply_rate(pdev, isp_drv_default_clock(&index));
	}
	if (isp_mid_log_mask() & LOG_DRV)
		printk("isp: clock chosen by %s\n", mhal_param_isp_clk_rate ? "rate" :
			    mhal_param_isp_clk_idx != -1 ? "index" : "default");
	isp_clk.resumed = 1;
}

void isp_clock_remove(void)
{
	isp_clock_disable(isp_pdev());
	isp_clock_release(isp_pdev());
	isp_clk.resumed = 0;
}

void isp_clock_stage_rate(u32 hz)
{
	mhal_param_isp_clk_rate = hz;
}

static bool clk_unset(void)
{
	return !mhal_param_isp_clk_rate && mhal_param_isp_clk_idx == -1;
}

u32 isp_clock_read_rate(void)
{
	u32 index;

	return clk_unset() ? isp_drv_default_clock(&index) : isp_clk.hz;
}

int isp_clock_parent_index(void)
{
	u32 index;

	if (clk_unset()) {
		isp_drv_default_clock(&index);
		return index;
	}
	return mhal_param_isp_clk_idx != -1 ? mhal_param_isp_clk_idx : isp_clk.index;
}

/* Platform suspend and resume: the clock once off, once on again at the index it had. */
int isp_clock_suspend(void)
{
	if (!isp_clk.resumed) {
		if (isp_mid_log_mask() & LOG_INFO)
			printk("isp: clock already suspended\n");
		return 0;
	}
	isp_clock_remove();
	return 0;
}

int isp_clock_resume(void)
{
	if (isp_clk.resumed) {
		if (isp_mid_log_mask() & LOG_INFO)
			printk("isp: clock already resumed\n");
		return 0;
	}
	mhal_param_isp_clk_idx = isp_clock_parent_index();
	isp_clock_probe();
	return 0;
}
