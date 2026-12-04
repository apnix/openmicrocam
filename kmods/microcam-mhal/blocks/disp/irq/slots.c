/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * DISP irq: the six lines DT gives (§9.1) and the mask / flag / clear of the device, DMA and LCD sources. The flag
 * and clear entries run in mi_disp's interrupt handler: nothing here sleeps.
 */
#include <linux/of.h>
#include <linux/of_irq.h>
#include "irq.h"

u32 irq_lines[IRQ_SLOTS];
static u16 lcd_frames[DISP_DEVS];	/* MCU frame number, one more at each LCD clear; 1171:1F gets it with FRM_END */

static const char *const src_names[] = {
	[DISP_IRQ_DEV] = "device", [DISP_IRQ_DMA] = "dma", [DISP_IRQ_LCD] = "lcd", [DISP_IRQ_DEV_BYID] = "device",
};

/* the debug bits a source's lines print under */
static u32 src_bits(unsigned src)
{
	return src == DISP_IRQ_DMA ? DBG_DMA : src == DISP_IRQ_LCD ? DBG_IRQ | DBG_LCD : DBG_IRQ;
}

int disp_irq_probe(struct device_node *np)
{
	unsigned i;

	for (i = 0; i < IRQ_SLOTS; i++) {
		irq_lines[i] = irq_of_parse_and_map(np, i);
		if (!irq_lines[i])
			irq_err("[DISPMODULE] Can't Get SCL_IRQ, Idx=%d, DevId=%d\n", i, i);
	}
	return DISP_OK;
}

/* the DMA's edges come on the line of the device it reads from */
static bool dma_dev(u8 *dev)
{
	if (disp_dma0.src_dev < 0) {
		irq_err("HalDispIrqIoCtl %d, Dma No Bind Src Device\n", 893);
		return false;
	}
	*dev = disp_dma0.src_dev;
	return true;
}

/* the slot of a source's line */
static unsigned slot_of(unsigned src, u8 dev)
{
	return src == DISP_IRQ_DMA ? SLOT_INNER(dev) : src == DISP_IRQ_LCD ? SLOT_LCD : dev ? 1 : 0;
}

int disp_irq_get(unsigned src, u8 dev, u32 *virq)
{
	unsigned s;

	if (src == DISP_IRQ_DMA && !dma_dev(&dev)) {	/* answered with line 0, and success */
		irq_err("DrvDispIrqGetIsrNum %d, Irq Ioctl(11) Fail\n", 154);
		*virq = 0;
		return DISP_OK;
	}
	s = slot_of(src, dev);
	irq_dbg(src_bits(src) & ~DBG_LCD, "%s line of dev%u: slot %u, irq %u\n", src_names[src], dev, s, irq_lines[s]);
	if (!irq_lines[s]) {
		if (src == DISP_IRQ_LCD)
			irq_err("DrvDispIrqGetLcdIsrNum %d, Irq Idx %d, not init\n", 355, s);
		else if (src == DISP_IRQ_DEV_BYID)
			irq_err("DrvDispIrqGetIsrNumByDevId %d, Irq Idx %d, not init\n", 107, s);
		else
			irq_err("DrvDispIrqGetIsrNum %d, Irq Idx %d, not init\n", src == DISP_IRQ_DMA ? 172 : 141, s);
		return DISP_CFGERR;
	}
	*virq = irq_lines[s];
	return DISP_OK;
}

/* a mask bit: 0 lets the event through, 1 holds it */
static void mask_bit(u32 bank, u32 reg, u16 bit, bool on)
{
	u16 v = irq_get16(bank, reg);

	irq_put(bank, reg, on ? v & ~bit : v | bit);
}

int disp_irq_enable(unsigned src, u8 dev, u32 virq, bool on)
{
	bool match;

	if (src == DISP_IRQ_DMA && !dma_dev(&dev))
		return DISP_CFGERR;
	match = virq == irq_lines[slot_of(src, dev)];
	irq_dbg(match ? src_bits(src) : src_bits(src) & ~DBG_LCD, "dev%u %s events %s on irq %u%s\n", dev,
		src_names[src], on ? "on" : "off", virq, match ? "" : ", not its line");
	if (!match) {
		if (src == DISP_IRQ_LCD)	/* the line logged is the device's own */
			irq_err("DrvDispIrqEnableLcd %d, IrqNum not match %d != %d\n", 403, virq, irq_lines[dev ? 1 : 0]);
		else
			irq_err("DrvDispIrqEnable %d, IrqNum not match %d != %d\n", 215, virq, irq_lines[slot_of(src, dev)]);
		return DISP_CFGERR;
	}
	if (src == DISP_IRQ_DMA)
		mask_bit(bank_dev(dev), 0x03, 0x0004, on);
	else if (src == DISP_IRQ_LCD)
		mask_bit(0x1154, 0x08, LCD_FRM_END | LCD_FLM, on);
	else
		mask_bit(bank_mop(dev), 0x0C, 0x0001, on);
	return DISP_OK;
}

int disp_irq_flag(unsigned src, u8 dev, MHAL_DISP_IrqFlag_t *f)
{
	u16 st;

	if (src == DISP_IRQ_DMA) {
		f->mask = EV_DMA_OFF;
		f->flag = 0;
		if (!dma_dev(&dev))
			return DISP_OK;
		st = irq_get16(bank_dev(dev), 0x02);
		f->flag = ((st & 0x0004) ? EV_DMA_OFF : 0) | ((st & 0x0008) ? EV_DMA_ON : 0);
	} else if (src == DISP_IRQ_LCD) {
		f->mask = LCD_FRM_END;
		st = irq_get16(0x1154, 0x0B);
		f->flag = st & (LCD_FRM_END | LCD_IDX_RDY | LCD_CMD_RDY);
	} else {
		f->mask = EV_VSYNC;
		st = irq_get16(bank_mop(dev), 0x02);
		f->flag = st & EV_VSYNC;
	}
	f->flag &= f->mask;
	irq_dbg(src_bits(src), "dev%u %s status %04x, flag %x\n", dev, src_names[src], st, f->flag);
	return DISP_OK;
}

int disp_irq_clear(unsigned src, u8 dev, const MHAL_DISP_IrqFlag_t *f)
{
	u32 ev = f->mask & f->flag;
	u16 v, mask;

	if (src == DISP_IRQ_DMA && !dma_dev(&dev))
		return DISP_OK;
	irq_dbg(src_bits(src), "dev%u %s clear %x\n", dev, src_names[src], ev);
	if (src == DISP_IRQ_DMA) {
		irq_put(bank_dev(dev), 0x02, ((ev & EV_DMA_ON) ? 0x0008 : 0) | ((ev & EV_DMA_OFF) ? 0x0004 : 0));
	} else if (src == DISP_IRQ_LCD) {
		lcd_frames[dev]++;
		if (ev & LCD_FRM_END) {
			irq_put(0x1154, 0x0D, irq_get16(0x1154, 0x0D) | LCD_FRM_END);
			irq_put(0x1171, 0x1F, lcd_frames[dev]);
		}
		v = ev & (LCD_IDX_RDY | LCD_CMD_RDY);
		if (v) {	/* these two are masked as they are cleared (§9.3) */
			irq_put(0x1154, 0x0D, irq_get16(0x1154, 0x0D) | v);
			irq_put(0x1154, 0x08, irq_get16(0x1154, 0x08) | v);
		}
	} else {
		/* a VSync clear is a pulse of its mask bit; the caller's mask stays */
		mask = irq_get16(bank_mop(dev), 0x0C);
		irq_put(bank_mop(dev), 0x0C, mask | (ev & EV_VSYNC));
		irq_put(bank_mop(dev), 0x0C, mask);
	}
	return DISP_OK;
}
