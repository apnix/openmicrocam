/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * Internal definitions for the AUDIO ("bach") hardware block of mhal.ko on
 * the YIZHAN 4K microscope camera (SigmaStar SSC8836 / Mercury6).
 *
 * Specification: docs/firmware/components/audio.md §5.
 */
#ifndef MICROCAM_MHAL_AUDIO_PRIV_H
#define MICROCAM_MHAL_AUDIO_PRIV_H

#include <linux/clk.h>
#include <linux/io.h>
#include <linux/mutex.h>
#include <linux/semaphore.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <mhal/core.h>
#include <mhal/pads.h>

/* ---- Public ABI structures (matches audio.md §5.3) ---- */

struct mhal_audio_pcm_cfg {
	u32 rate_hz;
	u32 bit_width_id;	/* 0 = 16-bit, 1 = 32-bit */
	u16 channels;
	u8 interleaved;
	u8 rsv0;
	u8 *dma_virt;
	u64 dma_phys;
	u32 buf_bytes;
	u32 period_bytes;
	u32 start_threshold;
	u32 rsv1;
};

struct mhal_audio_i2s_cfg {
	u32 mode;		/* 0: I2S master, 1: I2S slave, 2: TDM master, 3: TDM slave */
	u32 bit_width_id;	/* 0 = 16-bit, 1 = 32-bit */
	u32 fmt;		/* 0 = I2S-MSB, 1 = left-justified */
	u32 rate_hz;
	u32 mclk_id;		/* 0=off, 1..4=synth, 5=24M, 6=48M */
	u32 four_wire;		/* 0 = 6-wire, 1 = 4-wire */
	u16 channels;
};

/* Passed by value (3 bytes packed in one ARM EABI argument register). */
struct mhal_audio_sinegen_cfg {
	u8 enable;
	u8 freq_sel;
	s8 gain_sel;
};

/* ---- RIU bank numbers ---- */

#define AUD_BANK_CORE		0x1502U
#define AUD_BANK_I2S		0x1503U
#define AUD_BANK_DMIC		0x1504U
#define AUD_BANK_ATOP		0x1034U
#define AUD_BANK_PADTOP		0x103CU

/* Padmux byte offsets in bank 0x103C */
#define AUD_PAD_I2S_REG		0xC4U
#define AUD_PAD_DMIC_REG	0xF2U

/* Padmux use identifiers */
#define AUD_PUSE_DMIC_CLK	0x00090002U
#define AUD_PUSE_I2S_BCK	0x000A0001U
#define AUD_PUSE_AMP_PWR	0x000F0000U
#define AUD_PUSE_MCK		0x000F0001U
#define AUD_PUSE_I2S_RX_BCK	0x00110001U
#define AUD_PUSE_I2S_TX_BCK	0x00110004U

#define AUD_MIU_UNIT_BYTES	16U
#define AUD_WR_LOCAL_LINES	4U
#define AUD_WAIT_TIMEOUT_MS	5000U

#define AUD_AI_DEV_COUNT	9U
#define AUD_AO_DEV_COUNT	6U
#define AUD_AMP_CH_COUNT	2U

/* ---- Internal enumerations ---- */

enum aud_engine_id {
	AUD_ENG_WR1 = 0,
	AUD_ENG_WR2 = 1,
	AUD_ENG_RD1 = 2,
	AUD_ENG_RD2 = 3,
	AUD_ENG_COUNT = 4,
};

enum aud_i2s_port {
	AUD_I2S_RX = 0,
	AUD_I2S_TX = 1,
	AUD_I2S_COUNT = 2,
};

enum aud_atop_path {
	AUD_ATOP_NONE = 0,
	AUD_ATOP_LINEIN = 1,
	AUD_ATOP_MICIN = 2,
	AUD_ATOP_DAC = 3,
};

/* What the ADC inputs are switched to before a capture. */
enum aud_adc_input {
	AUD_IN_NONE,
	AUD_IN_LINE,		/* ADC0/1 from the line input */
	AUD_IN_MIC01,		/* ADC0/1 from the microphones */
	AUD_IN_MIC23,
	AUD_IN_MIC0123,
};

/* Digital gain stages, in register order. */
enum aud_gain_stage {
	AUD_GAIN_MIX1,		/* 0x1502:0x40 */
	AUD_GAIN_MIX2,		/* 0x1502:0x44 */
	AUD_GAIN_ADC0,		/* 0x1502:0x48, the left ADC channel */
	AUD_GAIN_ADC1,		/* 0x1502:0x50, the right ADC channel */
	AUD_GAIN_SRC,		/* 0x1502:0x60 */
	AUD_GAIN_ADC23,		/* 0x1502:0x64 */
	AUD_GAIN_I2S_TX,	/* 0x1503:0x70 */
	AUD_GAIN_COUNT,
};

/* Routing fields, in register order (audio_hw.c route_fields). */
enum aud_route {
	AUD_RT_MIX1,		/* 0x1502:0x06 bit 5 */
	AUD_RT_MIX2,		/* 0x1502:0x06 bit 4 */
	AUD_RT_DAC_L,		/* 0x1502:0xCC bits 10:8 */
	AUD_RT_DAC_R,		/* 0x1502:0xCC bits 6:4 */
	AUD_RT_WR1_ADC,		/* 0x1503:0x1C bit 1 */
	AUD_RT_I2S_TX_IN,	/* 0x1503:0x2C bits 3:2 */
	AUD_RT_I2S_RX_TDM,	/* 0x1503:0x78 bit 0 */
	AUD_RT_I2S_PINS,	/* 0x1503:0x78 bits 2:1 */
	AUD_RT_WR1_MCH,		/* 0x1503:0x96 bit 1 */
	AUD_RT_WR2_MCH,		/* 0x1503:0x98 bit 1 */
	AUD_RT_RD1_OUT,		/* 0x1503:0x9A bit 3 */
	AUD_RT_RD2_OUT,		/* 0x1503:0x9A bit 2 */
	AUD_RT_COUNT,
};

/* Pin groups, in the order of their fields: 0x103C:0xC4 bits 3:0 … 15:12, then 0xF2. */
enum aud_pins {
	AUD_PINS_MCK,
	AUD_PINS_I2S_RX,
	AUD_PINS_I2S_TX,
	AUD_PINS_I2S_SHARED,
	AUD_PINS_DMIC,
};

enum aud_mch_slot {
	AUD_SLOT_DMIC01 = 0,
	AUD_SLOT_DMIC23 = 1,
	AUD_SLOT_AMIC01 = 4,
	AUD_SLOT_AMIC23 = 5,
	AUD_SLOT_I2S01  = 8,
	AUD_SLOT_I2S23  = 9,
	AUD_SLOT_I2S45  = 10,
	AUD_SLOT_I2S67  = 11,
	AUD_SLOT_SRC    = 12,
	AUD_SLOT_NULL   = 15,
};

enum aud_mch_clkref {
	AUD_CLKREF_DMIC   = 0,
	AUD_CLKREF_ADC    = 1,
	AUD_CLKREF_I2S_RX = 2,
	AUD_CLKREF_SRC    = 3,
};

enum aud_ring_state {
	AUD_RING_IDLE,
	AUD_RING_CONFIGURED,
	AUD_RING_OPEN,
	AUD_RING_READY,
	AUD_RING_RUNNING,
	AUD_RING_PAUSED,
	AUD_RING_STOPPED,	/* the hardware stopped at the ring's boundary */
};

enum aud_ring_cond {
	AUD_COND_INIT     = 0,
	AUD_COND_NORMAL   = 1,
	AUD_COND_EMPTY    = 2,
	AUD_COND_FULL     = 3,
	AUD_COND_OVERRUN  = 4,
	AUD_COND_UNDERRUN = 5,
};

/* ---- Device topology descriptors ---- */

struct aud_route_step {
	u8 route;
	u8 val;
};

struct aud_mch_rule {
	u8 req_ch;
	u8 hw_ch;		/* 2, 4, or 8 */
	u8 clkref;
	u8 slots[4];		/* slot pairs ch01, ch23, ch45, ch67 */
};

struct aud_ai_desc {
	enum aud_engine_id eng;
	enum aud_atop_path atop;
	enum aud_adc_input adc_in;
	bool dmic;
	bool i2s;
	bool src_ref;		/* the SRC's channels ride beside each captured one */
	u8 n_route;
	struct aud_route_step route[3];
	u8 n_i2s_route;
	struct aud_route_step i2s_route[2];
	u8 n_gain;
	u8 gain[3];
	u8 mch_cnt;
	struct aud_mch_rule mch[3];
};

struct aud_ao_desc {
	enum aud_engine_id eng;
	enum aud_atop_path atop;
	bool i2s;
	bool hdmi;
	u8 n_route;
	struct aud_route_step route[6];
	u8 n_i2s_route;
	struct aud_route_step i2s_route[3];
	u8 n_gain;
	u8 gain[2];
};

/* ---- Runtime state structures ---- */

struct aud_tdm_dt {
	u32 ws_pgm;
	u32 ws_width;
	u32 ws_inv;
	u32 ch_swap[2];
	u32 tx_active_slot;
};

struct aud_i2s_state {
	u32 mclk_id;
	bool master;		/* drives the bit clock */
	bool mck_active;	/* holds the shared master clock on */
};

struct aud_dma_ring {
	enum aud_engine_id id;
	bool is_reader;
	bool configured;
	bool irq_registered;
	u16 dev_id;		/* Configuring device, then owner while open. */
	enum aud_ring_state state;
	enum aud_ring_cond cond;

	u16 dma_channels;	/* hardware slot channels in ring */
	u8 interleaved;
	u32 frame_bytes;	/* bytes per interleaved hardware frame */

	u8 *buf_virt;
	u32 buf_bytes;
	u32 period_bytes;
	u32 sw_pos;
	u32 pending_rem;	/* sub-16-byte remainder waiting for next trigger */

	u64 start_pts_us;

	spinlock_t lock;
	struct semaphore sem;
};

struct aud_pcm_status {
	u32 rate_hz;
	u8 enabled;
	u16 channels;
	u16 bit_width;
};

struct aud_ctx {
	struct mutex api_lock;
	bool initialized;

	/* Platform resources */
	unsigned int irq_num;
	struct clk *clk;
	struct mhal_line amp[AUD_AMP_CH_COUNT];
	u32 amp_active[AUD_AMP_CH_COUNT];
	bool amp_valid[AUD_AMP_CH_COUNT];
	bool amp_on[AUD_AMP_CH_COUNT];

	/* Padmux & DT configuration */
	u32 pad_dmic;
	u32 pad_i2s_tx;
	u32 pad_i2s_rx;
	u32 pad_mck;
	u32 pad_i2s_rxtx;
	bool pad_tx_on;
	bool pad_rx_on;
	u32 keep_i2s_clk;
	u8 adc23_mode;
	u8 dmic_bck[4];		/* 8k, 16k, 32k, 48k */
	u8 dmic_gain[4];
	u32 dmic_rate_hz;
	struct aud_tdm_dt tdm_rx;
	struct aud_tdm_dt tdm_tx;

	/* Analog front-end path flags */
	bool atop_linein;
	bool atop_micin;
	bool atop_dac;

	/* I2S ports & DMA engines */
	struct aud_i2s_state i2s[AUD_I2S_COUNT];
	struct aud_dma_ring eng[AUD_ENG_COUNT];

	/* PCM status per API device */
	struct aud_pcm_status pcm_ai[AUD_AI_DEV_COUNT];
	struct aud_pcm_status pcm_ao[AUD_AO_DEV_COUNT];
	struct proc_dir_entry *proc_root;
};

extern struct aud_ctx aud_state;
extern const struct aud_ai_desc aud_ai_devs[AUD_AI_DEV_COUNT];
extern const struct aud_ao_desc aud_ao_devs[AUD_AO_DEV_COUNT];

/* ---- RIU inline helpers ---- */

static inline void __iomem *aud_reg_ptr(u16 bank, u16 byte_off)
{
	return mhal_riu_direct(bank, (u8)(byte_off >> 1)) + (byte_off & 1U);
}

static inline u16 aud_rd16(u16 bank, u16 byte_off)
{
	return readw(aud_reg_ptr(bank, byte_off & ~1U));
}

static inline void aud_wr16_mask(u16 bank, u16 byte_off, u16 mask, u16 val)
{
	void __iomem *p = aud_reg_ptr(bank, byte_off & ~1U);
	u16 cur = readw(p);

	cur = (u16)((cur & ~mask) | (val & mask));
	writew(cur, p);
}

/* One byte, read before it is written as the init's register writes are. */
static inline void aud_wr8_raw(u16 bank, u16 byte_off, u8 val)
{
	void __iomem *p = aud_reg_ptr(bank, byte_off);

	(void)readb(p);
	writeb(val, p);
}

/* ---- Internal cross-file functions ---- */

/* audio_hw.c */
void aud_hw_init_defaults(struct aud_ctx *c);
bool aud_hw_atop_conflicts(const struct aud_ctx *c, enum aud_atop_path path);
void aud_hw_atop_open(struct aud_ctx *c, enum aud_atop_path path);
void aud_hw_atop_close(struct aud_ctx *c, enum aud_atop_path path);
void aud_hw_set_adc_input(enum aud_adc_input in);
int aud_hw_set_adc_gain(enum aud_adc_input in, s16 idx, s8 ch);
void aud_hw_route(enum aud_route rt, u8 val);
void aud_hw_set_pins(struct aud_ctx *c, enum aud_pins grp, bool enable);
void aud_hw_src_set_rate(u32 rate_hz);
void aud_hw_dmard_swap(u8 sel);
int aud_hw_gain_set(enum aud_gain_stage st, s8 gain_db, s8 ch);
int aud_hw_gain_set_fading(enum aud_gain_stage st, s8 ch, u8 fading);
void aud_hw_dmic_record_src(void);
void aud_hw_dmic_set_channels(u16 ch);
bool aud_hw_dmic_dividers_valid(const struct aud_ctx *c);
void aud_hw_dmic_set_rate(struct aud_ctx *c, u32 rate_hz);
int aud_hw_dmic_set_gain(struct aud_ctx *c, s16 gain, s8 ch);
void aud_hw_i2s_configure(struct aud_ctx *c, enum aud_i2s_port port,
			  const struct mhal_audio_i2s_cfg *cfg);
void aud_hw_i2s_enable(struct aud_ctx *c, enum aud_i2s_port port, bool enable);
void aud_hw_hdmi_enable(enum aud_engine_id eng, bool enable);
bool aud_hw_dma_rate_valid(enum aud_engine_id eng, u32 rate_hz);
void aud_hw_dma_set_rate(enum aud_engine_id eng, u32 rate_hz);
void aud_hw_dma_reset(enum aud_engine_id eng);
void aud_hw_dma_enable(enum aud_engine_id eng, bool enable);
void aud_hw_dma_int_ctrl(enum aud_engine_id eng, bool trig_en, bool bound_en);
void aud_hw_dma_int_get(enum aud_engine_id eng, bool *trig_en, bool *bound_en);
void aud_hw_dma_clear_int(enum aud_engine_id eng);
void aud_hw_dma_get_flags(enum aud_engine_id eng, bool *trig_hit, bool *bound_hit);
u32 aud_hw_dma_level_bytes(enum aud_engine_id eng);
void aud_hw_dma_trigger_bytes(enum aud_engine_id eng, u32 bytes);
bool aud_hw_dma_buf_valid(u64 phys, u32 size);
void aud_hw_dma_set_buf(enum aud_engine_id eng, u64 phys, u32 size);
void aud_hw_dma_set_threshold(enum aud_engine_id eng, u32 bytes);
void aud_hw_dma_set_mch(enum aud_engine_id eng, const struct aud_mch_rule *rule);
void aud_hw_dma_set_mono(enum aud_engine_id eng, bool mono);
int aud_hw_dma_sinegen(enum aud_engine_id eng, struct mhal_audio_sinegen_cfg cfg);

/* audio_dma.c */
int aud_drv_init(struct aud_ctx *c);
void aud_drv_deinit(struct aud_ctx *c);
void aud_drv_amp_enable(struct aud_ctx *c, bool enable, s8 ch);
bool aud_drv_dma_config_valid(const struct aud_dma_ring *r,
			      const struct mhal_audio_pcm_cfg *cfg);
void aud_drv_dma_config(struct aud_ctx *c, enum aud_engine_id eng,
		       const struct mhal_audio_pcm_cfg *cfg,
		       u16 dev_id, u16 dma_ch, const struct aud_mch_rule *mch);
int aud_drv_dma_open(struct aud_ctx *c, enum aud_engine_id eng);
int aud_drv_dma_prepare(struct aud_ctx *c, enum aud_engine_id eng);
int aud_drv_dma_start(struct aud_ctx *c, enum aud_engine_id eng);
int aud_drv_dma_stop(struct aud_ctx *c, enum aud_engine_id eng);
int aud_drv_dma_pause(struct aud_ctx *c, enum aud_engine_id eng);
int aud_drv_dma_resume(struct aud_ctx *c, enum aud_engine_id eng);
int aud_drv_dma_close(struct aud_ctx *c, enum aud_engine_id eng);
int aud_drv_dma_is_xrun(struct aud_ctx *c, enum aud_engine_id eng);
int aud_drv_dma_read(struct aud_ctx *c, enum aud_engine_id eng,
		     void *dst, u32 bytes, bool block);
int aud_drv_dma_write(struct aud_ctx *c, enum aud_engine_id eng,
		      const void *src, u32 bytes, bool block);
int aud_drv_dma_curr_len(struct aud_ctx *c, enum aud_engine_id eng, u32 *out);
int aud_drv_dma_start_pts(struct aud_ctx *c, enum aud_engine_id eng, u64 *out);

/* audio_proc.c */
void aud_proc_init(struct aud_ctx *c);
void aud_proc_deinit(struct aud_ctx *c);

/* audio_api.c */
int MHAL_AUDIO_Init(void *pData);
int MHAL_AUDIO_DeInit(void);
int MHAL_AUDIO_ConfigI2sIn(u16 dev_id, struct mhal_audio_i2s_cfg *cfg);
int MHAL_AUDIO_ConfigPcmIn(u16 dev_id, struct mhal_audio_pcm_cfg *cfg);
int MHAL_AUDIO_OpenPcmIn(u16 dev_id);
int MHAL_AUDIO_ClosePcmIn(u16 dev_id);
int MHAL_AUDIO_StartPcmIn(u16 dev_id);
int MHAL_AUDIO_StopPcmIn(u16 dev_id);
int MHAL_AUDIO_ReadDataIn(u16 dev_id, void *buf, u32 bytes, u8 block);
int MHAL_AUDIO_IsPcmInXrun(u16 dev_id);
u8 MHAL_AUDIO_PrepareToRestartPcmIn(u16 dev_id);
int MHAL_AUDIO_SetGainIn(u16 dev_id, s16 gain_db, s8 ch);
int MHAL_AUDIO_SetAdcGain(u16 dev_id, s16 gain_idx, s8 ch);
int MHAL_AUDIO_SetDmicGain(u16 dev_id, s16 gain, s8 ch);
int MHAL_AUDIO_GetPcmInCurrDataLen(u16 dev_id, u32 *out_len);
int MHAL_AUDIO_DmaSineGenIn(u16 dev_id, struct mhal_audio_sinegen_cfg cfg);
int MHAL_AUDIO_ConfigI2sOut(u16 dev_id, struct mhal_audio_i2s_cfg *cfg);
int MHAL_AUDIO_ConfigPcmOut(u16 dev_id, struct mhal_audio_pcm_cfg *cfg);
int MHAL_AUDIO_OpenPcmOut(u16 dev_id);
int MHAL_AUDIO_ClosePcmOut(u16 dev_id);
int MHAL_AUDIO_StartPcmOut(u16 dev_id);
int MHAL_AUDIO_StopPcmOut(u16 dev_id);
int MHAL_AUDIO_PausePcmOut(u16 dev_id);
int MHAL_AUDIO_ResumePcmOut(u16 dev_id);
int MHAL_AUDIO_WriteDataOut(u16 dev_id, void *buf, u32 bytes, u8 block);
int MHAL_AUDIO_IsPcmOutXrun(u16 dev_id);
u8 MHAL_AUDIO_PrepareToRestartPcmOut(u16 dev_id);
int MHAL_AUDIO_SetGainOut(u16 dev_id, s16 gain_db, s8 ch, u32 fading);
int MHAL_AUDIO_SetSrcGain(u16 dev_id, s16 gain_db, s8 ch);
int MHAL_AUDIO_GetPcmOutCurrDataLen(u16 dev_id, u32 *out_len);
int MHAL_AUDIO_GetPcmOutStartPts(u16 dev_id, u64 *out_pts);
int MHAL_AUDIO_DmaSineGenOut(u16 dev_id, struct mhal_audio_sinegen_cfg cfg);
int MHAL_AUDIO_AmpEnable(u8 enable, s8 ch);
int MHAL_AUDIO_DmaRdSwap(u8 sel);

#endif /* MICROCAM_MHAL_AUDIO_PRIV_H */
