/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * ISP HAL debug layer: /dev/isp ioctl and command console, sysfs isp_info / isp_ints
 * formatters, and register bank dumper [R isp-1-hal.md §§3.2, 4.5].
 */
#include "dbg.h"
#include <linux/cpumask.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/string.h>
#include <linux/uaccess.h>

/* Read a 16-bit register from a bank byte pointer with bit-width masking. */
static u32 bank_bits(const u8 *base, u32 off, u32 mask)
{
	u32 val = base[off] | ((u32)base[off + 1] << 8);

	return val & mask;
}

static u32 stats_phys_addr(u32 lo, u32 hi)
{
	return ((lo + (hi << 16)) << 4) + 0x20000000U;
}

int isp_dbg_report_hw(struct isp_hal *hal, char *buf, int size)
{
	static const u8 bpp_map[4] = { 8, 10, 16, 12 };
	static const char *const bayer_map[4] = { "RG", "GR", "GB", "BG" };
	const u8 *b0 = (const u8 *)hal->bank[0];
	const u8 *b9 = (const u8 *)hal->bank[9];
	const u8 *b10 = (const u8 *)hal->bank[10];
	const u8 *b41 = (const u8 *)hal->bank[41];
	u32 bpp = bpp_map[b41[4] & 3];
	const char *pix = (b0[0x50] & 1) ? "RGB" : "YUV422";
	const char *bayer = bayer_map[b0[0x51] & 3];
	u32 hist_hi = bank_bits(b10, 0x34, 0x0fff);
	int pos = 0;

	pos += snprintf(buf + pos, size - pos, "PIPE0 ACK TIE:\t %d\n", b0[0x58] & 1);
	pos += snprintf(buf + pos, size - pos, "HDR mode:\t %d\n", (b0[0x10] & 7) >> 2);
	pos += snprintf(buf + pos, size - pos, "PixelFmt: %s%d", pix, bpp);
	pos += snprintf(buf + pos, size - pos, " BayerID:%s\n", bayer);
	pos += snprintf(buf + pos, size - pos, "P0 HS:%d HF:%d\t\n", b0[0x40] & 1, (b0[0x40] & 3) >> 1);
	pos += snprintf(buf + pos, size - pos, "P1 HS:%d HF:%d\t\n", (b0[0x40] & 0x1f) >> 4, (b0[0x40] & 0x3f) >> 5);
	pos += snprintf(buf + pos, size - pos, "P2 HS:%d, P3 HS:%d, P4 HS:%d, P5 HS:%d, P6 HS:%d, P7 HS:%d\t\n", b0[0x41] & 1, (b0[0x41] & 0x1f) >> 4, b0[0x48] & 1, (b0[0x48] & 0x1f) >> 4, b0[0x49] & 1, (b0[0x49] & 0x1f) >> 4);
	pos += snprintf(buf + pos, size - pos, "AE Stats: x=%d, y=%d,blk_w=%d, blk_h=%d\n", bank_bits(b10, 0xd0, 0x1fff), bank_bits(b10, 0xd4, 0x1fff), b10[0xc0], b10[0xc4]);
	pos += snprintf(buf + pos, size - pos, "AWB Stats: x=%d, y=%d, m=%d, n=%d, blk_w=%d, blk_h=%d\n", bank_bits(b10, 0x110, 0x1fff), bank_bits(b10, 0x114, 0x1fff), b10[0x108] & 0x7f, b10[0x10c] & 0x7f, bank_bits(b10, 0x100, 0x07ff), bank_bits(b10, 0x104, 0x07ff));
	pos += snprintf(buf + pos, size - pos, "AE0 addr: 0x%X\n", stats_phys_addr(bank_bits(b10, 0x20, 0xffff),
					     bank_bits(b10, 0x24, 0x0fff)));
	pos += snprintf(buf + pos, size - pos, "Histo0 addr: 0x%X\n", stats_phys_addr(hist_hi, hist_hi));
	pos += snprintf(buf + pos, size - pos, "AWB addr: 0x%X\n", stats_phys_addr(bank_bits(b10, 0x28, 0xffff),
					     bank_bits(b10, 0x2c, 0x0fff)));
	pos += snprintf(buf + pos, size - pos, "AF addr: 0x%X\n", stats_phys_addr(bank_bits(b9, 0x184, 0xffff),
					     bank_bits(b9, 0x188, 0x0fff)));
	pos += snprintf(buf + pos, size - pos, "Output Line Cnt: %d\n", isp_hal_output_lines(hal));
	pos += snprintf(buf + pos, size - pos, "Output Pixel Cnt: %d\n", isp_hal_output_pixels(hal));
	pos += snprintf(buf + pos, size - pos, "Input Line Cnt: %d\n", bank_bits(b0, 0x9c, 0x1fff));
	pos += snprintf(buf + pos, size - pos, "Input Pixel Cnt: %d\n", isp_hal_input_pixels(hal));
	pos += snprintf(buf + pos, size - pos, "SCL ACK: %d\n", isp_hal_read_scaler_ack(hal));
	pos += snprintf(buf + pos, size - pos, "DNR/ROT Addr: %d/%x\n", isp_dma_nr3d_slot(hal), isp_dma_rotator_base(hal));
	pos += snprintf(buf + pos, size - pos, "Misc_Done: 0x%0x\n", isp_hal_debug_misc_done(hal));
	buf[pos] = '\0';
	return pos;
}

int isp_dbg_report_device(struct isp_drv *drv, char *buf, int size)
{
	return isp_dbg_report_hw(drv->hal, buf, size);
}

ssize_t isp_dbg_hw_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return isp_dbg_report_device(isp_drv_current, buf, PAGE_SIZE);
}

void isp_dbg_dump_registers(int bank)
{
	u32 base_off = (u32)bank * 0x100U;
	u32 row, col;
	char line[128];

	if (isp_mid_log_mask() & 1)
		printk("BANK x%04X :\n", base_off >> 8);

	for (row = 0; row < 0x100; row += 0x10) {
		int pos = snprintf(line, sizeof(line), "%02X:", row >> 1);

		for (col = 0; col < 0x10; col += 2) {
			const u16 *reg = (const u16 *)((const u8 *)isp_hal_riu_base() +
						       (base_off + row + col) * 2U);
			pos += snprintf(line + pos, sizeof(line) - pos, " %04X", *reg);
		}
		if (isp_mid_log_mask() & 1)
			printk("%s\n", line);
	}

	if (isp_mid_log_mask() & 1)
		printk("Dump End\n");
}

void DrvIsp_Dump_Reg(int bank)
{
	isp_dbg_dump_registers(bank);
}
EXPORT_SYMBOL(DrvIsp_Dump_Reg);

/* How a row of isp_ints shows its event: the count, the period, or the count with the stamp. */
enum int_row_kind {
	ROW_CNT_3TAB,
	ROW_CNT_4TAB,
	ROW_CNT_2TAB,
	ROW_US_3TAB,
	ROW_US_2TAB,
	ROW_TS_LINE,
	ROW_TS_3TAB,
	ROW_TS_2TAB,
};

struct int_row {
	enum int_row_kind kind;
	const char *label;
	u8 id;		/* ISP_IRQ_ID(group, bit) */
};

static int emit_int_rows(char *buf, int size, int pos, const struct int_row *rows, u32 n)
{
	const struct isp_irq_info *info = &isp_irq_state;
	u32 i;

	for (i = 0; i < n; i++) {
		const struct int_row *r = &rows[i];
		u32 count = info->count[r->id], us = info->interval[r->id].period / 1000U;
		u32 s = info->stamp[r->id].s % 100U, stamp_us = info->stamp[r->id].ns / 1000U;

		switch (r->kind) {
		case ROW_CNT_3TAB:
			pos += snprintf(buf + pos, size - pos, "%s\t\t\t: %d\n", r->label, count);
			break;
		case ROW_CNT_4TAB:
			pos += snprintf(buf + pos, size - pos, "%s\t\t\t\t: %d\n", r->label, count);
			break;
		case ROW_CNT_2TAB:
			pos += snprintf(buf + pos, size - pos, "%s\t\t: %d\n", r->label, count);
			break;
		case ROW_US_3TAB:
			pos += snprintf(buf + pos, size - pos, "%s\t\t\t: %d us\n", r->label, us);
			break;
		case ROW_US_2TAB:
			pos += snprintf(buf + pos, size - pos, "%s\t\t: %d us\n", r->label, us);
			break;
		case ROW_TS_LINE:
			pos += snprintf(buf + pos, size - pos, "%s\t\t\t: %d, %02d.%06u, %u\n", r->label, count, s, stamp_us, info->line[r->id]);
			break;
		case ROW_TS_3TAB:
			pos += snprintf(buf + pos, size - pos, "%s\t\t\t: %d, %02d.%06u\n", r->label, count, s, stamp_us);
			break;
		case ROW_TS_2TAB:
			pos += snprintf(buf + pos, size - pos, "%s\t\t: %d, %02d.%06u\n", r->label, count, s, stamp_us);
			break;
		}
	}
	return pos;
}

#define ID ISP_IRQ_ID

int isp_dbg_report_irqs(char *buf, int size)
{
	static const struct int_row top_rows[] = {
		{ ROW_US_3TAB,  "frame interval",         ISP_IRQ_VSYNC },
		{ ROW_CNT_3TAB, "P0 VIF FS Rising",       ID(0, 0) },
		{ ROW_CNT_3TAB, "P0_FIFO_FULL",           ID(0, 6) },
		{ ROW_CNT_3TAB, "P1_FIFO_FULL",           ID(0, 7) },
		{ ROW_CNT_3TAB, "P2_FIFO_FULL",           ID(0, 8) },
		{ ROW_CNT_3TAB, "P0_VS_ERR",              ID(0, 14) },
		{ ROW_CNT_3TAB, "P1_VS_ERR",              ID(0, 15) },
		{ ROW_CNT_3TAB, "ISP1_START",             ID(6, 3) },
		{ ROW_CNT_3TAB, "ISP1_DONE",              ID(6, 4) },
		{ ROW_CNT_3TAB, "ISP1_IN_HIT",            ID(6, 5) },
		{ ROW_CNT_3TAB, "ISP1_OUT_HIT",           ID(6, 6) },
		{ ROW_TS_LINE,  "ISPIF_VSYNC",            ISP_IRQ_VSYNC },
		{ ROW_TS_LINE,  "AE_DONE    ",            ID(3, 1) },
		{ ROW_US_3TAB,  "AE_DONE period",         ID(3, 1) },
		{ ROW_CNT_3TAB, "AWB_DONE",               ID(3, 3) },
		{ ROW_CNT_4TAB, "AF_DONE",                ID(3, 7) },
		{ ROW_CNT_3TAB, "AF_DMA_ERR",             ID(3, 9) },
		{ ROW_CNT_4TAB, "AF_ROW_DONE",            ID(3, 8) },
		{ ROW_CNT_3TAB, "MLOAD_DONE",             ID(3, 0) },
		{ ROW_TS_2TAB,  "SW_INT_OUTPUT_DONE    ", ID(1, 14) },
		{ ROW_US_2TAB,  "OUTPUT_DONE period",     ID(1, 14) },
	};
	static const struct int_row tail_rows[] = {
		{ ROW_TS_3TAB,  "ISP_IDLE",               ID(0, 10) },
		{ ROW_US_3TAB,  "ISP BUSY period",        ID(0, 10) },
		{ ROW_CNT_3TAB, "RDMA0_DONE",             ID(2, 3) },
		{ ROW_CNT_3TAB, "RDMA1_DONE",             ID(2, 4) },
		{ ROW_CNT_3TAB, "WDMA0_DONE",             ID(4, 0) },
		{ ROW_CNT_3TAB, "WDMA1_DONE",             ID(4, 3) },
		{ ROW_CNT_3TAB, "WDMA2_DONE",             ID(4, 6) },
		{ ROW_CNT_3TAB, "WDMA3_DONE",             ID(4, 9) },
		{ ROW_CNT_3TAB, "WDMA4_DONE",             ID(5, 0) },
		{ ROW_CNT_3TAB, "WDMA5_DONE",             ID(5, 3) },
		{ ROW_CNT_3TAB, "WDMA6_DONE",             ID(5, 6) },
		{ ROW_CNT_3TAB, "WDMA7_DONE",             ID(5, 9) },
		{ ROW_CNT_3TAB, "WDMA0_LINE_HIT",         ID(4, 1) },
		{ ROW_CNT_3TAB, "WDMA1_LINE_HIT",         ID(4, 4) },
		{ ROW_CNT_3TAB, "WDMA2_LINE_HIT",         ID(4, 7) },
		{ ROW_CNT_3TAB, "WDMA3_LINE_HIT",         ID(4, 10) },
		{ ROW_CNT_2TAB, "WDMA420_LINE_HIT",       ID(2, 6) },
		{ ROW_CNT_2TAB, "WDMA420_DONE_HIT",       ID(2, 7) },
		{ ROW_CNT_3TAB, "WDMA420_DONE",           ID(2, 5) },
		{ ROW_CNT_2TAB, "RGBIR_HISTO_DONE",       ID(3, 10) },
		{ ROW_CNT_3TAB, "AWB_ROW_DONE",           ID(3, 4) },
		{ ROW_CNT_2TAB, "WDR_DONE",               ID(3, 11) },
		{ ROW_CNT_3TAB, "HDR_FRAME_DONE",         ID(1, 8) },
		{ ROW_TS_2TAB,  "3DNR0_FRAME_DONE",       ID(2, 0) },
		{ ROW_US_2TAB,  "3DNR0_FRAME_DONE period", ID(2, 0) },
		{ ROW_CNT_3TAB, "ROT_FRAME_DONE",         ID(1, 10) },
		{ ROW_CNT_3TAB, "NE_DONE",                ID(1, 12) },
		{ ROW_US_2TAB,  "ROT_FRAME_DONE period",  ID(1, 10) },
		{ ROW_CNT_3TAB, "ROT_ERR_TRIG",           ID(1, 11) },
	};
	const struct isp_irq_info *info = &isp_irq_state;
	int pos = 0;
	u32 i;

	pos += snprintf(buf + pos, size - pos, "frame_count\t\t\t: %d\n", info->frames);
	pos = emit_int_rows(buf, size, pos, top_rows, ARRAY_SIZE(top_rows));
	if (info->fence6) {
		for (i = 0; i < 32; i++) {
			if (info->fence7 & (1U << i))
				pos += snprintf(buf + pos, size - pos, "\t%s%d\t\t\t: %d (%d us)\n", "CH", i, info->ch_frames[i], info->ch_period[i]);
		}
	}
	pos = emit_int_rows(buf, size, pos, tail_rows, ARRAY_SIZE(tail_rows));
	pos += snprintf(buf + pos, size - pos, "\n");
	pos += snprintf(buf + pos, size - pos, "%s", "ISPIF_VSYNC :");
	for (i = 0; i < 16; i++)
		pos += snprintf(buf + pos, size - pos, "%d, ", isp_irq_line_history[ISP_IRQ_VSYNC][i]);
	pos += snprintf(buf + pos, size - pos, "\n");
	return pos;
}

#undef ID

ssize_t isp_dbg_irqs_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return isp_dbg_report_irqs(buf, PAGE_SIZE);
}

long isp_dbg_hw_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct {
		u32 r0, r1, h, w, addr;
	} wdma;
	u8 scratch[0x288];

	if (((cmd & 0xffffU) >> 8) != 'I')
		return -ENOTTY;

	switch (cmd) {
	case 0x4901:
		if (copy_from_user(scratch, (void __user *)arg, sizeof(scratch)))
			return -EFAULT;
		break;
	case 0x4902:
		DrvIsp_PowerOff(isp_drv_current, 0);
		break;
	case 0x4908:
		if (copy_from_user(&wdma, (void __user *)arg, sizeof(wdma)))
			return -EFAULT;
		if (isp_mid_log_mask() & 8)
			printk("isp: output WDMA %ux%u at 0x%x\n", wdma.w, wdma.h, wdma.addr);
		break;
	case 0x4909:
		if (copy_from_user(scratch, (void __user *)arg, 0x18))
			return -EFAULT;
		break;
	default:
		break;
	}
	return 0;
}

static void isp_cmd_log_en(const struct dbg_line *l)
{
	isp_mid_set_log_mask(l->arg[0], l->arg[1]);
}

static void isp_cmd_isr(const struct dbg_line *l)
{
	u32 irq = DrvIsp_GetIrqNum();
	int err;

	if (isp_mid_log_mask() & 1)
		printk("== [ISP] Register ISR ==\n");
	err = request_threaded_irq(irq, isp_hal_irq_handler, NULL, 0, "isp interrupt", NULL);
	if (!err)
		irq_set_affinity_hint(irq, cpu_online_mask);
	else if (isp_mid_log_mask() & 2)
		printk("[ISP] isp interrupt failed\n");
}

/* Bit 15 of the IRQ word holds isp_hal_irq_handler off. */
static void isp_cmd_isr_toggle(const struct dbg_line *l)
{
	bool held = !(isp_irq_line & BIT(15));

	isp_irq_line ^= BIT(15);
	if (isp_mid_log_mask() & 1)
		printk(held ? "== [ISP] g_IspIsrNum |= 0x8000 ==\n" :
				   "== [ISP] g_IspIsrNum &= ~0x8000 ==\n");
}

static void isp_cmd_irq_mask(const struct dbg_line *l)
{
	if (isp_mid_log_mask() & 1)
		printk("== [ISP] IRQ MASK ALL ==, Drv_Handler = 0x%x\n", (u32)(uintptr_t)isp_drv_current);
	if (isp_drv_current)
		isp_drv_mask_all_irqs(isp_drv_current);
}

static const struct dbg_cmd isp_cmds[] = {
	{ "isp_isr", isp_cmd_isr },
	{ "isp_isr_toggle", isp_cmd_isr_toggle },
	{ "isp_irq_mask", isp_cmd_irq_mask },
	{ "log_en", isp_cmd_log_en },
};

ssize_t isp_dbg_hw_write(struct file *filp, const char __user *ubuf, size_t len, loff_t *ppos)
{
	static const char log_name[] = "isp_fwrite";
	const struct dbg_cmd *cmd;
	struct dbg_line l;
	if (dbg_line_read(&l, ubuf, len, log_name))
		return 0;
	if (isp_mid_log_mask() & 1)
		printk("[%s] CMD:%s PARAM:%d,%d,%d %d\n", log_name, l.name, l.arg[0], l.arg[1], l.arg[2], l.arg[3]);
	cmd = dbg_cmd_find(isp_cmds, ARRAY_SIZE(isp_cmds), l.name);
	if (cmd)
		cmd->run(&l);
	dbg_line_free(&l);
	return len;
}
