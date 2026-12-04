// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Exported MHAL_AUDIO_* interface (34 symbols) for the AUDIO ("bach") block
 * on the YIZHAN 4K microscope camera (SigmaStar SSC8836 / Mercury6).
 *
 * Specification: docs/firmware/components/audio.md §5.3-§5.4.
 */
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/kernel.h>
#include <linux/mutex.h>

#include "audio_priv.h"

static const struct aud_mch_rule *find_ai_mch(const struct aud_ai_desc *d,
					      u16 req_ch)
{
	u8 i;

	for (i = 0; i < d->mch_cnt; i++) {
		if (d->mch[i].req_ch == req_ch)
			return &d->mch[i];
	}
	return NULL;
}

static void apply_routes(const struct aud_route_step *steps, u8 n)
{
	u8 i;

	for (i = 0; i < n; i++)
		aud_hw_route((enum aud_route)steps[i].route, steps[i].val);
}

/* Checked whole before a write: a refused configuration leaves the routes as they were. */
static bool i2s_cfg_valid(const struct mhal_audio_i2s_cfg *cfg)
{
	bool tdm = cfg->mode >= 2U;

	return cfg->mode < 4U && cfg->bit_width_id <= 1U && cfg->fmt <= 1U &&
	       cfg->mclk_id <= 6U && cfg->four_wire <= 1U &&
	       (cfg->channels == 4U || cfg->channels == 8U ||
		(cfg->channels == 2U && !tdm)) &&
	       (cfg->rate_hz == 8000U || cfg->rate_hz == 16000U ||
		cfg->rate_hz == 32000U || cfg->rate_hz == 48000U);
}

/* Whether an engine other than @self has a device open on the analog path. */
static bool atop_in_use(enum aud_atop_path path, enum aud_engine_id self)
{
	int i;

	for (i = 0; i < AUD_ENG_COUNT; i++) {
		const struct aud_dma_ring *r = &aud_state.eng[i];

		if (i != self && r->irq_registered &&
		    path == (r->is_reader ? aud_ao_devs[r->dev_id].atop :
					    aud_ai_devs[r->dev_id].atop))
			return true;
	}
	return false;
}

static bool owns_engine(enum aud_engine_id eng, u16 dev_id)
{
	return aud_state.eng[eng].irq_registered && aud_state.eng[eng].dev_id == dev_id;
}

static int close_pcm_out(u16 dev_id);
static int close_pcm_in(u16 dev_id);

/* ---- Module init / deinit ---- */

int MHAL_AUDIO_Init(void *pData)
{
	int rc = 0;

	(void)pData;
	mutex_lock(&aud_state.api_lock);
	if (!aud_state.initialized) {
		memset(aud_state.pcm_ai, 0, sizeof(aud_state.pcm_ai));
		memset(aud_state.pcm_ao, 0, sizeof(aud_state.pcm_ao));
		rc = aud_drv_init(&aud_state);
		if (rc == 0) {
			aud_proc_init(&aud_state);
			aud_state.initialized = true;
		}
	}
	mutex_unlock(&aud_state.api_lock);
	return rc;
}
EXPORT_SYMBOL(MHAL_AUDIO_Init);

int MHAL_AUDIO_DeInit(void)
{
	int i;

	mutex_lock(&aud_state.api_lock);
	if (aud_state.initialized) {
		for (i = 0; i < AUD_ENG_COUNT; i++) {
			struct aud_dma_ring *r = &aud_state.eng[i];

			if (!r->irq_registered)
				continue;
			aud_drv_dma_stop(&aud_state, r->id);
			if (r->is_reader)
				close_pcm_out(r->dev_id);
			else
				close_pcm_in(r->dev_id);
		}
		aud_proc_deinit(&aud_state);
		aud_drv_deinit(&aud_state);
		aud_state.initialized = false;
	}
	mutex_unlock(&aud_state.api_lock);
	return 0;
}
EXPORT_SYMBOL(MHAL_AUDIO_DeInit);

/* ---- Capture (AI devices) ---- */

int MHAL_AUDIO_ConfigI2sIn(u16 dev_id, struct mhal_audio_i2s_cfg *cfg)
{
	const struct aud_ai_desc *d;

	if (dev_id >= AUD_AI_DEV_COUNT || !cfg)
		return -1;
	d = &aud_ai_devs[dev_id];
	if (!d->i2s)
		return -1;

	if (!i2s_cfg_valid(cfg))
		return -1;

	apply_routes(d->i2s_route, d->n_i2s_route);
	aud_hw_i2s_configure(&aud_state, AUD_I2S_RX, cfg);
	return 0;
}
EXPORT_SYMBOL(MHAL_AUDIO_ConfigI2sIn);

int MHAL_AUDIO_ConfigPcmIn(u16 dev_id, struct mhal_audio_pcm_cfg *cfg)
{
	const struct aud_ai_desc *d;
	const struct aud_mch_rule *mch;
	u16 dma_ch;
	int rc = -1;

	if (dev_id >= AUD_AI_DEV_COUNT || !cfg || cfg->bit_width_id != 0U)
		return -1;

	d = &aud_ai_devs[dev_id];
	mch = find_ai_mch(d, cfg->channels);
	if (!mch)
		return -1;

	mutex_lock(&aud_state.api_lock);
	if (!aud_drv_dma_config_valid(&aud_state.eng[d->eng], cfg) ||
	    (d->dmic && !aud_hw_dmic_dividers_valid(&aud_state)))
		goto unlock;

	/* With the SRC's reference beside it, each captured channel takes two slots; mono takes a pair. */
	dma_ch = d->src_ref ?
		 ((cfg->channels == 1U) ? 2U : (u16)(cfg->channels * 2U)) :
		 cfg->channels;
	aud_drv_dma_config(&aud_state, d->eng, cfg, dev_id, dma_ch, mch);
	apply_routes(d->route, d->n_route);
	if (d->adc_in != AUD_IN_NONE)
		aud_hw_set_adc_input(d->adc_in);
	if (d->dmic) {
		aud_hw_dmic_set_channels(cfg->channels);
		aud_hw_dmic_set_rate(&aud_state, cfg->rate_hz);
	}
	if (d->src_ref)
		aud_hw_src_set_rate(cfg->rate_hz);
	aud_state.pcm_ai[dev_id].rate_hz = cfg->rate_hz;
	aud_state.pcm_ai[dev_id].channels = cfg->channels;
	aud_state.pcm_ai[dev_id].bit_width = 16U;
	rc = 0;
unlock:
	mutex_unlock(&aud_state.api_lock);
	return rc;
}
EXPORT_SYMBOL(MHAL_AUDIO_ConfigPcmIn);

int MHAL_AUDIO_OpenPcmIn(u16 dev_id)
{
	const struct aud_ai_desc *d;
	int rc = -1;

	if (dev_id >= AUD_AI_DEV_COUNT)
		return -1;
	d = &aud_ai_devs[dev_id];

	mutex_lock(&aud_state.api_lock);
	if (aud_hw_atop_conflicts(&aud_state, d->atop) ||
	    aud_drv_dma_open(&aud_state, d->eng) != 0)
		goto unlock;

	if (d->dmic) {
		aud_hw_set_pins(&aud_state, AUD_PINS_DMIC, true);
		aud_hw_dmic_record_src();
	}
	if (d->atop != AUD_ATOP_NONE)
		aud_hw_atop_open(&aud_state, d->atop);
	if (d->i2s)
		aud_hw_i2s_enable(&aud_state, AUD_I2S_RX, true);
	aud_state.eng[d->eng].dev_id = dev_id;
	rc = aud_drv_dma_prepare(&aud_state, d->eng);
unlock:
	mutex_unlock(&aud_state.api_lock);
	return rc;
}
EXPORT_SYMBOL(MHAL_AUDIO_OpenPcmIn);

static int close_pcm_in(u16 dev_id)
{
	const struct aud_ai_desc *d = &aud_ai_devs[dev_id];

	if (!owns_engine(d->eng, dev_id))
		return -1;
	if (d->i2s)
		aud_hw_i2s_enable(&aud_state, AUD_I2S_RX, false);
	if (d->atop != AUD_ATOP_NONE && !atop_in_use(d->atop, d->eng))
		aud_hw_atop_close(&aud_state, d->atop);
	if (d->dmic) {
		aud_hw_dmic_record_src();
		aud_hw_set_pins(&aud_state, AUD_PINS_DMIC, false);
	}
	aud_drv_dma_close(&aud_state, d->eng);

	aud_state.pcm_ai[dev_id].enabled = 0;
	return 0;
}

int MHAL_AUDIO_ClosePcmIn(u16 dev_id)
{
	int rc;

	if (dev_id >= AUD_AI_DEV_COUNT)
		return -1;
	mutex_lock(&aud_state.api_lock);
	rc = close_pcm_in(dev_id);
	mutex_unlock(&aud_state.api_lock);
	return rc;
}
EXPORT_SYMBOL(MHAL_AUDIO_ClosePcmIn);

int MHAL_AUDIO_StartPcmIn(u16 dev_id)
{
	int rc;

	if (dev_id >= AUD_AI_DEV_COUNT)
		return -1;
	rc = aud_drv_dma_start(&aud_state, aud_ai_devs[dev_id].eng);
	if (rc == 0)
		aud_state.pcm_ai[dev_id].enabled = 1;
	return rc;
}
EXPORT_SYMBOL(MHAL_AUDIO_StartPcmIn);

int MHAL_AUDIO_StopPcmIn(u16 dev_id)
{
	int rc;

	if (dev_id >= AUD_AI_DEV_COUNT)
		return -1;
	rc = aud_drv_dma_stop(&aud_state, aud_ai_devs[dev_id].eng);
	if (rc == 0)
		aud_state.pcm_ai[dev_id].enabled = 0;
	return rc;
}
EXPORT_SYMBOL(MHAL_AUDIO_StopPcmIn);

int MHAL_AUDIO_ReadDataIn(u16 dev_id, void *buf, u32 bytes, u8 block)
{
	int rc;

	if (dev_id >= AUD_AI_DEV_COUNT || !buf)
		return -1;
	rc = aud_drv_dma_read(&aud_state, aud_ai_devs[dev_id].eng,
			      buf, bytes, block != 0U);
	if (rc == -EAGAIN)
		return -2;
	if (rc < 0)
		return -1;
	return rc;
}
EXPORT_SYMBOL(MHAL_AUDIO_ReadDataIn);

int MHAL_AUDIO_IsPcmInXrun(u16 dev_id)
{
	enum aud_engine_id eng;

	if (dev_id >= AUD_AI_DEV_COUNT)
		return 0xff;
	eng = aud_ai_devs[dev_id].eng;
	if (aud_drv_dma_is_xrun(&aud_state, eng)) {
		aud_drv_dma_prepare(&aud_state, eng);
		return 1;
	}
	return 0;
}
EXPORT_SYMBOL(MHAL_AUDIO_IsPcmInXrun);

u8 MHAL_AUDIO_PrepareToRestartPcmIn(u16 dev_id)
{
	enum aud_engine_id eng;

	if (dev_id >= AUD_AI_DEV_COUNT)
		return (u8)-1;
	eng = aud_ai_devs[dev_id].eng;
	if (aud_drv_dma_stop(&aud_state, eng) != 0)
		return (u8)-1;
	return (aud_drv_dma_prepare(&aud_state, eng) == 0) ? 0U : (u8)-1;
}
EXPORT_SYMBOL(MHAL_AUDIO_PrepareToRestartPcmIn);

int MHAL_AUDIO_SetGainIn(u16 dev_id, s16 gain_db, s8 ch)
{
	const struct aud_ai_desc *d;
	u8 i;

	if (dev_id >= AUD_AI_DEV_COUNT)
		return -1;
	d = &aud_ai_devs[dev_id];
	if (d->n_gain == 0U)
		return -1;

	for (i = 0; i < d->n_gain; i++) {
		if (aud_hw_gain_set((enum aud_gain_stage)d->gain[i], (s8)gain_db, ch) != 0)
			return -1;
	}
	return 0;
}
EXPORT_SYMBOL(MHAL_AUDIO_SetGainIn);

int MHAL_AUDIO_SetAdcGain(u16 dev_id, s16 gain_idx, s8 ch)
{
	if (dev_id >= AUD_AI_DEV_COUNT)
		return -1;
	return aud_hw_set_adc_gain(aud_ai_devs[dev_id].adc_in, gain_idx, ch);
}
EXPORT_SYMBOL(MHAL_AUDIO_SetAdcGain);

int MHAL_AUDIO_SetDmicGain(u16 dev_id, s16 gain, s8 ch)
{
	if (dev_id >= AUD_AI_DEV_COUNT || !aud_ai_devs[dev_id].dmic)
		return -1;
	return aud_hw_dmic_set_gain(&aud_state, gain, ch);
}
EXPORT_SYMBOL(MHAL_AUDIO_SetDmicGain);

int MHAL_AUDIO_GetPcmInCurrDataLen(u16 dev_id, u32 *out_len)
{
	if (dev_id >= AUD_AI_DEV_COUNT || !out_len)
		return -1;
	return aud_drv_dma_curr_len(&aud_state, aud_ai_devs[dev_id].eng, out_len);
}
EXPORT_SYMBOL(MHAL_AUDIO_GetPcmInCurrDataLen);

int MHAL_AUDIO_DmaSineGenIn(u16 dev_id, struct mhal_audio_sinegen_cfg cfg)
{
	if (dev_id >= AUD_AI_DEV_COUNT)
		return -1;
	return aud_hw_dma_sinegen(aud_ai_devs[dev_id].eng, cfg);
}
EXPORT_SYMBOL(MHAL_AUDIO_DmaSineGenIn);

/* ---- Playback (AO devices) ---- */

int MHAL_AUDIO_ConfigI2sOut(u16 dev_id, struct mhal_audio_i2s_cfg *cfg)
{
	const struct aud_ao_desc *d;

	if (dev_id >= AUD_AO_DEV_COUNT || !cfg)
		return -1;
	d = &aud_ao_devs[dev_id];
	if (!d->i2s)
		return -1;

	/* Shared RX/TX pins (padmux mode 1) leave no 6-wire TX. */
	if (!i2s_cfg_valid(cfg) ||
	    (cfg->four_wire == 0U && aud_state.pad_i2s_rxtx == 1U))
		return -1;

	apply_routes(d->i2s_route, d->n_i2s_route);
	aud_hw_i2s_configure(&aud_state, AUD_I2S_TX, cfg);
	return 0;
}
EXPORT_SYMBOL(MHAL_AUDIO_ConfigI2sOut);

int MHAL_AUDIO_ConfigPcmOut(u16 dev_id, struct mhal_audio_pcm_cfg *cfg)
{
	const struct aud_ao_desc *d;
	int rc = -1;

	if (dev_id >= AUD_AO_DEV_COUNT || !cfg || cfg->bit_width_id == 1U)
		return -1;
	if (cfg->bit_width_id != 0U)
		return 3;

	d = &aud_ao_devs[dev_id];
	mutex_lock(&aud_state.api_lock);
	if (aud_drv_dma_config_valid(&aud_state.eng[d->eng], cfg)) {
		aud_drv_dma_config(&aud_state, d->eng, cfg, dev_id, cfg->channels, NULL);
		apply_routes(d->route, d->n_route);
		aud_state.pcm_ao[dev_id].rate_hz = cfg->rate_hz;
		aud_state.pcm_ao[dev_id].channels = cfg->channels;
		aud_state.pcm_ao[dev_id].bit_width = 16U;
		rc = 0;
	}
	mutex_unlock(&aud_state.api_lock);
	return rc;
}
EXPORT_SYMBOL(MHAL_AUDIO_ConfigPcmOut);

int MHAL_AUDIO_OpenPcmOut(u16 dev_id)
{
	const struct aud_ao_desc *d;
	int rc = -1;

	if (dev_id >= AUD_AO_DEV_COUNT)
		return -1;
	d = &aud_ao_devs[dev_id];

	mutex_lock(&aud_state.api_lock);
	if (aud_hw_atop_conflicts(&aud_state, d->atop) ||
	    aud_drv_dma_open(&aud_state, d->eng) != 0)
		goto unlock;

	if (d->atop != AUD_ATOP_NONE)
		aud_hw_atop_open(&aud_state, d->atop);
	if (d->i2s)
		aud_hw_i2s_enable(&aud_state, AUD_I2S_TX, true);
	if (d->hdmi)
		aud_hw_hdmi_enable(d->eng, true);
	aud_state.eng[d->eng].dev_id = dev_id;
	rc = aud_drv_dma_prepare(&aud_state, d->eng);
unlock:
	mutex_unlock(&aud_state.api_lock);
	return rc;
}
EXPORT_SYMBOL(MHAL_AUDIO_OpenPcmOut);

static int close_pcm_out(u16 dev_id)
{
	const struct aud_ao_desc *d = &aud_ao_devs[dev_id];

	if (!owns_engine(d->eng, dev_id))
		return -1;
	if (d->hdmi)
		aud_hw_hdmi_enable(d->eng, false);
	if (d->i2s)
		aud_hw_i2s_enable(&aud_state, AUD_I2S_TX, false);
	if (d->atop != AUD_ATOP_NONE && !atop_in_use(d->atop, d->eng))
		aud_hw_atop_close(&aud_state, d->atop);
	aud_drv_dma_close(&aud_state, d->eng);

	aud_state.pcm_ao[dev_id].enabled = 0;
	return 0;
}

int MHAL_AUDIO_ClosePcmOut(u16 dev_id)
{
	int rc;

	if (dev_id >= AUD_AO_DEV_COUNT)
		return -1;
	mutex_lock(&aud_state.api_lock);
	rc = close_pcm_out(dev_id);
	mutex_unlock(&aud_state.api_lock);
	return rc;
}
EXPORT_SYMBOL(MHAL_AUDIO_ClosePcmOut);

int MHAL_AUDIO_StartPcmOut(u16 dev_id)
{
	int rc;

	if (dev_id >= AUD_AO_DEV_COUNT)
		return -1;
	rc = aud_drv_dma_start(&aud_state, aud_ao_devs[dev_id].eng);
	if (rc == 0)
		aud_state.pcm_ao[dev_id].enabled = 1;
	return rc;
}
EXPORT_SYMBOL(MHAL_AUDIO_StartPcmOut);

int MHAL_AUDIO_StopPcmOut(u16 dev_id)
{
	int rc;

	if (dev_id >= AUD_AO_DEV_COUNT)
		return -1;
	rc = aud_drv_dma_stop(&aud_state, aud_ao_devs[dev_id].eng);
	if (rc == 0)
		aud_state.pcm_ao[dev_id].enabled = 0;
	return rc;
}
EXPORT_SYMBOL(MHAL_AUDIO_StopPcmOut);

int MHAL_AUDIO_PausePcmOut(u16 dev_id)
{
	if (dev_id >= AUD_AO_DEV_COUNT)
		return -1;
	return aud_drv_dma_pause(&aud_state, aud_ao_devs[dev_id].eng);
}
EXPORT_SYMBOL(MHAL_AUDIO_PausePcmOut);

int MHAL_AUDIO_ResumePcmOut(u16 dev_id)
{
	if (dev_id >= AUD_AO_DEV_COUNT)
		return -1;
	return aud_drv_dma_resume(&aud_state, aud_ao_devs[dev_id].eng);
}
EXPORT_SYMBOL(MHAL_AUDIO_ResumePcmOut);

int MHAL_AUDIO_WriteDataOut(u16 dev_id, void *buf, u32 bytes, u8 block)
{
	int rc;

	if (dev_id >= AUD_AO_DEV_COUNT || !buf)
		return -1;
	rc = aud_drv_dma_write(&aud_state, aud_ao_devs[dev_id].eng,
			       buf, bytes, block != 0U);
	if (rc == -EAGAIN)
		return -2;
	if (rc < 0)
		return -1;
	return rc;
}
EXPORT_SYMBOL(MHAL_AUDIO_WriteDataOut);

int MHAL_AUDIO_IsPcmOutXrun(u16 dev_id)
{
	enum aud_engine_id eng;

	if (dev_id >= AUD_AO_DEV_COUNT)
		return 0xff;
	eng = aud_ao_devs[dev_id].eng;
	if (aud_drv_dma_is_xrun(&aud_state, eng)) {
		aud_drv_dma_prepare(&aud_state, eng);
		return 1;
	}
	return 0;
}
EXPORT_SYMBOL(MHAL_AUDIO_IsPcmOutXrun);

u8 MHAL_AUDIO_PrepareToRestartPcmOut(u16 dev_id)
{
	enum aud_engine_id eng;

	if (dev_id >= AUD_AO_DEV_COUNT)
		return (u8)-1;
	eng = aud_ao_devs[dev_id].eng;
	if (aud_drv_dma_stop(&aud_state, eng) != 0)
		return (u8)-1;
	return (aud_drv_dma_prepare(&aud_state, eng) == 0) ? 0U : (u8)-1;
}
EXPORT_SYMBOL(MHAL_AUDIO_PrepareToRestartPcmOut);

int MHAL_AUDIO_SetGainOut(u16 dev_id, s16 gain_db, s8 ch, u32 fading)
{
	const struct aud_ao_desc *d;
	u8 i;

	if (dev_id >= AUD_AO_DEV_COUNT)
		return -1;
	d = &aud_ao_devs[dev_id];
	if (d->n_gain == 0U)
		return -1;

	/* A stage takes its fading before its gain. */
	for (i = 0; i < d->n_gain; i++) {
		enum aud_gain_stage st = (enum aud_gain_stage)d->gain[i];

		if (aud_hw_gain_set_fading(st, ch, (u8)fading) != 0 ||
		    aud_hw_gain_set(st, (s8)gain_db, ch) != 0)
			return -1;
	}
	return 0;
}
EXPORT_SYMBOL(MHAL_AUDIO_SetGainOut);

int MHAL_AUDIO_SetSrcGain(u16 dev_id, s16 gain_db, s8 ch)
{
	if (dev_id >= AUD_AO_DEV_COUNT)
		return -1;
	return aud_hw_gain_set(AUD_GAIN_SRC, (s8)gain_db, ch);
}
EXPORT_SYMBOL(MHAL_AUDIO_SetSrcGain);

int MHAL_AUDIO_GetPcmOutCurrDataLen(u16 dev_id, u32 *out_len)
{
	if (dev_id >= AUD_AO_DEV_COUNT || !out_len)
		return -1;
	return aud_drv_dma_curr_len(&aud_state, aud_ao_devs[dev_id].eng, out_len);
}
EXPORT_SYMBOL(MHAL_AUDIO_GetPcmOutCurrDataLen);

int MHAL_AUDIO_GetPcmOutStartPts(u16 dev_id, u64 *out_pts)
{
	if (dev_id >= AUD_AO_DEV_COUNT || !out_pts)
		return -1;
	return aud_drv_dma_start_pts(&aud_state, aud_ao_devs[dev_id].eng, out_pts);
}
EXPORT_SYMBOL(MHAL_AUDIO_GetPcmOutStartPts);

int MHAL_AUDIO_DmaSineGenOut(u16 dev_id, struct mhal_audio_sinegen_cfg cfg)
{
	if (dev_id >= AUD_AO_DEV_COUNT)
		return -1;
	return aud_hw_dma_sinegen(aud_ao_devs[dev_id].eng, cfg);
}
EXPORT_SYMBOL(MHAL_AUDIO_DmaSineGenOut);

/* ---- Amplifier and reader swap ---- */

int MHAL_AUDIO_AmpEnable(u8 enable, s8 ch)
{
	aud_drv_amp_enable(&aud_state, enable != 0U, ch);
	return 0;
}
EXPORT_SYMBOL(MHAL_AUDIO_AmpEnable);

int MHAL_AUDIO_DmaRdSwap(u8 sel)
{
	aud_hw_dmard_swap(sel);
	return 0;
}
EXPORT_SYMBOL(MHAL_AUDIO_DmaRdSwap);
