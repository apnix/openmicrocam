// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * HDMI transmitter in mhal.ko: the device node "mhdmitx" with its five
 * sysfs files, the board wiring read from the device tree, and the small
 * OS helpers other modules may import.
 * Specification: docs/firmware/components/mhal-hdmitx.md §9.
 */
#include <linux/device.h>
#include <linux/export.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/ktime.h>

#include <linux/fs.h>
#include <linux/of.h>
#include <linux/mutex.h>

#include "hdmitx.h"

#define TOKENS_MAX	12

u32 hx_mhal_dbg;

static dev_t hx_devt;
static bool hx_region;
static struct class *hx_cls;
static struct device *hx_node;

/* forcecfg: what was forced through sysfs. */
static u32 fc_flags;
static bool fc_mode_en;
static bool fc_mode_hdmi = true;

/*
 * Split a sysfs write into words, dropping only a trailing newline when one
 * is present so commands written without echo's newline arrive whole.
 */
static int split(const char *buf, size_t count, char *copy, size_t room, char **tok)
{
	char *p = copy;
	char *w;
	size_t len;
	int n = 0;

	if (!count || room < 2)
		return 0;
	len = count;
	if (buf[len - 1] == '\n')
		len--;
	if (!len)
		return 0;
	if (len >= room)
		len = room - 1;
	memcpy(copy, buf, len);
	copy[len] = '\0';
	while ((w = strsep(&p, " ")) && n < TOKENS_MAX)
		tok[n++] = w;
	return n;
}

static void num(const char *s, unsigned int base, u32 *v)
{
	long x;

	if (!kstrtol(s, base, &x))
		*v = x;
}

/* The level last written here; mi_hdmi's own setting is not shown. */
static u32 dbg_written;

static ssize_t dbgmg_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sprintf(buf, "dbglevle: %08x \n", dbg_written);
}

static ssize_t dbgmg_store(struct device *d, struct device_attribute *a, const char *buf, size_t count)
{
	char copy[64];
	char *tok[TOKENS_MAX];

	if (split(buf, count, copy, sizeof(copy), tok) >= 1) {
		num(tok[0], 16, &dbg_written);
		MhalHdmitxSetDebugLevel(NULL, dbg_written);
	}
	return count;
}

/* Pattern generator: kept as a node, refused until the M6 register is confirmed. */
static ssize_t ptgen_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sprintf(buf, "ptgen=0 0 \n");
}

static ssize_t ptgen_store(struct device *d, struct device_attribute *a, const char *buf, size_t count)
{
	return -EOPNOTSUPP;
}

static ssize_t clk_show(struct device *d, struct device_attribute *a, char *buf)
{
	bool on;
	u32 rate;

	hx_clk_query(&on, &rate);
	/* the clock name in a 15-column field, as the stock file shows it */
	return sprintf(buf, "%-15s: En:%d, ClkRate:%d \n", "CLK_HDMI", on, rate);
}

static ssize_t clk_store(struct device *d, struct device_attribute *a, const char *buf, size_t count)
{
	char copy[64];
	char *tok[TOKENS_MAX];
	u32 en = 0, rate = 0;

	if (split(buf, count, copy, sizeof(copy), tok) != 3 || strcmp(tok[0], "clktree")) {
		pr_info("hdmitx: clktree <enable> <rate>\n");
		return count;
	}
	num(tok[1], 10, &en);
	num(tok[2], 10, &rate);
	hx_clk_request(en, rate);
	return count;
}

static ssize_t forcecfg_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sprintf(buf, "Flag:%x, ForceOutputMode(%d, %s), HpdDetect:%x \n", fc_flags,
		       fc_mode_en, fc_mode_hdmi ? "HDMI" : "DVI", hx.hpd_detect);
}

/* forcecfg's two settings: the word that names each and how many words follow it. */
static const struct {
	const char *word;
	int args;
} fc_words[] = { { "outputmode", 2 }, { "hpddetect", 1 } };

static ssize_t forcecfg_store(struct device *d, struct device_attribute *a, const char *buf, size_t count)
{
	char copy[64];
	char *tok[TOKENS_MAX];
	int n = split(buf, count, copy, sizeof(copy), tok);
	unsigned int k;
	u32 v;

	for (k = 0; k < ARRAY_SIZE(fc_words); k++)
		if (n == fc_words[k].args + 1 && !strcmp(tok[0], fc_words[k].word))
			break;
	switch (k) {
	case 0:
		v = fc_mode_en;
		num(tok[1], 10, &v);
		fc_mode_en = v;
		fc_mode_hdmi = tok[2][0] == 'h' && !strcmp(tok[2] + 1, "dmi");
		fc_flags |= BIT(0);
		MApi_HDMITx_ForceHDMIOutputMode(fc_mode_en, fc_mode_hdmi ? HX_HDMI : HX_DVI);
		break;
	case 1:
		v = hx.hpd_detect;
		num(tok[1], 10, &v);
		fc_flags |= BIT(1);
		hx.hpd_detect = v;
		break;
	default:
		pr_info("hdmitx: forcecfg takes 'outputmode EN MODE' (MODE hdmi or dvi) or 'hpddetect EN'\n");
	}
	return count;
}

static ssize_t drvcurcfg_show(struct device *d, struct device_attribute *a, char *buf)
{
	u8 c[11];

	hx_drive_current_read(c);
	return sprintf(buf, "Tap1(0x%02x 0x%02x 0x%02x 0x%02x) Tap2(0x%02x 0x%02x 0x%02x 0x%02x), "
		       "RterM:0x%x, LdoPreDrvCh:0x%x, LdoMuxCh:0x%x \n",
		       c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7], c[8], c[9], c[10]);
}

static ssize_t drvcurcfg_store(struct device *d, struct device_attribute *a, const char *buf, size_t count)
{
	char copy[96];
	char *tok[TOKENS_MAX];
	u8 cur[11];
	u32 v = 0;
	int i;

	if (split(buf, count, copy, sizeof(copy), tok) != 11) {
		pr_info("hdmitx: drvcurcfg <tap1 ch0..3> <tap2 ch0..3> <rterm> <ldo pre-driver> <ldo mux>\n");
		return count;
	}
	for (i = 0; i < 11; i++) {
		num(tok[i], 16, &v);
		cur[i] = v;
	}
	MApi_HDMITX_SetAnalogDrvCur(cur);
	return count;
}

static struct device_attribute hx_attrs[] = {
	__ATTR(dbgmg, 0644, dbgmg_show, dbgmg_store),
	__ATTR(ptgen, 0644, ptgen_show, ptgen_store),
	__ATTR(clk, 0644, clk_show, clk_store),
	__ATTR(forcecfg, 0644, forcecfg_show, forcecfg_store),
	__ATTR(drvcurcfg, 0644, drvcurcfg_show, drvcurcfg_store),
};

/* ---- board wiring ---- */

/* The DDC bus on two GPIOs needs both lines; without one of them there is no bus. */
static void read_ddc_bus(struct device_node *np)
{
	struct mhal_line sda, scl;
	u32 sw = 0;

	of_property_read_u32(np, "i2c_sw", &sw);
	if (!sw) {
		hx_ddc_bus = HX_DDC_ADAPTER;
		return;
	}
	hx_ddc_bus = HX_DDC_NONE;
	if (mhal_line_of(&sda, np, "i2c_sda_gpio", "sda")) {
		pr_warn("hdmitx: no DDC bus: no SDA line in the device tree\n");
		return;
	}
	if (mhal_line_of(&scl, np, "i2c_scl_gpio", "scl")) {
		pr_warn("hdmitx: no DDC bus: no SCL line in the device tree\n");
		mhal_line_put(&sda);
		return;
	}
	hx_ddc_sda = sda;
	hx_ddc_scl = scl;
	hx_ddc_bus = HX_DDC_GPIO;
}

static void read_wiring(void)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, "sstar,hdmitx");
	u32 v;

	if (!np)
		return;
	if (!of_property_read_u32(np, "i2c_id", &v))
		hx_ddc_set_adapter(v);
	if (!mhal_line_of(&hx.hpd, np, "hpd_gpio", "hpd"))
		hx_hpd_take();
	else
		pr_warn("hdmitx: no hot-plug GPIO in the device tree\n");
	if (!of_property_read_u32(np, "hpd_irq", &v))
		hx.hpd_irq = v;
	read_ddc_bus(np);
}

/*
 * The device "mhdmitx" in the platform's class, with a device number but no
 * character device behind it: only its sysfs files are used.
 */
int _DrvHdmitxModuleInit(void)
{
	int i;

	if (hx_region)
		return 0;
	/* the exported calls take the lock whether or not the device below comes up */
	mutex_init(&hx.lock);
	if (alloc_chrdev_region(&hx_devt, 0, 1, "mhdmitx"))
		return -ENODEV;
	hx_region = true;
	hx_cls = msys_get_sysfs_class();
	if (!hx_node) {
		hx_node = device_create(hx_cls, NULL, hx_devt, NULL, "mhdmitx");
		if (IS_ERR(hx_node)) {
			hx_node = NULL;
		} else {
			for (i = 0; i < ARRAY_SIZE(hx_attrs); i++)
				device_create_file(hx_node, &hx_attrs[i]);
		}
	}
	read_wiring();
	return 0;
}

void _DrvHdmitxModuleDeInit(void)
{
	int i;

	if (!hx_region)
		return;
	if (hx_node) {
		for (i = ARRAY_SIZE(hx_attrs) - 1; i >= 0; i--)
			device_remove_file(hx_node, &hx_attrs[i]);
		device_destroy(hx_cls, hx_devt);
		hx_node = NULL;
	}
	hx_cls = NULL;
	mhal_line_put(&hx.hpd);
	mhal_line_put(&hx_ddc_sda);
	mhal_line_put(&hx_ddc_scl);
	hx_clk_put();
	unregister_chrdev_region(hx_devt, 1);
	hx_region = false;
}

/* ---- helpers exported for other modules ---- */

void *DrvHdmitxOsMemAlloc(u32 size)
{
	return kzalloc(size, GFP_KERNEL);
}
EXPORT_SYMBOL(DrvHdmitxOsMemAlloc);

void DrvHdmitxOsMemRelease(void *p)
{
	kfree(p);
}
EXPORT_SYMBOL(DrvHdmitxOsMemRelease);

/* Milliseconds of the monotonic clock. */
u32 DrvHdmitxOsGetSystemTime(void)
{
	struct timespec64 ts;

	ktime_get_ts64(&ts);
	return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
EXPORT_SYMBOL(DrvHdmitxOsGetSystemTime);
