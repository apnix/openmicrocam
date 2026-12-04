/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * DISP irq, inside the part: the six interrupt lines from DT, the event bits of §9.2 and the debug lines the part
 * prints under disp_dbgmg.
 */
#ifndef DISP_IRQ_H
#define DISP_IRQ_H

#include <linux/printk.h>
#include "../disp.h"

#define IRQ_SLOTS	6
#define SLOT_LCD	5
#define SLOT_INNER(dev)	(2 + (dev))	/* the time-zone and DMA edges of a device */

extern u32 irq_lines[IRQ_SLOTS];	/* the Linux IRQ of each DT line, 0 when DT gave none */

/* event bits (§9.2) */
#define EV_VSYNC	0x0001
#define EV_VDE_FALL	0x0100
#define EV_DMA_ON	0x4000
#define EV_DMA_OFF	0x8000
#define LCD_FRM_END	0x0001
#define LCD_IDX_RDY	0x0002
#define LCD_CMD_RDY	0x0004
#define LCD_FLM		0x0200

/* disp_dbgmg bits of this part */
#define DBG_IRQ		0x0020
#define DBG_ZONE	0x0040
#define DBG_DMA		0x0800
#define DBG_LCD		0x1000

#define irq_dbg(bits, fmt, ...) \
	do { if (disp_dbgmg & (bits)) printk(KERN_DEBUG "disp-irq: " fmt, ##__VA_ARGS__); } while (0)
#define irq_err(fmt, ...)	printk("\033[1;31m" fmt "\033[m", ##__VA_ARGS__)

static inline u32 bank_dev(u8 dev)	{ return dev ? 0x1160 : 0x1150; }
static inline u32 bank_mop(u8 dev)	{ return dev ? 0x1175 : 0x1170; }

/* full-word stores straight to the RIU, outside the register shadow */
static inline void irq_put(u32 bank, u32 reg, u16 val)	{ disp_w16_raw(DISP_REG(bank, reg), val, 0xFFFF); }
static inline u16 irq_get16(u32 bank, u32 reg)		{ return disp_r16(DISP_REG(bank, reg)); }

void irq_monitor_frame(u8 dev);	/* §9.5, at a VDE fall */

#endif
