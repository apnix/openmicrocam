/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * DISP output, inside the part: what its files share. Specification: docs/firmware/components/mhal-disp.md §6.1–§6.3,
 * §7.2–§7.4, §8, §10, §12.6.
 */
#ifndef DISP_OUTPUT_H
#define DISP_OUTPUT_H

#include "../disp.h"

/* interface bits (§2.2) */
enum {
	IF_HDMI = 0x1, IF_CVBS = 0x2, IF_VGA = 0x4, IF_TTL = 0x10000, IF_DSI = 0x20000, IF_BT656 = 0x40000,
	IF_BT601 = 0x80000, IF_BT1120 = 0x100000, IF_MCU = 0x200000, IF_SRGB = 0x400000, IF_MCU_NOFLM = 0x800000,
};
#define IF_MCU_ANY	(IF_MCU | IF_MCU_NOFLM)
#define IF_HDMI_VGA	(IF_HDMI | IF_VGA)

/* the device top, its OP2 bank and the shared banks */
#define TOP(dev)	((dev) ? 0x1160 : 0x1150)
#define OP2(dev)	((dev) ? 0x1161 : 0x1151)
#define B_TOP0		0x1150
#define B_OP2_0		0x1151
#define B_DAC		0x145B
#define B_ATOP		0x145A
#define B_GP		0x1137
#define B_CLKGEN	0x1038
#define B_LCD		0x1154
#define B_LCDMISC	0x1156
#define B_TVENC		0x1157

/* clocks (clk.c) */
enum out_clk {
	CK_ODCLK0, CK_ODCLK1, CK_MIPI_PIXG, CK_MIPI_PIX, CK_LCD_SRC, CK_LCD, CK_FPLL_ODCLK0, CK_FPLL_ODCLK1,
	CK_HDMI, CK_TVE, CK_DAC, CK_DAC_WAFF, CK_DSI_APB, CK_MOP0, CK_MOP1, CK_DISP432, CK_DISP216, CK_PIX0, CK_PIX1,
	CK_DSI, CK_COUNT
};
void out_clk_set(enum out_clk c, bool on, unsigned sel);
bool out_clk_get(enum out_clk c, unsigned *sel);
/*
 * The output path of each device's interface, as DEVICE_INTERFACE left it: what the GP clocks are set from. PLAIN is
 * an interface with no path of its own; NONE a device without an interface.
 */
enum out_path { OUT_NONE, OUT_PLAIN, OUT_HDMI, OUT_VGA, OUT_HDMI_VGA, OUT_LCD, OUT_DSI, OUT_CVBS };
extern enum out_path out_path[DISP_DEVS];
void out_gp_apply(void);
/* the DT clocks mop0, mop1, disp432, disp216: enable and rate as the clock registers hold them */
#define OUT_DT_CLOCKS	4
u32 out_dt_get(unsigned i, bool *on);
void out_dt_store(unsigned which, u8 en, u32 rate);
int out_dt_tree(bool on, const u32 rate[OUT_DT_CLOCKS]);

/* the analog outputs' settings (tables.c), by HAL timing id */
bool out_analog_has(u32 id);
void out_synth(struct disp_ch *ch, u32 reg, u32 id);
void out_hdmi_tx(struct disp_ch *ch, u32 id);
void out_vga_dac(struct disp_ch *ch, u32 id);
void out_cvbs(struct disp_ch *ch, bool ntsc);

/* the frame-lock flag of the device, 1172:3F bit dev (§7.3 step 1, §6.3 monitor) */
#define FRAMELOCK	DISP_REG(0x1172, 0x3F)
static inline u16 out_lock_bit(u8 dev) { return dev ? 2 : 1; }

/* the drive tuning of the VGA DAC (dev.c) */
void out_drive_tune(int delta);

#endif
