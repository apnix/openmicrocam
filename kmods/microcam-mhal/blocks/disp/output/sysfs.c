/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * DISP output: the texts of the sysfs files clk and turndrv (§10.3, §12.6). Split the writable kernfs
 * buffer at spaces. Parse all arguments before changing a clock or DAC trim.
 */
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/printk.h>
#include <linux/string.h>
#include "output.h"

/* ---- clk: the four DT clocks of §10.1 ---- */
static const char *const clk_names[OUT_DT_CLOCKS] = { "mop0", "mop1", "disp432", "disp216" };

ssize_t disp_out_clk_show(char *buf)
{
	ssize_t n = 0;
	unsigned i;

	for (i = 0; i < OUT_DT_CLOCKS; i++) {
		bool on;
		u32 rate = out_dt_get(i, &on);

		n += scnprintf(buf + n, PAGE_SIZE - n, "CLK_%-15s: En:%d, ClkRate:%u \n", clk_names[i], on, rate);
	}
	return n;
}

/*
 * "<clock> <enable> <rate>" sets one clock. Four rates may stand in place of one: the clock takes the last.
 * "clktree 1" requires four rates. "clktree 0" permits the same rate arguments as before, but needs none.
 */
ssize_t disp_out_clk_store(const char *buf, size_t n)
{
	char *w[DISP_WORDS];
	unsigned words = disp_cut_words(buf, w), i;
	u32 en, rates[OUT_DT_CLOCKS];
	bool tree = !strcmp(w[0], "clktree");
	unsigned clk = 0;

	if (words != 3 && words != 2 + OUT_DT_CLOCKS && !(tree && words == 2)) {
		printk("\033[1;32m----------------- CLK TREE  -----------------\nclktree [En] [Value0 ~ 3]\n"
		       "----------------- DRV Update -----------------\n[CLK Type] [En] [Value]\n"
		       "----------------- CLK Type ----------------- \nmop0, ClkRate\nmop1, ClkRate\ndisp432, ClkRate\n"
		       "disp216, ClkRate\n\n\033[m");
		return -EINVAL;
	}
	while (!tree && clk < OUT_DT_CLOCKS && strcmp(w[0], clk_names[clk]))
		clk++;
	if (clk == OUT_DT_CLOCKS) {
		pr_err("disp: clk: no clock %s\n", w[0]);
		return -EINVAL;
	}
	if (kstrtouint(w[1], 10, &en) || en > 1 || (tree && en && words != 2 + OUT_DT_CLOCKS))
		return -EINVAL;
	for (i = 2; i < words; i++)
		if (kstrtouint(w[i], 10, &rates[i - 2]))
			return -EINVAL;
	if (tree) {
		if (out_dt_tree(en, rates)) {
			pr_err("disp: clk: the clock tree did not turn %s\n", en ? "on" : "off");
			return -EIO;
		}
		return n;
	}
	out_dt_store(clk, en, rates[words - 3]);
	return n;
}

/* ---- turndrv: the VGA DAC trim, R G B ---- */
ssize_t disp_out_turndrv_show(char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "Vga Drv: 0x%02x 0x%02x 0x%02x \n", disp_r16(DISP_REG(B_DAC, 0x1C)) & 0x7f,
			 disp_r16(DISP_REG(B_DAC, 0x1B)) & 0x7f, disp_r16(DISP_REG(B_DAC, 0x1A)) & 0x7f);
}

ssize_t disp_out_turndrv_store(const char *buf, size_t n)
{
	char *w[DISP_WORDS];
	long v;

	if (disp_cut_words(buf, w) != 2 || strcmp(w[0], "vga_drv")) {
		printk("\033[1;32mvga_drv [value] \n\033[m");
		return -EINVAL;
	}
	if (kstrtol(w[1], 10, &v) || v < S16_MIN || v > S16_MAX)
		return -EINVAL;
	out_drive_tune(v);
	return n;
}
