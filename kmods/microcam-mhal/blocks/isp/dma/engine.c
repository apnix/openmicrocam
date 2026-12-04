/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * The RDMA and WDMA engines and the raw store / fetch pipes [R isp-1-hal.md §7.1–§7.4].
 * A driver "node" names a DMA and a pipe (hal's dma_node). Engine registers are
 * given as in the specification's tables; every write goes through hal's writer.
 */
#include <linux/module.h>
#include "dma.h"

#define LOG_INFO 0x1

/* The four WDMA groups: their first engine's slot and their common block (X.78). */
static const u8 wdma_first[4] = { 37, 44, 49, 54 };
static const u8 wdma_common[4] = { ISP_SLOT_1308_78, ISP_SLOT_130B_78, ISP_SLOT_1348_78, ISP_SLOT_1349_78 };

u16 *dma_wdma(struct isp_hal *hal, u32 wdma)
{
	if (wdma < 16)
		return hal->bank[wdma_first[wdma / 4] + wdma % 4];
	if (isp_mid_log_mask() & LOG_INFO)
		printk("isp dma: no WDMA %u\n", wdma);
	return NULL;
}

u16 *dma_rdma(struct isp_hal *hal, u32 rdma)
{
	if (rdma < 2)
		return hal->bank[DMA_SLOT_RDMA0 + rdma];
	if (isp_mid_log_mask() & LOG_INFO)
		printk("isp dma: no RDMA %u\n", rdma);
	return NULL;
}

static u16 *wdma_group(struct isp_hal *hal, u32 wdma)
{
	return wdma < 16 ? hal->bank[wdma_common[wdma / 4]] : NULL;
}

/* ---- WDMA: W.00 control, W.01 pitch, W.04 / W.05 size, W.08–W.0F addresses ---- */

void wdma_enable(struct isp_hal *hal, u32 wdma, u32 on, u32 direct)
{
	u16 *w = dma_wdma(hal, wdma);

	if (!direct) {
		dma_set(w, 0x00, on, 0x1);
		return;
	}
	/* Immediate even while a CMDQ or batch target is installed. */
	*(volatile u8 *)w = (*(volatile u8 *)w & ~1) | (on != 0);
}

/* A pulse of W.00[15], with the group's reset line in 1302.09 low across it. */
void wdma_reset(struct isp_hal *hal, u32 wdma)
{
	u16 *w = dma_wdma(hal, wdma);
	u32 line = wdma < 4 ? BIT(3) : BIT(4);

	dma_set(w, 0x00, 1, 0x8000);
	dma_set(hal->bank[ISP_SLOT_1302], 0x09, 0, line);
	dma_set(w, 0x00, 0, 0x8000);
	dma_set(hal->bank[ISP_SLOT_1302], 0x09, 1, line);
}

/* Precision codes of W.00[11:8]: formats 0–7 as they are, the compressed format 10 as 6. */
static int wdma_precision(struct isp_hal *hal, u32 wdma, u32 format)
{
	if (format == 10)
		format = 6;
	else if (format > 7)
		return -1;
	dma_set(dma_wdma(hal, wdma), 0x00, format, 0xf00);
	return 0;
}

/*
 * The line pitch in 16-byte units and the pixels a width unit holds: 8-, 10-, 16- and 12-bit
 * pixels one by one, the packed formats 4–7 four at a time, the compressed format 10 eight.
 */
static int wdma_pitch(s32 width, u32 format, u32 *unit)
{
	s32 pitch;

	*unit = 1;
	switch (format) {
	case 0: pitch = (width + 15) * 8 / 128; break;
	case 1: pitch = width * 10 / 128; break;
	case 2: pitch = (width + 7) * 16 / 128; break;
	case 3: pitch = width * 12 / 128; break;
	case 4: pitch = (width + 15) / 16; *unit = 4; break;
	case 5: pitch = (width + 63) / 64 * 5; *unit = 4; break;
	case 6: pitch = (width + 7) / 8; *unit = 4; break;
	case 7: pitch = (width + 31) / 32 * 3; *unit = 4; break;
	case 10: pitch = (width + 15) / 16; *unit = 8; break;
	default: return -1;
	}
	return dma_min(pitch, 0xfff);
}

/*
 * The frame size in width units and lines, with the pixel width also kept by the group (in its
 * third engine, W.18 to W.1B), then the pitch and the precision. A format without a pitch rule
 * leaves the engine as it is.
 */
void wdma_layout(struct isp_hal *hal, u32 wdma, u32 format, s32 width, u32 height)
{
	u16 *w = dma_wdma(hal, wdma);
	u32 unit;
	int pitch = wdma_pitch(width, format, &unit);

	if (pitch < 0)
		return;
	dma_set(w, 0x04, (width - 1 + (s32)unit) / (s32)unit - 1, 0xffff);
	dma_set(w, 0x05, height - 1, 0x1fff);
	dma_set(w, 0x05, 1, 0x8000);
	if (wdma < 16)
		dma_set(dma_wdma(hal, (wdma & ~3) + 2), 0x18 + wdma % 4, width - 1, 0xffff);
	dma_set(w, 0x01, pitch, 0x1fff);
	wdma_precision(hal, wdma, format);
}

int wdma_address(struct isp_hal *hal, u32 wdma, u32 addr)
{
	return wdma_address_ex(hal, wdma, addr, 0);
}

/* Frame 0 in W.08 / W.09, frame 1 in W.0E / W.0F; bit 15 of the high half marks no buffer. */
int wdma_address_ex(struct isp_hal *hal, u32 wdma, u32 addr, u32 index)
{
	u16 *w = dma_wdma(hal, wdma);
	u32 reg;

	if ((s32)addr < 0 || index > 1)
		return -1;
	reg = index ? 0x0e : 0x08;
	dma_set_addr(w, reg, addr);
	dma_set(w, reg + 1, (addr >> 4) == 0, 0x8000);
	return 0;
}

/* W.00[7] high priority, W.0C request and high-priority thresholds, W.0D burst. */
void wdma_requests(struct isp_hal *hal, u32 wdma, u32 high, u32 threshold, u32 high_threshold, u32 burst)
{
	u16 *w = dma_wdma(hal, wdma);

	dma_set(w, 0x00, high, 0x80);
	dma_set(w, 0x0c, dma_smin(threshold, 0x7f), 0xff);
	dma_set(w, 0x0c, dma_smin(high_threshold, 0x1f), 0x3f00);
	dma_set(w, 0x0d, dma_smin(burst, 0xff), 0xff);
}

void wdma_auto(struct isp_hal *hal, u32 wdma, u32 on)
{
	dma_set(dma_wdma(hal, wdma), 0x00, on, 0x10);
}

void wdma_status_clear(struct isp_hal *hal, u32 wdma)
{
	dma_set(dma_wdma(hal, wdma), 0x16, 1, 0x8000);
}

void wdma_trigger(struct isp_hal *hal, u32 wdma)
{
	u16 *w = dma_wdma(hal, wdma);

	dma_set(w, 0x10, 1, 0x2);
	dma_set(w, 0x10, 1, 0x1);
}

void wdma_line_count(struct isp_hal *hal, u32 wdma, u32 line)
{
	dma_set(dma_wdma(hal, wdma), 0x02, dma_min(line, 0x1fff), 0x1fff);
}

void wdma_dummy(struct isp_hal *hal, u32 wdma, u32 value)
{
	dma_set(dma_wdma(hal, wdma), 0x12, dma_min(value, 0xffff), 0xffff);
}

void wdma_index_mode(struct isp_hal *hal, u32 wdma, u32 on)
{
	dma_set(dma_wdma(hal, wdma), 0x03, on != 0, 0x30);
}

/* X.79: the "4 pixels at the MSB" bit of each group member. */
void wdma_msb_pack(struct isp_hal *hal, u32 wdma, u32 on)
{
	if (wdma < 16)
		dma_set(wdma_group(hal, wdma), 0x01, on, BIT(2 + 4 * (wdma % 4)));
}

/* X.78[7:4]: frame-buffer compression of each group member. */
int wdma_fbc(struct isp_hal *hal, u32 wdma, u32 on)
{
	if (wdma >= 16)
		return -1;
	dma_set(wdma_group(hal, wdma), 0x00, on, BIT(4 + wdma % 4));
	return 0;
}

/* The raw store bit of a WDMA in 1302.10 (0–3), 1302.12 (4–7) or 1302.13 (8–15). */
void wdma_store_mode(struct isp_hal *hal, u32 wdma, bool on)
{
	u16 *top = hal->bank[ISP_SLOT_1302];
	u32 value = on;

	if (wdma < 4)
		dma_set(top, 0x10, value, BIT(4 * wdma));
	else if (wdma < 8)
		dma_set(top, 0x12, value, BIT(4 * (wdma - 4)));
	else if (wdma < 16)
		dma_set(top, 0x13, value, BIT(wdma - 8));
}

/* ---- RDMA: R.00 control, R.01 pitch, R.04–R.06 size, R.08 / R.09 and R.12 / R.13 addresses ---- */

static void rdma_enable(struct isp_hal *hal, u32 rdma, u32 on)
{
	dma_set(dma_rdma(hal, rdma), 0x00, on, 0x1);
}

void rdma_auto(struct isp_hal *hal, u32 rdma, u32 on)
{
	dma_set(dma_rdma(hal, rdma), 0x00, on, 0x10);
}

/*
 * Size and start, then pitch and precision. Width units: one pixel for formats 0–3, eight for
 * the compressed format 10.
 */
void rdma_layout(struct isp_hal *hal, u32 rdma, u32 format, s32 width, u32 height, u32 pitch, u32 start)
{
	u16 *r = dma_rdma(hal, rdma);
	s32 unit;
	u32 precision;

	if (format <= 3) {
		unit = 1;
		precision = format;
	} else if (format == 10) {
		unit = 8;
		precision = 6;
	} else {
		return;
	}
	dma_set(r, 0x04, (width - 1 + unit) / unit - 1, 0x1fff);
	dma_set(r, 0x05, height - 1, 0x1fff);
	dma_set(r, 0x06, start / unit, 0x3f);
	dma_set(r, 0x01, (pitch & 0xfffff) >> 4, 0x1fff);
	dma_set(r, 0x00, precision, 0xf00);
}

int rdma_address(struct isp_hal *hal, u32 rdma, u32 addr)
{
	return rdma_address_ex(hal, rdma, addr, 0);
}

int rdma_address_ex(struct isp_hal *hal, u32 rdma, u32 addr, u32 index)
{
	if ((s32)addr < 0 || index > 1)
		return -1;
	dma_set_addr(dma_rdma(hal, rdma), index ? 0x12 : 0x08, addr);
	return 0;
}

/*
 * The fetch bits of 1302.10: [1] is RDMA 0's, [5] RDMA 1's. Configuring RDMA 0 sets [5]
 * with its own bit; turning RDMA 0 off leaves [5] alone.
 */
static void rdma_fetch_mode(struct isp_hal *hal, u32 rdma, bool on, bool configure)
{
	u16 *top = hal->bank[ISP_SLOT_1302];

	if (rdma == 0)
		dma_set(top, 0x10, on, 0x2);
	if (rdma == 1 || (rdma == 0 && configure))
		dma_set(top, 0x10, on, 0x20);
}

static void rdma_index_mode(struct isp_hal *hal, u32 rdma, u32 on)
{
	dma_set(dma_rdma(hal, rdma), 0x19, on != 0, 0x10);
}

void rdma_ring(struct isp_hal *hal, u32 rdma, u32 on)
{
	dma_set(dma_rdma(hal, rdma), 0x00, on, 0x4);
}

void rdma_ring_lines(struct isp_hal *hal, u32 rdma, s32 lines)
{
	dma_set(dma_rdma(hal, rdma), 0x02, (u16)dma_smin(lines, 0x1fff), 0x1fff);
}

/* ---- the entries hal calls ---- */

int isp_dma_read_enable(struct isp_hal *hal, u32 rdma, u32 on)
{
	rdma_enable(hal, rdma, on);
	return 0;
}

int isp_dma_read_request_threshold(struct isp_hal *hal, u32 rdma, u32 threshold)
{
	dma_set(dma_rdma(hal, rdma), 0x0c, dma_smin(threshold, 0xff), 0xff);
	return 0;
}

int isp_dma_read_burst_length(struct isp_hal *hal, u32 rdma, u32 burst)
{
	dma_set(dma_rdma(hal, rdma), 0x0c, dma_smin(burst, 0xff), 0xff00);
	return 0;
}

int isp_dma_read_request_gap(struct isp_hal *hal, u32 rdma, u32 blank)
{
	dma_set(dma_rdma(hal, rdma), 0x0d, dma_smin(blank, 0x3f), 0x3f);
	return 0;
}

/* A pulse of R.00[15], with the RDMA reset line 1302.08[3] low across it. */
int isp_dma_read_reset(struct isp_hal *hal, u32 rdma)
{
	u16 *r = dma_rdma(hal, rdma);

	dma_set(r, 0x00, 1, 0x8000);
	dma_set(hal->bank[ISP_SLOT_1302], 0x08, 0, 0x8);
	dma_set(r, 0x00, 0, 0x8000);
	dma_set(hal->bank[ISP_SLOT_1302], 0x08, 1, 0x8);
	return 0;
}

u32 isp_dma_read_fence(struct isp_hal *hal, u32 rdma)
{
	u16 *r = dma_rdma(hal, rdma);

	return r ? r[2 * 0x03] : 0;
}

/* X.78[9:8]: decompression of RDMA 0 and 1, in the first group's common block. */
int isp_dma_fbd_enable(struct isp_hal *hal, u32 rdma, u32 on)
{
	if (rdma > 1)
		return -1;
	dma_set(hal->bank[ISP_SLOT_1308_78], 0x00, on, BIT(8 + rdma));
	return 0;
}

/* X.7F[5:4] of all four groups. */
int isp_dma_fbc_vsync_source(struct isp_hal *hal, u32 select)
{
	u32 g;

	if (select > 3)
		return -1;
	for (g = 0; g < 4; g++)
		dma_set(hal->bank[wdma_common[g]], 0x07, select, 0x30);
	return 0;
}

/* ---- the driver's entries ---- */

/* The store formats a WDMA packs at the MSB: all but 6, the 16-bit one. */
static bool wdma_packed(u32 format)
{
	return format == 4 || format == 5 || format == 7 || format == 10;
}

u32 DrvIsp_InitSwIfWdma(void *isp)
{
	struct isp_hal *hal = dma_hal(isp);
	u16 *top = hal->bank[ISP_SLOT_1302];
	u32 i;

	isp_hal_set_input_mask(hal, 0, 1);
	isp_hal_set_input_mask(hal, 1, 1);
	dma_set(top, 0x10, 1, 0x2);
	dma_set(top, 0x10, 1, 0x20);
	/* The four software-interface lines of 1302.09 low, then high; 1302.05 sets them too. */
	for (i = 0; i < 4; i++)
		dma_set(top, 0x09, 0, BIT(8 + i));
	for (i = 0; i < 4; i++)
		dma_set(top, 0x09, 1, BIT(8 + i));
	for (i = 0; i < 4; i++)
		dma_set(top, 0x05, 1, BIT(8 + i));
	dma_set(top, 0x68, 0x300, 0xffff);
	dma_set(top, 0x69, 1, 0xffff);
	dma_set(top, 0x6a, 0xff, 0xffff);
	dma_set(top, 0x6b, 0xf, 0xffff);
	/* Each WDMA: its dummy value, no compression. */
	for (i = 0; i < 16; i++) {
		wdma_dummy(hal, i, 0x8010);
		wdma_fbc(hal, i, 0);
	}
	for (i = 0; i < 8; i++) {
		dma_set(hal->bank[ISP_SLOT_1303], 0x10 + i, 4, 0x7);
		dma_set(hal->bank[ISP_SLOT_1303], 0x10 + i, 3, 0x300);
	}
	/* The three software interfaces: clocks on, then their interrupt resets pulsed; then the IP's. */
	for (i = 0; i < 3; i++)
		isp_hal_gate_interface_clock(hal, i, 1);
	for (i = 0; i < 3; i++) {
		isp_hal_reset_interface(hal, i, 1);
		isp_hal_reset_interface(hal, i, 0);
	}
	isp_hal_reset_blocks(hal, 0x10);
	return 0;
}
EXPORT_SYMBOL(DrvIsp_InitSwIfWdma);

u32 DrvIsp_DeinitSwIfWdma(void *isp)
{
	struct isp_hal *hal = dma_hal(isp);
	u32 i;

	isp_hal_reset_blocks(hal, 0x10);
	for (i = 0; i < 3; i++) {
		isp_hal_reset_interface(hal, i, 1);
		isp_hal_reset_interface(hal, i, 0);
	}
	for (i = 0; i < 3; i++)
		isp_hal_gate_interface_clock(hal, i, 0);
	return 0;
}
EXPORT_SYMBOL(DrvIsp_DeinitSwIfWdma);

/*
 * cfg: {u32 width, height, format, on; u8 auto @0x10, threshold @0x14, burst @0x15}. With
 * the store on, the format becomes its WDMA format in cfg itself, as the callers expect.
 */
u32 DrvIsp_RawStorePipeConfig(void *isp, u32 node, u32 *cfg)
{
	static const u8 store_format[4] = { 4, 5, 6, 7 };
	struct isp_hal *hal = dma_hal(isp);
	u8 *bytes = (u8 *)cfg;
	u32 wdma, pipe, pack = 0;

	dma_node(node, &wdma, &pipe);
	if (cfg[3]) {
		if (cfg[2] != 10)
			cfg[2] = cfg[2] < 4 ? store_format[cfg[2]] : 6;
		pack = wdma_packed(cfg[2]);
	}
	wdma_msb_pack(hal, wdma, pack);
	wdma_enable(hal, wdma, 0, 0);
	if (wdma == 1)
		wdma_reset(hal, wdma);
	/* The pipe's side, then the engine's. */
	isp_hal_set_input_depth(hal, wdma, cfg[2]);
	wdma_store_mode(hal, wdma, cfg[3] != 0);
	wdma_layout(hal, wdma, cfg[2], cfg[0], cfg[1]);
	wdma_requests(hal, wdma, 0, bytes[0x14], 0xf, bytes[0x15]);
	wdma_auto(hal, wdma, bytes[0x10]);
	wdma_status_clear(hal, wdma);
	wdma_enable(hal, wdma, 1, 0);
	return 0;
}
EXPORT_SYMBOL(DrvIsp_RawStorePipeConfig);

u32 DrvIsp_RawStorePipeDisable(void *isp, u32 node)
{
	struct isp_hal *hal = dma_hal(isp);
	u16 *w;
	u32 wdma, pipe;

	dma_node(node, &wdma, &pipe);
	wdma_enable(hal, wdma, 0, 0);
	w = dma_wdma(hal, wdma);
	dma_set(w, 0x0c, 0x10, 0xff);
	dma_set(w, 0x0d, 0x20, 0xff);
	wdma_store_mode(hal, wdma, false);
	return 0;
}
EXPORT_SYMBOL(DrvIsp_RawStorePipeDisable);

/*
 * cfg: {u32 width, height, pitch, start (u16), format, Bayer order, YC order, off;
 * u8 auto @0x20; u16 v-sync line @0x28, v-sync source @0x2c, trigger mode @0x30;
 * u32 data type @0x34; u8 threshold @0x38, burst @0x39 (0: keep)}.
 */
u32 DrvIsp_RawFetchPipeConfig(void *isp, u32 node, u32 *cfg)
{
	struct isp_hal *hal = dma_hal(isp);
	const u8 *bytes = (const u8 *)cfg;
	const u16 *halves = (const u16 *)cfg;
	u32 rdma, pipe;

	if (!hal)
		return -1;
	dma_node(node, &rdma, &pipe);
	rdma_enable(hal, rdma, 0);
	/* The pipe's side: its fetch bit and the data it takes (three fields of 1302.14). */
	rdma_fetch_mode(hal, rdma, cfg[7] != 0, true);
	isp_hal_set_bayer_order(hal, pipe, cfg[5]);
	isp_hal_set_input_type(hal, pipe, cfg[13]);
	if (cfg[13] == 0)
		isp_hal_set_yuv_order(hal, pipe, cfg[6]);
	/*
	 * The engine's side: layout, how it starts (R.00[4], R.00[1], the auto-trigger mode and
	 * the line of the same-numbered WDMA that starts it), its requests.
	 */
	rdma_layout(hal, rdma, cfg[4], cfg[0], cfg[1], cfg[2], halves[6]);
	rdma_auto(hal, rdma, bytes[0x20]);
	dma_set(dma_rdma(hal, rdma), 0x00, halves[0x16] != 0, 0x2);
	if (cfg[8])
		isp_dma_read_trigger_source(hal, rdma, halves[0x18]);
	dma_set(dma_wdma(hal, rdma), 0x0a, halves[0x14], 0xffff);
	if (bytes[0x38])
		isp_dma_read_request_threshold(hal, rdma, bytes[0x38]);
	if (bytes[0x39])
		isp_dma_read_burst_length(hal, rdma, bytes[0x39]);
	isp_hal_gate_interface_clock(hal, rdma, 1);
	rdma_enable(hal, rdma, 1);
	return 0;
}
EXPORT_SYMBOL(DrvIsp_RawFetchPipeConfig);

u32 DrvIsp_RawFetchPipeDisable(void *isp, u32 node)
{
	struct isp_hal *hal = dma_hal(isp);
	u32 rdma, pipe;

	dma_node(node, &rdma, &pipe);
	rdma_enable(hal, rdma, 0);
	rdma_fetch_mode(hal, rdma, false, false);
	return 0;
}
EXPORT_SYMBOL(DrvIsp_RawFetchPipeDisable);

/* The auto-trigger mode of RDMA 0 / 1 in 1302.11[3:0] / [7:4]. */
int isp_dma_read_trigger_source(struct isp_hal *hal, u32 rdma, u32 mode)
{
	if (rdma > 1) {
		if (isp_mid_log_mask() & LOG_INFO)
			printk("isp dma: no auto trigger for RDMA %u\n", rdma);
		return -1;
	}
	dma_set(hal->bank[ISP_SLOT_1302], 0x11, dma_min(mode, 0xf), rdma ? 0xf0 : 0xf);
	return 0;
}

#define NODE_ENTRY(name, body)						\
void name(void *isp, u32 node, u32 value)				\
{									\
	struct isp_hal *hal = dma_hal(isp);				\
	u32 dma, pipe;							\
									\
	dma_node(node, &dma, &pipe);				\
	body;								\
}									\
EXPORT_SYMBOL(name)

NODE_ENTRY(DrvIsp_RdmaMiuSel, dma_set(dma_rdma(hal, dma), 0x00, dma_min(value, 3), 0x3000));
NODE_ENTRY(DrvIsp_RdmaSetFrameIndexMode, rdma_index_mode(hal, dma, value));
NODE_ENTRY(DrvIsp_WdmaMiuSel, dma_set(dma_wdma(hal, dma), 0x00, dma_min(value, 3), 0x3000));
NODE_ENTRY(DrvIsp_WdmaSetFrameIndexMode, wdma_index_mode(hal, dma, value));
NODE_ENTRY(DrvIsp_DMA_RingBufferEnable, rdma_ring(hal, dma & 1, value));
NODE_ENTRY(DrvIsp_DMA_RingBufferSetSize, rdma_ring_lines(hal, dma, value));
NODE_ENTRY(DrvIsp_DMA_FbcEnable, wdma_fbc(hal, dma, value));
NODE_ENTRY(DrvIsp_DMA_FbdEnable, isp_dma_fbd_enable(hal, dma, value));
NODE_ENTRY(DrvIsp_DMA_FbdFrameWidth,
	   dma_set(dma_rdma(hal, dma), 0x1a, (u16)dma_smin(value - 1, 0xfff), 0x1fff));

/* R.00[6]: double buffering, written as its negation into both RDMAs. */
void DrvIsp_DMA_DoubleBuffEnable(void *isp, u32 node, int on)
{
	struct isp_hal *hal = dma_hal(isp);

	dma_set(hal->bank[DMA_SLOT_RDMA0], 0x00, on == 0, 0x40);
	dma_set(hal->bank[DMA_SLOT_RDMA1], 0x00, on == 0, 0x40);
}
EXPORT_SYMBOL(DrvIsp_DMA_DoubleBuffEnable);

u32 DrvIsp_RawStorePipeUpdateAddr(void *isp, u32 node, u32 addr)
{
	u32 wdma, pipe;

	dma_node(node, &wdma, &pipe);
	wdma_address(dma_hal(isp), wdma, addr);
	return 0;
}
EXPORT_SYMBOL(DrvIsp_RawStorePipeUpdateAddr);

u32 DrvIsp_RawFetchPipeUpdateAddr(void *isp, u32 node, u32 addr)
{
	u32 rdma, pipe;

	dma_node(node, &rdma, &pipe);
	rdma_address(dma_hal(isp), rdma, addr);
	return 0;
}
EXPORT_SYMBOL(DrvIsp_RawFetchPipeUpdateAddr);

u32 DrvIsp_RawStorePipeTrigger(void *isp, u32 node, u32 unused)
{
	u32 wdma, pipe;

	dma_node(node, &wdma, &pipe);
	wdma_trigger(dma_hal(isp), wdma);
	return 0;
}
EXPORT_SYMBOL(DrvIsp_RawStorePipeTrigger);

u32 DrvIsp_RawFetchPipeTrigger(void *isp, u32 node)
{
	u32 rdma, pipe;

	dma_node(node, &rdma, &pipe);
	dma_set(dma_rdma(dma_hal(isp), rdma), 0x10, 1, 0x1);
	return 0;
}
EXPORT_SYMBOL(DrvIsp_RawFetchPipeTrigger);

void DrvIsp_RdmaUpdateBaseAddrEx(void *isp, u32 node, u32 addr, u32 index)
{
	u32 rdma, pipe;

	dma_node(node, &rdma, &pipe);
	rdma_address_ex(dma_hal(isp), rdma, addr, index);
}
EXPORT_SYMBOL(DrvIsp_RdmaUpdateBaseAddrEx);

void DrvIsp_WdmaUpdateBaseAddrEx(void *isp, u32 node, u32 addr, u32 index)
{
	u32 wdma, pipe;

	dma_node(node, &wdma, &pipe);
	wdma_address_ex(dma_hal(isp), wdma, addr, index);
}
EXPORT_SYMBOL(DrvIsp_WdmaUpdateBaseAddrEx);

/* The fence id in R.03 of the RDMA the caller's id selects. */
int DrvIsp_SetRdmaFenceID(void *isp, u32 rdma, u16 value)
{
	dma_set(dma_rdma(dma_hal(isp), rdma), 0x03, value, 0xffff);
	return 0;
}
EXPORT_SYMBOL(DrvIsp_SetRdmaFenceID);

u16 DrvIsp_GetRdmaFenceID(void *isp, u32 rdma)
{
	return isp_dma_read_fence(dma_hal(isp), rdma);
}
EXPORT_SYMBOL(DrvIsp_GetRdmaFenceID);

/*
 * HDR capture: compression for format 10 (or for a 10/12-bit format when compress is set),
 * the layout, then one address with the ring off, or both ping-pong addresses.
 */
int DrvIsp_RawStorePitchAddrConfig(void *isp, u32 node, u32 on, u32 width, u32 height,
				   u32 format, u32 addr, u32 compress, u32 ping_pong)
{
	static const u8 store_format[11] = { 4, 5, 6, 7, 6, 6, 6, 6, 6, 6, 10 };
	struct isp_hal *hal = dma_hal(isp);
	u32 wdma, pipe, pack = 0;

	dma_node(node, &wdma, &pipe);
	if (compress && (format == 1 || format == 3))
		format = 10;
	wdma_fbc(hal, wdma, format == 10);
	if (on) {
		format = format < 11 ? store_format[format] : 6;
		pack = wdma_packed(format);
	}
	wdma_msb_pack(hal, wdma, pack);
	wdma_layout(hal, wdma, format, width, height);
	isp_hal_set_input_depth(hal, wdma, format);
	wdma_index_mode(hal, wdma, ping_pong);
	wdma_address(hal, wdma, addr);
	if (ping_pong) {
		wdma_address_ex(hal, wdma, addr, 1);
	} else {
		/* The ring bit of the RDMA with the WDMA's parity. */
		rdma_ring(hal, wdma & 1, 0);
	}
	return 0;
}
EXPORT_SYMBOL(DrvIsp_RawStorePitchAddrConfig);

/* HDR fetch: decompression, layout, both ping-pong addresses, ring of h or h / 8 lines. */
int DrvIsp_RawFetchPitchAddrConfig(void *isp, u32 node, u32 width, u32 height, u32 format,
				   u32 addr, u32 compress, u32 eighth, u32 pitch, u16 start)
{
	struct isp_hal *hal = dma_hal(isp);
	u32 rdma, pipe;

	if (!hal)
		return -1;
	dma_node(node, &rdma, &pipe);
	if (compress && (format == 1 || format == 3))
		format = 10;
	isp_dma_fbd_enable(hal, rdma, format == 10);
	rdma_layout(hal, rdma, format, width, height, pitch, start);
	rdma_index_mode(hal, rdma, 1);
	rdma_address_ex(hal, rdma, addr, 0);
	rdma_address_ex(hal, rdma, addr, 1);
	rdma_ring_lines(hal, rdma, (eighth ? (height + 7) >> 3 : height) - 1);
	return 0;
}
EXPORT_SYMBOL(DrvIsp_RawFetchPitchAddrConfig);

/* 1308.7E: which FIFO each of the eight WDMA slots uses; mode 1 is the HDR pipe's order. */
void DrvIsp_DMA_WdmaFifoConfig(void *isp, u32 mode)
{
	static const u8 order[2][8] = { { 0, 1, 2, 3, 0, 0, 0, 0 }, { 0, 2, 1, 3, 0, 1, 0, 3 } };
	u16 *x = dma_hal(isp)->bank[ISP_SLOT_1308_78];
	u32 i;

	mode = mode != 0;
	for (i = 0; i < 8; i++)
		dma_set(x, 0x06, order[mode][i], 3 << (2 * i));
}
EXPORT_SYMBOL(DrvIsp_DMA_WdmaFifoConfig);

void DrvIsp_DMA_FbcVsyncSelection(void *isp, u32 select)
{
	isp_dma_fbc_vsync_source(dma_hal(isp), select);
}
EXPORT_SYMBOL(DrvIsp_DMA_FbcVsyncSelection);

/* Compression stays empty on this chip. */
void DrvIsp_DMA_CompressEnable(void *isp, u32 on)
{
}
EXPORT_SYMBOL(DrvIsp_DMA_CompressEnable);

/* FBC goes off in the first group unless the format is 10. */
u32 DrvIsp_DMA_FbcInit(void *isp, int format)
{
	u32 i;

	if (format != 10)
		for (i = 0; i < 4; i++)
			wdma_fbc(dma_hal(isp), i, 0);
	return 0;
}
EXPORT_SYMBOL(DrvIsp_DMA_FbcInit);
