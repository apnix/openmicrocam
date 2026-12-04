/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * mhal's border with Linux for the pads: what differs between the camera's 4.9.227 and 7.3 for a block's GPIO lines
 * and pad modes is written here once. On 4.9 a line is a pad number driven by the vendor kernel's GPIO calls, and the
 * vendor's padmux driver, when it probed, gives a use's pad and mode; a block writes its own pad mode registers. On 7.3
 * a line is a GPIO line of the block's DT node, taken at its lookup, and the pads are pinctrl's: there is no padmux
 * table and no block writes a pad register; a block selects a pinctrl state of its node, and one whose pads the DT
 * does not give reports them absent.
 */
#ifndef MHAL_PADS_H
#define MHAL_PADS_H

#include <linux/version.h>
#include <linux/types.h>
#include <linux/errno.h>
#include <linux/of.h>

#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 0, 0)

/* The vendor kernel's GPIO and padmux exports; the chip argument is NULL on this platform. */
struct gpio_chip;
int mdrv_padmux_active(void);
int mdrv_padmux_getpad(int puse);
int mdrv_padmux_getmode(int puse);
void MDrv_GPIO_PadVal_Set(u8 pad, u32 mode);
int CamGpioRequest(int gpio, const char *label);
int camdriver_gpio_request(struct gpio_chip *chip, unsigned int pin);
int camdriver_gpio_direction_output(struct gpio_chip *chip, unsigned int pin, int value);
int camdriver_gpio_direction_input(struct gpio_chip *chip, unsigned int pin);
int camdriver_gpio_get(struct gpio_chip *chip, unsigned int pin);
int camdriver_gpio_to_irq(struct gpio_chip *chip, unsigned int pin);

/* A line: its pad number; MHAL_LINE_NONE, no line. */
struct mhal_line {
	u32 pad;
};
#define MHAL_LINE_NONE			((struct mhal_line){ .pad = 0xFFFF })
#define mhal_line_ok(l)			((l)->pad != 0xFFFF)

#define mhal_padmux_active()		mdrv_padmux_active()
#define mhal_padmux_getpad(puse)	mdrv_padmux_getpad(puse)
#define mhal_padmux_getmode(puse)	mdrv_padmux_getmode(puse)
#define mhal_pads_by_block()		true

/* The line in the node's property: on 4.9 the vendor's, a pad number; on 7.3 the line named con. */
static inline int mhal_line_of(struct mhal_line *l, struct device_node *np, const char *vendor, const char *con)
{
	return of_property_read_u32(np, vendor, &l->pad);
}

/* Taking the pad as a GPIO again before the line is driven; on 7.3 the lookup took it. */
static inline void mhal_line_take(struct mhal_line *l)
{
	camdriver_gpio_request(NULL, l->pad);
}

static inline void mhal_line_out(struct mhal_line *l, int level)
{
	camdriver_gpio_direction_output(NULL, l->pad, level);
}

static inline void mhal_line_in(struct mhal_line *l)
{
	camdriver_gpio_direction_input(NULL, l->pad);
}

static inline int mhal_line_level(struct mhal_line *l)
{
	return camdriver_gpio_get(NULL, l->pad);
}

static inline int mhal_line_irq(struct mhal_line *l)
{
	return camdriver_gpio_to_irq(NULL, l->pad);
}

/* A caller naming the line's pad by number. */
static inline void mhal_line_set_pad(struct mhal_line *l, u8 pad)
{
	l->pad = pad;
}

/* The pad in GPIO mode, where no padmux driver did it. */
static inline void mhal_line_gpio_mode(struct mhal_line *l)
{
	MDrv_GPIO_PadVal_Set((u8)l->pad, 0);
}

static inline void mhal_line_put(struct mhal_line *l)
{
}

/*
 * The audio amplifier's lines, channel by channel, with each one's active level; a channel the board does not wire
 * keeps MHAL_LINE_NONE. 4.9: the node's amp-gpio, {pad, level} per channel, all or none; with the padmux driver
 * channel 0's pad is the one of its amplifier-power use; each pad requested. 7.3: the node's amp-gpios, a line per
 * channel, its active level in the line's flags.
 */
static inline void mhal_amp_lines(struct device_node *np, struct mhal_line *l, u32 *active, int amp_power_use)
{
	u32 raw[4];
	int i;

	if (of_property_read_u32_array(np, "amp-gpio", raw, 4))
		return;
	l[0].pad = raw[0];
	active[0] = raw[1];
	l[1].pad = raw[2];
	active[1] = raw[3];
	if (mdrv_padmux_active())
		l[0].pad = (u32)mdrv_padmux_getpad(amp_power_use);
	for (i = 0; i < 2; i++)
		if (mhal_line_ok(&l[i]))
			CamGpioRequest((int)l[i].pad, "amp-gpio");
}

/* A block's pad states: none here, the block writes its pad registers itself. */
struct mhal_pads {
};

static inline void mhal_pads_get(struct mhal_pads *pads, struct device_node *np)
{
}

static inline int mhal_pads_select(struct mhal_pads *pads, const char *state)
{
	return -ENODEV;
}

static inline void mhal_pads_put(struct mhal_pads *pads)
{
}

#else

#include <linux/gpio/consumer.h>
#include <linux/of_platform.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/printk.h>

struct mhal_line {
	struct gpio_desc *d;
};
#define MHAL_LINE_NONE			((struct mhal_line){ NULL })
#define mhal_line_ok(l)			((l)->d != NULL)

#define mhal_padmux_active()		1
#define mhal_padmux_getpad(puse)	(-ENODEV)
#define mhal_padmux_getmode(puse)	(-ENODEV)
#define mhal_pads_by_block()		false

static inline int mhal_line_of(struct mhal_line *l, struct device_node *np, const char *vendor, const char *con)
{
	struct gpio_desc *d = fwnode_gpiod_get_index(of_fwnode_handle(np), con, 0, GPIOD_ASIS, con);

	if (IS_ERR(d))
		return PTR_ERR(d);
	l->d = d;
	return 0;
}

static inline void mhal_line_take(struct mhal_line *l)
{
}

static inline void mhal_line_out(struct mhal_line *l, int level)
{
	gpiod_direction_output_raw(l->d, level);
}

static inline void mhal_line_in(struct mhal_line *l)
{
	gpiod_direction_input(l->d);
}

static inline int mhal_line_level(struct mhal_line *l)
{
	return gpiod_get_raw_value(l->d);
}

static inline int mhal_line_irq(struct mhal_line *l)
{
	return gpiod_to_irq(l->d);
}

/* The line is the DT's: a pad named by a caller does not move it. */
static inline void mhal_line_set_pad(struct mhal_line *l, u8 pad)
{
	pr_warn_once("mhal: GPIO line by pad number %u ignored, the device tree names the line\n", pad);
}

static inline void mhal_line_gpio_mode(struct mhal_line *l)
{
}

static inline void mhal_line_put(struct mhal_line *l)
{
	if (!IS_ERR_OR_NULL(l->d))
		gpiod_put(l->d);
	l->d = NULL;
}

static inline void mhal_amp_lines(struct device_node *np, struct mhal_line *l, u32 *active, int amp_power_use)
{
	int i;

	for (i = 0; i < 2; i++) {
		struct gpio_desc *d = fwnode_gpiod_get_index(of_fwnode_handle(np), "amp", i, GPIOD_ASIS, "amp-gpio");

		if (IS_ERR(d))
			continue;
		l[i].d = d;
		active[i] = !gpiod_is_active_low(d);
	}
}

/*
 * A block's pad states: the pinctrl states of its node, reached through the device the OF core made for the node. No
 * driver binds that device, so no state is selected until the block selects one; the pads of the state selected stay
 * claimed until the handle is put.
 */
struct mhal_pads {
	struct platform_device *pdev;
	struct pinctrl *p;
};

static inline void mhal_pads_get(struct mhal_pads *pads, struct device_node *np)
{
	struct platform_device *pdev = of_find_device_by_node(np);
	struct pinctrl *p;

	if (!pdev)
		return;
	p = pinctrl_get(&pdev->dev);
	if (IS_ERR(p)) {
		put_device(&pdev->dev);
		return;
	}
	pads->pdev = pdev;
	pads->p = p;
}

/* The pads to the node's state of that name; -ENODEV when the node has none. */
static inline int mhal_pads_select(struct mhal_pads *pads, const char *state)
{
	struct pinctrl_state *s;

	if (!pads->p)
		return -ENODEV;
	s = pinctrl_lookup_state(pads->p, state);
	if (IS_ERR(s))
		return PTR_ERR(s);
	return pinctrl_select_state(pads->p, s);
}

static inline void mhal_pads_put(struct mhal_pads *pads)
{
	if (pads->p)
		pinctrl_put(pads->p);
	if (pads->pdev)
		put_device(&pads->pdev->dev);
	pads->p = NULL;
	pads->pdev = NULL;
}

#endif

#endif
