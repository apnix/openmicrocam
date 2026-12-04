// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * GE block's place in mhal.ko: the start and stop the module's load and unload call, the
 * "mge" device with its geclk file, the engine clock of the device tree node, the interrupt number.
 * Specification: docs/firmware/components/gfx-ge.md §4.2.
 */
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/export.h>
#include <linux/kdev_t.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <microcam_linux.h>

#include <mhal/core.h>
#include "ge.h"

static struct device_node *ge_node;
static struct class *ge_class;
static struct device *ge_dev;
static bool ge_class_own;
static u32 ge_irq;
static bool ge_irq_known;
static u32 ge_rate_hz;		/* rate set through geclk; 0: the clock follows its first parent */

/* the rates of the engine clock's parents after the first one */
static const u32 ge_rates[] = { 216000000, 172800000, 144000000, 320000000, 384000000, 432000000, 240000000 };

/* rate 0: switch every clock of the node to its first parent; otherwise set the rate. Then run it. */
void ge_clock_on(u32 rate_hz)
{
	int i, n = ge_node ? of_clk_get_parent_count(ge_node) : 0;

	for (i = 0; i < n; i++) {
		struct clk *c = of_clk_get(ge_node, i);

		if (IS_ERR(c))
			continue;
		if (rate_hz) {
			clk_set_rate(c, rate_hz);
		} else {
			struct clk_hw *p = clk_hw_get_parent_by_index(__clk_get_hw(c), 0);

			if (p)
				clk_set_parent(c, p->clk);
		}
		clk_prepare(c);
		clk_enable(c);
		clk_put(c);
	}
}

void ge_clock_off(void)
{
	int i, n = ge_node ? of_clk_get_parent_count(ge_node) : 0;

	for (i = 0; i < n; i++) {
		struct clk *c = of_clk_get(ge_node, i);

		if (IS_ERR(c))
			continue;
		clk_disable(c);
		clk_unprepare(c);
		clk_put(c);
	}
}

u32 ge_irq_number(void)
{
	if (!ge_irq_known)
		pr_err("ge: no interrupt number from the device tree\n");
	return ge_irq_known ? ge_irq : 0;
}

static ssize_t geclk_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	char *p = buf;
	unsigned int i;

	if (ge_rate_hz)
		p += sprintf(p, "geclk: %u Hz\n", ge_rate_hz);
	else
		p += sprintf(p, "geclk: follows the MIU clock\n");
	p += sprintf(p, "available:");
	for (i = 0; i < ARRAY_SIZE(ge_rates); i++)
		p += sprintf(p, " %u", ge_rates[i]);
	p += sprintf(p, "\n");
	return p - buf;
}

/* "<id> clk=<rate in Hz>": the id is read and not used; a rate of 0 is refused */
static ssize_t geclk_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t n)
{
	unsigned int id, rate;

	if (sscanf(buf, "%u clk=%u", &id, &rate) == 2 && rate) {
		ge_rate_hz = rate;
		ge_clock_on(ge_rate_hz);
		pr_info("ge: clock set to %u Hz\n", rate);
	} else {
		pr_info("ge: write \"<id> clk=<rate>\" to geclk, a rate of:");
		for (id = 0; id < ARRAY_SIZE(ge_rates); id++)
			pr_cont(" %u", ge_rates[id]);
		pr_cont("\n");
	}
	return n;
}

static DEVICE_ATTR(geclk, 0644, geclk_show, geclk_store);

int _DrvGeModuleInit(void)
{
	struct device *dev;
	int irq;

	if (!ge_class) {
		ge_class = msys_get_sysfs_class();
		if (!ge_class) {
			ge_class = class_create("m_ge_class");
			ge_class_own = true;
		}
		dev = device_create(ge_class, NULL, MKDEV(250, 240), NULL, "mge");
		device_create_file(dev, &dev_attr_geclk);
		ge_dev = dev;
	}
	ge_node = of_find_compatible_node(NULL, NULL, "sstar,ge0");
	irq = of_irq_to_resource(ge_node, 0, NULL);
	if (irq > 0) {
		ge_irq = irq;
		ge_irq_known = true;
	} else {
		pr_err("ge: no interrupt in the device tree node\n");
	}
	return 1;
}
EXPORT_SYMBOL(_DrvGeModuleInit);

/* tear down what _DrvGeModuleInit created: geclk, the mge device and our own class */
void DrvGeModuleExit(void)
{
	pr_info("ge: module exit\n");
	if (!ge_class)
		return;
	if (!IS_ERR_OR_NULL(ge_dev)) {
		device_remove_file(ge_dev, &dev_attr_geclk);
		device_destroy(ge_class, MKDEV(250, 240));
	}
	if (ge_class_own)
		class_destroy(ge_class);
	ge_dev = NULL;
	ge_class = NULL;
	ge_class_own = false;
}
EXPORT_SYMBOL(DrvGeModuleExit);
