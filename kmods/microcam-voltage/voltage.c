// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_voltage — Mercury6's core voltage rails. A rail's regulator takes its level from a few VID pins: the level
 * whose index the pins spell (pin b = bit b) is the voltage in the rail's list. Several parts of the system ask a rail
 * for a voltage, each with its own demand; the rail runs at the highest demand, raised to the next level it has.
 *
 * A DT node per rail (compatible "sstar,voltage-ctrl", the node's name is the rail's): vid-gpios, the pins from bit 0;
 * vid-voltages, the mV of each level, rising; init-voltage, the user's demand at start. The chip's demands at a rail's
 * start, as the vendor's kernel makes them: a rail with init-voltage puts the temperature demand of 1000 mV on each of
 * the chip's rails up so far, itself included; a chip's rail without it starts with the user's demand at 1000 mV, any
 * other rail with no demand.
 * /sys/devices/system/voltage/<rail>/ has the stock files: scaling_voltage, voltage_available, voltage_current,
 * vid_gpio_map.
 */
#include <linux/module.h>
#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <microcam_voltage.h>
#include "voltage_linux.h"

enum demander { CPUFREQ, TEMPERATURE, VENC, MIU, IPUFREQ, USER, DEMANDERS };

static const char *const demander_name[DEMANDERS] = {
	"VOLTAGE_DEMANDER_CPUFREQ", "VOLTAGE_DEMANDER_TEMPERATURE", "VOLTAGE_DEMANDER_VENC",
	"VOLTAGE_DEMANDER_MIU", "VOLTAGE_DEMANDER_IPUFREQ", "VOLTAGE_DEMANDER_USER",
};

#define CHIP_MV		1000	/* the temperature demand, and a chip's rail's user demand without init-voltage */

static const char *const chip_rails[] = { "cpu_power", "core_power", "dla_power" };

static bool chip_rail(const char *name)
{
	return match_string(chip_rails, ARRAY_SIZE(chip_rails), name) >= 0;
}

struct rail {
	struct device dev;		/* /sys/devices/system/voltage/<name> */
	const char *name;
	unsigned int width;		/* VID pins */
	struct gpio_desc **pins;
	int *pin_nr;			/* the pins' numbers as the vendor names them, for vid_gpio_map */
	u32 *levels;			/* mV, 1 << width of them */
	int mv;				/* the level the pins spell now */
	bool scaling;			/* the pins follow the demands */
	int demand[DEMANDERS];		/* mV, 0 for none */
	struct mutex lock;
	struct list_head node;
};

static LIST_HEAD(rails);
static DEFINE_MUTEX(rails_lock);

static struct bus_type rails_bus = { .name = "voltage", .dev_name = "voltage" };
static bool subsys_up;

static struct rail *rail_by_name(const char *name)
{
	struct rail *r, *found = NULL;

	mutex_lock(&rails_lock);
	list_for_each_entry(r, &rails, node)
		if (!strcmp(r->name, name)) {
			found = r;
			break;
		}
	mutex_unlock(&rails_lock);
	return found;
}

/* the lowest level that gives at least mv, else the highest */
static int level_for(struct rail *r, int mv)
{
	unsigned int n = 1 << r->width, i;

	for (i = 0; i < n; i++)
		if (r->levels[i] >= mv)
			break;
	if (i == n)
		i = n - 1;
	if (r->levels[i] != mv)
		pr_err("[Core Voltage] %s: Not support %dmV, use %dmV\n", r->name, mv, r->levels[i]);
	return i;
}

/* the pins to the highest demand; the caller holds the rail's lock, or the rail is not published yet */
static void drive(struct rail *r)
{
	int want = 0, i, level, b;

	if (!r->scaling)
		return;
	for (i = 0; i < DEMANDERS; i++)
		want = max(want, r->demand[i]);
	level = level_for(r, want);
	for (b = 0; b < r->width; b++)
		gpiod_direction_output_raw(r->pins[b], level >> b & 1);
	r->mv = r->levels[level];
}

int set_core_voltage(const char *name, int demander, int mv)
{
	struct rail *r;

	if (demander < 0 || demander >= DEMANDERS)
		return -EINVAL;
	r = rail_by_name(name);
	if (!r)
		return -EINVAL;
	mutex_lock(&r->lock);
	r->demand[demander] = mv;
	drive(r);
	mutex_unlock(&r->lock);
	return 0;
}
EXPORT_SYMBOL(set_core_voltage);

int get_core_voltage(const char *name, int *mv)
{
	struct rail *r = rail_by_name(name);

	if (!r)
		return -EINVAL;
	*mv = r->mv;
	return 0;
}
EXPORT_SYMBOL(get_core_voltage);

/* the rail's levels (mV) and their count */
int core_voltage_available(const char *name, u32 **levels, int *n)
{
	struct rail *r = rail_by_name(name);

	if (!r)
		return -EINVAL;
	if (!levels || !n)
		return -1;
	*levels = r->levels;
	*n = 1 << r->width;
	return 0;
}
EXPORT_SYMBOL(core_voltage_available);

/* the rail's VID pins (their numbers) and their count */
int core_voltage_pin(const char *name, int **pins, int *n)
{
	struct rail *r = rail_by_name(name);

	if (!r)
		return -EINVAL;
	if (!pins || !n)
		return -1;
	*pins = r->pin_nr;
	*n = r->width;
	return 0;
}
EXPORT_SYMBOL(core_voltage_pin);

/* --- /sys/devices/system/voltage/<rail>/ --- */

#define rail_of(d)	container_of(d, struct rail, dev)
#define emit(...)	(len += scnprintf(buf + len, PAGE_SIZE - len, __VA_ARGS__))

static ssize_t scaling_voltage_show(struct device *d, struct device_attribute *a, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", rail_of(d)->scaling);
}

static ssize_t scaling_voltage_store(struct device *d, struct device_attribute *a, const char *buf, size_t n)
{
	struct rail *r = rail_of(d);
	int on;

	if (sscanf(buf, "%d", &on) != 1)
		return -EINVAL;
	mutex_lock(&r->lock);
	r->scaling = on;
	drive(r);
	mutex_unlock(&r->lock);
	return n;
}

static ssize_t voltage_available_show(struct device *d, struct device_attribute *a, char *buf)
{
	struct rail *r = rail_of(d);
	unsigned int i, b;
	ssize_t len = 0;

	emit("\tVcore(mV)");
	for (b = 0; b < r->width; b++)
		emit("\tvid_%d(%d)", b, r->pin_nr[b]);
	emit("\n");
	for (i = 0; i < 1 << r->width; i++) {
		emit("[%d]\t%u", i, r->levels[i]);
		for (b = 0; b < r->width; b++)
			emit("\t\t%u", i >> b & 1);
		emit("\n");
	}
	return len;
}

static ssize_t voltage_current_show(struct device *d, struct device_attribute *a, char *buf)
{
	struct rail *r = rail_of(d);
	ssize_t len = 0;
	int i;

	emit("%d\n", r->mv);
	for (i = 0; i < DEMANDERS; i++)
		if (r->demand[i])
			emit("    %-32s%d\n", demander_name[i], r->demand[i]);
		else
			emit("    %-32s-\n", demander_name[i]);
	return len;
}

static ssize_t voltage_current_store(struct device *d, struct device_attribute *a, const char *buf, size_t n)
{
	struct rail *r = rail_of(d);
	bool scaling;
	int mv;

	if (sscanf(buf, "%d", &mv) != 1)
		return -EINVAL;
	mutex_lock(&r->lock);
	scaling = r->scaling;
	if (scaling) {
		r->demand[USER] = mv;
		drive(r);
	}
	mutex_unlock(&r->lock);
	if (!scaling)
		printk(KERN_DEFAULT "[Core Voltage] voltage scaling not enable\n");
	return n;
}

static ssize_t vid_gpio_map_show(struct device *d, struct device_attribute *a, char *buf)
{
	struct rail *r = rail_of(d);
	ssize_t len = 0;
	unsigned int b;

	for (b = 0; b < r->width; b++)
		emit("vid_%d=%d ", b, r->pin_nr[b]);
	emit("\n");
	return len;
}

static DEVICE_ATTR_RW(scaling_voltage);
static DEVICE_ATTR_RO(voltage_available);
static DEVICE_ATTR_RW(voltage_current);
static DEVICE_ATTR_RO(vid_gpio_map);

static struct attribute *rail_attrs[] = {
	&dev_attr_scaling_voltage.attr, &dev_attr_voltage_available.attr, &dev_attr_voltage_current.attr,
	&dev_attr_vid_gpio_map.attr, NULL
};
ATTRIBUTE_GROUPS(rail);

/* --- the rails --- */

static void rail_free(struct device *d)
{
}

/* a VID pin's number: its line on the pad controller, the number the vendor's DT gives it */
static int pin_nr(struct device_node *np, unsigned int b)
{
	struct of_phandle_args pin;

	if (of_parse_phandle_with_args(np, "vid-gpios", "#gpio-cells", b, &pin))
		return -1;
	of_node_put(pin.np);
	return pin.args[0];
}

static int rail_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct rail *r, *other;
	unsigned int b;
	int n, err;
	u32 init;

	r = devm_kzalloc(dev, sizeof(*r), GFP_KERNEL);
	if (!r)
		return -ENOMEM;
	r->name = np->name;
	mutex_init(&r->lock);
	n = gpiod_count(dev, "vid");
	if (n <= 0 || n > 4 || of_property_count_u32_elems(np, "vid-voltages") != 1 << n) {
		dev_err(dev, "give vid-gpios (1 to 4) and as many vid-voltages as their levels\n");
		return -EINVAL;
	}
	r->width = n;
	r->pins = devm_kcalloc(dev, n, sizeof(*r->pins), GFP_KERNEL);
	r->pin_nr = devm_kcalloc(dev, n, sizeof(*r->pin_nr), GFP_KERNEL);
	r->levels = devm_kcalloc(dev, 1 << n, sizeof(*r->levels), GFP_KERNEL);
	if (!r->pins || !r->pin_nr || !r->levels)
		return -ENOMEM;
	of_property_read_u32_array(np, "vid-voltages", r->levels, 1 << n);
	for (b = 0; b < n; b++) {
		r->pins[b] = devm_gpiod_get_index(dev, "vid", b, GPIOD_ASIS);
		if (IS_ERR(r->pins[b]))
			return dev_err_probe(dev, PTR_ERR(r->pins[b]), "VID pin %u\n", b);
		r->pin_nr[b] = pin_nr(np, b);
	}

	mutex_lock(&rails_lock);
	if (!subsys_up) {
		err = subsys_system_register(&rails_bus, NULL);
		subsys_up = !err;
	}
	mutex_unlock(&rails_lock);
	if (!subsys_up)
		return -ENODEV;

	/* the chip's demands, then the pins follow them: first the rails up before, which take the temperature demand */
	if (!of_property_read_u32(np, "init-voltage", &init)) {
		mutex_lock(&rails_lock);
		list_for_each_entry(other, &rails, node)
			if (chip_rail(other->name)) {
				mutex_lock(&other->lock);
				other->demand[TEMPERATURE] = CHIP_MV;
				drive(other);
				mutex_unlock(&other->lock);
			}
		mutex_unlock(&rails_lock);
		if (chip_rail(r->name))
			r->demand[TEMPERATURE] = CHIP_MV;
		r->demand[USER] = init;
	} else if (chip_rail(r->name)) {
		r->demand[USER] = CHIP_MV;
	}
	r->scaling = true;
	drive(r);

	/* the rail set up, now the others and sysfs may see it */
	r->dev.bus = &rails_bus;
	r->dev.groups = rail_groups;
	r->dev.release = rail_free;
	dev_set_name(&r->dev, "%s", r->name);
	err = device_register(&r->dev);
	if (err) {
		put_device(&r->dev);
		return err;
	}
	platform_set_drvdata(pdev, r);
	mutex_lock(&rails_lock);
	list_add_tail(&r->node, &rails);
	mutex_unlock(&rails_lock);
	return 0;
}

static VOLTAGE_REMOVE_RET rail_remove(struct platform_device *pdev)
{
	struct rail *r = platform_get_drvdata(pdev);

	mutex_lock(&rails_lock);
	list_del(&r->node);
	mutex_unlock(&rails_lock);
	device_unregister(&r->dev);
	return VOLTAGE_REMOVE_OK;
}

static const struct of_device_id rail_ids[] = {
	{ .compatible = "sstar,voltage-ctrl" },
	{ }
};
MODULE_DEVICE_TABLE(of, rail_ids);

static struct platform_driver rail_driver = {
	.probe = rail_probe,
	.remove = rail_remove,
	.driver = { .name = "microcam-voltage", .of_match_table = rail_ids },
};

static int __init voltage_init(void)
{
	return platform_driver_register(&rail_driver);
}
module_init(voltage_init);

static void __exit voltage_exit(void)
{
	platform_driver_unregister(&rail_driver);
	if (subsys_up)
		bus_unregister(&rails_bus);
}
module_exit(voltage_exit);

MODULE_DESCRIPTION("Mercury6 core voltage rails: VID pins, the demands of the system's parts, the stock sysfs files");
MODULE_LICENSE("Dual MIT/GPL");
