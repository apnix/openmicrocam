/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * The shadow image to the hardware, one IQ block at a time [R isp-1-hal.md §10.4,
 * isp-4-iq-engine.md §10.3]. A block moves as a list of fields, then as runs of whole
 * registers. image is the shadow, second the image of banks 1312 and 1313.
 */
#include <linux/module.h>
#include "../hal/hal.h"
#include "iqreg.h"

#define F(reg, mask) { 2 * (reg), (mask) }
#define BANK(image, code) ((u8 *)((struct iq_shadow *)(image))->bank[IQ_BANK_##code].reg)
#include "apply.inc"
#undef F

static void fields(struct isp_hal *hal, u32 slot, const u8 *image, const u16 (*table)[2], u32 count)
{
	isp_hal_write_indexed_fields(hal->bank[slot], (const u16 *)image, table, count);
}
#define FIELDS(hal, slot, image, table) fields(hal, slot, image, table, ARRAY_SIZE(table))

/* count whole registers from reg on; bank is the bank's image, one 32-bit slot a register. */
static void run(struct isp_hal *hal, u32 slot, const u8 *bank, u32 reg, u32 count)
{
	const u16 *from = (const u16 *)bank + 2 * reg;
	u16 *to = hal->bank[slot] + 2 * reg;

	for (; count; count--, from += 2, to += 2)
		isp_hal_write(hal, to, 0, *from);
}

static int iq_apply_decomp(struct isp_hal *hal, u8 *image, u8 *second)
{
	FIELDS(hal, ISP_SLOT_1311, BANK(image, 11), apply_decomp);
	return 0;
}

static int iq_apply_nr3d(struct isp_hal *hal, u8 *image, u8 *second)
{
	FIELDS(hal, ISP_SLOT_1328, BANK(image, 28), apply_nr3d_1328);
	run(hal, ISP_SLOT_1328, BANK(image, 28), 0x31, 11);
	run(hal, ISP_SLOT_1328, BANK(image, 28), 0x3d, 3);
	run(hal, ISP_SLOT_1328, BANK(image, 28), 0x5a, 16);
	FIELDS(hal, ISP_SLOT_1329, BANK(image, 29), apply_nr3d_1329);
	run(hal, ISP_SLOT_1329, BANK(image, 29), 0x05, 12);
	run(hal, ISP_SLOT_1329, BANK(image, 29), 0x1a, 12);
	run(hal, ISP_SLOT_1329, BANK(image, 29), 0x26, 12);
	run(hal, ISP_SLOT_1329, BANK(image, 29), 0x32, 12);
	run(hal, ISP_SLOT_1329, BANK(image, 29), 0x3e, 12);
	run(hal, ISP_SLOT_1329, BANK(image, 29), 0x4a, 12);
	run(hal, ISP_SLOT_1329, BANK(image, 29), 0x57, 6);
	FIELDS(hal, ISP_SLOT_132A, BANK(image, 2a), apply_nr3d_132a);
	run(hal, ISP_SLOT_132A, BANK(image, 2a), 0x60, 18);
	FIELDS(hal, ISP_SLOT_132B, BANK(image, 2b), apply_nr3d_132b);
	run(hal, ISP_SLOT_132B, BANK(image, 2b), 0x48, 56);
	return 0;
}

static int iq_apply_obc(struct isp_hal *hal, u8 *image, u8 *second)
{
	FIELDS(hal, ISP_SLOT_1312, second, apply_obc);
	return 0;
}

/* The second black-level stage, after the white balance gains. */
static int iq_apply_obc_offsets(struct isp_hal *hal, u8 *image, u8 *second)
{
	FIELDS(hal, ISP_SLOT_1312, second, apply_obc_b);
	return 0;
}

static int iq_apply_obc_p1(struct isp_hal *hal, u8 *image, u8 *second)
{
	FIELDS(hal, ISP_SLOT_1313, second + sizeof(struct iq_bank), apply_obc_p1);
	return 0;
}

static int iq_apply_lsc(struct isp_hal *hal, u8 *image, u8 *second)
{
	FIELDS(hal, ISP_SLOT_1319, BANK(image, 19), apply_lsc);
	run(hal, ISP_SLOT_1319, BANK(image, 19), 0x10, 32);
	run(hal, ISP_SLOT_1319, BANK(image, 19), 0x30, 32);
	run(hal, ISP_SLOT_1319, BANK(image, 19), 0x50, 32);
	return 0;
}

static int iq_apply_alsc(struct isp_hal *hal, u8 *image, u8 *second)
{
	FIELDS(hal, ISP_SLOT_131D, BANK(image, 1d), apply_alsc);
	run(hal, ISP_SLOT_131D, BANK(image, 1d), 0x50, 13);
	run(hal, ISP_SLOT_131D, BANK(image, 1d), 0x60, 13);
	return 0;
}

static int iq_apply_hdr(struct isp_hal *hal, u8 *image, u8 *second)
{
	FIELDS(hal, ISP_SLOT_131E, BANK(image, 1e), apply_hdr);
	run(hal, ISP_SLOT_131E, BANK(image, 1e), 0x0b, 16);
	run(hal, ISP_SLOT_131E, BANK(image, 1e), 0x30, 16);
	return 0;
}

static int iq_apply_dpc(struct isp_hal *hal, u8 *image, u8 *second)
{
	FIELDS(hal, ISP_SLOT_1316, BANK(image, 16), apply_dpc);
	run(hal, ISP_SLOT_1316, BANK(image, 16), 0x53, 6);
	run(hal, ISP_SLOT_1316, BANK(image, 16), 0x59, 6);
	run(hal, ISP_SLOT_1316, BANK(image, 16), 0x5f, 6);
	return 0;
}

static int iq_apply_antict(struct isp_hal *hal, u8 *image, u8 *second)
{
	FIELDS(hal, ISP_SLOT_1317, BANK(image, 17), apply_antict);
	return 0;
}

static int iq_apply_rgbir(struct isp_hal *hal, u8 *image, u8 *second)
{
	FIELDS(hal, ISP_SLOT_1318, BANK(image, 18), apply_rgbir);
	return 0;
}

static int iq_apply_wdr_local(struct isp_hal *hal, u8 *image, u8 *second)
{
	FIELDS(hal, ISP_SLOT_1321, BANK(image, 21), apply_wdr_1321);
	FIELDS(hal, ISP_SLOT_1322, BANK(image, 22), apply_wdr_1322);
	return 0;
}

static int iq_apply_spike_nr(struct isp_hal *hal, u8 *image, u8 *second)
{
	FIELDS(hal, ISP_SLOT_1317, BANK(image, 17), apply_spike_nr);
	return 0;
}

static int iq_apply_sdc(struct isp_hal *hal, u8 *image, u8 *second)
{
	FIELDS(hal, ISP_SLOT_1316, BANK(image, 16), apply_sdc);
	return 0;
}

static int iq_apply_dm(struct isp_hal *hal, u8 *image, u8 *second)
{
	FIELDS(hal, ISP_SLOT_1325, BANK(image, 25), apply_dm);
	run(hal, ISP_SLOT_1325, BANK(image, 25), 0x07, 20);
	return 0;
}

static int iq_apply_ccm(struct isp_hal *hal, u8 *image, u8 *second)
{
	FIELDS(hal, ISP_SLOT_1338, BANK(image, 38), apply_ccm);
	return 0;
}

static int iq_apply_hsv(struct isp_hal *hal, u8 *image, u8 *second)
{
	FIELDS(hal, ISP_SLOT_1338, BANK(image, 38), apply_hsv);
	return 0;
}

static int iq_apply_gamma_rgb(struct isp_hal *hal, u8 *image, u8 *second)
{
	FIELDS(hal, ISP_SLOT_1339, BANK(image, 39), apply_gamma_rgb);
	return 0;
}

static int iq_apply_r2y(struct isp_hal *hal, u8 *image, u8 *second)
{
	FIELDS(hal, ISP_SLOT_1339, BANK(image, 39), apply_r2y);
	return 0;
}

static int iq_apply_xnr(struct isp_hal *hal, u8 *image, u8 *second)
{
	FIELDS(hal, ISP_SLOT_133D, BANK(image, 3d), apply_xnr);
	return 0;
}

static int iq_apply_yee(struct isp_hal *hal, u8 *image, u8 *second)
{
	FIELDS(hal, ISP_SLOT_133A, BANK(image, 3a), apply_yee_133a);
	run(hal, ISP_SLOT_133A, BANK(image, 3a), 0x4a, 4);
	run(hal, ISP_SLOT_133A, BANK(image, 3a), 0x50, 12);
	FIELDS(hal, ISP_SLOT_1333, BANK(image, 33), apply_yee_1333);
	run(hal, ISP_SLOT_1333, BANK(image, 33), 0x00, 5);
	run(hal, ISP_SLOT_1333, BANK(image, 33), 0x04, 5);
	run(hal, ISP_SLOT_1333, BANK(image, 33), 0x0c, 5);
	run(hal, ISP_SLOT_1333, BANK(image, 33), 0x12, 5);
	run(hal, ISP_SLOT_1333, BANK(image, 33), 0x19, 7);
	run(hal, ISP_SLOT_1333, BANK(image, 33), 0x20, 7);
	run(hal, ISP_SLOT_1333, BANK(image, 33), 0x26, 5);
	run(hal, ISP_SLOT_1333, BANK(image, 33), 0x2b, 5);
	run(hal, ISP_SLOT_1333, BANK(image, 33), 0x32, 7);
	run(hal, ISP_SLOT_1333, BANK(image, 33), 0x71, 9);
	FIELDS(hal, ISP_SLOT_1334, BANK(image, 34), apply_yee_1334);
	run(hal, ISP_SLOT_1334, BANK(image, 34), 0x01, 8);
	run(hal, ISP_SLOT_1334, BANK(image, 34), 0x17, 16);
	run(hal, ISP_SLOT_1334, BANK(image, 34), 0x27, 16);
	run(hal, ISP_SLOT_1334, BANK(image, 34), 0x3e, 16);
	FIELDS(hal, ISP_SLOT_1335, BANK(image, 35), apply_yee_1335);
	run(hal, ISP_SLOT_1335, BANK(image, 35), 0x03, 8);
	run(hal, ISP_SLOT_1335, BANK(image, 35), 0x30, 8);
	run(hal, ISP_SLOT_1335, BANK(image, 35), 0x55, 16);
	run(hal, ISP_SLOT_1335, BANK(image, 35), 0x65, 16);
	return 0;
}

static int iq_apply_siir(struct isp_hal *hal, u8 *image, u8 *second)
{
	FIELDS(hal, ISP_SLOT_133A, BANK(image, 3a), apply_siir);
	run(hal, ISP_SLOT_133A, BANK(image, 3a), 0x30, 8);
	run(hal, ISP_SLOT_133A, BANK(image, 3a), 0x38, 8);
	return 0;
}

static int iq_apply_pfc(struct isp_hal *hal, u8 *image, u8 *second)
{
	FIELDS(hal, ISP_SLOT_1327, BANK(image, 27), apply_pfc);
	return 0;
}

static int iq_apply_adjuv(struct isp_hal *hal, u8 *image, u8 *second)
{
	FIELDS(hal, ISP_SLOT_133E, BANK(image, 3e), apply_adjuv);
	return 0;
}

static int iq_apply_mxnr(struct isp_hal *hal, u8 *image, u8 *second)
{
	FIELDS(hal, ISP_SLOT_133E, BANK(image, 3e), apply_mxnr);
	return 0;
}

static int iq_apply_gamma_yuv(struct isp_hal *hal, u8 *image, u8 *second)
{
	FIELDS(hal, ISP_SLOT_133E, BANK(image, 3e), apply_gamma_yuv);
	return 0;
}

static int iq_apply_ycuvm10(struct isp_hal *hal, u8 *image, u8 *second)
{
	FIELDS(hal, ISP_SLOT_133E, BANK(image, 3e), apply_ycuvm10);
	return 0;
}

static int iq_apply_colortrans(struct isp_hal *hal, u8 *image, u8 *second)
{
	FIELDS(hal, ISP_SLOT_133E, BANK(image, 3e), apply_colortrans);
	return 0;
}

static int iq_apply_gamma_16_to_12(struct isp_hal *hal, u8 *image, u8 *second)
{
	run(hal, ISP_SLOT_1320, BANK(image, 20), 0x01, 15);
	run(hal, ISP_SLOT_1320, BANK(image, 20), 0x10, 15);
	run(hal, ISP_SLOT_1320, BANK(image, 20), 0x20, 16);
	run(hal, ISP_SLOT_1320, BANK(image, 20), 0x30, 32);
	return 0;
}

static int iq_apply_bnr(struct isp_hal *hal, u8 *image, u8 *second)
{
	FIELDS(hal, ISP_SLOT_1326, BANK(image, 26), apply_bnr);
	run(hal, ISP_SLOT_1326, BANK(image, 26), 0x20, 16);
	return 0;
}

/* Bank 1331 comes from image slots no IQ code writes (isp-4-iq-engine.md §12.3). */
static int iq_apply_gnr(struct isp_hal *hal, u8 *image, u8 *second)
{
	FIELDS(hal, ISP_SLOT_1330, BANK(image, 30), apply_gnr);
	run(hal, ISP_SLOT_1330, BANK(image, 30), 0x02, 8);
	run(hal, ISP_SLOT_1330, BANK(image, 30), 0x0a, 8);
	run(hal, ISP_SLOT_1330, BANK(image, 30), 0x18, 8);
	run(hal, ISP_SLOT_1330, BANK(image, 30), 0x20, 16);
	run(hal, ISP_SLOT_1330, BANK(image, 30), 0x30, 16);
	run(hal, ISP_SLOT_1330, BANK(image, 30), 0x40, 12);
	run(hal, ISP_SLOT_1330, BANK(image, 30), 0x50, 4);
	run(hal, ISP_SLOT_1330, BANK(image, 30), 0x58, 8);
	run(hal, ISP_SLOT_1331, BANK(image, 31), 0x00, 62);
	return 0;
}

static int iq_apply_uvm(struct isp_hal *hal, u8 *image, u8 *second)
{
	FIELDS(hal, ISP_SLOT_133D, BANK(image, 3d), apply_uvm);
	run(hal, ISP_SLOT_133D, BANK(image, 3d), 0x20, 16);
	return 0;
}

/*
 * A shadow id (isp-4-iq-engine.md §10.3) to its apply; isp is the driver context. An id
 * without an apply, the second 3DNR's among them, writes nothing.
 */
u32 DrvIsp_ApplyShadow(void *isp, int image_addr, int second_addr, u32 id)
{
	struct isp_hal *hal = ((struct isp_drv *)isp)->hal;
	u8 *image = (u8 *)(uintptr_t)image_addr, *second = (u8 *)(uintptr_t)second_addr;
	static int (*const apply[IQ_SH_COUNT])(struct isp_hal *, u8 *, u8 *) = {
		[IQ_SH_DECOMP] = iq_apply_decomp, [IQ_SH_NR3D] = iq_apply_nr3d,
		[IQ_SH_OBC_P1] = iq_apply_obc_p1,
		[IQ_SH_LSC] = iq_apply_lsc, [IQ_SH_ALSC] = iq_apply_alsc,
		[IQ_SH_HDR] = iq_apply_hdr, [IQ_SH_DPC] = iq_apply_dpc,
		[IQ_SH_ANTICT] = iq_apply_antict, [IQ_SH_RGBIR] = iq_apply_rgbir,
		[IQ_SH_WDR_LOCAL] = iq_apply_wdr_local, [IQ_SH_SPIKE_NR] = iq_apply_spike_nr,
		[IQ_SH_SDC] = iq_apply_sdc, [IQ_SH_DM] = iq_apply_dm,
		[IQ_SH_CCM] = iq_apply_ccm, [IQ_SH_HSV] = iq_apply_hsv,
		[IQ_SH_GAMMA_RGB] = iq_apply_gamma_rgb, [IQ_SH_R2Y] = iq_apply_r2y,
		[IQ_SH_XNR] = iq_apply_xnr, [IQ_SH_YEE] = iq_apply_yee,
		[IQ_SH_SIIR] = iq_apply_siir, [IQ_SH_PFC] = iq_apply_pfc,
		[IQ_SH_ADJUV] = iq_apply_adjuv, [IQ_SH_MXNR] = iq_apply_mxnr,
		[IQ_SH_GAMMA_YUV] = iq_apply_gamma_yuv, [IQ_SH_CCR] = iq_apply_ycuvm10,
		[IQ_SH_COLORTRANS] = iq_apply_colortrans,
		[IQ_SH_GAMMA_16_TO_12] = iq_apply_gamma_16_to_12, [IQ_SH_BNR] = iq_apply_bnr,
		[IQ_SH_GNR] = iq_apply_gnr, [IQ_SH_UVM] = iq_apply_uvm,
	};

	if (id == IQ_SH_OBC) {
		iq_apply_obc(hal, image, second);
		iq_apply_obc_offsets(hal, image, second);
	} else if (id < IQ_SH_COUNT && apply[id]) {
		apply[id](hal, image, second);
	}
	return 0;
}
EXPORT_SYMBOL(DrvIsp_ApplyShadow);

/* The simple-Bayer pipe applies only the blocks it keeps. */
u32 DrvIsp_ApplySimpleBayerShadow(void *isp, int image_addr, u32 second_addr, u32 id)
{
	switch (id) {
	case IQ_SH_NR3D: case IQ_SH_WDR_LOCAL: case IQ_SH_DM: case IQ_SH_CCM: case IQ_SH_HSV:
	case IQ_SH_GAMMA_RGB: case IQ_SH_YEE: case IQ_SH_BNR: case IQ_SH_GNR:
		return DrvIsp_ApplyShadow(isp, image_addr, second_addr, id);
	}
	return 0;
}
EXPORT_SYMBOL(DrvIsp_ApplySimpleBayerShadow);

u32 DrvIsp_ApplyWdrEfRatio(void)
{
	return 0;
}
EXPORT_SYMBOL(DrvIsp_ApplyWdrEfRatio);
