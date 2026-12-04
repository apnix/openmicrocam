// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Register programming and device topology tables for the AUDIO ("bach")
 * block on the YIZHAN 4K microscope camera (SigmaStar SSC8836 / Mercury6).
 *
 * Covers RIU banks 0x1502 (codec/DMA/DPGA), 0x1503 (I2S/TDM/routing/IRQ),
 * 0x1504 (DMIC), 0x1034 (ATOP analog front-end), and 0x103C (padmux).
 *
 * Specification: docs/firmware/components/audio.md §5.2, §5.4, §5.8-§5.14.
 */
#include <linux/delay.h>
#include <linux/kernel.h>

#include "audio_priv.h"

/* ---- Static device topology tables (9 AI, 6 AO; audio.md §5.4) ---- */

const struct aud_ai_desc aud_ai_devs[AUD_AI_DEV_COUNT] = {
	[0] = { /* ADC0/1 */
		.eng = AUD_ENG_WR1, .atop = AUD_ATOP_MICIN, .adc_in = AUD_IN_MIC01,
		.src_ref = 1,
		.n_route = 2,
		.route = { { AUD_RT_WR1_ADC, 1 }, { AUD_RT_WR1_MCH, 1 } },
		.n_gain = 2, .gain = { AUD_GAIN_ADC0, AUD_GAIN_ADC1 },
		.mch_cnt = 2,
		.mch = {
			{ 1, 4, AUD_CLKREF_ADC, { AUD_SLOT_AMIC01, AUD_SLOT_SRC, AUD_SLOT_NULL, AUD_SLOT_NULL } },
			{ 2, 4, AUD_CLKREF_ADC, { AUD_SLOT_AMIC01, AUD_SLOT_SRC, AUD_SLOT_NULL, AUD_SLOT_NULL } },
		},
	},
	[1] = { /* DMIC on WRITER1 */
		.eng = AUD_ENG_WR1, .atop = AUD_ATOP_NONE, .adc_in = AUD_IN_NONE,
		.dmic = 1, .src_ref = 1,
		.n_route = 1, .route = { { AUD_RT_WR1_MCH, 1 } },
		.mch_cnt = 3,
		.mch = {
			{ 1, 4, AUD_CLKREF_DMIC, { AUD_SLOT_DMIC01, AUD_SLOT_SRC, AUD_SLOT_NULL, AUD_SLOT_NULL } },
			{ 2, 4, AUD_CLKREF_DMIC, { AUD_SLOT_DMIC01, AUD_SLOT_SRC, AUD_SLOT_NULL, AUD_SLOT_NULL } },
			{ 4, 8, AUD_CLKREF_DMIC, { AUD_SLOT_NULL, AUD_SLOT_SRC, AUD_SLOT_DMIC01, AUD_SLOT_DMIC23 } },
		},
	},
	[2] = { /* I2S RX on WRITER1 */
		.eng = AUD_ENG_WR1, .atop = AUD_ATOP_NONE, .adc_in = AUD_IN_NONE,
		.i2s = 1,
		.n_i2s_route = 2,
		.i2s_route = { { AUD_RT_I2S_RX_TDM, 1 }, { AUD_RT_WR1_MCH, 1 } },
		.mch_cnt = 3,
		.mch = {
			{ 2, 2, AUD_CLKREF_I2S_RX, { AUD_SLOT_I2S01, AUD_SLOT_NULL, AUD_SLOT_NULL, AUD_SLOT_NULL } },
			{ 4, 4, AUD_CLKREF_I2S_RX, { AUD_SLOT_I2S01, AUD_SLOT_I2S23, AUD_SLOT_NULL, AUD_SLOT_NULL } },
			{ 8, 8, AUD_CLKREF_I2S_RX, { AUD_SLOT_I2S01, AUD_SLOT_I2S23, AUD_SLOT_I2S45, AUD_SLOT_I2S67 } },
		},
	},
	[3] = { /* LineIn */
		.eng = AUD_ENG_WR1, .atop = AUD_ATOP_LINEIN, .adc_in = AUD_IN_LINE,
		.src_ref = 1,
		.n_route = 2,
		.route = { { AUD_RT_WR1_ADC, 1 }, { AUD_RT_WR1_MCH, 1 } },
		.n_gain = 2, .gain = { AUD_GAIN_ADC0, AUD_GAIN_ADC1 },
		.mch_cnt = 2,
		.mch = {
			{ 1, 4, AUD_CLKREF_ADC, { AUD_SLOT_AMIC01, AUD_SLOT_SRC, AUD_SLOT_NULL, AUD_SLOT_NULL } },
			{ 2, 4, AUD_CLKREF_ADC, { AUD_SLOT_AMIC01, AUD_SLOT_SRC, AUD_SLOT_NULL, AUD_SLOT_NULL } },
		},
	},
	[4] = { /* ADC2/3 on WRITER2 */
		.eng = AUD_ENG_WR2, .atop = AUD_ATOP_MICIN, .adc_in = AUD_IN_MIC23,
		.src_ref = 1,
		.n_route = 1, .route = { { AUD_RT_WR2_MCH, 1 } },
		.n_gain = 1, .gain = { AUD_GAIN_ADC23 },
		.mch_cnt = 2,
		.mch = {
			{ 1, 4, AUD_CLKREF_ADC, { AUD_SLOT_AMIC23, AUD_SLOT_SRC, AUD_SLOT_NULL, AUD_SLOT_NULL } },
			{ 2, 4, AUD_CLKREF_ADC, { AUD_SLOT_AMIC23, AUD_SLOT_SRC, AUD_SLOT_NULL, AUD_SLOT_NULL } },
		},
	},
	[5] = { /* ADC0-3 on WRITER2 */
		.eng = AUD_ENG_WR2, .atop = AUD_ATOP_MICIN, .adc_in = AUD_IN_MIC0123,
		.src_ref = 1,
		.n_route = 2,
		.route = { { AUD_RT_WR1_ADC, 1 }, { AUD_RT_WR2_MCH, 1 } },
		.n_gain = 3, .gain = { AUD_GAIN_ADC0, AUD_GAIN_ADC1, AUD_GAIN_ADC23 },
		.mch_cnt = 1,
		.mch = {
			{ 4, 8, AUD_CLKREF_ADC, { AUD_SLOT_AMIC01, AUD_SLOT_AMIC23, AUD_SLOT_SRC, AUD_SLOT_NULL } },
		},
	},
	[6] = { /* DMIC on WRITER2 */
		.eng = AUD_ENG_WR2, .atop = AUD_ATOP_NONE, .adc_in = AUD_IN_NONE,
		.dmic = 1, .src_ref = 1,
		.n_route = 1, .route = { { AUD_RT_WR2_MCH, 1 } },
		.mch_cnt = 3,
		.mch = {
			{ 1, 4, AUD_CLKREF_DMIC, { AUD_SLOT_DMIC01, AUD_SLOT_SRC, AUD_SLOT_NULL, AUD_SLOT_NULL } },
			{ 2, 4, AUD_CLKREF_DMIC, { AUD_SLOT_DMIC01, AUD_SLOT_SRC, AUD_SLOT_NULL, AUD_SLOT_NULL } },
			{ 4, 8, AUD_CLKREF_DMIC, { AUD_SLOT_NULL, AUD_SLOT_SRC, AUD_SLOT_DMIC01, AUD_SLOT_DMIC23 } },
		},
	},
	[7] = { /* I2S RX on WRITER2 */
		.eng = AUD_ENG_WR2, .atop = AUD_ATOP_NONE, .adc_in = AUD_IN_NONE,
		.i2s = 1,
		.n_i2s_route = 2,
		.i2s_route = { { AUD_RT_I2S_RX_TDM, 1 }, { AUD_RT_WR2_MCH, 1 } },
		.mch_cnt = 3,
		.mch = {
			{ 2, 2, AUD_CLKREF_I2S_RX, { AUD_SLOT_I2S01, AUD_SLOT_NULL, AUD_SLOT_NULL, AUD_SLOT_NULL } },
			{ 4, 4, AUD_CLKREF_I2S_RX, { AUD_SLOT_I2S01, AUD_SLOT_I2S23, AUD_SLOT_NULL, AUD_SLOT_NULL } },
			{ 8, 8, AUD_CLKREF_I2S_RX, { AUD_SLOT_I2S01, AUD_SLOT_I2S23, AUD_SLOT_I2S45, AUD_SLOT_I2S67 } },
		},
	},
	[8] = { /* 4 Amic + 4 Dmic on WRITER2 */
		.eng = AUD_ENG_WR2, .atop = AUD_ATOP_MICIN, .adc_in = AUD_IN_MIC0123,
		.dmic = 1,
		.n_route = 2,
		.route = { { AUD_RT_WR1_ADC, 1 }, { AUD_RT_WR2_MCH, 1 } },
		.n_gain = 3, .gain = { AUD_GAIN_ADC0, AUD_GAIN_ADC1, AUD_GAIN_ADC23 },
		.mch_cnt = 1,
		.mch = {
			{ 8, 8, AUD_CLKREF_ADC, { AUD_SLOT_AMIC01, AUD_SLOT_AMIC23, AUD_SLOT_DMIC01, AUD_SLOT_DMIC23 } },
		},
	},
};

const struct aud_ao_desc aud_ao_devs[AUD_AO_DEV_COUNT] = {
	[0] = { /* Line out */
		.eng = AUD_ENG_RD1, .atop = AUD_ATOP_DAC,
		.n_route = 4,
		.route = {
			{ AUD_RT_MIX1, 1 }, { AUD_RT_RD1_OUT, 0 },
			{ AUD_RT_DAC_L, 0 }, { AUD_RT_DAC_R, 0 },
		},
		.n_gain = 1, .gain = { AUD_GAIN_MIX1 },
	},
	[1] = { /* I2S TX */
		.eng = AUD_ENG_RD2, .atop = AUD_ATOP_NONE, .i2s = 1,
		.n_i2s_route = 3,
		.i2s_route = {
			{ AUD_RT_I2S_PINS, 2 }, { AUD_RT_I2S_RX_TDM, 1 },
			{ AUD_RT_RD2_OUT, 1 },
		},
		.n_gain = 1, .gain = { AUD_GAIN_I2S_TX },
	},
	[2] = { /* DAC0 mono */
		.eng = AUD_ENG_RD1, .atop = AUD_ATOP_DAC,
		.n_route = 6,
		.route = {
			{ AUD_RT_MIX1, 1 }, { AUD_RT_MIX2, 1 },
			{ AUD_RT_RD1_OUT, 0 }, { AUD_RT_RD2_OUT, 0 },
			{ AUD_RT_DAC_L, 0 }, { AUD_RT_DAC_R, 5 },
		},
		.n_gain = 2, .gain = { AUD_GAIN_MIX1, AUD_GAIN_MIX2 },
	},
	[3] = { /* DAC1 mono */
		.eng = AUD_ENG_RD2, .atop = AUD_ATOP_DAC,
		.n_route = 6,
		.route = {
			{ AUD_RT_MIX1, 1 }, { AUD_RT_MIX2, 1 },
			{ AUD_RT_RD1_OUT, 0 }, { AUD_RT_RD2_OUT, 0 },
			{ AUD_RT_DAC_L, 0 }, { AUD_RT_DAC_R, 5 },
		},
		.n_gain = 2, .gain = { AUD_GAIN_MIX1, AUD_GAIN_MIX2 },
	},
	[4] = { /* HDMI (READER1 + DAC) */
		.eng = AUD_ENG_RD1, .atop = AUD_ATOP_DAC, .hdmi = 1,
		.n_route = 4,
		.route = {
			{ AUD_RT_MIX1, 1 }, { AUD_RT_RD1_OUT, 0 },
			{ AUD_RT_DAC_L, 0 }, { AUD_RT_DAC_R, 0 },
		},
		.n_gain = 1, .gain = { AUD_GAIN_MIX1 },
	},
	[5] = { /* HDMI + Line out (READER2) */
		.eng = AUD_ENG_RD2, .atop = AUD_ATOP_NONE, .hdmi = 1,
		.n_route = 2,
		.route = { { AUD_RT_MIX2, 1 }, { AUD_RT_RD2_OUT, 0 } },
		.n_gain = 1, .gain = { AUD_GAIN_MIX2 },
	},
};

/* ---- Init register sequences (audio.md §5.8) ---- */

struct aud_reg_byte {
	u16 bank;
	u8 reg;
	u8 val;
};

static const struct aud_reg_byte init_atop_seq[] = {
	{ AUD_BANK_ATOP, 0x00, 0x14 }, { AUD_BANK_ATOP, 0x01, 0x0A },
	{ AUD_BANK_ATOP, 0x02, 0x30 }, { AUD_BANK_ATOP, 0x03, 0x00 },
	{ AUD_BANK_ATOP, 0x04, 0x80 }, { AUD_BANK_ATOP, 0x05, 0x00 },
	{ AUD_BANK_ATOP, 0x06, 0x00 }, { AUD_BANK_ATOP, 0x07, 0x00 },
	{ AUD_BANK_ATOP, 0x08, 0x00 }, { AUD_BANK_ATOP, 0x09, 0x00 },
	{ AUD_BANK_ATOP, 0x0A, 0x77 }, { AUD_BANK_ATOP, 0x0B, 0x00 },
	{ AUD_BANK_ATOP, 0x0C, 0x00 }, { AUD_BANK_ATOP, 0x0D, 0x00 },
	{ AUD_BANK_ATOP, 0x0E, 0x00 }, { AUD_BANK_ATOP, 0x0F, 0x00 },
	{ AUD_BANK_ATOP, 0x10, 0x00 }, { AUD_BANK_ATOP, 0x11, 0x30 },
	{ AUD_BANK_ATOP, 0x24, 0x00 }, { AUD_BANK_ATOP, 0x25, 0x00 },
	{ AUD_BANK_ATOP, 0x12, 0x04 }, { AUD_BANK_ATOP, 0x13, 0x02 },
	{ AUD_BANK_ATOP, 0x14, 0x10 }, { AUD_BANK_ATOP, 0x15, 0x00 },
	{ AUD_BANK_ATOP, 0x16, 0x00 }, { AUD_BANK_ATOP, 0x17, 0x00 },
	{ AUD_BANK_ATOP, 0x18, 0x77 }, { AUD_BANK_ATOP, 0x19, 0x00 },
	{ AUD_BANK_ATOP, 0x1A, 0x00 }, { AUD_BANK_ATOP, 0x1B, 0x30 },
};

static const struct aud_reg_byte init_core_seq[] = {
	/* Soft reset pulse */
	{ AUD_BANK_CORE, 0x00, 0x00 }, { AUD_BANK_CORE, 0x01, 0x40 },
	/* Codec core clocks, sample rates, mixers */
	{ AUD_BANK_CORE, 0x00, 0xFF }, { AUD_BANK_CORE, 0x01, 0x89 },
	{ AUD_BANK_CORE, 0x02, 0x88 }, { AUD_BANK_CORE, 0x03, 0xFF },
	{ AUD_BANK_CORE, 0x04, 0x03 }, { AUD_BANK_CORE, 0x05, 0x00 },
	{ AUD_BANK_CORE, 0x06, 0xB4 }, { AUD_BANK_CORE, 0x07, 0x19 },
	{ AUD_BANK_CORE, 0x08, 0x00 }, { AUD_BANK_CORE, 0x09, 0xF0 },
	{ AUD_BANK_CORE, 0x0A, 0x00 }, { AUD_BANK_CORE, 0x0B, 0x80 },
	{ AUD_BANK_CORE, 0x0C, 0x9A }, { AUD_BANK_CORE, 0x0D, 0xC0 },
	{ AUD_BANK_CORE, 0x0E, 0x5A }, { AUD_BANK_CORE, 0x0F, 0x55 },
	{ AUD_BANK_CORE, 0x12, 0x09 }, { AUD_BANK_CORE, 0x13, 0x02 },
	{ AUD_BANK_CORE, 0x14, 0x00 }, { AUD_BANK_CORE, 0x15, 0x00 },
	{ AUD_BANK_CORE, 0x16, 0x7D }, { AUD_BANK_CORE, 0x17, 0x00 },
	/* Sub-block reset pulse */
	{ AUD_BANK_CORE, 0x3A, 0x1D }, { AUD_BANK_CORE, 0x3B, 0x02 },
	{ AUD_BANK_CORE, 0x3A, 0x00 }, { AUD_BANK_CORE, 0x3B, 0x00 },
	/* Routing and DPGA base bytes */
	{ AUD_BANK_I2S,  0x1C, 0x03 }, { AUD_BANK_I2S,  0x1D, 0x00 },
	{ AUD_BANK_I2S,  0x2C, 0x03 }, { AUD_BANK_I2S,  0x2D, 0xC0 },
	{ AUD_BANK_CORE, 0x26, 0x00 }, { AUD_BANK_CORE, 0x27, 0xD4 },
	{ AUD_BANK_CORE, 0x48, 0x07 }, { AUD_BANK_CORE, 0x49, 0x00 },
	{ AUD_BANK_CORE, 0x50, 0x07 },
	{ AUD_BANK_I2S,  0x78, 0x1C }, { AUD_BANK_I2S,  0x79, 0x11 },
	{ AUD_BANK_CORE, 0xC8, 0xFD }, { AUD_BANK_CORE, 0xC9, 0x09 },
	{ AUD_BANK_CORE, 0xCC, 0x00 }, { AUD_BANK_CORE, 0xCD, 0xF0 },
	/* DMIC reset pulse and defaults */
	{ AUD_BANK_DMIC, 0x0C, 0x00 }, { AUD_BANK_DMIC, 0x0D, 0x80 },
	{ AUD_BANK_DMIC, 0x0C, 0x00 }, { AUD_BANK_DMIC, 0x0D, 0x00 },
	{ AUD_BANK_DMIC, 0x02, 0x21 }, { AUD_BANK_DMIC, 0x03, 0x00 },
	{ AUD_BANK_DMIC, 0x06, 0x00 }, { AUD_BANK_DMIC, 0x07, 0x00 },
	{ AUD_BANK_DMIC, 0x08, 0x0A }, { AUD_BANK_DMIC, 0x09, 0x00 },
	{ AUD_BANK_DMIC, 0x0C, 0x1F }, { AUD_BANK_DMIC, 0x0D, 0x01 },
	{ AUD_BANK_DMIC, 0x20, 0x00 }, { AUD_BANK_DMIC, 0x21, 0x00 },
	{ AUD_BANK_DMIC, 0x22, 0x01 }, { AUD_BANK_DMIC, 0x23, 0x00 },
	{ AUD_BANK_DMIC, 0x24, 0x00 }, { AUD_BANK_DMIC, 0x25, 0x80 },
	{ AUD_BANK_DMIC, 0x26, 0x01 }, { AUD_BANK_DMIC, 0x27, 0x00 },
	{ AUD_BANK_DMIC, 0x28, 0x00 }, { AUD_BANK_DMIC, 0x29, 0x80 },
	{ AUD_BANK_DMIC, 0x40, 0x01 }, { AUD_BANK_DMIC, 0x41, 0x00 },
	{ AUD_BANK_I2S,  0x9E, 0x00 }, { AUD_BANK_I2S,  0x9F, 0x00 },
};

/* ---- Analog front-end (ATOP, bank 0x1034; audio.md §5.9) ---- */

static void atop_set_adc_power(const struct aud_ctx *c, bool enable)
{
	u16 mode = (u16)(c->adc23_mode & 3U);

	if (enable) {
		aud_wr16_mask(AUD_BANK_ATOP, 0x06, 0x002DU, 0x0000U);
		aud_wr16_mask(AUD_BANK_ATOP, 0x16, 0x002DU, 0x0000U);
	} else {
		aud_wr16_mask(AUD_BANK_ATOP, 0x06, 0x002DU, 0x0025U);
		if (c->atop_micin || c->atop_linein)
			aud_wr16_mask(AUD_BANK_ATOP, 0x16, 0x002DU, 0x0025U);
	}
	aud_wr16_mask(AUD_BANK_ATOP, 0x04, 0xC000U, (u16)(mode << 14));
	aud_wr16_mask(AUD_BANK_ATOP, 0x04, 0x0C00U, (u16)(mode << 10));
}

static void atop_set_dac_ramp(u16 step3)
{
	u16 shifted = (u16)((step3 & 7U) << 13);

	aud_wr16_mask(AUD_BANK_I2S, 0x7A, 0xE000U, shifted);
	aud_wr16_mask(AUD_BANK_I2S, 0x7C, 0xE000U, shifted);
}

static void atop_switch_path(struct aud_ctx *c, enum aud_atop_path path,
			     bool enable)
{
	switch (path) {
	case AUD_ATOP_LINEIN:
		atop_set_adc_power(c, enable);
		if (enable)
			msleep(50);
		c->atop_linein = enable;
		break;
	case AUD_ATOP_MICIN:
		atop_set_adc_power(c, enable);
		if (enable) {
			aud_wr16_mask(AUD_BANK_ATOP, 0x06, 0x0180U, 0x0000U);
			aud_wr16_mask(AUD_BANK_ATOP, 0x16, 0x0180U, 0x0000U);
			msleep(50);
		} else {
			aud_wr16_mask(AUD_BANK_ATOP, 0x06, 0x0180U, 0x0180U);
			if (c->atop_micin)
				aud_wr16_mask(AUD_BANK_ATOP, 0x16, 0x0180U, 0x0180U);
		}
		c->atop_micin = enable;
		break;
	case AUD_ATOP_DAC:
		if (enable) {
			atop_set_dac_ramp(7);
			aud_wr16_mask(AUD_BANK_ATOP, 0x06, 0x0652U, 0x0000U);
			atop_set_dac_ramp(5);
			msleep(150);
			atop_set_dac_ramp(0);
			c->atop_dac = true;
			aud_drv_amp_enable(c, true, 0);
			aud_drv_amp_enable(c, true, 1);
		} else {
			aud_drv_amp_enable(c, false, 0);
			aud_drv_amp_enable(c, false, 1);
			atop_set_dac_ramp(4);
			atop_set_dac_ramp(6);
			msleep(150);
			aud_wr16_mask(AUD_BANK_ATOP, 0x06, 0x0652U, 0x0652U);
			c->atop_dac = false;
		}
		break;
	default:
		break;
	}
}

bool aud_hw_atop_conflicts(const struct aud_ctx *c, enum aud_atop_path path)
{
	return (path == AUD_ATOP_LINEIN && c->atop_micin) ||
	       (path == AUD_ATOP_MICIN && c->atop_linein);
}

void aud_hw_atop_open(struct aud_ctx *c, enum aud_atop_path path)
{
	if (!c->atop_linein && !c->atop_micin && !c->atop_dac)
		aud_wr16_mask(AUD_BANK_ATOP, 0x06, 0x1800U, 0x0000U);

	if ((path == AUD_ATOP_LINEIN && !c->atop_linein) ||
	    (path == AUD_ATOP_MICIN && !c->atop_micin) ||
	    (path == AUD_ATOP_DAC && !c->atop_dac))
		atop_switch_path(c, path, true);
}

void aud_hw_atop_close(struct aud_ctx *c, enum aud_atop_path path)
{
	if ((path == AUD_ATOP_LINEIN && c->atop_linein) ||
	    (path == AUD_ATOP_MICIN && c->atop_micin) ||
	    (path == AUD_ATOP_DAC && c->atop_dac))
		atop_switch_path(c, path, false);

	if (!c->atop_linein && !c->atop_micin && !c->atop_dac)
		aud_wr16_mask(AUD_BANK_ATOP, 0x06, 0x1800U, 0x1800U);
}

void aud_hw_set_adc_input(enum aud_adc_input in)
{
	if (in == AUD_IN_LINE)
		aud_wr16_mask(AUD_BANK_ATOP, 0x0A, 0x00FFU, 0x0000U);
	if (in == AUD_IN_MIC01 || in == AUD_IN_MIC0123)
		aud_wr16_mask(AUD_BANK_ATOP, 0x0A, 0x00FFU, 0x0077U);
	if (in == AUD_IN_MIC23 || in == AUD_IN_MIC0123)
		aud_wr16_mask(AUD_BANK_ATOP, 0x18, 0x00FFU, 0x0077U);
}

/* Combined analog gain steps 0..21 (-6..+57 dB in 3 dB increments). */
struct aud_mic_gain_pair {
	u8 adc_step;
	u8 pre_step;
};

static const struct aud_mic_gain_pair mic_gain_steps[22] = {
	{ 0, 0 }, { 1, 0 }, { 2, 0 }, { 3, 0 }, { 4, 0 }, { 5, 0 },
	{ 6, 0 }, { 7, 0 }, { 8, 0 }, { 9, 0 }, { 8, 1 }, { 9, 1 },
	{ 2, 4 }, { 3, 4 }, { 2, 5 }, { 3, 5 }, { 4, 5 }, { 5, 5 },
	{ 6, 5 }, { 7, 5 }, { 8, 5 }, { 9, 5 },
};

static void write_adc_pga_step(u8 hw_ch, u8 step)
{
	static const u8 gain_lut[8] = { 1, 2, 0, 3, 4, 5, 6, 7 };
	static const u8 reg0c_shift[4] = { 0, 4, 10, 13 };
	u16 ctrl_reg = (hw_ch < 2) ? 0x10U : 0x1AU;
	u16 inmux_bit = (hw_ch & 1U) ? 0x0002U : 0x0001U;
	u8 n = step;
	u16 enc;

	if (n >= 8U) {
		aud_wr16_mask(AUD_BANK_ATOP, ctrl_reg, inmux_bit, inmux_bit);
		n -= 2U;
	} else {
		aud_wr16_mask(AUD_BANK_ATOP, ctrl_reg, inmux_bit, 0x0000U);
	}

	enc = gain_lut[n & 7U];
	aud_wr16_mask(AUD_BANK_ATOP, 0x0C,
		      (u16)(0x0007U << reg0c_shift[hw_ch]),
		      (u16)(enc << reg0c_shift[hw_ch]));
}

static void write_mic_preamp_step(u8 hw_ch, u8 pre_step)
{
	u16 ctrl_reg = (hw_ch < 2) ? 0x10U : 0x1AU;
	bool right = (hw_ch & 1U) != 0;
	u16 mask = right ? 0x2030U : 0x100CU;
	u16 ext_bit = right ? 0x2000U : 0x1000U;
	u8 shift = right ? 4U : 2U;
	u16 val;

	if (pre_step < 2U)
		val = ext_bit | (u16)(pre_step << shift);
	else
		val = (u16)((pre_step - 2U) << shift);

	aud_wr16_mask(AUD_BANK_ATOP, ctrl_reg, mask, val);
}

int aud_hw_set_adc_gain(enum aud_adc_input sel, s16 idx, s8 ch)
{
	u8 hw_ch;

	if (idx < 0 || idx >= (s16)ARRAY_SIZE(mic_gain_steps))
		return -1;

	switch (sel) {
	case AUD_IN_LINE:
		if (ch < 0 || ch >= 2)
			return -1;
		write_adc_pga_step((u8)ch, mic_gain_steps[idx].adc_step);
		return 0;
	case AUD_IN_MIC01:
		if (ch < 0 || ch >= 2)
			return -1;
		hw_ch = (u8)ch;
		break;
	case AUD_IN_MIC23:
		if (ch < 0 || ch >= 2)
			return -1;
		hw_ch = (u8)(ch + 2);
		break;
	case AUD_IN_MIC0123:
		if (ch < 0 || ch >= 4)
			return -1;
		hw_ch = (u8)ch;
		break;
	default:
		return -1;
	}

	write_adc_pga_step(hw_ch, mic_gain_steps[idx].adc_step);
	write_mic_preamp_step(hw_ch, mic_gain_steps[idx].pre_step);
	return 0;
}

/* ---- Routing muxes, padmux, SRC rate, reader swap (audio.md §5.10) ---- */

struct aud_field {
	u16 bank;
	u8 reg;
	u16 mask;
	u8 shift;
};

static const struct aud_field route_fields[AUD_RT_COUNT] = {
	[AUD_RT_MIX1]       = { AUD_BANK_CORE, 0x06, 0x0020U, 5 },
	[AUD_RT_MIX2]       = { AUD_BANK_CORE, 0x06, 0x0010U, 4 },
	[AUD_RT_DAC_L]      = { AUD_BANK_CORE, 0xCC, 0x0700U, 8 },
	[AUD_RT_DAC_R]      = { AUD_BANK_CORE, 0xCC, 0x0070U, 4 },
	[AUD_RT_WR1_ADC]    = { AUD_BANK_I2S,  0x1C, 0x0002U, 1 },
	[AUD_RT_I2S_TX_IN]  = { AUD_BANK_I2S,  0x2C, 0x000CU, 2 },
	[AUD_RT_I2S_RX_TDM] = { AUD_BANK_I2S,  0x78, 0x0001U, 0 },
	[AUD_RT_I2S_PINS]   = { AUD_BANK_I2S,  0x78, 0x0006U, 1 },
	[AUD_RT_WR1_MCH]    = { AUD_BANK_I2S,  0x96, 0x0002U, 1 },
	[AUD_RT_WR2_MCH]    = { AUD_BANK_I2S,  0x98, 0x0002U, 1 },
	[AUD_RT_RD1_OUT]    = { AUD_BANK_I2S,  0x9A, 0x0008U, 3 },
	[AUD_RT_RD2_OUT]    = { AUD_BANK_I2S,  0x9A, 0x0004U, 2 },
};

void aud_hw_route(enum aud_route rt, u8 val)
{
	const struct aud_field *f = &route_fields[rt];

	aud_wr16_mask(f->bank, f->reg, f->mask, (u16)(val << f->shift));
}

static void apply_pad_bits(u16 byte_off, u32 mode, u8 shift, bool enable)
{
	u16 field = (u16)((mode & 0xFU) << shift);

	if (!mhal_pads_by_block())
		return;
	aud_wr16_mask(AUD_BANK_PADTOP, byte_off, field, enable ? field : 0U);
}

void aud_hw_set_pins(struct aud_ctx *c, enum aud_pins grp, bool enable)
{
	bool i2s_port = grp == AUD_PINS_I2S_RX || grp == AUD_PINS_I2S_TX;

	/* A board with shared RX/TX pins switches them for either port. */
	if (i2s_port && c->pad_i2s_rxtx != 0)
		grp = AUD_PINS_I2S_SHARED;

	switch (grp) {
	case AUD_PINS_MCK:
		apply_pad_bits(AUD_PAD_I2S_REG, c->pad_mck, 0, enable);
		return;
	case AUD_PINS_I2S_RX:
		apply_pad_bits(AUD_PAD_I2S_REG, c->pad_i2s_rx, 4, enable);
		c->pad_rx_on = enable;
		break;
	case AUD_PINS_I2S_TX:
		apply_pad_bits(AUD_PAD_I2S_REG, c->pad_i2s_tx, 8, enable);
		c->pad_tx_on = enable;
		break;
	case AUD_PINS_I2S_SHARED:
		apply_pad_bits(AUD_PAD_I2S_REG, c->pad_i2s_rxtx, 12, enable);
		c->pad_rx_on = enable;
		c->pad_tx_on = enable;
		break;
	case AUD_PINS_DMIC:
		apply_pad_bits(AUD_PAD_DMIC_REG, c->pad_dmic, 0, enable);
		return;
	}
	if (!i2s_port)
		return;

	/* The master clock's pin serves whichever port is on; keep-i2s-clk holds it. */
	if (enable || (!c->pad_rx_on && !c->pad_tx_on && !c->keep_i2s_clk))
		apply_pad_bits(AUD_PAD_I2S_REG, c->pad_mck, 0, enable);
}

static int rate4_index(u32 rate_hz)
{
	switch (rate_hz) {
	case 8000:  return 0;
	case 16000: return 1;
	case 32000: return 2;
	case 48000: return 3;
	default:    return -1;
	}
}

void aud_hw_src_set_rate(u32 rate_hz)
{
	int sel = rate4_index(rate_hz);

	if (sel >= 0)
		aud_wr16_mask(AUD_BANK_CORE, 0x02, 0xC000U, (u16)(sel << 14));
}

void aud_hw_dmard_swap(u8 sel)
{
	if (sel == 0) {
		aud_wr16_mask(AUD_BANK_CORE, 0x0E, 0xC000U, 0x4000U);
		aud_wr16_mask(AUD_BANK_CORE, 0x0E, 0x3000U, 0x1000U);
	} else {
		aud_wr16_mask(AUD_BANK_CORE, 0x0E, 0xC000U, 0x8000U);
		aud_wr16_mask(AUD_BANK_CORE, 0x0E, 0x3000U, 0x2000U);
	}
}

/* ---- Digital gain stages (DPGA; audio.md §5.13) ---- */

struct aud_gain_regs {
	u16 bank;
	u8 cfg1;
	u8 cfg2;
};

static const struct aud_gain_regs gain_regs[AUD_GAIN_COUNT] = {
	[AUD_GAIN_MIX1] = { AUD_BANK_CORE, 0x40, 0x42 },
	[AUD_GAIN_MIX2] = { AUD_BANK_CORE, 0x44, 0x46 },
	[AUD_GAIN_ADC0]  = { AUD_BANK_CORE, 0x48, 0x4A },
	[AUD_GAIN_ADC1] = { AUD_BANK_CORE, 0x50, 0x52 },
	[AUD_GAIN_SRC] = { AUD_BANK_CORE, 0x60, 0x62 },
	[AUD_GAIN_ADC23] = { AUD_BANK_CORE, 0x64, 0x66 },
	[AUD_GAIN_I2S_TX]  = { AUD_BANK_I2S,  0x70, 0x72 },
};

static void gain_init_stage(enum aud_gain_stage id)
{
	const struct aud_gain_regs *r = &gain_regs[id];

	aud_wr16_mask(r->bank, r->cfg1, 0x0007U, 0x0007U);
	aud_wr16_mask(r->bank, r->cfg1, 0x0038U, 6U << 3);
}

int aud_hw_gain_set(enum aud_gain_stage dpga, s8 gain_db, s8 ch)
{
	const struct aud_gain_regs *r;
	u8 enc;

	if (dpga >= AUD_GAIN_COUNT)
		return -1;
	r = &gain_regs[dpga];

	if (gain_db > 34)
		gain_db = 34;
	if (gain_db <= -64)
		enc = 0x7FU;
	else
		enc = (u8)(-(gain_db * 2));

	if (dpga == AUD_GAIN_ADC0) {
		if (ch == 0)
			aud_wr16_mask(r->bank, r->cfg2, 0x00FFU, enc);
		return 0;
	}
	if (dpga == AUD_GAIN_ADC1) {
		if (ch == 1)
			aud_wr16_mask(r->bank, r->cfg2, 0x00FFU, enc);
		return 0;
	}

	if (ch == 0)
		aud_wr16_mask(r->bank, r->cfg2, 0x00FFU, enc);
	else if (ch == 1)
		aud_wr16_mask(r->bank, r->cfg2, 0xFF00U, (u16)enc << 8);
	return 0;
}

/*
 * Kept whole and out of line: the AUDIO 9 test case calls it by name with offsets no caller
 * here passes, which GCC would otherwise drop the clamp and the field mask for.
 */
static __attribute__((noipa)) void src_gain_set_offset(s8 offset, s8 ch)
{
	const struct aud_gain_regs *r = &gain_regs[AUD_GAIN_SRC];
	u8 raw;

	if (offset > 15)
		offset = 15;
	else if (offset < -16)
		offset = -16;
	raw = (u8)offset & 0x1FU;

	if (ch == 0)
		aud_wr16_mask(r->bank, r->cfg1, 0x07C0U, (u16)raw << 6);
	else if (ch == 1)
		aud_wr16_mask(r->bank, r->cfg1, 0xF800U, (u16)raw << 11);
}

int aud_hw_gain_set_fading(enum aud_gain_stage dpga, s8 ch, u8 fading)
{
	const struct aud_gain_regs *r;
	u16 val;

	if (dpga >= AUD_GAIN_COUNT)
		return -1;
	if (dpga == AUD_GAIN_ADC0 || dpga == AUD_GAIN_ADC1 ||
	    dpga == AUD_GAIN_SRC || dpga == AUD_GAIN_ADC23)
		return -1;

	r = &gain_regs[dpga];
	if (ch != 0 && ch != 1)
		return 0;
	if (fading == 0) {
		val = 0U;
	} else {
		val = (u16)(0x0002U | (((fading - 1U) & 7U) << 3));
	}
	aud_wr16_mask(r->bank, r->cfg1, 0x003AU, val);
	return 0;
}

/* ---- DMIC (bank 0x1504; audio.md §5.14) ---- */

/* The record source select the DMIC block powers up with is cleared at each DMIC open and close. */
void aud_hw_dmic_record_src(void)
{
	aud_wr16_mask(AUD_BANK_DMIC, 0x04, 0x0002U, 0x0000U);
}

void aud_hw_dmic_set_channels(u16 ch)
{
	u16 sel;

	switch (ch) {
	case 1:  sel = 0; break;
	case 2:  sel = 1; break;
	case 4:
	case 8:  sel = 2; break;
	default: return;
	}
	aud_wr16_mask(AUD_BANK_DMIC, 0x02, 0x0030U, (u16)(sel << 4));
}

static void dmic_apply_gain_reg(const struct aud_ctx *c, u8 ch)
{
	u16 reg = (ch < 2U) ? 0x42U : 0x44U;
	u8 shift = (ch & 1U) ? 12U : 8U;
	u16 g = c->dmic_gain[ch];

	if (c->dmic_rate_hz == 32000U || c->dmic_rate_hz == 48000U)
		g += 1U;
	aud_wr16_mask(AUD_BANK_DMIC, reg, (u16)(7U << shift),
		      (u16)((g & 7U) << shift));
}

int aud_hw_dmic_set_gain(struct aud_ctx *c, s16 gain, s8 ch)
{
	if (ch < 0 || ch >= 4 || gain > 4)
		return -1;
	c->dmic_gain[ch] = (u8)gain;
	dmic_apply_gain_reg(c, (u8)ch);
	return 0;
}

bool aud_hw_dmic_dividers_valid(const struct aud_ctx *c)
{
	return c->dmic_bck[0] >= 1U && c->dmic_bck[0] <= 7U &&
	       c->dmic_bck[1] >= 8U && c->dmic_bck[1] <= 14U &&
	       c->dmic_bck[2] == 15U && c->dmic_bck[3] == 16U;
}

void aud_hw_dmic_set_rate(struct aud_ctx *c, u32 rate_hz)
{
	u8 fs_sel = c->dmic_bck[rate4_index(rate_hz)];
	u16 dec3;
	u8 ch;

	c->dmic_rate_hz = rate_hz;
	for (ch = 0; ch < 4; ch++)
		dmic_apply_gain_reg(c, ch);

	aud_wr16_mask(AUD_BANK_DMIC, 0x08, 0x001FU, fs_sel & 0x1FU);

	dec3 = (rate_hz == 8000U || rate_hz == 16000U) ? 1U : 0U;
	aud_wr16_mask(AUD_BANK_DMIC, 0x42, 0x0001U, dec3);
	aud_wr16_mask(AUD_BANK_DMIC, 0x44, 0x0001U, dec3);
}

/* ---- I2S / TDM interface (bank 0x1503; audio.md §5.11) ---- */

struct aud_mck_synth {
	u32 nf;
	u8 duty;
};

static const struct aud_mck_synth mck_synth_tbl[4] = {
	[0] = { 0x1F4000U, 15 }, /* 12.288 MHz */
	[1] = { 0x177000U, 11 }, /* 16.384 MHz */
	[2] = { 0x14D555U, 10 }, /* 18.432 MHz */
	[3] = { 0x0FA000U,  7 }, /* 24.576 MHz */
};

/* The master clock: 48 MHz, 24 MHz or one of the synthesizer's rates (started at enable). */
static void i2s_program_mck(u32 mclk_id)
{
	const struct aud_mck_synth *m;

	if (mclk_id >= 5U) {
		aud_wr16_mask(AUD_BANK_I2S, 0x78, 0x00C0U, mclk_id == 5U ? 0x0040U : 0x0000U);
		return;
	}
	aud_wr16_mask(AUD_BANK_I2S, 0x78, 0x00C0U, 0x0080U);
	if (mclk_id == 0U)
		return;
	m = &mck_synth_tbl[mclk_id - 1U];
	aud_wr16_mask(AUD_BANK_I2S, 0x90, 0xFFFFU, (u16)m->nf);
	aud_wr16_mask(AUD_BANK_I2S, 0x92, 0xFFFFU,
		      (u16)(((u16)m->duty << 8) | ((m->nf >> 16) & 0xFFU)));
}

static void i2s_program_bck_rate(enum aud_i2s_port port, u32 rate_hz, u32 width_bits,
				 u16 channels)
{
	u32 rate_khz, denom, nf;

	/* NF = (2^22 * 384 / 8) / (rate_kHz * width * ch / 2) * 1000 */
	rate_khz = rate_hz / 1000U;
	denom = rate_khz * width_bits * (channels >> 1);
	nf = (0x0C000000U / denom) * 1000U;

	if (port == AUD_I2S_RX) {
		aud_wr16_mask(AUD_BANK_I2S, 0x78, 0xC000U, 0xC000U);
		aud_wr16_mask(AUD_BANK_I2S, 0x84, 0xFFFFU, (u16)(nf & 0xFFFFU));
		aud_wr16_mask(AUD_BANK_I2S, 0x86, 0xFFFFU, (u16)(nf >> 16));
	} else {
		aud_wr16_mask(AUD_BANK_I2S, 0x78, 0x0C00U, 0x0C00U);
		aud_wr16_mask(AUD_BANK_I2S, 0x8A, 0xFFFFU, (u16)(nf & 0xFFFFU));
		aud_wr16_mask(AUD_BANK_I2S, 0x8C, 0xFFFFU, (u16)(nf >> 16));
	}
}

/*
 * One port's frame format, from a configuration the caller has checked. The port's
 * format word (0x60 RX, 0x6A TX) and its TDM words are each written once.
 */
void aud_hw_i2s_configure(struct aud_ctx *c, enum aud_i2s_port port,
			  const struct mhal_audio_i2s_cfg *cfg)
{
	const struct aud_tdm_dt *t = (port == AUD_I2S_RX) ? &c->tdm_rx : &c->tdm_tx;
	bool master = !(cfg->mode & 1U);
	u32 width_bits = cfg->bit_width_id ? 32U : 16U;
	u16 swap = (u16)((t->ch_swap[0] ? 1U : 0U) | (t->ch_swap[1] ? 2U : 0U));
	u16 mask = 0x62E0U, val = 0;

	if (cfg->fmt)
		val |= 0x0040U;
	if (cfg->mode >= 2U)
		val |= 0x2000U;
	if (master)
		val |= 0x4000U;
	if (width_bits == 32U)
		val |= 0x0200U;
	if (t->ws_pgm)
		val |= 0x0080U;
	if (t->ws_inv)
		val |= 0x0020U;
	if (cfg->channels != 2U) {
		mask |= 0x0100U;
		val |= (cfg->channels == 8U) ? 0x0100U : 0U;
	}

	if (port == AUD_I2S_RX) {
		aud_wr16_mask(AUD_BANK_I2S, 0x60, mask, val);
		aud_wr16_mask(AUD_BANK_I2S, 0x62, 0x03E0U, (u16)((t->ws_width & 0x1FU) << 5));
		aud_wr16_mask(AUD_BANK_I2S, 0x64, 0x0003U, swap);
		aud_wr16_mask(AUD_BANK_I2S, 0x9A, 0x0003U, AUD_CLKREF_I2S_RX);
	} else {
		/* TX alone has the wire-mode bit. */
		aud_wr16_mask(AUD_BANK_I2S, 0x6A, mask | 0x1000U,
			      val | (cfg->four_wire ? 0x1000U : 0U));
		aud_wr16_mask(AUD_BANK_I2S, 0x6C, 0x7FFFU,
			      (u16)(((t->ws_width & 0x1FU) << 8) | (swap << 13) |
				    (t->tx_active_slot & 0xFFU)));
	}

	c->i2s[port].mclk_id = cfg->mclk_id;
	c->i2s[port].master = master;
	i2s_program_mck(cfg->mclk_id);
	if (master)
		i2s_program_bck_rate(port, cfg->rate_hz, width_bits, cfg->channels);
}

static void pulse_synth_en(u16 reg)
{
	aud_wr16_mask(AUD_BANK_I2S, reg, 0x0015U, 0x0011U);
	aud_wr16_mask(AUD_BANK_I2S, reg, 0x0015U, 0x0015U);
	aud_wr16_mask(AUD_BANK_I2S, reg, 0x0015U, 0x0011U);
}

/*
 * A port on or off: its pins, the master clock and, as master, its bit clock. The master
 * clock serves both ports; a port with no master clock of its own does not hold it on.
 */
void aud_hw_i2s_enable(struct aud_ctx *c, enum aud_i2s_port port, bool enable)
{
	struct aud_i2s_state *st = &c->i2s[port];
	u16 bck_reg = (port == AUD_I2S_RX) ? 0x82U : 0x88U;

	aud_hw_set_pins(c, port == AUD_I2S_RX ? AUD_PINS_I2S_RX : AUD_PINS_I2S_TX, enable);

	if (enable && st->mclk_id != 0U) {
		st->mck_active = true;
		pulse_synth_en(0x8EU);
	} else if (!enable) {
		st->mck_active = false;
		if (!c->i2s[AUD_I2S_RX].mck_active && !c->i2s[AUD_I2S_TX].mck_active)
			aud_wr16_mask(AUD_BANK_I2S, 0x8EU, 0x0015U, 0x0000U);
	}

	if (!st->master)
		return;
	if (enable)
		pulse_synth_en(bck_reg);
	else
		aud_wr16_mask(AUD_BANK_I2S, bck_reg, 0x0015U, 0x0000U);
}

/* ---- HDMI audio output (bank 0x1502; audio.md §5.14) ---- */

void aud_hw_hdmi_enable(enum aud_engine_id eng, bool enable)
{
	u16 mux_bits;

	if (eng == AUD_ENG_RD1)
		mux_bits = 0x0000U;
	else if (eng == AUD_ENG_RD2)
		mux_bits = 0x1000U;
	else
		return;

	if (enable) {
		aud_wr16_mask(AUD_BANK_CORE, 0xF0, 0x8000U, 0x8000U);
		aud_wr16_mask(AUD_BANK_CORE, 0xF0, 0x3000U, mux_bits);
		aud_wr16_mask(AUD_BANK_CORE, 0xF2, 0xFFFFU, 0x0000U);
	} else {
		aud_wr16_mask(AUD_BANK_CORE, 0xF0, 0x8000U, 0x0000U);
	}
}

/* ---- DMA engine hardware registers (bank 0x1502; audio.md §5.12) ---- */

static u16 eng_group_base(enum aud_engine_id eng)
{
	return (eng == AUD_ENG_WR1 || eng == AUD_ENG_RD1) ? 0x80U : 0xA0U;
}

static bool eng_is_writer(enum aud_engine_id eng)
{
	return eng == AUD_ENG_WR1 || eng == AUD_ENG_WR2;
}

/* Side-local register base: reader is group+0x00 (CTRL_0..7), writer is group+0x10 (CTRL_8..15). */
static u16 eng_side_base(enum aud_engine_id eng)
{
	return eng_group_base(eng) + (eng_is_writer(eng) ? 0x10U : 0x00U);
}

static int rate9_index(u32 rate_hz)
{
	switch (rate_hz) {
	case 8000:  return 0;
	case 11000: return 1;
	case 12000: return 2;
	case 16000: return 3;
	case 22000: return 4;
	case 24000: return 5;
	case 32000: return 6;
	case 44000: return 7;
	case 48000: return 8;
	default:    return -1;
	}
}

bool aud_hw_dma_rate_valid(enum aud_engine_id eng, u32 rate_hz)
{
	return (eng_is_writer(eng) ? rate4_index(rate_hz) : rate9_index(rate_hz)) >= 0;
}

void aud_hw_dma_set_rate(enum aud_engine_id eng, u32 rate_hz)
{
	int sel;
	s8 dec_off;

	if (eng_is_writer(eng)) {
		sel = rate4_index(rate_hz);
		/* The writer's two rate fields (bits 9:8 and 11:10) take the same index. */
		aud_wr16_mask(AUD_BANK_CORE, eng == AUD_ENG_WR1 ? 0x02U : 0xCAU, 0x0F00U,
			      (u16)((sel << 10) | (sel << 8)));
		dec_off = (rate_hz == 48000U) ? 3 : 0;
		src_gain_set_offset(dec_off, 0);
		src_gain_set_offset(dec_off, 1);
		return;
	}

	sel = rate9_index(rate_hz);
	if (eng == AUD_ENG_RD1)
		aud_wr16_mask(AUD_BANK_CORE, 0x02, 0x00F0U, (u16)(sel << 4));
	else
		aud_wr16_mask(AUD_BANK_CORE, 0x02, 0x000FU, (u16)sel);
}

void aud_hw_dma_reset(enum aud_engine_id eng)
{
	u16 ctrl1 = eng_side_base(eng) + 0x02U;

	msleep(2);
	aud_wr16_mask(AUD_BANK_CORE, ctrl1, 0x2000U, 0x0000U);
	aud_wr16_mask(AUD_BANK_CORE, ctrl1, 0x4000U, 0x4000U);
	msleep(2);
	aud_wr16_mask(AUD_BANK_CORE, ctrl1, 0x4000U, 0x0000U);
}

void aud_hw_dma_enable(enum aud_engine_id eng, bool enable)
{
	u16 ctrl0 = eng_group_base(eng);
	u16 ctrl1 = eng_side_base(eng) + 0x02U;

	if (eng_is_writer(eng)) {
		aud_wr16_mask(AUD_BANK_CORE, ctrl1, 0x8000U,
			      enable ? 0x8000U : 0x0000U);
		return;
	}

	if (enable) {
		aud_wr16_mask(AUD_BANK_CORE, ctrl0, 0x0002U, 0x0002U);
		udelay(10);
		aud_wr16_mask(AUD_BANK_CORE, ctrl1, 0x8000U, 0x8000U);
	} else {
		aud_wr16_mask(AUD_BANK_CORE, ctrl1, 0x8000U, 0x0000U);
		udelay(10);
		aud_wr16_mask(AUD_BANK_CORE, ctrl0, 0x0002U, 0x0000U);
	}
}

void aud_hw_dma_int_ctrl(enum aud_engine_id eng, bool trig_en, bool bound_en)
{
	u16 ctrl0 = eng_group_base(eng);
	u16 trig_bit  = eng_is_writer(eng) ? 0x4000U : 0x2000U;
	u16 bound_bit = eng_is_writer(eng) ? 0x0800U : 0x0400U;
	u16 val = (trig_en ? trig_bit : 0U) | (bound_en ? bound_bit : 0U);

	aud_wr16_mask(AUD_BANK_CORE, ctrl0, trig_bit | bound_bit, val);
}

void aud_hw_dma_int_get(enum aud_engine_id eng, bool *trig_en, bool *bound_en)
{
	u16 v = aud_rd16(AUD_BANK_CORE, eng_group_base(eng));

	if (eng_is_writer(eng)) {
		*trig_en  = (v & 0x4000U) != 0;
		*bound_en = (v & 0x0800U) != 0;
	} else {
		*trig_en  = (v & 0x2000U) != 0;
		*bound_en = (v & 0x0400U) != 0;
	}
}

void aud_hw_dma_clear_int(enum aud_engine_id eng)
{
	u16 ctrl0 = eng_group_base(eng);
	u16 clr_bit = eng_is_writer(eng) ? 0x0200U : 0x0100U;

	aud_wr16_mask(AUD_BANK_CORE, ctrl0, clr_bit, clr_bit);
	aud_wr16_mask(AUD_BANK_CORE, ctrl0, clr_bit, 0x0000U);
}

void aud_hw_dma_get_flags(enum aud_engine_id eng, bool *trig_hit, bool *bound_hit)
{
	u16 sts = aud_rd16(AUD_BANK_CORE, eng_group_base(eng) + 0x10U);

	if (eng_is_writer(eng)) {
		*trig_hit  = (sts & 0x0002U) != 0;
		*bound_hit = (sts & 0x0020U) != 0;
	} else {
		*trig_hit  = (sts & 0x0004U) != 0;
		*bound_hit = (sts & 0x0010U) != 0;
	}
}

static u16 latch_miu_level_units(enum aud_engine_id eng)
{
	u16 side = eng_side_base(eng);
	u16 units;

	aud_wr16_mask(AUD_BANK_CORE, side + 0x02U, 0x1000U, 0x1000U);
	units = aud_rd16(AUD_BANK_CORE, side + 0x0EU);
	aud_wr16_mask(AUD_BANK_CORE, side + 0x02U, 0x1000U, 0x0000U);
	return units;
}


u32 aud_hw_dma_level_bytes(enum aud_engine_id eng)
{
	u16 units = latch_miu_level_units(eng);

	if (eng_is_writer(eng))
		return (units > AUD_WR_LOCAL_LINES) ?
		       (u32)(units - AUD_WR_LOCAL_LINES) * AUD_MIU_UNIT_BYTES : 0U;

	/* Reader rings holding <= 4 MIU units (64 B) report empty. */
	return (units <= AUD_WR_LOCAL_LINES) ?
	       0U : (u32)units * AUD_MIU_UNIT_BYTES;
}

void aud_hw_dma_trigger_bytes(enum aud_engine_id eng, u32 bytes)
{
	u16 side = eng_side_base(eng);
	u16 ctrl1 = side + 0x02U;
	u16 trig_bit;

	aud_wr16_mask(AUD_BANK_CORE, side + 0x08U, 0xFFFFU,
		      (u16)(bytes / AUD_MIU_UNIT_BYTES));
	trig_bit = aud_rd16(AUD_BANK_CORE, ctrl1) & 0x2000U;
	aud_wr16_mask(AUD_BANK_CORE, ctrl1, 0x2000U, trig_bit ^ 0x2000U);
}

bool aud_hw_dma_buf_valid(u64 phys, u32 size)
{
	return size != 0 && size <= 0xFFFFFU && !(size & 0xFU) && !(phys & 0xFULL);
}

void aud_hw_dma_set_buf(enum aud_engine_id eng, u64 phys, u32 size)
{
	u16 side = eng_side_base(eng);
	u16 miu_mask = (eng == AUD_ENG_WR1 || eng == AUD_ENG_RD1) ? 0x0030U : 0x00C0U;
	u8 miu_shift = (eng == AUD_ENG_WR1 || eng == AUD_ENG_RD1) ? 4U : 6U;
	u16 miu_sel;
	u32 addr_u, size_u;

	miu_sel = (phys >= 0x80000000ULL) ? 1U : 0U;
	aud_wr16_mask(AUD_BANK_CORE, 0xEE, miu_mask, (u16)(miu_sel << miu_shift));

	addr_u = (u32)(phys >> 4);
	size_u = size >> 4;
	aud_wr16_mask(AUD_BANK_CORE, side + 0x02U, 0x0FFFU, (u16)(addr_u & 0x0FFFU));
	aud_wr16_mask(AUD_BANK_CORE, side + 0x04U, 0x7FFFU, (u16)((addr_u >> 12) & 0x7FFFU));
	aud_wr16_mask(AUD_BANK_CORE, side + 0x06U, 0xFFFFU, (u16)size_u);
}

void aud_hw_dma_set_threshold(enum aud_engine_id eng, u32 bytes)
{
	u16 side = eng_side_base(eng);
	u16 reg = eng_is_writer(eng) ? (side + 0x0AU) : (side + 0x0CU);

	aud_wr16_mask(AUD_BANK_CORE, reg, 0xFFFFU,
		      (u16)(bytes / AUD_MIU_UNIT_BYTES));
}

void aud_hw_dma_set_mch(enum aud_engine_id eng, const struct aud_mch_rule *rule)
{
	u16 cfg_reg, ch_mode, high;

	if (eng == AUD_ENG_WR1)
		cfg_reg = 0x96U;
	else if (eng == AUD_ENG_WR2)
		cfg_reg = 0x98U;
	else
		return;

	switch (rule->hw_ch) {
	case 1: ch_mode = 0; break;
	case 2: ch_mode = 1; break;
	case 4: ch_mode = 2; break;
	case 8: ch_mode = 3; break;
	default: return;
	}

	/* Slot pairs ch45 / ch67 share word 0x9C: WR1 its low byte, WR2 its high byte. */
	high = (u16)(((rule->slots[3] & 0xFU) << 4) | (rule->slots[2] & 0xFU));
	aud_wr16_mask(AUD_BANK_I2S, 0x9C, eng == AUD_ENG_WR1 ? 0x00FFU : 0xFF00U,
		      eng == AUD_ENG_WR1 ? high : (u16)(high << 8));
	aud_wr16_mask(AUD_BANK_I2S, cfg_reg, 0xFFCCU,
		      (u16)(((rule->slots[1] & 0xFU) << 12) | ((rule->slots[0] & 0xFU) << 8) |
			    ((rule->clkref & 3U) << 6) | (ch_mode << 2)));
}

void aud_hw_dma_set_mono(enum aud_engine_id eng, bool mono)
{
	u16 mask;

	switch (eng) {
	case AUD_ENG_WR1: mask = 0x4000U; break;
	case AUD_ENG_WR2: mask = 0x0400U; break;
	case AUD_ENG_RD1: mask = 0xA000U; break;
	case AUD_ENG_RD2: mask = 0x0A00U; break;
	default: return;
	}
	aud_wr16_mask(AUD_BANK_CORE, 0xEE, mask, mono ? mask : 0U);
}

int aud_hw_dma_sinegen(enum aud_engine_id eng, struct mhal_audio_sinegen_cfg cfg)
{
	u16 reg = (eng == AUD_ENG_WR1 || eng == AUD_ENG_RD1) ? 0xEAU : 0xECU;

	if (eng >= AUD_ENG_COUNT)
		return -1;

	/* Enable, bits 14:13 set, the writer side, gain, frequency: one word. */
	aud_wr16_mask(AUD_BANK_CORE, reg, 0xF0FFU,
		      (u16)((cfg.enable ? 0x8000U : 0U) | 0x6000U |
			    (eng_is_writer(eng) ? 0x1000U : 0U) |
			    (((u8)cfg.gain_sel & 0xFU) << 4) | (cfg.freq_sel & 0xFU)));
	return 0;
}

/* ---- Master default register initialization (audio.md §5.8) ---- */

void aud_hw_init_defaults(struct aud_ctx *c)
{
	size_t i;
	int d;

	for (i = 0; i < ARRAY_SIZE(init_atop_seq); i++)
		aud_wr8_raw(init_atop_seq[i].bank,
			    init_atop_seq[i].reg, init_atop_seq[i].val);

	/* Every analog path starts off: the ADCs, the microphone preamp, then the DAC. */
	atop_set_adc_power(c, false);
	aud_wr16_mask(AUD_BANK_ATOP, 0x06, 0x0180U, 0x0180U);
	atop_switch_path(c, AUD_ATOP_DAC, false);
	aud_hw_set_adc_input(AUD_IN_LINE);

	for (i = 0; i < ARRAY_SIZE(init_core_seq); i++)
		aud_wr8_raw(init_core_seq[i].bank,
			    init_core_seq[i].reg, init_core_seq[i].val);

	/* DMA1 & DMA2 initial clear and soft-reset pulse */
	for (d = 0; d < 2; d++) {
		u16 base = (d == 0) ? 0x80U : 0xA0U;

		aud_wr16_mask(AUD_BANK_CORE, base + 0x08U, 0xFFFFU, 0x0000U);
		aud_wr16_mask(AUD_BANK_CORE, base + 0x18U, 0xFFFFU, 0x0000U);
		aud_wr16_mask(AUD_BANK_CORE, base + 0x00U, 0x0001U, 0x0001U);
		aud_wr16_mask(AUD_BANK_CORE, base + 0x00U, 0x0001U, 0x0000U);
		aud_wr16_mask(AUD_BANK_CORE, base + 0x00U, 0x0014U, 0x0014U);
	}

	/* Multichannel source enable defaults */
	for (d = 0; d < 2; d++) {
		u16 mch_reg = (d == 0) ? 0x96U : 0x98U;

		aud_wr16_mask(AUD_BANK_I2S, mch_reg, 0x0020U, 0x0000U);
		aud_wr16_mask(AUD_BANK_I2S, mch_reg, 0x0010U, 0x0000U);
		aud_wr16_mask(AUD_BANK_I2S, mch_reg, 0x0001U, 0x0001U);
	}

	for (d = 0; d < AUD_GAIN_COUNT; d++)
		gain_init_stage((enum aud_gain_stage)d);

	aud_hw_set_pins(c, AUD_PINS_DMIC, false);
	aud_hw_set_pins(c, AUD_PINS_I2S_TX, false);
	aud_hw_set_pins(c, AUD_PINS_I2S_RX, false);

	aud_wr16_mask(AUD_BANK_I2S, 0x0E, 0x0002U, 0x0002U);
}
