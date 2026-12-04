// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * The SCL block's exported OS helpers (time, interrupts, memory, strings, files), the scaler clock fclk1 and
 * the DMA memory mi_scl lends through its allocator callbacks.
 * Specification: mhal-scl-jpe-cmdq.md §3.5, §3.16; mhal-core.md §5 (the clock parameters).
 */
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/delay.h>
#include <linux/export.h>
#include <linux/fs.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/ktime.h>
#include <linux/uaccess.h>
#include <microcam_linux.h>

#include "scl.h"

/* The platform's DMA allocator (the CamOs contract every mhal block keeps for MIU memory). */

struct scl_clk_state scl_clk = { .rate = 432000000 };
struct scl_alloc_ops scl_ops;
bool scl_ops_kept;

/* ---- time, delays, interrupts ---- */

u32 DrvSclOsGetSystemTimeStamp(void)
{
	struct timespec64 now;

	ktime_get_ts64(&now);
	return (u32)now.tv_sec * 1000000U + (u32)now.tv_nsec / 1000U;
}
EXPORT_SYMBOL(DrvSclOsGetSystemTimeStamp);

void DrvSclOsDelayTask(u32 ms)
{
	msleep(ms);
}
EXPORT_SYMBOL(DrvSclOsDelayTask);

/* The platform asks for its interrupts shared and one-shot (IRQF_SHARED | IRQF_ONESHOT). */
#define SCL_IRQ_FLAGS	(IRQF_SHARED | IRQF_ONESHOT)

int DrvSclOsAttachInterrupt(u32 irq, irq_handler_t isr, u32 unused, const char *name)
{
	return request_threaded_irq(irq, isr, NULL, SCL_IRQ_FLAGS, name, NULL);
}
EXPORT_SYMBOL(DrvSclOsAttachInterrupt);

int DrvSclOsDetachInterrupt(u32 irq)
{
	free_irq(irq, NULL);
	return 1;
}
EXPORT_SYMBOL(DrvSclOsDetachInterrupt);

int DrvSclOsEnableInterrupt(u32 irq)
{
	enable_irq(irq);
	return 1;
}
EXPORT_SYMBOL(DrvSclOsEnableInterrupt);

int DrvSclOsDisableInterrupt(u32 irq)
{
	disable_irq(irq);
	return 1;
}
EXPORT_SYMBOL(DrvSclOsDisableInterrupt);

/* ---- memory and strings ---- */

int DrvSclOsStrcmp(const char *a, const char *b)
{
	return strcmp(a, b);
}
EXPORT_SYMBOL(DrvSclOsStrcmp);

void *DrvSclOsMemalloc(u32 size, u32 flags)
{
	return kmalloc(size, GFP_KERNEL);
}
EXPORT_SYMBOL(DrvSclOsMemalloc);

void DrvSclOsMemFree(void *p)
{
	kfree(p);
}
EXPORT_SYMBOL(DrvSclOsMemFree);

void *DrvSclOsMemset(void *p, int c, u32 n)
{
	return memset(p, c, n);
}
EXPORT_SYMBOL(DrvSclOsMemset);

char *DrvSclOsStrcat(char *dst, const char *src)
{
	return strcat(dst, src);
}
EXPORT_SYMBOL(DrvSclOsStrcat);

int DrvSclOsStrToL(const char *s, int base, long *out)
{
	*out = simple_strtol(s, NULL, base);
	return 1;
}
EXPORT_SYMBOL(DrvSclOsStrToL);

/*
 * Split a written sysfs text at spaces in place into the caller's token array; the last token loses its last
 * character (the newline echo adds).
 */
void DrvSclOsSplitString(char *text, struct scl_words *out)
{
	char *rest = text;
	char *t;
	u32 n = 0;

	while ((t = strsep(&rest, " ")) != NULL)
		out->word[n++] = t;
	out->n = n;
	if (n)
		out->word[n - 1][strlen(out->word[n - 1]) - 1] = '\0';
}
EXPORT_SYMBOL(DrvSclOsSplitString);

/* ---- files (the debug surface reads filter and CSC tables from them) ---- */

struct file *DrvSclFsOpenFile(const char *path, int flags, umode_t mode)
{
	struct file *f = filp_open(path, flags, mode);

	if (IS_ERR(f)) {
		pr_err("scl: cannot open %s\n", path);
		return NULL;
	}
	return f;
}
EXPORT_SYMBOL(DrvSclFsOpenFile);

void DrvSclFsCloseFile(struct file *f)
{
	filp_close(f, NULL);
}
EXPORT_SYMBOL(DrvSclFsCloseFile);

ssize_t DrvSclFsReadFile(struct file *f, char *buf, size_t n)
{
	loff_t pos = 0;

	return kernel_read(f, buf, n, &pos);
}
EXPORT_SYMBOL(DrvSclFsReadFile);

ssize_t DrvSclFsWriteFile(struct file *f, const char *buf, size_t n)
{
	loff_t pos = 0;

	return kernel_write(f, buf, n, &pos);
}
EXPORT_SYMBOL(DrvSclFsWriteFile);

/* The length of a file: where its end is. The read position goes there; DrvSclFsReadFile reads from its own. */
u32 DrvSclFsGetSize(struct file *f)
{
	return (u32)vfs_llseek(f, 0, SEEK_END);
}
EXPORT_SYMBOL(DrvSclFsGetSize);

/* ---- DMA memory: mi_scl's allocator once MHalVpeSclInit kept it, the platform's before ---- */

void *DrvSclOsDirectMemAlloc(const char *name, u32 size, u32 *miu)
{
	void *va = NULL;
	u32 pa, m;
	u64 phys;

	if (scl_ops_kept) {
		if (scl_ops.alloc(NULL, size, &phys, 2))
			return NULL;
		va = scl_ops.map(phys, size, 0);
		*miu = (u32)phys;
		return va;
	}
	/* before the start only the MIU address comes back; the caller gets no mapping */
	if (mhal_dmem_alloc(name, size, &va, &pa, &m)) {
		pr_err("scl: no DMA memory for %s\n", name);
		*miu = 0;
		return NULL;
	}
	*miu = m;
	return NULL;
}
EXPORT_SYMBOL(DrvSclOsDirectMemAlloc);

int DrvSclOsDirectMemFree(const char *name, u32 size, void *va, u32 miu)
{
	if (scl_ops_kept) {
		scl_ops.unmap(va, size);
		scl_ops.free(miu);
	} else {
		mhal_dmem_free(va);
	}
	return 0;
}
EXPORT_SYMBOL(DrvSclOsDirectMemFree);

/* ---- the scaler clock fclk1 ---- */

/* The clock's parents are its selectable rates; the DT node gives the clock, the clock its parents. */
int scl_clk_init(void)
{
	struct clk_hw *hw;
	u32 i, n;

	scl_clk.clk = of_clk_get(scl_np, 0);
	if (IS_ERR(scl_clk.clk)) {
		scl_clk.clk = NULL;
		return -ENODEV;
	}
	hw = __clk_get_hw(scl_clk.clk);
	n = clk_hw_get_num_parents(hw);
	scl_clk.rate = 0;
	scl_clk.idx = 0;
	scl_clk.nr_rates = min_t(u32, n, SCL_MAX_CLKS);
	for (i = 0; i < scl_clk.nr_rates; i++)
		scl_clk.rates[i] = clk_get_rate(clk_hw_get_parent_by_index(hw, i)->clk);
	return 0;
}

void scl_clk_set_rate(u32 rate)
{
	u32 i;

	for (i = 0; i < scl_clk.nr_rates && scl_clk.rates[i] != rate; i++)
		;
	if (i == scl_clk.nr_rates) {
		if (scl_clk.on)
			pr_err("scl: fclk1 has no parent at %u Hz\n", rate);
		else
			pr_info("scl: fclk1 %u Hz noted, the clock is off\n", rate);
		return;
	}
	scl_clk_hold(i, true);
	scl_clk.rate = rate;
	scl_clk.idx = i;
}

/* fclk1 from its parent at idx, running or stopped: the scaler's one hold of it, started once; none while the
 * scaler is not started */
void scl_clk_hold(u32 idx, bool on)
{
	struct clk_hw *parent;

	if (!scl_clk.clk)
		return;
	parent = clk_hw_get_parent_by_index(__clk_get_hw(scl_clk.clk), idx);
	/* the clock is its parent's: no divider, so the parent sets the rate */
	clk_set_parent(scl_clk.clk, parent->clk);
	if (on && !scl_clk.on) {
		clk_prepare(scl_clk.clk);
		clk_enable(scl_clk.clk);
	} else if (!on && scl_clk.on) {
		clk_disable(scl_clk.clk);
		clk_unprepare(scl_clk.clk);
	}
	scl_clk.on = on;
}

void scl_clk_set_index(u32 idx)
{
	if (idx >= scl_clk.nr_rates) {
		pr_err("scl: fclk1 index %u, %u parents\n", idx, scl_clk.nr_rates);
		return;
	}
	scl_clk_set_rate(scl_clk.rates[idx]);
}

/* Over-drive raises the default scaler clock from 432 to 480 MHz. */
u32 scl_default_rate(void)
{
	return mhal_param_scl_od_level ? 480000000U : 432000000U;
}

void scl_clk_release(void)
{
	if (!scl_clk.clk)
		return;
	scl_clk_hold(scl_clk.idx, false);
	clk_put(scl_clk.clk);
	scl_clk.clk = NULL;
}

void DrvSclModuleSetClk(u32 rate)
{
	scl_clk_set_rate(rate);
}
EXPORT_SYMBOL(DrvSclModuleSetClk);

/* Without a preset the default rate; with one, the preset until the clock is up, then the rate last set. */
u32 DrvSclModuleGetClk(void)
{
	if (!mhal_param_scl_clk_rate && mhal_param_scl_clk_idx == -1)
		return scl_default_rate();
	if (!scl_clk.clk)
		return mhal_param_scl_clk_rate;
	return scl_clk.rate;
}
EXPORT_SYMBOL(DrvSclModuleGetClk);
