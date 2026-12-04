// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_sdmmc — its border with Linux: what differs between the camera's 4.9.227 and the current kernel (7.3) is
 * written here once, and the rest of the driver uses only these. The pads, the card's power switch and its detect pin
 * are the vendor kernel's GPIO and padmux calls on 4.9, the slot's pinctrl states and GPIO lines on 7.3; and the MMC
 * core's interface.
 */
#ifndef MICROCAM_SD_LINUX_H
#define MICROCAM_SD_LINUX_H

#include <linux/version.h>
#include <linux/device.h>
#include <linux/mmc/host.h>
#include <linux/mmc/card.h>
#include <microcam_linux.h>

#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 0, 0)

/* The kernel's SigmaStar GPIO and padmux exports. */
int mdrv_padmux_active(void);
int mdrv_padmux_getpad(int puse);
int mdrv_padmux_getmode(int puse);
void MDrv_GPIO_Pad_Set(u8 pad);
int MDrv_GPIO_PadGroupMode_Set(u32 mode);
int MDrv_GPIO_PadVal_Set(u8 pad, u32 mode);
void MDrv_GPIO_Pad_Odn(u8 pad);
u8 MDrv_GPIO_Pad_Read(u8 pad);
void MDrv_GPIO_Pull_Up(u8 pad);
void MDrv_GPIO_Pull_Down(u8 pad);
void MDrv_GPIO_Set_High(u8 pad);
void MDrv_GPIO_Set_Low(u8 pad);
void MDrv_GPIO_Drv_Set(u8 pad, u8 level);

/* A slot's pads by number, and the padmux modes of its data and detect pads. */
struct sd_pads {
	u32 data_mode, pwr_mode, cdz_mode;
	u32 d[4], clk, cmd, pwr, cdz;
};

/* The pads padmux gives IP n's slot (PUSE 0x2n00 + 0 PWR, 1 CDZ, 2 CLK, 3 CMD, 4..7 D0..D3); again at resume. */
static inline void sd_pads_reload(struct sd_pads *p, unsigned int ip)
{
	int puse = 0x20000 | ip << 8, i;

	if (ip > 1 || !mdrv_padmux_active())
		return;
	p->data_mode = mdrv_padmux_getmode(puse + 5);
	p->pwr_mode = mdrv_padmux_getmode(puse);
	p->cdz_mode = mdrv_padmux_getmode(puse + 1);
	p->pwr = mdrv_padmux_getpad(puse);
	p->cdz = mdrv_padmux_getpad(puse + 1);
	p->clk = mdrv_padmux_getpad(puse + 2);
	p->cmd = mdrv_padmux_getpad(puse + 3);
	for (i = 0; i < 4; i++)
		p->d[i] = mdrv_padmux_getpad(puse + 4 + i);
}

static inline int sd_pads_get(struct sd_pads *p, unsigned int ip, struct device *dev, unsigned int slot)
{
	sd_pads_reload(p, ip);
	return 0;
}

static inline int sd_padmux_pad(unsigned int ip, bool pwr)
{
	if (ip > 1) {
		pr_err("microcam_sdmmc: IP%u has no pads\n", ip);
		return -1;
	}
	return mdrv_padmux_getpad((0x20000 | ip << 8) + (pwr ? 0 : 1));
}

/* With padmux the DT's pad numbers are not read; its power and detect pads must be there. */
#define sd_pads_dt_numbers()	(!mdrv_padmux_active())

static inline int sd_pads_check(unsigned int ip)
{
	if (mdrv_padmux_active() && (sd_padmux_pad(ip, false) < 0 || sd_padmux_pad(ip, true) < 0))
		return -EINVAL;
	return 0;
}

static inline void sd_pads_power(struct sd_pads *p, bool on, bool active_high)
{
	if (on == active_high)
		MDrv_GPIO_Set_High(p->pwr);
	else
		MDrv_GPIO_Set_Low(p->pwr);
}

/*
 * Pulled down and driven low while the card is off; on: clock and command released, command and data pulled up, the
 * pads back to SD mode.
 */
static inline void sd_pads_set(struct sd_pads *p, bool on)
{
	int i;

	if (on) {
		MDrv_GPIO_Pad_Odn(p->clk);
		MDrv_GPIO_Pull_Up(p->cmd);
		MDrv_GPIO_Pad_Odn(p->cmd);
		for (i = 0; i < 4; i++) {
			MDrv_GPIO_Pull_Up(p->d[i]);
			MDrv_GPIO_Pad_Odn(p->d[i]);
		}
		MDrv_GPIO_PadGroupMode_Set(p->data_mode);
		return;
	}
	MDrv_GPIO_Set_Low(p->clk);
	MDrv_GPIO_PadVal_Set(p->clk, 0);
	for (i = -1; i < 4; i++) {
		u8 pad = i < 0 ? p->cmd : p->d[i];

		MDrv_GPIO_Pull_Down(pad);
		MDrv_GPIO_Set_Low(pad);
		MDrv_GPIO_PadVal_Set(pad, 0);
	}
}

/* The slot's pads at probe and resume: modes (without padmux), power off, card detect input. */
static inline void sd_pads_setup(struct sd_pads *p, unsigned int ip, bool cdz, bool pwr_high)
{
	bool mux = mdrv_padmux_active();
	int i;

	if (!mux) {
		MDrv_GPIO_PadGroupMode_Set(p->data_mode);
		MDrv_GPIO_PadGroupMode_Set(p->cdz_mode);
	}
	if (ip > 1) {
		pr_err("microcam_sdmmc: IP%u has no power switch\n", ip);
	} else {
		if (!mux)
			MDrv_GPIO_PadVal_Set(p->pwr, p->pwr_mode);
		sd_pads_power(p, false, pwr_high);
		if (cdz) {
			if (!mux)
				MDrv_GPIO_PadGroupMode_Set(p->cdz_mode);
			MDrv_GPIO_Pad_Set(p->cdz);
			MDrv_GPIO_Pad_Odn(p->cdz);
		}
	}
	MDrv_GPIO_Pull_Up(p->cdz);
	MDrv_GPIO_Drv_Set(p->clk, 1);
	MDrv_GPIO_Pull_Down(p->cmd);
	MDrv_GPIO_Drv_Set(p->cmd, 1);
	for (i = 0; i < 4; i++) {
		MDrv_GPIO_Pull_Down(p->d[i]);
		MDrv_GPIO_Drv_Set(p->d[i], 1);
	}
	sd_pads_set(p, false);
}

static inline bool sd_pads_cd_low(struct sd_pads *p)
{
	return MDrv_GPIO_Pad_Read(p->cdz) == 0;
}

/* A pad's drive level, on the pads whose level is a GPIO field (IP 1's). */
static inline void sd_pads_drive(u8 pad, int level)
{
	MDrv_GPIO_Drv_Set(pad, level);
}

/* The MMC core: the host is claimed by its public calls, the card's removal marked by its driver too, a card reset
 * by its host. */
#define sd_card_removed(card)		mmc_card_removed(card)
#define sd_card_set_removed(card)	mmc_card_set_removed(card)
#define sd_hw_reset(mmc)		mmc_hw_reset(mmc)

#else

#include <linux/pinctrl/consumer.h>
#include <linux/gpio/consumer.h>

/*
 * A slot's pads: its two pinctrl states, "slotN" (SD mode, the pulls and drive levels) and "slotN-off" (the pads
 * GPIO, driven low, pulled down), and its lines "pwr" and "cd", N-th of each (the DT: the power line's polarity in its
 * flags; the detect line read raw).
 */
struct sd_pads {
	struct pinctrl *pc;
	struct pinctrl_state *on, *off;
	struct gpio_desc *pwr, *cd;
};

/* The states and lines stay held from the probe. */
static inline void sd_pads_reload(struct sd_pads *p, unsigned int ip)
{
}

static inline int sd_pads_get(struct sd_pads *p, unsigned int ip, struct device *dev, unsigned int slot)
{
	char on[8], off[12];

	snprintf(on, sizeof(on), "slot%u", slot);
	snprintf(off, sizeof(off), "slot%u-off", slot);
	p->pc = devm_pinctrl_get(dev);
	if (IS_ERR(p->pc))
		return dev_err_probe(dev, PTR_ERR(p->pc), "slot %u: no pinctrl\n", slot);
	p->on = pinctrl_lookup_state(p->pc, on);
	if (IS_ERR(p->on))
		return dev_err_probe(dev, PTR_ERR(p->on), "slot %u: no pinctrl state %s\n", slot, on);
	p->off = pinctrl_lookup_state(p->pc, off);
	if (IS_ERR(p->off))
		return dev_err_probe(dev, PTR_ERR(p->off), "slot %u: no pinctrl state %s\n", slot, off);
	p->pwr = devm_gpiod_get_index(dev, "pwr", slot, GPIOD_ASIS);
	if (IS_ERR(p->pwr))
		return dev_err_probe(dev, PTR_ERR(p->pwr), "slot %u: no power line\n", slot);
	p->cd = devm_gpiod_get_index(dev, "cd", slot, GPIOD_IN);
	if (IS_ERR(p->cd))
		return dev_err_probe(dev, PTR_ERR(p->cd), "slot %u: no card detect line\n", slot);
	return 0;
}

#define sd_pads_dt_numbers()	false

static inline int sd_pads_check(unsigned int ip)
{
	return 0;
}

static inline void sd_pads_power(struct sd_pads *p, bool on, bool active_high)
{
	gpiod_direction_output(p->pwr, on);
}

static inline void sd_pads_set(struct sd_pads *p, bool on)
{
	int err = pinctrl_select_state(p->pc, on ? p->on : p->off);

	if (err)
		pr_err("microcam_sdmmc: pads %s: %d\n", on ? "on" : "off", err);
}

static inline void sd_pads_setup(struct sd_pads *p, unsigned int ip, bool cdz, bool pwr_high)
{
	sd_pads_power(p, false, pwr_high);
	sd_pads_set(p, false);
}

static inline bool sd_pads_cd_low(struct sd_pads *p)
{
	return gpiod_get_raw_value(p->cd) == 0;
}

/* IP 1's pads take their drive level from the slot's states only. */
static inline void sd_pads_drive(u8 pad, int level)
{
	pr_warn_once("microcam_sdmmc: IP1's drive level comes from its pinctrl state\n");
}

/* The MMC core claims a host by calls it exports without a public header, marks a card removed itself at its
 * detect (from get_cd), and resets a card. */
int __mmc_claim_host(struct mmc_host *host, struct mmc_ctx *ctx, atomic_t *abort);
void mmc_release_host(struct mmc_host *host);
static inline void mmc_claim_host(struct mmc_host *host)
{
	__mmc_claim_host(host, NULL, NULL);
}
#define sd_card_removed(card)		(!(card)->host->ops->get_cd((card)->host))
#define sd_card_set_removed(card)	do { } while (0)
#define sd_hw_reset(mmc)		mmc_hw_reset((mmc)->card)

#endif

#endif
