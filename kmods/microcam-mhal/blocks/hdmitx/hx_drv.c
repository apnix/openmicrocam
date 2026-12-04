// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * HDMI transmitter output: the state the callers set, how each part of it
 * reaches the hardware, the hot-plug poll and the output thread that reads
 * the EDID and starts the picture once a sink is there.
 * Specification: docs/firmware/components/mhal-hdmitx.md §4.5, §5.
 */
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/kthread.h>
#include <linux/sched.h>
#include <linux/string.h>
#include <linux/mutex.h>
#include <microcam_linux.h>

#include "hdmitx.h"

#define POLL_MS		100

struct hx_dev hx = {
	.hpd_detect = true,
};

/* What the caller and the sink have set goes back to the power-on values. */
static void hx_defaults(void)
{
	hx.mode = HX_DVI;
	hx.sink_mode = HX_DVI;
	hx.in_color = HX_RGB;
	hx.out_color = HX_RGB;
	hx.depth = HX_CD_24;
	hx.timing = HX_T_720x480P60;
	hx.aspect = 1;
	hx.scan = 0;
	hx.afd = 0;
	hx.afd_on = false;
	hx.afd_valid = 1;
	hx.colorimetry = 0;
	hx.ext_colorimetry = 0;
	hx.vs_fmt = 0;
	hx.vs_3d = 0;
	hx.vs_vic = 0;
	hx.audio_rate = 3;
	hx.audio_ch = 2;
	hx.audio_coding = 0;
	hx.force_mode = false;
	hx.force_color = false;
	hx.color_pending = false;
	hx.pending_color = HX_RGB;
	hx.video_on = false;
	hx.avmute = false;
	hx.fsm = HX_FSM_PENDING;
	hx.rx_status = 0;
	hx.edid_ready = false;
	hx.edid_pending = true;
	hx.rx_valid = false;
	hx.suspended = false;
	hx_ddc_delay = hx_ddc_count_for(100);
	hx.sink = (struct hx_sink){ 0 };
	hx_forget_user_pkts();
	hx_drive_forget();
}

void hx_lock(void)
{
	mutex_lock(&hx.lock);
}

void hx_unlock(void)
{
	mutex_unlock(&hx.lock);
}

/* ---- events of the output thread ---- */

void hx_post(u32 ev)
{
	unsigned long flags;

	spin_lock_irqsave(&hx.ev_lock, flags);
	hx.events |= ev;
	spin_unlock_irqrestore(&hx.ev_lock, flags);
	wake_up(&hx.wq);
}

static u32 take_events(void)
{
	unsigned long flags;
	u32 ev;

	spin_lock_irqsave(&hx.ev_lock, flags);
	ev = hx.events;
	hx.events = 0;
	spin_unlock_irqrestore(&hx.ev_lock, flags);
	return ev;
}

/* ---- colour ---- */

/* Colour conversion for a pair, or -1 when the block cannot convert it. */
static int csc_for(u8 in, u8 out)
{
	if (in == out && (in == HX_RGB || in == HX_YUV444))
		return 0;
	if (in == HX_RGB && out == HX_YUV444)
		return 4;
	if (in == HX_YUV444 && out == HX_RGB)
		return 2;
	return -1;
}

/*
 * Colour conversion and the AVI infoframe that announces the output colour.
 * With the picture off, the black the block sends is RGB. A non-RGB output
 * waits until the sink has shown it speaks HDMI.
 */
void hx_apply_color(void)
{
	int sel;

	if (hx.out_color != HX_RGB && !(hx.sink_mode & 2) && !hx.force_color) {
		hx.color_pending = true;
		hx.pending_color = hx.out_color;
		pr_debug("hdmitx: sink not known as HDMI, RGB only\n");
		return;
	}
	hx.color_pending = false;
	sel = csc_for(hx.video_on ? hx.in_color : HX_RGB, hx.out_color);
	if (sel >= 0)
		hx_csc(sel);
	hx_send_avi();
}

/* ---- picture, sound, mutes ---- */

void hx_set_video(bool on)
{
	hx.video_on = on;
	hx_apply_color();
	hx_video_mute(!on);
}

/* The audio infoframe, then clock regeneration, samples and the infoframe on or off together. */
static void audio_stream(bool on)
{
	if (on)
		hx_send_aud();
	hx_pkt_enable(HX_PK_ACR | HX_PK_ASAMPLE | HX_PK_AUDIF, on);
}

/* IEC 60958 channel status bytes 0..5: PCM or not, the layout, the rate code. */
void hx_channel_status(void)
{
	hx_wr(HX_DTOP, 0x21, hx.audio_coding ? 0x02 : 0x00);
	hx_wr(HX_DTOP, 0x22, ((u16)hx_acr_tab[hx.audio_rate & 7].cs_rate << 8) | (hx.audio_ch == 8 ? 0x80 : 0x20));
	hx_wr(HX_DTOP, 0x23, 0);
}

void hx_set_audio(bool on)
{
	hx_audio_mute(!on);
	audio_stream(on);
	hx_channel_status();
}

void hx_set_avmute(bool on)
{
	if (hx.avmute_ctrl_off)
		return;
	hx.avmute = on;
	hx_avmute_bit(on);
}

void hx_set_tmds(bool on)
{
	if (hx.tmds_ctrl_off)
		return;
	hx_tmds(on);
}

/* ---- output mode, timing, audio clock ---- */

/* HDMI or DVI framing; HDMI also announces the source in the SPD infoframe. */
void hx_apply_mode(void)
{
	bool hdmi = hx.mode >= HX_HDMI;

	hx_hdmi_bit(hdmi);
	if (!hdmi)
		return;
	hx_pkt_enable(HX_PK_GC, true);
	hx_pkt_enable(HX_PK_VS, false);
	hx_pkt_ready(HX_PK_VS, false);
	hx_send_spd();
}

/* TMDS rates above 3.4 Gbit/s, which this transmitter cannot send. */
static bool beyond_hdmi14(u8 t, u8 depth, u8 color)
{
	bool deep = depth != HX_CD_NONE && depth != HX_CD_24;

	switch (t) {
	case HX_T_2160P50: case HX_T_2160P60: case HX_T_4096P50: case HX_T_4096P60:
		return !(color == HX_YUV420 && !deep);
	case HX_T_1280x1470P60: case HX_T_2160P24: case HX_T_2160P25: case HX_T_2160P30:
	case HX_T_4096P24: case HX_T_4096P25: case HX_T_4096P30: case HX_T_2160P2997:
		return deep;
	default:
		return false;
	}
}

void hx_apply_timing(void)
{
	u8 t = hx.timing;

	hx_drive_current(hx.drv_cur);
	if (beyond_hdmi14(t, hx.depth, hx.out_color))
		pr_debug("hdmitx: timing %u needs HDMI 2.0\n", t);
	else if (!hx_tgen_load(t))
		pr_debug("hdmitx: no timing generator values for %u\n", t);
	hx_sync_polarity(t);
	/* the AVI infoframe announces the new timing's VIC */
	hx_send_avi();
}

/* Audio clock regeneration and channel status for the rate; in HDMI framing the audio packets follow them. */
void hx_apply_audio(void)
{
	hx_audio_regs(hx.audio_rate, hx.audio_ch);
	hx_channel_status();
	if (hx.mode < HX_HDMI)
		return;
	hx_send_aud();
	hx_pkt_enable(HX_PK_ACR | HX_PK_ASAMPLE | HX_PK_AUDIF, true);
}

/* ---- sink presence ---- */

bool hx_rx_ok(void)
{
	return hx_rx_status() == 3;
}

u8 hx_fsm_public(void)
{
	switch (hx.fsm) {
	case HX_FSM_PENDING:
		return 0;
	case HX_FSM_EDID:
		return 1;
	case HX_FSM_DONE:
		return 3;
	default:
		return 2;
	}
}

/* With the hot-plug interrupt, the poll only reports the sink going away. */
static void poll_tick(struct timer_list *unused)
{
	if (!READ_ONCE(hx.poll_running))
		return;
	mod_timer(&hx.poll, jiffies + msecs_to_jiffies(POLL_MS));
	hx.rx_polled = hx_rx_status();
	if (!hx.hpd_irq || !(hx.rx_polled & 1))
		hx_post(HX_EV_POLL);
}

static irqreturn_t hpd_rising(int irq, void *unused)
{
	hx_post(HX_EV_HPD);
	return IRQ_HANDLED;
}

static void hpd_irq_drop(void)
{
	if (hx.irq_armed)
		free_irq(mhal_line_irq(&hx.hpd), NULL);
	hx.irq_armed = false;
}

/* (Re)take the hot-plug pin's rising-edge interrupt. */
static void hpd_irq_arm(void)
{
	if (!hx.hpd_irq)
		return;
	hpd_irq_drop();
	hx_hpd_take();
	hx.irq_armed = !request_threaded_irq(mhal_line_irq(&hx.hpd), hpd_rising, NULL,
					     IRQF_TRIGGER_RISING, "HPD_ISR", NULL);
}

/* (Re)start the poll from now, and with it the hot-plug interrupt. */
static void poll_start(void)
{
	hpd_irq_arm();
	if (!hx.poll_armed) {
		timer_setup(&hx.poll, poll_tick, 0);
		hx.poll_armed = true;
	} else if (hx.poll_running) {
		WRITE_ONCE(hx.poll_running, false);
		timer_delete_sync(&hx.poll);
	}
	WRITE_ONCE(hx.poll_running, true);
	mod_timer(&hx.poll, jiffies + msecs_to_jiffies(POLL_MS));
}

static void poll_stop(void)
{
	if (hx.poll_armed && hx.poll_running) {
		WRITE_ONCE(hx.poll_running, false);
		timer_delete_sync(&hx.poll);
	}
	WRITE_ONCE(hx.poll_running, false);
}

/* ---- the output state machine ---- */

/* A sink came or went: its EDID is read again, or the link stops. */
static void sink_changed(u8 st)
{
	bool there = st == 1 || st == 3;

	hx.rx_status = st;
	hx.edid_ready = false;
	if (there) {
		hx.edid_pending = true;
		hx.fsm = HX_FSM_EDID;
	} else {
		hx.rx_valid = false;
		hx.fsm = HX_FSM_PENDING;
	}
	hx_set_tmds(there);
}

static void run_fsm(void)
{
	switch (hx.fsm) {
	case HX_FSM_EDID:
		if (hx_edid_check()) {
			hx.edid_ready = true;
			hx_apply_timing();
			hx.fsm = HX_FSM_TX;
		} else {
			hx.fsm = HX_FSM_PENDING;
		}
		hx_post(HX_EV_RUN);
		break;
	case HX_FSM_TX:
		/* framing first; the picture's switch applies the colour */
		hx_apply_mode();
		hx_apply_audio();
		hx.rx_valid = true;
		if (hx.hdcp && hx.unhdcp_ctl) {
			/* HDCP asked for: this block has none, so the output stays muted */
			hx_set_avmute(true);
			hx_set_video(false);
			hx_set_audio(false);
		} else {
			hx_set_video(true);
			hx_set_audio(true);
			if (hx.avmute)
				hx_set_avmute(false);
		}
		hx.fsm = HX_FSM_DONE;
		hx_post(HX_EV_RUN);
		break;
	default:
		break;
	}
}

static void handle(u32 ev)
{
	if (hx.rx_bypass)
		return;
	if (ev & (HX_EV_POLL | HX_EV_HPD)) {
		u8 st = (ev & HX_EV_HPD) ? hx_rx_status() : hx.rx_polled;

		if (st != hx.rx_status) {
			sink_changed(st);
			hx_post(HX_EV_RUN);
		} else if (ev & HX_EV_RUN) {
			hx_post(HX_EV_RUN);
		}
	} else if ((ev & HX_EV_RUN) && (hx.rx_status == 1 || hx.rx_status == 3)) {
		run_fsm();
	}
}

static int output_thread(void *unused)
{
	u32 ev;

	while (!kthread_should_stop()) {
		ev = 0;
		wait_event_interruptible(hx.wq, (ev = take_events()) != 0 || kthread_should_stop());
		if (kthread_should_stop())
			break;
		hx_lock();
		handle(ev);
		hx_unlock();
	}
	return 0;
}

/* ---- life cycle ---- */

/* Power and, the first time, the start-up values, the state and the output thread. */
bool hx_init(void)
{
	hx_power(true);
	if (!hx.started_once) {
		hx_start_bits();
		hx_defaults();
		hx.started_once = true;
	}
	if (!hx.thread) {
		init_waitqueue_head(&hx.wq);
		spin_lock_init(&hx.ev_lock);
		hx.events = 0;
		hx.thread = kthread_run(output_thread, NULL, "hdmitx");
		if (IS_ERR(hx.thread)) {
			hx.thread = NULL;
			return false;
		}
		if (hx_ddc_bus == HX_DDC_GPIO)
			hx_ddc_idle();
	}
	hx.inited = true;
	return true;
}

/* No drive-current set of our own: DISP's per-timing PHY values stay. */
void hx_drive_forget(void)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(hx.drv_cur); i++)
		hx.drv_cur[i] = 0;
}

/* Keep a drive-current set and put it on the PHY. */
void hx_drive_apply(const u8 cur[11])
{
	memcpy(hx.drv_cur, cur, sizeof(hx.drv_cur));
	hx_drive_current(hx.drv_cur);
}

/* Stop the hot-plug timer before joining the output thread so no callback outlives exit. */
void hx_exit(void)
{
	poll_stop();
	if (hx.thread) {
		kthread_stop(hx.thread);
		hx.thread = NULL;
	}
	hx_power(false);
	hx.inited = false;
	hx.started_once = false;
}

/* Suspend: the block's power off. Resume: power, TMDS off, the sink validated again from the next tick. */
bool hx_power_state(bool resume)
{
	if (!resume) {
		hx_power(false);
		hx.suspended = true;
		return true;
	}
	if (!hx.suspended)
		return false;
	hx_power(true);
	hx_tmds(false);
	hx.fsm = HX_FSM_EDID;
	hx.edid_pending = true;
	WRITE_ONCE(hx.poll_running, true);
	mod_timer(&hx.poll, jiffies + msecs_to_jiffies(POLL_MS));
	hx.suspended = false;
	return true;
}

/* Rx bypass is not in this transmitter: asking for it only stops the poll. */
void hx_bypass(void)
{
	poll_stop();
}

/* Turn the output off (TMDS, state machine, poll) or let it run again. */
void hx_turn(bool on)
{
	if (on)
		return;
	hx_set_tmds(false);
	hx.fsm = HX_FSM_PENDING;
	hx.rx_status = 0;
	poll_stop();
}

/*
 * Program everything the caller set and let the poll find the sink; the
 * state machine starts the picture on the next tick.
 */
/* The frame-packed 3D and the 50/60 Hz 4K timings: sent with 24-bit colour unless the output is 4:2:2 or 4:2:0. */
static bool only_24bit(u8 t)
{
	switch (t) {
	case HX_T_1920x2205P24: case HX_T_1280x1470P50: case HX_T_1280x1470P60:
	case HX_T_2160P50: case HX_T_2160P60: case HX_T_4096P50: case HX_T_4096P60:
		return true;
	default:
		return false;
	}
}

void hx_exhibit(void)
{
	hx.hdcp = hx.mode & 1;
	if (hx.out_color != HX_YUV422 && hx.out_color != HX_YUV420 && only_24bit(hx.timing))
		hx.depth = HX_CD_24;
	if ((hx.force_mode ? hx.forced_mode : hx.mode) < HX_HDMI)
		hx.out_color = HX_RGB;
	hx_apply_mode();
	hx_apply_timing();
	hx_apply_audio();
	hx_apply_color();
	if (hx.edid_ready && hx.rx_status == 3) {
		/* the sink is known: the thread sends the picture again at once */
		hx.fsm = HX_FSM_TX;
		hx_post(HX_EV_RUN);
		return;
	}
	hx.fsm = HX_FSM_EDID;
	poll_start();
}
