// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * The scaler's start and stop, its filter SRAM, its interrupt masks and its colour matrices.
 * Specification: mhal-scl-jpe-cmdq.md §3.4, §3.12–§3.14, §3.16.
 */
#include <linux/kernel.h>
#include <linux/string.h>
#include <microcam_linux.h>

#include "scl_inst.h"


/* The colour matrices the start writes (BT.601 at load); the sysfs file csc changes them for the next start. */
u16 scl_csc_now[2][9] = {
	{ 0x0b37, 0x0800, 0x0000, 0x39aa, 0x0800, 0x3d40, 0x0000, 0x0800, 0x0e2d },
	{ 0x0200, 0x1e53, 0x1fad, 0x0132, 0x0259, 0x0075, 0x1f53, 0x1ead, 0x0200 },
};
/* The filter table loaded per port, horizontal 0..5 then vertical 0..5 (ids of §3.14; all 0x01 at load). */
u8 scl_sram_ids[12] = { 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1 };

/* The low-pass level the parameter gbHvspLpfSetting asks for (1-3) fills the 1:1 low-pass table with that
 * level's five bytes in every phase; 0 keeps the table. */
void scl_lpf_init(void)
{
	u32 lv = mhal_param_scl_hvsp_lpf, i;

	if (lv < 1 || lv > 3)
		return;
	for (i = 0; i < SCL_FILTER_BYTES; i++)
		scl_filter_lpf[i] = scl_lpf_levels[5 * lv + i % 5];
}

const u8 *scl_filter_table(u8 id)
{
	switch (id) {
	case 0x01: return scl_filter_up;
	case 0x11: return scl_filter_lpf;
	case 0x00: return scl_filter_down;
	case 0x10: return scl_filter_down_strong;
	}
	return NULL;
}

/* One table into a port's filter SRAM: select, then per phase its five bytes and a write pulse. */
static void sram_load(u32 port, bool vertical, const u8 *t)
{
	u32 ph;

	riu_w16(R(HVSP(port), 0x41), 1, 0x0001);
	for (ph = 0; ph < 64; ph++, t += 5) {
		riu_w16(R(HVSP(port), 0x42), ph + (vertical ? 0x40 : 0), 0x00ff);
		riu_w16(R(HVSP(port), 0x43), t[0] | t[1] << 8, 0xffff);
		riu_w16(R(HVSP(port), 0x44), t[2] | t[3] << 8, 0xffff);
		riu_w16(R(HVSP(port), 0x45), t[4], 0x00ff);
		riu_w16(R(HVSP(port), 0x41), 0x0301, 0x0301);
	}
	riu_w16(R(HVSP(port), 0x41), 0, 0x0001);
}

/* ---- interrupt masks (the four IRQ tops and the four CMDQ-trigger groups) ---- */

static void irq_mask_all(void)
{
	u32 t, r;

	for (t = 0; t < SCL_TOPS; t++)
		for (r = 0; r < 3; r++)
			riu_w16(R(TOP, 0x40 + 0x10 * t + r), 0xffff, 0xffff);
	/* the first top's clear words clear every top's flags */
	for (r = 0; r < 3; r++)
		riu_w16(R(TOP, 0x49 + r), 0xffff, 0xffff);
	for (r = 0; r < 3; r++)
		riu_w16(R(TOP, 0x49 + r), 0, 0xffff);
	for (t = 0; t < 4; t++) {
		riu_w16(R(TOP, 0x20 + 4 * t), 0xffff, 0xffff);
		riu_w16(R(TOP, 0x23 + 4 * t), 0xffff, 0xffff);
		riu_w16(R(TOP, 0x23 + 4 * t), 0, 0xffff);
	}
}

void scl_hw_irq_init(void)
{
	irq_mask_all();
	/* the realtime pipes start in blanking; every pipe starts idle for the CMDQ (the two frame pipes behind
	 * the read DMA 1 share their flag) */
	riu_w16(R(HVSP(0), 0x59), 2, 0x0002);
	riu_w16(R(HVSP(3), 0x59), 2, 0x0002);
	riu_w16(R(HVSP(0), 0x58), 1, 0x0001);
	riu_w16(R(HVSP(3), 0x58), 1, 0x0001);
	riu_w16(R(CROP(0), 0x61), 1, 0x0001);
	riu_w16(R(WDMA(4), 0x40), 1, 0x0001);
}

void scl_hw_irq_exit(void)
{
	irq_mask_all();
}

/* ---- start and stop ---- */

/* A DMA's levels from its threshold: the request (high byte) and threshold (low byte) of 21 and of 22 at half,
 * which stay as they are while the debug flags dmareq / dmath are set; 23 and 24 always. */
static void dma_levels(u32 bank, u16 thr)
{
	u16 keep = (scl_func[F_DMAREQ] ? 0 : 0xff00) | (scl_func[F_DMATH] ? 0 : 0x00ff);

	if (keep) {
		riu_w16(R(bank, 0x21), thr << 8 | thr, keep);
		riu_w16(R(bank, 0x22), (thr / 2) << 8 | thr / 2, keep);
	}
	riu_w16(R(bank, 0x23), thr << 8 | thr, 0xffff);
	riu_w16(R(bank, 0x24), thr * 2, 0x00ff);
}

/* Every output port leaves every pipe and its routing; its crop gate as given. */
static void ports_detach(u16 crop_gate)
{
	u32 p;

	riu_w16(R(TOP, 0x02), 0, 0x3f3f);
	riu_w16(R(TOP, 0x03), 0, 0x3f3f);
	riu_w16(R(TOP, 0x07), 0x003f, 0x003f);
	for (p = 0; p < SCL_OUT_PORTS; p++)
		riu_w16(R(CROP(p), 0x02), crop_gate, 0x0001);
}

/* The start runs once per power-up: 121c:5b[0] says the scaler is set up (also by an early start). */
void scl_hw_init(void)
{
	u32 p, i;

	if (riu_r16(R(HVSP(2), 0x5b)) & 1)
		return;
	if (mc_chip_revision() == 2)
		for (p = 0; p < SCL_OUT_PORTS; p++)
			riu_w16(R(CROP(p), 0x60), 1, 0xffff);
	/* no port in a pipe, the rotate engine off its route */
	ports_detach(0);
	riu_w16(R(TOP, 0x06), 0, 0x8000);

	/* the top: the pattern generator's defaults, off */
	riu_w16(R(TOP, 0x08), 0x0080, 0x0080);
	riu_w16(R(TOP, 0x12), 0x00ff, 0xffff);
	riu_w16(R(TOP, 0x1a), 0x1010, 0xffff);
	riu_w16(R(TOP, 0x1b), 0x0008, 0x00ff);
	riu_w16(R(TOP, 0x1c), 0x0c00, 0xff0f);
	riu_w16(R(TOP, 0x30), 0, 0x0002);

	/* what the CMDQ may drive */
	riu_w16(R(TOP, 0x05), 0x0005, 0x0005);
	riu_w16(R(TOP, 0x07), 0x3f00, 0x3f00);
	riu_w16(R(TOP, 0x0a), 0, 0x0006);
	riu_w16(R(TOP, 0x0d), 0x0002, 0x0006);
	riu_w16(R(TOP, 0x10), 0x0004, 0x0006);
	riu_w16(R(TOP, 0x11), 0x0700, 0xffff);
	riu_w16(R(TOP, 0x13), 0x0004, 0x0006);
	riu_w16(R(TOP, 0x14), 0x0700, 0xffff);
	riu_w16(R(HK, 0x01), 0x8000, 0x8000);
	riu_w16(R(HK, 0x02), 0, 0xff00);
	riu_w16(R(HK, 0x03), 0x8080, 0xffff);

	/* the colour matrices: the write side's, then each read DMA's */
	for (i = 0; i < 9; i++) {
		riu_w16(R(HK, 0x04 + i), scl_csc_now[0][i], 0x3fff);
		riu_w16(R(RDMA(0), 0x55 + i), scl_csc_now[1][i], 0x1fff);
		riu_w16(R(RDMA(1), 0x55 + i), scl_csc_now[1][i], 0x1fff);
	}

	/* the DMAs' levels, the output ports' crop and scaler defaults */
	for (p = 0; p < SCL_OUT_PORTS; p++) {
		dma_levels(WDMA(p), 0x30);
		riu_w16(R(WDMA(p), 0x01), 0x000e, 0x000e);
		riu_w16(R(CROP(p), 0x10), 0x0080, 0x0080);
		riu_w16(R(HVSP(p), 0x51), 0x0008, 0x0008);
	}
	dma_levels(RDMA(0), 0x20);
	dma_levels(RDMA(1), 0x20);

	/* the filter tables, behind each port's closed crop gate */
	for (p = 0; p < SCL_OUT_PORTS; p++) {
		sram_load(p, false, scl_filter_table(scl_sram_ids[p]));
		sram_load(p, true, scl_filter_table(scl_sram_ids[6 + p]));
	}
	for (p = 0; p < SCL_OUT_PORTS; p++)
		riu_w16(R(CROP(p), 0x02), 1, 0x0001);
	riu_w16(R(WDMA(5), 0x40), 0, 0x0001);
	riu_w16(R(HVSP(2), 0x5b), 1, 0x0001);
}

void scl_hw_deinit(void)
{
	if (!(riu_r16(R(HVSP(2), 0x5b)) & 1))
		return;
	riu_w16(R(TOP, 0x06), 0, 0x8000);
	ports_detach(1);
	/* no encoder takes a port any more: every handshake off, its port fields at their idle values */
	riu_w16(R(HK, 0x10), 0x0707, 0xdf3f);
	riu_w16(R(ROT, 0x00), 0, 0x0100);
	riu_w16(R(HVSP(2), 0x5b), 0, 0x0001);
}
