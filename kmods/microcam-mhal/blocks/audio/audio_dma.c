// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * DMA ring management, IRQ handling, copy loops, device-tree parsing, and
 * amplifier GPIO glue for the AUDIO ("bach") block on SigmaStar SSC8836.
 *
 * Specification: docs/firmware/components/audio.md §5.5-§5.7.
 */
#include <linux/ktime.h>
#include <linux/clk.h>
#include <linux/errno.h>
#include <linux/interrupt.h>
#include <linux/ioport.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/string.h>
#include <linux/semaphore.h>
#include <microcam_linux.h>

#include "audio_priv.h"

struct aud_ctx aud_state = {
	.api_lock = __MUTEX_INITIALIZER(aud_state.api_lock),
};

static const char *const eng_irq_names[AUD_ENG_COUNT] = {
	[AUD_ENG_WR1] = "aio_dma0",
	[AUD_ENG_WR2] = "aio_dma1",
	[AUD_ENG_RD1] = "aio_dma2",
	[AUD_ENG_RD2] = "aio_dma3",
};

/* ---- Padmux driver mode translation (audio.md §5.7) ---- */

struct aud_pad_map {
	u32 puse;
	u32 base;
	u32 count;
};

static u32 map_padmux_mode(u32 raw, u32 base, u32 count)
{
	if (raw >= base && raw < base + count)
		return (raw - base) + 1U;
	return 0U;
}

static void load_padmux_from_driver(struct aud_ctx *c)
{
	/* In the order of enum aud_pins. */
	static const struct aud_pad_map maps[5] = {
		{ AUD_PUSE_MCK,        0x0F3U,  7U },
		{ AUD_PUSE_I2S_RX_BCK, 0x0FAU, 11U },
		{ AUD_PUSE_I2S_TX_BCK, 0x105U, 10U },
		{ AUD_PUSE_I2S_BCK,    0x10FU,  7U },
		{ AUD_PUSE_DMIC_CLK,   0x11FU, 10U },
	};
	u32 *const dst[5] = {
		&c->pad_mck, &c->pad_i2s_rx, &c->pad_i2s_tx,
		&c->pad_i2s_rxtx, &c->pad_dmic,
	};
	size_t i;

	for (i = 0; i < ARRAY_SIZE(maps); i++) {
		u32 raw = (u32)mhal_padmux_getmode(maps[i].puse);

		*dst[i] = map_padmux_mode(raw, maps[i].base, maps[i].count);
	}
}

/* ---- Amplifier GPIO control (audio.md §5.6) ---- */

void aud_drv_amp_enable(struct aud_ctx *c, bool enable, s8 ch)
{
	int level;

	if (ch < 0 || ch >= (s8)AUD_AMP_CH_COUNT) {
		pr_err("mhal-audio: invalid amplifier channel %d\n", (int)ch);
		return;
	}
	if (!c->amp_valid[ch] || !mhal_line_ok(&c->amp[ch]))
		return;

	level = enable ? (int)c->amp_active[ch] : (c->amp_active[ch] ? 0 : 1);
	mhal_line_out(&c->amp[ch], level);
	c->amp_on[ch] = enable;
}


/* ---- Device-tree parsing and clock bring-up (audio.md §5.6) ---- */

static void parse_amp_gpios(struct aud_ctx *c, struct device_node *np)
{
	int i;

	mhal_amp_lines(np, c->amp, c->amp_active, AUD_PUSE_AMP_PWR);
	for (i = 0; i < (int)AUD_AMP_CH_COUNT; i++)
		c->amp_valid[i] = mhal_line_ok(&c->amp[i]);
}

static void enable_audio_clock(struct aud_ctx *c, struct device_node *np)
{
	struct clk *clk = of_clk_get(np, 0);

	if (IS_ERR_OR_NULL(clk))
		return;
	if (clk_prepare_enable(clk) != 0) {
		pr_err("mhal-audio: failed to enable audio clock\n");
		clk_put(clk);
		return;
	}
	c->clk = clk;
}

struct dt_key {
	const char *key;
	u32 *dst;
};

static void parse_audio_dt(struct aud_ctx *c)
{
	struct device_node *np;
	struct resource irq_res;
	u32 bck_raw[4];
	u32 val;
	int i;

	c->irq_num = 0;
	for (i = 0; i < (int)AUD_AMP_CH_COUNT; i++) {
		c->amp[i] = MHAL_LINE_NONE;
		c->amp_active[i] = 1;
		c->amp_valid[i] = false;
	}
	c->pad_dmic = 5;
	c->pad_i2s_tx = 6;
	c->pad_i2s_rx = 7;
	c->pad_mck = 7;
	c->pad_i2s_rxtx = 0;
	c->keep_i2s_clk = 0;
	c->adc23_mode = 2;
	c->dmic_bck[0] = 7;
	c->dmic_bck[1] = 12;
	c->dmic_bck[2] = 15;
	c->dmic_bck[3] = 16;
	memset(&c->tdm_rx, 0, sizeof(c->tdm_rx));
	memset(&c->tdm_tx, 0, sizeof(c->tdm_tx));

	np = of_find_compatible_node(NULL, NULL, "sstar,audio");
	if (!np) {
		pr_err("mhal-audio: device-tree node sstar,audio missing\n");
		return;
	}

	memset(&irq_res, 0, sizeof(irq_res));
	if (of_irq_to_resource(np, 0, &irq_res) > 0)
		c->irq_num = (unsigned int)irq_res.start;

	parse_amp_gpios(c, np);

	/* Optional keys: a key the tree lacks leaves its default. Pins in the order of enum aud_pins. */
	{
		const struct dt_key pins[] = {
			{ "i2smck-padmux", &c->pad_mck },
			{ "i2s-rx-padmux", &c->pad_i2s_rx },
			{ "i2s-tx-padmux", &c->pad_i2s_tx },
			{ "i2s-trx-shared-padmux", &c->pad_i2s_rxtx },
			{ "digmic-padmux", &c->pad_dmic },
		};
		const struct dt_key i2s[] = {
			{ "keep-i2s-clk", &c->keep_i2s_clk },
			{ "i2s-rx-tdm-ws-pgm", &c->tdm_rx.ws_pgm },
			{ "i2s-rx-tdm-ws-width", &c->tdm_rx.ws_width },
			{ "i2s-rx-tdm-ws-inv", &c->tdm_rx.ws_inv },
			{ "i2s-tx-tdm-ws-pgm", &c->tdm_tx.ws_pgm },
			{ "i2s-tx-tdm-ws-width", &c->tdm_tx.ws_width },
			{ "i2s-tx-tdm-ws-inv", &c->tdm_tx.ws_inv },
			{ "i2s-tx-tdm-active-slot", &c->tdm_tx.tx_active_slot },
		};

		/* With 4.9's padmux driver active, the pins come from it; else, and always on 7.3, from the tree. */
		if (mhal_pads_by_block() && mhal_padmux_active())
			load_padmux_from_driver(c);
		else
			for (i = 0; i < (int)ARRAY_SIZE(pins); i++)
				of_property_read_u32(np, pins[i].key, pins[i].dst);
		for (i = 0; i < (int)ARRAY_SIZE(i2s); i++)
			of_property_read_u32(np, i2s[i].key, i2s[i].dst);
		of_property_read_u32_array(np, "i2s-rx-tdm-ch-swap", c->tdm_rx.ch_swap, 2);
		of_property_read_u32_array(np, "i2s-tx-tdm-ch-swap", c->tdm_tx.ch_swap, 2);
	}

	if (of_property_read_u32(np, "dmic-bck-mode-8k", &bck_raw[0]) == 0 &&
	    of_property_read_u32(np, "dmic-bck-mode-16k", &bck_raw[1]) == 0 &&
	    of_property_read_u32(np, "dmic-bck-mode-32k", &bck_raw[2]) == 0 &&
	    of_property_read_u32(np, "dmic-bck-mode-48k", &bck_raw[3]) == 0) {
		for (i = 0; i < 4; i++)
			c->dmic_bck[i] = (u8)bck_raw[i];
	}

	if (of_property_read_u32(np, "adc23-mode", &val) == 0)
		c->adc23_mode = (u8)val;

	enable_audio_clock(c, np);
	of_node_put(np);
}

static void init_amp_pads(struct aud_ctx *c)
{
	int i;

	if (mhal_padmux_active())
		return;
	for (i = 0; i < (int)AUD_AMP_CH_COUNT; i++) {
		if (c->amp_valid[i] && mhal_line_ok(&c->amp[i]))
			mhal_line_gpio_mode(&c->amp[i]);
	}
}

int aud_drv_init(struct aud_ctx *c)
{
	int i;

	parse_audio_dt(c);
	init_amp_pads(c);

	memset(c->dmic_gain, 0, sizeof(c->dmic_gain));
	c->dmic_rate_hz = 0;
	c->atop_linein = false;
	c->atop_micin = false;
	c->atop_dac = false;
	c->pad_tx_on = false;
	c->pad_rx_on = false;
	memset(c->i2s, 0, sizeof(c->i2s));
	/* A port drives its bit clock until it is configured as a slave. */
	c->i2s[AUD_I2S_RX].master = true;
	c->i2s[AUD_I2S_TX].master = true;

	aud_hw_init_defaults(c);

	for (i = 0; i < AUD_ENG_COUNT; i++) {
		struct aud_dma_ring *r = &c->eng[i];

		memset(r, 0, sizeof(*r));
		r->id = (enum aud_engine_id)i;
		r->is_reader = (i == AUD_ENG_RD1 || i == AUD_ENG_RD2);
		r->state = AUD_RING_IDLE;
		r->cond = AUD_COND_INIT;
		spin_lock_init(&r->lock);
		sema_init(&r->sem, 0);
		aud_hw_dma_int_ctrl(r->id, false, false);
	}

	return 0;
}

void aud_drv_deinit(struct aud_ctx *c)
{
	int ch;

	for (ch = 0; ch < AUD_AMP_CH_COUNT; ch++) {
		if (c->amp_on[ch])
			aud_drv_amp_enable(c, false, ch);
	}
	for (ch = 0; ch < AUD_AMP_CH_COUNT; ch++)
		mhal_line_put(&c->amp[ch]);
	if (c->clk) {
		clk_disable_unprepare(c->clk);
		clk_put(c->clk);
		c->clk = NULL;
	}
}

/* ---- Monotonic timestamp helper (µs) ---- */

static u64 now_mono_us(void)
{
	struct timespec64 ts;

	ktime_get_raw_ts64(&ts);
	return (u64)ts.tv_sec * 1000000ULL + (u64)(ts.tv_nsec / 1000L);
}

/* ---- Shared DMA IRQ handler (SPI 0x4A; audio.md §5.5) ---- */

static irqreturn_t aud_dma_irq_handler(int irq, void *dev_id)
{
	struct aud_dma_ring *r = dev_id;
	unsigned long flags;
	bool trig_hit = false, bound_hit = false;
	bool trig_en = false, bound_en = false;

	(void)irq;
	if (!r)
		return IRQ_NONE;

	spin_lock_irqsave(&r->lock, flags);
	aud_hw_dma_get_flags(r->id, &trig_hit, &bound_hit);
	aud_hw_dma_int_get(r->id, &trig_en, &bound_en);

	if (!(trig_hit && trig_en) && !(bound_hit && bound_en)) {
		spin_unlock_irqrestore(&r->lock, flags);
		return IRQ_NONE;
	}

	if (r->state != AUD_RING_RUNNING) {
		pr_err("mhal-audio: unexpected IRQ on engine %d in state %d\n",
		       (int)r->id, (int)r->state);
		aud_hw_dma_int_ctrl(r->id, false, false);
		spin_unlock_irqrestore(&r->lock, flags);
		return IRQ_HANDLED;
	}

	if (bound_hit && bound_en) {
		aud_hw_dma_int_ctrl(r->id, false, false);
		aud_hw_dma_enable(r->id, false);
		r->start_pts_us = 0;
		r->state = AUD_RING_STOPPED;
		r->cond = r->is_reader ? AUD_COND_EMPTY : AUD_COND_FULL;
	} else if (trig_hit && trig_en) {
		/* Hand off to boundary interrupt until copy path restores margin. */
		aud_hw_dma_int_ctrl(r->id, false, true);
		r->cond = r->is_reader ? AUD_COND_UNDERRUN : AUD_COND_OVERRUN;
		up(&r->sem);
	}

	spin_unlock_irqrestore(&r->lock, flags);
	return IRQ_HANDLED;
}

/* ---- Sample copy between the caller's buffer and the ring (audio.md §5.5) ---- */

/*
 * The ring holds interleaved 16-bit frames. A caller's planar buffer of @total bytes holds
 * one plane per channel; @done bytes of it are already moved, @bytes move now.
 */
static void copy_frames(const struct aud_dma_ring *r, u8 *ring, u8 *user,
			u32 done, u32 total, u32 bytes, bool to_ring)
{
	u32 n = r->dma_channels, frames, k, f;

	if (r->interleaved || n <= 1U) {
		if (to_ring)
			memcpy(ring, user + done, bytes);
		else
			memcpy(user + done, ring, bytes);
		return;
	}

	frames = bytes / (n * 2U);
	for (k = 0; k < n; k++) {
		u8 *plane = user + k * (total / n) + done / n;

		for (f = 0; f < frames; f++) {
			u8 *slot = ring + (f * n + k) * 2U;

			if (to_ring)
				memcpy(slot, plane + f * 2U, 2);
			else
				memcpy(plane + f * 2U, slot, 2);
		}
	}
}

/* ---- Ring transfer core (audio.md §5.5) ---- */

static u32 ring_avail_bytes(const struct aud_dma_ring *r)
{
	u32 lvl = aud_hw_dma_level_bytes(r->id);

	if (r->is_reader) {
		u32 used = lvl + r->pending_rem;

		return (r->buf_bytes > used) ? (r->buf_bytes - used) : 0U;
	}

	return (lvl > r->pending_rem) ? (lvl - r->pending_rem) : 0U;
}

static u32 transfer_ring_chunk(struct aud_dma_ring *r, u8 *caller_base,
			       u32 done_bytes, u32 total_req_bytes,
			       u32 req_bytes)
{
	unsigned long flags;
	u32 lvl, copy_bytes, trig_total, trig_aligned;
	u8 *ring_ptr;

	spin_lock_irqsave(&r->lock, flags);
	lvl = aud_hw_dma_level_bytes(r->id);

	if (r->is_reader) {
		u32 used = lvl + r->pending_rem;
		u32 free_b = (r->buf_bytes > used) ? (r->buf_bytes - used) : 0U;

		if (r->cond == AUD_COND_EMPTY) {
			spin_unlock_irqrestore(&r->lock, flags);
			return 0U;
		}
		copy_bytes = (req_bytes <= free_b) ? req_bytes : free_b;
		if (copy_bytes == 0U) {
			spin_unlock_irqrestore(&r->lock, flags);
			return 0U;
		}
		ring_ptr = r->buf_virt + r->sw_pos;
		copy_frames(r, ring_ptr, caller_base, done_bytes, total_req_bytes,
			    copy_bytes, true);
		mc_miu_flush();
	} else {
		u32 avail_b = (lvl > r->pending_rem) ?
			      (lvl - r->pending_rem) : 0U;

		if (r->cond == AUD_COND_FULL) {
			spin_unlock_irqrestore(&r->lock, flags);
			return 0U;
		}
		copy_bytes = (req_bytes <= avail_b) ? req_bytes : avail_b;
		if (copy_bytes == 0U) {
			spin_unlock_irqrestore(&r->lock, flags);
			return 0U;
		}
		ring_ptr = r->buf_virt + r->sw_pos;
		copy_frames(r, ring_ptr, caller_base, done_bytes, total_req_bytes,
			    copy_bytes, false);
	}

	r->sw_pos += copy_bytes;
	if (r->sw_pos >= r->buf_bytes)
		r->sw_pos -= r->buf_bytes;

	/* Accumulate sub-16-byte remainders across transfers. */
	trig_total = copy_bytes + r->pending_rem;
	trig_aligned = trig_total & ~(AUD_MIU_UNIT_BYTES - 1U);
	r->pending_rem = trig_total - trig_aligned;

	if (trig_aligned > 0U)
		aud_hw_dma_trigger_bytes(r->id, trig_aligned);

	if (r->cond == AUD_COND_INIT) {
		aud_hw_dma_clear_int(r->id);
		r->cond = AUD_COND_NORMAL;
	}

	/* Re-arm threshold IRQ when ring level crosses one-period margin. */
	if (r->state == AUD_RING_RUNNING) {
		if (r->is_reader) {
			if (lvl + trig_aligned >= r->buf_bytes - r->period_bytes) {
				r->cond = AUD_COND_NORMAL;
				aud_hw_dma_int_ctrl(r->id, true, false);
			}
		} else {
			if (lvl < r->period_bytes + trig_aligned) {
				r->cond = AUD_COND_NORMAL;
				aud_hw_dma_int_ctrl(r->id, true, false);
			}
		}
	}

	spin_unlock_irqrestore(&r->lock, flags);
	return copy_bytes;
}

/* Sleeps until a whole period is free to move; answers the room in bytes or an error. */
static int wait_for_period(struct aud_dma_ring *r)
{
	for (;;) {
		u32 room = ring_avail_bytes(r);

		if (room >= r->period_bytes)
			return (int)room;
		if (r->state == AUD_RING_STOPPED)
			return -EPIPE;
		if (r->state != AUD_RING_RUNNING && r->state != AUD_RING_READY &&
		    r->state != AUD_RING_PAUSED)
			return -EBADFD;
		if (down_timeout(&r->sem, msecs_to_jiffies(AUD_WAIT_TIMEOUT_MS)) != 0)
			return -ETIME;
	}
}

/* ---- DMA engine lifecycle operations ---- */

bool aud_drv_dma_config_valid(const struct aud_dma_ring *r,
			      const struct mhal_audio_pcm_cfg *cfg)
{
	return !r->irq_registered && cfg->dma_virt && cfg->channels &&
	       cfg->period_bytes <= cfg->buf_bytes &&
	       aud_hw_dma_buf_valid(cfg->dma_phys, cfg->buf_bytes) &&
	       aud_hw_dma_rate_valid(r->id, cfg->rate_hz);
}

void aud_drv_dma_config(struct aud_ctx *c, enum aud_engine_id eng,
			const struct mhal_audio_pcm_cfg *cfg,
			u16 dev_id, u16 dma_ch, const struct aud_mch_rule *mch)
{
	struct aud_dma_ring *r = &c->eng[eng];

	aud_hw_dma_set_mono(eng, cfg->channels == 1U);
	aud_hw_dma_set_buf(eng, cfg->dma_phys, cfg->buf_bytes);
	if (r->is_reader) {
		aud_hw_dma_set_threshold(eng, cfg->buf_bytes - cfg->period_bytes);
	} else {
		/* A capture period of 0 leaves the threshold at 0. */
		aud_hw_dma_set_threshold(eng, cfg->period_bytes ? cfg->period_bytes + 64U : 0U);
		aud_hw_dma_set_mch(eng, mch);
	}

	r->dev_id = dev_id;
	r->dma_channels = dma_ch;
	r->interleaved = cfg->interleaved;
	r->frame_bytes = (u32)dma_ch * sizeof(u16);
	r->buf_virt = cfg->dma_virt;
	r->buf_bytes = cfg->buf_bytes;
	r->period_bytes = cfg->period_bytes;
	r->configured = true;
	r->state = AUD_RING_CONFIGURED;
}

int aud_drv_dma_open(struct aud_ctx *c, enum aud_engine_id eng)
{
	struct aud_dma_ring *r = &c->eng[eng];
	int rc;

	if (!r->configured || r->state != AUD_RING_CONFIGURED)
		return -1;

	rc = request_threaded_irq(c->irq_num, aud_dma_irq_handler, NULL,
				  IRQF_SHARED, eng_irq_names[eng], r);
	if (rc != 0) {
		return -1;
	}
	r->irq_registered = true;

	aud_hw_dma_set_rate(eng, r->is_reader ? c->pcm_ao[r->dev_id].rate_hz :
					       c->pcm_ai[r->dev_id].rate_hz);

	r->state = AUD_RING_OPEN;
	return 0;
}

int aud_drv_dma_prepare(struct aud_ctx *c, enum aud_engine_id eng)
{
	struct aud_dma_ring *r = &c->eng[eng];
	unsigned long flags;

	if (!r->irq_registered)
		return -1;
	if (r->state != AUD_RING_OPEN &&
	    r->state != AUD_RING_IDLE &&
	    r->state != AUD_RING_READY &&
	    r->state != AUD_RING_STOPPED)
		return -1;

	spin_lock_irqsave(&r->lock, flags);
	aud_hw_dma_int_ctrl(eng, false, false);
	r->cond = AUD_COND_INIT;
	r->sw_pos = 0U;
	r->pending_rem = 0U;
	r->start_pts_us = 0ULL;
	if (r->buf_virt && r->buf_bytes)
		memset(r->buf_virt, 0, r->buf_bytes);
	spin_unlock_irqrestore(&r->lock, flags);

	aud_hw_dma_reset(eng);
	r->state = AUD_RING_READY;
	return 0;
}

int aud_drv_dma_start(struct aud_ctx *c, enum aud_engine_id eng)
{
	struct aud_dma_ring *r = &c->eng[eng];
	unsigned long flags;

	if (r->state != AUD_RING_READY)
		return -1;

	spin_lock_irqsave(&r->lock, flags);
	if (!r->is_reader)
		mc_miu_flush();
	aud_hw_dma_clear_int(eng);
	aud_hw_dma_enable(eng, true);
	r->state = AUD_RING_RUNNING;
	if (r->is_reader)
		r->start_pts_us = now_mono_us();
	aud_hw_dma_int_ctrl(eng, true, false);
	spin_unlock_irqrestore(&r->lock, flags);
	return 0;
}

int aud_drv_dma_stop(struct aud_ctx *c, enum aud_engine_id eng)
{
	struct aud_dma_ring *r = &c->eng[eng];
	unsigned long flags;

	if (!r->irq_registered)
		return -1;

	spin_lock_irqsave(&r->lock, flags);
	aud_hw_dma_int_ctrl(eng, false, false);
	aud_hw_dma_enable(eng, false);
	r->start_pts_us = 0ULL;
	r->state = AUD_RING_IDLE;
	spin_unlock_irqrestore(&r->lock, flags);

	aud_hw_dma_reset(eng);
	return 0;
}

int aud_drv_dma_pause(struct aud_ctx *c, enum aud_engine_id eng)
{
	struct aud_dma_ring *r = &c->eng[eng];

	if (!r->is_reader || r->state != AUD_RING_RUNNING)
		return -1;
	aud_hw_dma_enable(eng, false);
	r->state = AUD_RING_PAUSED;
	return 0;
}

int aud_drv_dma_resume(struct aud_ctx *c, enum aud_engine_id eng)
{
	struct aud_dma_ring *r = &c->eng[eng];

	if (!r->is_reader || r->state != AUD_RING_PAUSED)
		return -1;
	aud_hw_dma_enable(eng, true);
	r->state = AUD_RING_RUNNING;
	return 0;
}

int aud_drv_dma_close(struct aud_ctx *c, enum aud_engine_id eng)
{
	struct aud_dma_ring *r = &c->eng[eng];

	if (!r->irq_registered)
		return -1;

	free_irq(c->irq_num, r);
	r->irq_registered = false;
	r->state = AUD_RING_IDLE;
	r->configured = false;
	return 0;
}

int aud_drv_dma_is_xrun(struct aud_ctx *c, enum aud_engine_id eng)
{
	return (c->eng[eng].state == AUD_RING_STOPPED) ? 1 : 0;
}

/*
 * Moves whole frames between the caller's buffer and the ring, as far as the ring allows:
 * capture reads them out, playback writes them in. Answers the bytes moved or an error.
 */
static int ring_move(struct aud_dma_ring *r, u8 *user, u32 bytes, bool block)
{
	u32 fb = r->frame_bytes, want, room, done = 0U;

	if (bytes == 0U)
		return 0;
	if (r->state == AUD_RING_STOPPED)
		return -EPIPE;
	if (r->state != AUD_RING_READY && r->state != AUD_RING_RUNNING &&
	    r->state != AUD_RING_PAUSED)
		return -EBADFD;
	if (fb == 0U)
		return -EINVAL;

	want = bytes / fb * fb;
	room = ring_avail_bytes(r) / fb * fb;
	while (done < want) {
		u32 chunk = min3(want - done, room, r->buf_bytes - r->sw_pos) / fb * fb;
		u32 moved;

		if (room == 0U) {
			int rc;

			if (!block)
				return -EAGAIN;
			rc = wait_for_period(r);
			if (rc < 0)
				return rc;
			room = (u32)rc / fb * fb;
			continue;
		}
		if (chunk == 0U)
			break;
		moved = transfer_ring_chunk(r, user, done, bytes, chunk);
		if (moved == 0U)
			return -EAGAIN;
		done += moved;
		room -= min(room, moved);
	}
	return (int)done;
}

int aud_drv_dma_read(struct aud_ctx *c, enum aud_engine_id eng,
		     void *dst, u32 bytes, bool block)
{
	return ring_move(&c->eng[eng], dst, bytes, block);
}

int aud_drv_dma_write(struct aud_ctx *c, enum aud_engine_id eng,
		      const void *src, u32 bytes, bool block)
{
	return ring_move(&c->eng[eng], (u8 *)src, bytes, block);
}

int aud_drv_dma_curr_len(struct aud_ctx *c, enum aud_engine_id eng, u32 *out)
{
	struct aud_dma_ring *r = &c->eng[eng];
	unsigned long flags;
	u32 len;

	if (!out)
		return -1;
	spin_lock_irqsave(&r->lock, flags);
	len = aud_hw_dma_level_bytes(eng);
	spin_unlock_irqrestore(&r->lock, flags);
	*out = len;
	return 0;
}

int aud_drv_dma_start_pts(struct aud_ctx *c, enum aud_engine_id eng, u64 *out)
{
	if (!out)
		return -1;
	*out = c->eng[eng].start_pts_us;
	return 0;
}
