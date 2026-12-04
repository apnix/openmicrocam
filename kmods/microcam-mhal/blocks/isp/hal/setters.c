/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * The ISP top's single-field setters [R isp-1-hal.md §5.4, §6.1, §6.2]. A register r of the
 * specification is element 2 * r of its bank. The callers pass up to four arguments;
 * a setter reads only those it needs. -1 is the answer to a pipe or value out of range.
 */
#include <linux/kernel.h>
#include <linux/module.h>
#include "hal.h"

#define TOP(hal)	((hal)->bank[ISP_SLOT_1302])
#define TOP2(hal)	((hal)->bank[ISP_SLOT_1303])

/* Entry points this build keeps empty: they answer 0 and touch nothing. */
#define ISP_EMPTY(name) int name(void) { return 0; }
ISP_EMPTY(isp_hal_select_read_mux)
ISP_EMPTY(isp_hal_read_crop)
ISP_EMPTY(isp_hal_set_crop)
ISP_EMPTY(isp_hal_set_wdma_crop)
ISP_EMPTY(isp_hal_set_bayer_scaler)
ISP_EMPTY(isp_hal_gate_raw_clock)
ISP_EMPTY(isp_hal_gate_ispdp_clock)
ISP_EMPTY(isp_hal_gate_kernel_clock)
ISP_EMPTY(isp_hal_disable_ispdp_clock)
ISP_EMPTY(isp_hal_disable_raw_denoise_clock)
ISP_EMPTY(isp_hal_enable_raw_denoise_wdma_clock)
ISP_EMPTY(isp_hal_select_shading_source)
ISP_EMPTY(isp_hal_init_open_iq)

/* Pipes 0 and 1: their enable; pipe 2 (YUV): only "off", which sets its async bit 16[4]. */
int isp_hal_enable_pipe(struct isp_hal *hal, u32 pipe, u32 on)
{
	switch (pipe) {
	case 0:
	case 1:
		isp_hal_write_mask(TOP(hal), 2 * pipe, on, BIT(0));
		return 0;
	case 2:
		if (!on)
			isp_hal_write_mask(TOP(hal), 2 * 0x16, 1, BIT(4));
		return 0;
	}
	return -1;
}

/* Clock enables in 1302.04. */
static int top_clock(struct isp_hal *hal, u32 bit, u32 on)
{
	isp_hal_write_mask(TOP(hal), 2 * 0x04, on != 0, bit);
	return 0;
}

int isp_hal_gate_bayer_clock(struct isp_hal *hal, u32 on)
{
	return top_clock(hal, BIT(0), on);
}

int isp_hal_gate_pixel_clock(struct isp_hal *hal, u32 on)
{
	return top_clock(hal, BIT(1), on);
}

int isp_hal_gate_dpc_clock(struct isp_hal *hal, u32 on)
{
	return top_clock(hal, BIT(5), on);
}

int isp_hal_gate_wdr_clock(struct isp_hal *hal, u32 on)
{
	return top_clock(hal, BIT(6), on);
}

/* Both ISP-to-SCL outputs, one field each. */
int isp_hal_enable_scaler_link(struct isp_hal *hal, u32 on)
{
	isp_hal_write_mask(TOP(hal), 2 * 0x03, on != 0, BIT(0));
	isp_hal_write_mask(TOP(hal), 2 * 0x03, on != 0, BIT(1));
	return 0;
}

int isp_hal_gate_interface_clock(struct isp_hal *hal, u32 pipe, u32 on)
{
	if (pipe > 2)
		return -1;
	isp_hal_write_mask(TOP(hal), 2 * 0x05, on != 0, BIT(pipe));
	return 0;
}

/* The reset bits are active low: "reset" set holds the block in reset. */
int isp_hal_reset_pipe(struct isp_hal *hal, u32 pipe, u32 reset)
{
	if (pipe <= 2)
		isp_hal_write_mask(TOP(hal), 2 * 0x08, !reset, BIT(0));
	return 0;
}

int isp_hal_reset_interface(struct isp_hal *hal, u32 port, u32 reset)
{
	if (port <= 2)
		isp_hal_write_mask(TOP(hal), 2 * 0x09, !reset, BIT(port));
	return 0;
}

int isp_hal_set_latch_mode(struct isp_hal *hal, u32 mode)
{
	isp_hal_write_mask(TOP(hal), 2 * 0x0c, mode, BIT(2));
	return 0;
}

/* 1302.0C[15] set means no double buffer: register writes take effect at once. */
int isp_hal_set_double_buffering(struct isp_hal *hal, u32 unused, u32 enable)
{
	isp_hal_write_mask(TOP(hal), 2 * 0x0c, !enable, BIT(15));
	isp_hal_write_mask(TOP(hal), 2 * 0x0c, 0, BIT(1));
	return 0;
}

/* The ACK tie of pipe 0 and the async bit of pipe 2 share 1302.16. */
int isp_hal_set_icpa_sync(struct isp_hal *hal, u32 pipe, u32 value)
{
	if (pipe != 0 && pipe != 2)
		return 0;
	isp_hal_write_mask(TOP(hal), 2 * 0x16, value, pipe ? BIT(4) : BIT(0));
	return 0;
}

/* The input format fields of 1302.14; the per-pipe ones exist for pipe 0 only. */
int isp_hal_set_input_type(struct isp_hal *hal, u32 pipe, u32 type)
{
	if (!pipe) {
		isp_hal_write_mask(TOP(hal), 2 * 0x14, type == 1, BIT(0));
		isp_hal_write_mask(TOP(hal), 2 * 0x14, type == 0, BIT(2));
	}
	return 0;
}

int isp_hal_set_yuv_order(struct isp_hal *hal, u32 pipe, u32 order)
{
	if (order > 1)
		return -1;
	if (!pipe)
		isp_hal_write_mask(TOP(hal), 2 * 0x14, order, BIT(1));
	return 0;
}

int isp_hal_set_input_conversion(struct isp_hal *hal, u32 format)
{
	if (format > 7)
		return -1;
	isp_hal_write_mask(TOP(hal), 2 * 0x14, format & 1, BIT(3));
	return 0;
}

/* The register's Bayer codes 2 and 3 are in the other order from the callers' ids. */
int isp_hal_set_bayer_order(struct isp_hal *hal, u32 pipe, u32 id)
{
	static const u8 code[4] = { 0, 1, 3, 2 };

	if (id > 3)
		return -1;
	if (!pipe)
		isp_hal_write_mask(TOP(hal), 2 * 0x14, code[id], GENMASK(9, 8));
	return 0;
}

int isp_rgbir_format(struct isp_hal *hal, u32 format)
{
	if (format > 7)
		return -1;
	isp_hal_write_mask(TOP(hal), 2 * 0x14, format, GENMASK(15, 12));
	return 0;
}

/*
 * The precision of VIF channel 0..15: a 2-bit field per channel in register 1 of its WDMA
 * group's common block, four channels per group.
 */
int isp_hal_set_input_depth(struct isp_hal *hal, u32 channel, u32 precision)
{
	static const u8 group_common[4] = {
		ISP_SLOT_1308_78, ISP_SLOT_130B_78, ISP_SLOT_1348_78, ISP_SLOT_1349_78,
	};

	if (channel < 16)
		isp_hal_write_mask(hal->bank[group_common[channel / 4]], 2 * 0x01, precision & 3,
			  3 << 4 * (channel % 4));
	return 0;
}

/* Input width - 1 and height - 1 of a pipe, as the caller gives them. */
int isp_hal_set_input_size(struct isp_hal *hal, u32 pipe, u32 width, u32 height)
{
	static const u8 reg[3] = { 0x30, 0x32, 0x24 };

	if (pipe > 2)
		return 0;
	isp_hal_write_mask(TOP2(hal), 2 * reg[pipe], width, GENMASK(12, 0));
	isp_hal_write_mask(TOP2(hal), 2 * reg[pipe] + 2, height, GENMASK(12, 0));
	return 0;
}

/* The WDMA source is 7 or not. */
int isp_hal_select_write_mux(struct isp_hal *hal, u32 unused, u32 source)
{
	isp_hal_write_mask(TOP2(hal), 2 * 0x01, source == 7, BIT(0));
	return 0;
}

/* Line-count interrupts; a line past the field's range is its last value. */
int isp_hal_set_input_line_irq(struct isp_hal *hal, u32 line)
{
	isp_hal_write_mask(hal->bank[ISP_SLOT_1312], 2 * 0x5d, min_t(u32, line, 0x1fff), GENMASK(12, 0));
	return 0;
}

int isp_hal_set_output_line_irq(struct isp_hal *hal, u32 pipe, u32 line)
{
	u32 last;

	if (pipe == 0) {
		isp_hal_write_mask(TOP(hal), 2 * 0x1d, min_t(u32, line, 0x1fff), GENMASK(12, 0));
	} else if (pipe == 2) {
		last = line < 0x2000 ? line - 1 : 0x1ffe;
		isp_hal_write_mask(TOP(hal), 2 * 0x1e, last, GENMASK(12, 0));
		isp_hal_write_mask(TOP(hal), 2 * 0x1f, last, GENMASK(12, 0));
	}
	return 0;
}

int isp_hal_set_hdr_buffer_lines(struct isp_hal *hal, u32 line)
{
	isp_hal_write_mask(hal->bank[ISP_SLOT_131E], 2 * 0x78, min_t(u32, line, 0xffff), 0xffff);
	return 0;
}

int isp_hal_set_hdr_core_lines(struct isp_hal *hal, u32 line)
{
	isp_hal_write_mask(hal->bank[ISP_SLOT_131E], 2 * 0x79, min_t(u32, line, 0xffff), 0xffff);
	return 0;
}

/*
 * HDR on: HDR mode 1302.04[2], the HDR path 1302.06[4] on, then the fusion block 131E.00[0].
 * Off goes the other way; its 131E write is made with the double buffer off, by a direct
 * store to the high byte of 1302.0C whatever the writer, and the old bit put back after.
 */
int isp_hal_enable_hdr(struct isp_hal *hal, u32 on)
{
	volatile u8 *dbl_off = (volatile u8 *)&TOP(hal)[2 * 0x0c] + 1;
	u8 saved;

	if (on) {
		isp_hal_write_mask(TOP(hal), 2 * 0x04, 1, BIT(2));
		isp_hal_write_mask(TOP(hal), 2 * 0x06, 0, BIT(4));
		isp_hal_write_mask(hal->bank[ISP_SLOT_131E], 0, 1, BIT(0));
		return 0;
	}
	saved = *dbl_off;
	*dbl_off = saved | 0x80;
	isp_hal_write_mask(hal->bank[ISP_SLOT_131E], 0, 0, BIT(0));
	*dbl_off = (*dbl_off & 0x7f) | (saved & 0x80);
	isp_hal_write_mask(TOP(hal), 2 * 0x04, 0, BIT(2));
	isp_hal_write_mask(TOP(hal), 2 * 0x06, 1, BIT(4));
	return 0;
}

void isp_hal_write_debug_value(struct isp_hal *hal, u32 value)
{
	isp_hal_write_mask(hal->bank[ISP_SLOT_1321], 2 * 0x7f, value, 0xffff);
}

int isp_gamma16to12_enable(struct isp_hal *hal, u32 on)
{
	isp_hal_write_mask(hal->bank[ISP_SLOT_1320], 0, on, BIT(0));
	return 0;
}

/* The exports over them. */
static struct isp_hal *hal_of(void *isp)
{
	return ((struct isp_drv *)isp)->hal;
}

void DrvIsp_SaveDebugValue(void *isp, u32 gain)
{
	isp_hal_write_debug_value(hal_of(isp), gain);
}
EXPORT_SYMBOL(DrvIsp_SaveDebugValue);

void DrvIsp_SetWdrClk(void *isp, u8 on)
{
	isp_hal_gate_wdr_clock(hal_of(isp), on);
}
EXPORT_SYMBOL(DrvIsp_SetWdrClk);

void DrvIsp_HDREnable(void *isp, u32 on)
{
	isp_hal_enable_hdr(hal_of(isp), on);
}
EXPORT_SYMBOL(DrvIsp_HDREnable);

void DrvIsp_ConfigAckTie1(void *isp, u32 on)
{
	isp_hal_set_icpa_sync(hal_of(isp), 0, on != 0);
}
EXPORT_SYMBOL(DrvIsp_ConfigAckTie1);

int DrvIspEnableHwRegShadow(void *isp, u32 pipe, u32 enable)
{
	return isp_hal_set_double_buffering(hal_of(isp), 0, enable);
}
EXPORT_SYMBOL(DrvIspEnableHwRegShadow);

u32 DrvIsp_Init_Cfg_CameraOpen(void *isp)
{
	return isp_hal_init_open_iq();
}
EXPORT_SYMBOL(DrvIsp_Init_Cfg_CameraOpen);
