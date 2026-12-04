// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Part "core" of the codec group: the log table shared with JPE and the files of the class device "venc" — log_ctrl,
 * fw_log_ctrl, ramlog, venc_param_ctrl (venc's), ven_clock, ven_clock_2nd, ven_clock_axi.
 * Spec: mhal-vcodec.md §2.2, §2.8.
 */
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/device.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/string.h>
#include <mhal/pads.h>
#include "core_priv.h"


/* ---- the log table (E2: JPE names it too) --------------------------------------------------------------------- */
struct ven_log_filter { u32 id; const char *name; u32 level; };
struct ven_log_filter ven_log_filters[] = {
	{ 0, "mhe", 1 }, { 1, "mfe", 1 }, { 2, "sys", 1 }, { 3, "jpeg", 1 }, { 4, "jios", 1 }, { 5, "jops", 1 },
	{ 6, "jdev", 1 }, { 7, "jctx", 1 }, { 8, "jenc", 1 }, { 9, "wrap", 1 }, { 0xb, "dbg", 1 }, { 0xb, "vapi", 1 },
	{ 0xc, "vfun", 1 }, { 0xd, "waves", 1 }, { 0xe, "prod", 1 }, { 0xf, "vdi", 1 }, { 0x10, "ut", 1 },
	{ 0x11, "vcodec", 1 }, { 0x12, "vdec", 1 },
};
#define LOG_TOP 5

/* mod is the row's index in the table */
int codec_log_on(u32 mod, u32 level)
{
	return mod < ARRAY_SIZE(ven_log_filters) && ven_log_filters[mod].level >= level;
}

static ssize_t log_show(struct device *dev, struct device_attribute *a, char *buf)
{
	ssize_t n = 0;
	int i;

	for (i = 0; i < ARRAY_SIZE(ven_log_filters); i++)
		n += scnprintf(buf + n, PAGE_SIZE - n, "%s:%u ", ven_log_filters[i].name, ven_log_filters[i].level);
	return n;
}

/* "<name>:<level>" or "all:<level>"; the level is held to 0 … 5 */
static ssize_t log_store(struct device *dev, struct device_attribute *a, const char *buf, size_t count)
{
	const char *colon = strchr(buf, ':');
	size_t len = colon ? colon - buf : 0;
	long level;
	int i;

	if (!colon || sscanf(colon + 1, "%ld", &level) != 1)
		return count;
	level = clamp(level, 0L, (long)LOG_TOP);
	for (i = 0; i < ARRAY_SIZE(ven_log_filters); i++) {
		const char *row = ven_log_filters[i].name;

		if ((len == 3 && !strncmp(buf, "all", 3)) || (strlen(row) == len && !strncmp(buf, row, len)))
			ven_log_filters[i].level = level;
	}
	return count;
}

/* ---- the firmware's UART (§2.8): pads 4 / 5 in mode 0x73, 101E.54 low nibble 6 --------------------------------- */
#define PAD_TX		0x70020
#define PAD_RX		0x70021
#define PAD_MODE	0x73
#define REG_101E_54	((void __iomem *)(0xFD000000UL + (0x101Eu << 9) + (0x54u << 2)))

static ssize_t uart_show(struct device *dev, struct device_attribute *a, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "venc_fw uart is %s.\n", cc.fw_uart ? "enabled" : "disabled");
}

/* how many of the two UART lines the pad table does not give the firmware */
static int uart_pads_off(void)
{
	static const struct { int line, pad; } want[] = { { PAD_TX, 4 }, { PAD_RX, 5 } };
	int i, off = 0;

	for (i = 0; i < ARRAY_SIZE(want); i++)
		off += mhal_padmux_getmode(want[i].line) != PAD_MODE || mhal_padmux_getpad(want[i].line) != want[i].pad;
	return off;
}

static ssize_t uart_store(struct device *dev, struct device_attribute *a, const char *buf, size_t count)
{
	u16 v = readw(REG_101E_54) & ~0xf;
	int on;

	if (sscanf(buf, "%d", &on) != 1)
		return count;
	if (on && uart_pads_off())
		pr_warn("codec: firmware uart pads not in mode %#x\n", PAD_MODE);
	if (mhal_pads_by_block())	/* where the pads are pinctrl's, those of the firmware's UART are not wired */
		writew(on ? v | 6 : v, REG_101E_54);
	cc.fw_uart = on;
	return count;
}

/* ---- venc_param_ctrl: venc's settings ---------------------------------------------------------------------------- */
static ssize_t param_show(struct device *dev, struct device_attribute *a, char *buf)
{
	return venc_param_ctrl_show(buf);
}

static ssize_t param_store(struct device *dev, struct device_attribute *a, const char *buf, size_t count)
{
	return venc_param_ctrl_store(buf, count);
}

/* ---- the three clocks (§2.2) ------------------------------------------------------------------------------------ */
#define MHZ		1000000u
#define PLL_TOP		(1024 * MHZ)
#define PLL_STEP	(16 * MHZ)

static const int venpll_index[CODEC_CLKS] = { 0, 3, 3 };

static int clk_of(struct device_attribute *a);

static ssize_t rates_show(struct device *dev, struct device_attribute *a, char *buf)
{
	int i = clk_of(a), n;
	struct clk_hw *hw = cc.clk[i] ? __clk_get_hw(cc.clk[i]) : NULL, *p;
	ssize_t len = 0;
	u32 r, now = cc.rate[i];	/* the rate last chosen, the default before any */

	if (!hw)
		return 0;
	p = clk_hw_get_parent_by_index(hw, venpll_index[i]);
	for (r = PLL_TOP; p && p->clk && r >= PLL_STEP; r -= PLL_STEP) {
		u32 got = clk_round_rate(p->clk, r);

		if (got <= cc.rate_max)
			len += scnprintf(buf + len, PAGE_SIZE - len, " %u%s\n", got, got == now ? " <--" : "");
	}
	for (n = 0; (p = clk_hw_get_parent_by_index(hw, n)) != NULL; n++) {
		r = clk_hw_get_rate(p);
		if (n == venpll_index[i])
			continue;
		len += scnprintf(buf + len, PAGE_SIZE - len, " %u%s\n", r, r == now ? " <--" : "");
	}
	return len;
}

/* decimal Hz, held to 1 … the maximum; refused while the encoder device is up (the decoder's is not looked at) */
static ssize_t rate_store(struct device *dev, struct device_attribute *a, const char *buf, size_t count)
{
	int i = clk_of(a);
	unsigned long hz;

	if (sscanf(buf, "%lu", &hz) != 1)
		return count;
	if (codec_dev_up(CODEC_ENC)) {
		pr_err("codec: encoder device up, set the clock before it\n");
		return count;
	}
	hz = clamp(hz, 1ul, (unsigned long)cc.rate_max);
	cc.rate_req[i] = hz;
	codec_set_rate(i, hz);
	return count;
}

/* the clocks first, by their index; a reader opens each file by its name */
static struct device_attribute codec_attrs[] = {
	__ATTR(ven_clock, 0600, rates_show, rate_store),
	__ATTR(ven_clock_2nd, 0600, rates_show, rate_store),
	__ATTR(ven_clock_axi, 0600, rates_show, rate_store),
	__ATTR(venc_param_ctrl, 0600, param_show, param_store),
	__ATTR(log_ctrl, 0600, log_show, log_store),
	__ATTR(fw_log_ctrl, 0600, uart_show, uart_store),
	__ATTR(ramlog, 0600, codec_ramlog_show, codec_ramlog_store),
};
#define CLK_ATTR0	0	/* codec_attrs[i] is clock i's */

static int clk_of(struct device_attribute *a)
{
	return a - &codec_attrs[CLK_ATTR0];
}

int codec_sys_init(void)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(codec_attrs); i++)
		device_create_file(cc.cdevice, &codec_attrs[i]);
	return sysfs_create_link(&cc.pdev->dev.kobj, &cc.cdevice->kobj, "venc");
}

void codec_sys_exit(void)
{
	int i;

	sysfs_remove_link(&cc.pdev->dev.kobj, "venc");
	for (i = ARRAY_SIZE(codec_attrs) - 1; i >= 0; i--)
		device_remove_file(cc.cdevice, &codec_attrs[i]);
	codec_ramlog_exit();
}
