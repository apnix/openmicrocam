// SPDX-License-Identifier: GPL-2.0
/*
 * The pads of SigmaStar Mercury6 (SSC8836): which block drives each of the 163, and each one as a GPIO line.
 *
 * A pad is a GPIO line when the settings of its GPIO mode hold: on most pads one bit beside the pad's OEN, OUT and IN
 * bits, and the pad then stays the line's whatever block is routed to it. Otherwise a block reaches a pad through a
 * mode: a field in one of the routing banks whose value names the set of pads the block takes (the ETH and USB pads
 * go back to their PHY by several bits instead). Modes overlap, so selecting a mode first turns off every other mode
 * holding one of its pads, the GPIO mode too, in the bits the mode does not write itself: a pad never passes through a
 * value the mode does not end with. A pad of the PM domain routed from a block outside it
 * also needs its own crossing bit.
 *
 * The tables, pinctrl-mercury6.h, number the pads as the GPIO lines; a pinctrl function is a mode field, a group one
 * of its values. A pad's configuration is its pull (on or off, up or down) and its drive level, a field of one or two
 * bits on the pads that have them, and on the sensor pads their input on or off; the level is the field's value, so DT names it "sstar,drive-level", not in mA. A
 * pad driven to a level by its configuration is a GPIO output (its GPIO mode, OUT, OEN clear); its output off is OEN
 * set, in any mode. These two are not read back: debugfs reads every configuration of every pad, and those reads of
 * all the pads stopped the bus (likely the ETH PHY's banks, its PHY off). Facts: the OpenMicroCam specification, kernel-platform §6.1, §6.2.
 */
#include <linux/gpio/driver.h>
#include <linux/io.h>
#include <linux/mod_devicetable.h>
#include <linux/platform_device.h>
#include <linux/pinctrl/pinconf.h>
#include <linux/pinctrl/pinconf-generic.h>
#include <linux/pinctrl/pinctrl.h>
#include <linux/pinctrl/pinmux.h>
#include <linux/slab.h>
#include <linux/spinlock.h>

/* a 16-bit register: its RIU bank and its index there; the RIU starts at 0x1F000000, a bank is 0x200 bytes, its
 * registers 4 bytes apart */
#define RIU_BASE	0x1f000000
#define R(bank, idx)	((bank) << 8 | (idx))
#define R_BANK(r)	((r) >> 8)
#define R_IDX(r)	((r) & 0xff)
#define BANK_SIZE	0x200
#define PM_BANKS_END	0x1000	/* the PM domain's banks are the ones below */

struct m6_bit {
	u32 reg;
	u16 mask;
};

/* a field set to a value */
struct m6_set {
	u32 reg;
	u16 mask;
	u16 val;
};

struct m6_pad {
	const char *name;
	struct m6_bit oen, out, in;	/* OEN set: the output is off */
	const struct m6_set *gpio;	/* the settings of the GPIO mode */
	unsigned int ngpio;
	struct m6_bit drive;		/* the drive level field; mask 0: the pad has none */
	struct m6_bit pull, pull_up;	/* the pull on, and up rather than down; mask 0: no pull */
	struct m6_bit ie;		/* the input on; mask 0: not settable */
	struct m6_set ext;		/* a PM pad's crossing to a block outside the PM domain; mask 0: none */
};

struct m6_mode {
	unsigned int function;
	const char *name;
	const struct m6_set *sets;
	unsigned int nsets;
	const unsigned int *pins;
	unsigned int npins;
};

#define B(r, m)		{ r, m }
#define S(r, m, v)	{ r, m, v }
#define LIST(t, ...)	(const t[]){ __VA_ARGS__ }, sizeof((const t[]){ __VA_ARGS__ }) / sizeof(t)
#define GPIO(...)	.gpio = LIST(struct m6_set, __VA_ARGS__)
#define SETS(...)	.sets = LIST(struct m6_set, __VA_ARGS__)
#define PINS(...)	.pins = LIST(unsigned int, __VA_ARGS__)
/* most pads: OEN, OUT and IN are bits 2, 1, 0 of the pad's own register, the GPIO mode its bit 3 */
#define PAD(n, r, ...) \
	{ .name = n, .oen = B(r, BIT(2)), .out = B(r, BIT(1)), .in = B(r, BIT(0)), GPIO(S(r, BIT(3), BIT(3))), __VA_ARGS__ }
#define PAD_OF(n, o, out_, in_, gpio, ...) \
	{ .name = n, .oen = o, .out = out_, .in = in_, gpio, __VA_ARGS__ }
#define MODE(f, n, sets, pins)	{ .function = f, .name = n, sets, pins }

#include "pinctrl-mercury6.h"

#define NBANKS 10

struct mercury6_pinctrl {
	struct device *dev;
	struct {
		u16 bank;
		void __iomem *base;
	} banks[NBANKS];
	unsigned int nbanks;
	raw_spinlock_t lock;	/* a read-modify-write of a register: one register holds several pads' or modes' bits */
	struct pinctrl_dev *pctl;
	struct gpio_chip chip;
	const char **groups[ARRAY_SIZE(m6_functions)];
	unsigned int ngroups[ARRAY_SIZE(m6_functions)];
	DECLARE_BITMAP(requested, ARRAY_SIZE(m6_pads));	/* the GPIO lines in use */
};

static void __iomem *addr(struct mercury6_pinctrl *pc, u32 reg)
{
	unsigned int i;

	for (i = 0; i < pc->nbanks; i++)
		if (pc->banks[i].bank == R_BANK(reg))
			return pc->banks[i].base + 4 * R_IDX(reg);
	return NULL;	/* not reached: the probe checks the tables' banks */
}

static void update(struct mercury6_pinctrl *pc, u32 reg, u16 mask, u16 val)
{
	void __iomem *a = addr(pc, reg);

	writew((readw(a) & ~mask) | val, a);
}

static bool bit_set(struct mercury6_pinctrl *pc, const struct m6_bit *b)
{
	return readw(addr(pc, b->reg)) & b->mask;
}

/* the settings all hold */
static bool sets_hold(struct mercury6_pinctrl *pc, const struct m6_set *s, unsigned int n)
{
	while (n--) {
		if ((readw(addr(pc, s->reg)) & s->mask) != s->val)
			return false;
		s++;
	}
	return true;
}

static void sets_apply(struct mercury6_pinctrl *pc, const struct m6_set *s, unsigned int n)
{
	while (n--) {
		update(pc, s->reg, s->mask, s->val);
		s++;
	}
}

/* the bits of a register the mode's settings write */
static u16 mode_bits(const struct m6_mode *m, u32 reg)
{
	u16 bits = 0;
	unsigned int i;

	for (i = 0; i < m->nsets; i++)
		if (m->sets[i].reg == reg)
			bits |= m->sets[i].mask;
	return bits;
}

/* undoes settings that hold, but not in the bits the mode `next` writes after: a field set to a value is cleared, one
 * set to 0 filled */
static void sets_undo(struct mercury6_pinctrl *pc, const struct m6_set *s, unsigned int n, const struct m6_mode *next)
{
	for (; n--; s++) {
		u16 mask = s->mask & ~mode_bits(next, s->reg);

		if (mask)
			update(pc, s->reg, mask, s->val ? 0 : mask);
	}
}

static bool mode_has_pin(const struct m6_mode *m, unsigned int pin)
{
	unsigned int i;

	for (i = 0; i < m->npins; i++)
		if (m->pins[i] == pin)
			return true;
	return false;
}

/* pinctrl: the pads, the modes as groups */

static int m6_groups_count(struct pinctrl_dev *pctl)
{
	return ARRAY_SIZE(m6_modes);
}

static const char *m6_group_name(struct pinctrl_dev *pctl, unsigned int group)
{
	return m6_modes[group].name;
}

static int m6_group_pins(struct pinctrl_dev *pctl, unsigned int group, const unsigned int **pins,
			 unsigned int *npins)
{
	*pins = m6_modes[group].pins;
	*npins = m6_modes[group].npins;
	return 0;
}

static const struct pinctrl_ops m6_pinctrl_ops = {
	.get_groups_count = m6_groups_count,
	.get_group_name = m6_group_name,
	.get_group_pins = m6_group_pins,
	.dt_node_to_map = pinconf_generic_dt_node_to_map_all,
	.dt_free_map = pinconf_generic_dt_free_map,
};

static int m6_functions_count(struct pinctrl_dev *pctl)
{
	return ARRAY_SIZE(m6_functions);
}

static const char *m6_function_name(struct pinctrl_dev *pctl, unsigned int function)
{
	return m6_functions[function];
}

static int m6_function_groups(struct pinctrl_dev *pctl, unsigned int function, const char * const **groups,
			      unsigned int *ngroups)
{
	struct mercury6_pinctrl *pc = pinctrl_dev_get_drvdata(pctl);

	*groups = pc->groups[function];
	*ngroups = pc->ngroups[function];
	return 0;
}

static int m6_set_mux(struct pinctrl_dev *pctl, unsigned int function, unsigned int group)
{
	struct mercury6_pinctrl *pc = pinctrl_dev_get_drvdata(pctl);
	const struct m6_mode *m = &m6_modes[group];
	bool outside_pm = R_BANK(m->sets[0].reg) >= PM_BANKS_END;
	unsigned long flags;
	unsigned int i, j;

	raw_spin_lock_irqsave(&pc->lock, flags);
	for (i = 0; i < m->npins; i++) {
		const struct m6_pad *pad = &m6_pads[m->pins[i]];

		if (sets_hold(pc, pad->gpio, pad->ngpio))
			sets_undo(pc, pad->gpio, pad->ngpio, m);
		for (j = 0; j < ARRAY_SIZE(m6_modes); j++) {
			const struct m6_mode *o = &m6_modes[j];

			if (o != m && mode_has_pin(o, m->pins[i]) && sets_hold(pc, o->sets, o->nsets))
				sets_undo(pc, o->sets, o->nsets, m);
		}
		if (pad->ext.mask)
			update(pc, pad->ext.reg, pad->ext.mask, outside_pm ? pad->ext.val : 0);
	}
	sets_apply(pc, m->sets, m->nsets);
	raw_spin_unlock_irqrestore(&pc->lock, flags);
	return 0;
}

static int m6_gpio_request_enable(struct pinctrl_dev *pctl, struct pinctrl_gpio_range *range, unsigned int pin)
{
	struct mercury6_pinctrl *pc = pinctrl_dev_get_drvdata(pctl);
	const struct m6_pad *pad = &m6_pads[pin];
	unsigned long flags;

	raw_spin_lock_irqsave(&pc->lock, flags);
	sets_apply(pc, pad->gpio, pad->ngpio);
	raw_spin_unlock_irqrestore(&pc->lock, flags);
	return 0;
}

static const struct pinmux_ops m6_pinmux_ops = {
	.get_functions_count = m6_functions_count,
	.get_function_name = m6_function_name,
	.get_function_groups = m6_function_groups,
	.set_mux = m6_set_mux,
	.gpio_request_enable = m6_gpio_request_enable,
};

/* pinconf: a pad's pull and drive level */

#define M6_DRIVE_LEVEL	(PIN_CONFIG_END + 1)

static const struct pinconf_generic_params m6_custom_params[] = {
	{ "sstar,drive-level", M6_DRIVE_LEVEL, 0 },
};

/* the field's lowest bit */
static unsigned int field_shift(u16 mask)
{
	return __ffs(mask);
}

static int m6_pin_config_get(struct pinctrl_dev *pctl, unsigned int pin, unsigned long *config)
{
	struct mercury6_pinctrl *pc = pinctrl_dev_get_drvdata(pctl);
	const struct m6_pad *pad = &m6_pads[pin];
	unsigned int param = pinconf_to_config_param(*config), arg = 1;
	bool on, up;

	switch (param) {
	case PIN_CONFIG_BIAS_DISABLE:
	case PIN_CONFIG_BIAS_PULL_UP:
	case PIN_CONFIG_BIAS_PULL_DOWN:
		if (!pad->pull.mask)
			return -ENOTSUPP;
		on = bit_set(pc, &pad->pull);
		up = bit_set(pc, &pad->pull_up);
		if (param == PIN_CONFIG_BIAS_DISABLE ? on : !on || up != (param == PIN_CONFIG_BIAS_PULL_UP))
			return -EINVAL;
		break;
	case PIN_CONFIG_INPUT_ENABLE:
		if (!pad->ie.mask)
			return -ENOTSUPP;
		arg = bit_set(pc, &pad->ie);
		break;
	case M6_DRIVE_LEVEL:
		if (!pad->drive.mask)
			return -ENOTSUPP;
		arg = (readw(addr(pc, pad->drive.reg)) & pad->drive.mask) >> field_shift(pad->drive.mask);
		break;
	default:
		return -ENOTSUPP;
	}
	*config = pinconf_to_config_packed(param, arg);
	return 0;
}

/* a pull down is the pull on with its direction bit clear; the direction goes first, so a pull turned on or kept on
 * never pulls the old way */
static int m6_config_one(struct mercury6_pinctrl *pc, const struct m6_pad *pad, unsigned int param, u32 arg)
{
	const struct m6_bit *b = param == M6_DRIVE_LEVEL ? &pad->drive : &pad->pull;

	switch (param) {
	case PIN_CONFIG_LEVEL:
		sets_apply(pc, pad->gpio, pad->ngpio);
		update(pc, pad->out.reg, pad->out.mask, arg ? pad->out.mask : 0);
		update(pc, pad->oen.reg, pad->oen.mask, 0);
		return 0;
	case PIN_CONFIG_OUTPUT_ENABLE:
		update(pc, pad->oen.reg, pad->oen.mask, arg ? 0 : pad->oen.mask);
		return 0;
	case PIN_CONFIG_INPUT_ENABLE:
		if (!pad->ie.mask)
			return -ENOTSUPP;
		update(pc, pad->ie.reg, pad->ie.mask, arg ? pad->ie.mask : 0);
		return 0;
	case M6_DRIVE_LEVEL:
		if (!b->mask)
			return -ENOTSUPP;
		if (arg > b->mask >> field_shift(b->mask))
			return -EINVAL;
		update(pc, b->reg, b->mask, arg << field_shift(b->mask));
		return 0;
	case PIN_CONFIG_BIAS_DISABLE:
	case PIN_CONFIG_BIAS_PULL_UP:
	case PIN_CONFIG_BIAS_PULL_DOWN:
		if (!b->mask)
			return -ENOTSUPP;
		if (param != PIN_CONFIG_BIAS_DISABLE)
			update(pc, pad->pull_up.reg, pad->pull_up.mask,
			       param == PIN_CONFIG_BIAS_PULL_UP ? pad->pull_up.mask : 0);
		update(pc, b->reg, b->mask, param == PIN_CONFIG_BIAS_DISABLE ? 0 : b->mask);
		return 0;
	}
	return -ENOTSUPP;
}

static int m6_pin_config_set(struct pinctrl_dev *pctl, unsigned int pin, unsigned long *configs,
			     unsigned int nconfigs)
{
	struct mercury6_pinctrl *pc = pinctrl_dev_get_drvdata(pctl);
	unsigned long flags;
	unsigned int i;
	int ret = 0;

	for (i = 0; i < nconfigs && !ret; i++) {
		raw_spin_lock_irqsave(&pc->lock, flags);
		ret = m6_config_one(pc, &m6_pads[pin], pinconf_to_config_param(configs[i]),
				    pinconf_to_config_argument(configs[i]));
		raw_spin_unlock_irqrestore(&pc->lock, flags);
	}
	return ret;
}

static const struct pinconf_ops m6_pinconf_ops = {
	.is_generic = true,
	.pin_config_get = m6_pin_config_get,
	.pin_config_set = m6_pin_config_set,
};

/* the GPIO lines */

static int m6_gpio_request(struct gpio_chip *chip, unsigned int line)
{
	struct mercury6_pinctrl *pc = gpiochip_get_data(chip);
	int ret = gpiochip_generic_request(chip, line);

	if (!ret)
		set_bit(line, pc->requested);
	return ret;
}

static void m6_gpio_free(struct gpio_chip *chip, unsigned int line)
{
	struct mercury6_pinctrl *pc = gpiochip_get_data(chip);

	clear_bit(line, pc->requested);
	gpiochip_generic_free(chip, line);
}

/* read only for a line in use: gpiolib asks for every line as the chip is added, and a pad's register in the bank of a
 * block that is off stops the bus (the ETH pads' in the ETH PHY's, 2026-12-04); a line not in use has no direction
 * here, as a pad in another mode */
static int m6_get_direction(struct gpio_chip *chip, unsigned int line)
{
	struct mercury6_pinctrl *pc = gpiochip_get_data(chip);

	if (!test_bit(line, pc->requested))
		return -EINVAL;
	return bit_set(pc, &m6_pads[line].oen) ? GPIO_LINE_DIRECTION_IN : GPIO_LINE_DIRECTION_OUT;
}

static int m6_direction_input(struct gpio_chip *chip, unsigned int line)
{
	struct mercury6_pinctrl *pc = gpiochip_get_data(chip);
	const struct m6_bit *oen = &m6_pads[line].oen;
	unsigned long flags;

	raw_spin_lock_irqsave(&pc->lock, flags);
	update(pc, oen->reg, oen->mask, oen->mask);
	raw_spin_unlock_irqrestore(&pc->lock, flags);
	return 0;
}

static int m6_set(struct gpio_chip *chip, unsigned int line, int value)
{
	struct mercury6_pinctrl *pc = gpiochip_get_data(chip);
	const struct m6_bit *out = &m6_pads[line].out;
	unsigned long flags;

	raw_spin_lock_irqsave(&pc->lock, flags);
	update(pc, out->reg, out->mask, value ? out->mask : 0);
	raw_spin_unlock_irqrestore(&pc->lock, flags);
	return 0;
}

/* the level first, so the pad starts driving the one asked for */
static int m6_direction_output(struct gpio_chip *chip, unsigned int line, int value)
{
	struct mercury6_pinctrl *pc = gpiochip_get_data(chip);
	const struct m6_pad *pad = &m6_pads[line];
	unsigned long flags;

	raw_spin_lock_irqsave(&pc->lock, flags);
	update(pc, pad->out.reg, pad->out.mask, value ? pad->out.mask : 0);
	update(pc, pad->oen.reg, pad->oen.mask, 0);
	raw_spin_unlock_irqrestore(&pc->lock, flags);
	return 0;
}

static int m6_get(struct gpio_chip *chip, unsigned int line)
{
	return bit_set(gpiochip_get_data(chip), &m6_pads[line].in);
}

/* the banks the DT gives, each mapped without a claim: other drivers own the rest of some of them */
static int m6_map_banks(struct mercury6_pinctrl *pc, struct platform_device *pdev)
{
	struct resource *res;
	unsigned int i;

	for (i = 0; (res = platform_get_resource(pdev, IORESOURCE_MEM, i)); i++) {
		if (i == NBANKS || res->start < RIU_BASE || resource_size(res) < BANK_SIZE)
			return dev_err_probe(pc->dev, -EINVAL, "reg %u: not one of up to %u RIU banks\n", i, NBANKS);
		pc->banks[i].bank = (res->start - RIU_BASE) / BANK_SIZE;
		pc->banks[i].base = devm_ioremap(pc->dev, res->start, BANK_SIZE);
		if (!pc->banks[i].base)
			return -ENOMEM;
	}
	pc->nbanks = i;
	return 0;
}

static int m6_check_reg(struct mercury6_pinctrl *pc, u32 reg)
{
	return addr(pc, reg) ? 0 : dev_err_probe(pc->dev, -EINVAL, "bank %#06x not in reg\n", R_BANK(reg));
}

static int m6_check_sets(struct mercury6_pinctrl *pc, const struct m6_set *s, unsigned int n)
{
	int ret = 0;

	while (n-- && !ret)
		ret = m6_check_reg(pc, s++->reg);
	return ret;
}

/* every register the tables name lies in a mapped bank */
static int m6_check_tables(struct mercury6_pinctrl *pc)
{
	unsigned int i;
	int ret = 0;

	for (i = 0; i < ARRAY_SIZE(m6_pads) && !ret; i++) {
		const struct m6_pad *p = &m6_pads[i];

		ret = m6_check_reg(pc, p->oen.reg) ?: m6_check_reg(pc, p->out.reg) ?: m6_check_reg(pc, p->in.reg) ?:
		      m6_check_sets(pc, p->gpio, p->ngpio) ?: m6_check_sets(pc, &p->ext, p->ext.mask ? 1 : 0) ?:
		      (p->drive.mask ? m6_check_reg(pc, p->drive.reg) : 0) ?:
		      (p->pull.mask ? m6_check_reg(pc, p->pull.reg) : 0) ?:
		      (p->pull_up.mask ? m6_check_reg(pc, p->pull_up.reg) : 0) ?:
		      (p->ie.mask ? m6_check_reg(pc, p->ie.reg) : 0);
	}
	for (i = 0; i < ARRAY_SIZE(m6_modes) && !ret; i++)
		ret = m6_check_sets(pc, m6_modes[i].sets, m6_modes[i].nsets);
	return ret;
}

/* each function's groups: its modes, in the table's order */
static int m6_gather_groups(struct mercury6_pinctrl *pc)
{
	unsigned int f, i;

	for (i = 0; i < ARRAY_SIZE(m6_modes); i++)
		pc->ngroups[m6_modes[i].function]++;
	for (f = 0; f < ARRAY_SIZE(m6_functions); f++) {
		pc->groups[f] = devm_kcalloc(pc->dev, pc->ngroups[f], sizeof(*pc->groups[f]), GFP_KERNEL);
		if (!pc->groups[f])
			return -ENOMEM;
		pc->ngroups[f] = 0;
	}
	for (i = 0; i < ARRAY_SIZE(m6_modes); i++) {
		f = m6_modes[i].function;
		pc->groups[f][pc->ngroups[f]++] = m6_modes[i].name;
	}
	return 0;
}

static int mercury6_pinctrl_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mercury6_pinctrl *pc;
	struct pinctrl_pin_desc *pins;
	struct pinctrl_desc *desc;
	unsigned int i;
	int ret;

	pc = devm_kzalloc(dev, sizeof(*pc), GFP_KERNEL);
	desc = devm_kzalloc(dev, sizeof(*desc), GFP_KERNEL);
	pins = devm_kcalloc(dev, ARRAY_SIZE(m6_pads), sizeof(*pins), GFP_KERNEL);
	if (!pc || !desc || !pins)
		return -ENOMEM;
	pc->dev = dev;
	raw_spin_lock_init(&pc->lock);

	ret = m6_map_banks(pc, pdev) ?: m6_check_tables(pc) ?: m6_gather_groups(pc);
	if (ret)
		return ret;

	for (i = 0; i < ARRAY_SIZE(m6_pads); i++) {
		pins[i].number = i;
		pins[i].name = m6_pads[i].name;
	}
	desc->name = dev_name(dev);
	desc->owner = THIS_MODULE;
	desc->pins = pins;
	desc->npins = ARRAY_SIZE(m6_pads);
	desc->pctlops = &m6_pinctrl_ops;
	desc->pmxops = &m6_pinmux_ops;
	desc->confops = &m6_pinconf_ops;
	desc->custom_params = m6_custom_params;
	desc->num_custom_params = ARRAY_SIZE(m6_custom_params);
	ret = devm_pinctrl_register_and_init(dev, desc, pc, &pc->pctl);
	if (ret)
		return dev_err_probe(dev, ret, "pinctrl\n");
	ret = pinctrl_enable(pc->pctl);
	if (ret)
		return ret;

	pc->chip.label = dev_name(dev);
	pc->chip.parent = dev;
	pc->chip.owner = THIS_MODULE;
	pc->chip.base = -1;
	pc->chip.ngpio = ARRAY_SIZE(m6_pads);
	pc->chip.request = m6_gpio_request;
	pc->chip.free = m6_gpio_free;
	pc->chip.get_direction = m6_get_direction;
	pc->chip.direction_input = m6_direction_input;
	pc->chip.direction_output = m6_direction_output;
	pc->chip.get = m6_get;
	pc->chip.set = m6_set;
	return devm_gpiochip_add_data(dev, &pc->chip, pc);
}

static const struct of_device_id mercury6_pinctrl_of_match[] = {
	{ .compatible = "sstar,mercury6-pinctrl" },
	{ }
};

static struct platform_driver mercury6_pinctrl_driver = {
	.driver = {
		.name = "mercury6-pinctrl",
		.of_match_table = mercury6_pinctrl_of_match,
		.suppress_bind_attrs = true,
	},
	.probe = mercury6_pinctrl_probe,
};
builtin_platform_driver(mercury6_pinctrl_driver);
