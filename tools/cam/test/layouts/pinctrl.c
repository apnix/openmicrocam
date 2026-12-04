/* sdmmc_pads.py: the pin controller's driver and resources, what it registers with the pinctrl core and gpiolib, and
 * the generic pin configuration's parameters. */
#include "klayout.h"
#include <linux/gpio/consumer.h>
#include <linux/gpio/driver.h>
#include <linux/pinctrl/pinconf-generic.h>
#include <linux/pinctrl/pinconf.h>
#include <linux/pinctrl/pinctrl.h>
#include <linux/pinctrl/pinmux.h>
#include <linux/platform_device.h>

KL(PDRV_PROBE, offsetof(struct platform_driver, probe));
KL(RES_START, offsetof(struct resource, start));
KL(RES_END, offsetof(struct resource, end));
KL(RES_FLAGS, offsetof(struct resource, flags));
KL(RES_SIZE, sizeof(struct resource));
KL(PHYS_SIZE, sizeof(resource_size_t));
KL(IORESOURCE_MEM, IORESOURCE_MEM);

KL(DESC_PCTLOPS, offsetof(struct pinctrl_desc, pctlops));
KL(DESC_PMXOPS, offsetof(struct pinctrl_desc, pmxops));
KL(DESC_CONFOPS, offsetof(struct pinctrl_desc, confops));
KL(DESC_PINS, offsetof(struct pinctrl_desc, pins));
KL(DESC_NPINS, offsetof(struct pinctrl_desc, npins));
KL(DESC_CUSTOM, offsetof(struct pinctrl_desc, custom_params));
KL(DESC_NCUSTOM, offsetof(struct pinctrl_desc, num_custom_params));
KL(PIN_SIZE, sizeof(struct pinctrl_pin_desc));
KL(PIN_NAME, offsetof(struct pinctrl_pin_desc, name));
KL(PARAM_SIZE, sizeof(struct pinconf_generic_params));
KL(PARAM_PROPERTY, offsetof(struct pinconf_generic_params, property));
KL(PARAM_PARAM, offsetof(struct pinconf_generic_params, param));
KL(PCTL_GROUPS_COUNT, offsetof(struct pinctrl_ops, get_groups_count));
KL(PCTL_GROUP_NAME, offsetof(struct pinctrl_ops, get_group_name));
KL(PMX_FUNCS_COUNT, offsetof(struct pinmux_ops, get_functions_count));
KL(PMX_FUNC_NAME, offsetof(struct pinmux_ops, get_function_name));
KL(PMX_SET_MUX, offsetof(struct pinmux_ops, set_mux));
KL(PMX_GPIO_REQUEST, offsetof(struct pinmux_ops, gpio_request_enable));
KL(CONF_SET, offsetof(struct pinconf_ops, pin_config_set));

KL(CHIP_DIRECTION_INPUT, offsetof(struct gpio_chip, direction_input));
KL(CHIP_DIRECTION_OUTPUT, offsetof(struct gpio_chip, direction_output));
KL(CHIP_GET, offsetof(struct gpio_chip, get));
KL(GPIOD_IN, GPIOD_IN);
KL(GPIOD_ASIS, GPIOD_ASIS);

KL(CFG_BIAS_DISABLE, PIN_CONFIG_BIAS_DISABLE);
KL(CFG_BIAS_PULL_UP, PIN_CONFIG_BIAS_PULL_UP);
KL(CFG_BIAS_PULL_DOWN, PIN_CONFIG_BIAS_PULL_DOWN);
KL(CFG_OUTPUT_ENABLE, PIN_CONFIG_OUTPUT_ENABLE);
KL(CFG_LEVEL, PIN_CONFIG_LEVEL);
