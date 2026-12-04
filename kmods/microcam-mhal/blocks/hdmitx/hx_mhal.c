// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * HDMI transmitter: the 13 MhalHdmitx* calls mi_hdmi uses — instances,
 * attributes in the mhal enumerations, mutes, sink information,
 * infoframes, drive current, the clock of the block.
 * Specification: docs/firmware/components/mhal-hdmitx.md §2, §3, §4.7.
 */
#include <linux/clk.h>
#include <mhal/clocks.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/jiffies.h>
#include <linux/export.h>
#include <linux/kernel.h>
#include <linux/of.h>
#include <linux/string.h>

#include "hdmitx.h"

enum {
	MH_OK = 0,
	MH_CFGERR = 1,
	MH_NOTSUPPORT = 2,
	MH_HPDERR = 4,
	MH_ERR = 5,
};

#define MH_AUTO_MODE	4
#define MH_AUTO_COLOR	0x10
#define MH_TIMING_MAX	0x1E

#define CLK_RATE_HZ	432000000UL
#define CLK_STEP_HZ	1000000UL
#define END_POLL_MS	10
#define END_WAIT_MS	500
#define EDID_WAIT_MS	200

struct mh_attr {
	u32 video_en;
	u32 in_color;
	u32 out_color;
	u32 depth;
	u32 mode;
	u32 timing;
	u32 audio_en;
	u32 audio_rate;
	u32 audio_ch;
	u32 audio_coding;
	u32 audio_fmt;
};

struct mh_mute {
	u8 mute;
	u32 what;
};

#define MH_MUTE_VIDEO	BIT(0)
#define MH_MUTE_AUDIO	BIT(1)
#define MH_MUTE_AV	BIT(2)

struct mh_sink {
	u32 what;
	union {
		struct {
			u8 block;
			u8 data[128];
		} edid;
		u8 hdmi;
		struct {
			u32 timing;
			u32 formats;
		} color;
		u8 hpd;
	};
};

struct mh_infoframe {
	u8 enable;
	u32 type;
	union {
		struct {
			u32 scan, a0, color, afd_on, afd, aspect, colorimetry, ext_colorimetry, timing, quant;
		} avi;
		struct {
			u8 vendor[8];
			u8 product[16];
		} spd;
		struct {
			u32 channels, coding, rate;
		} audio;
		u8 raw[0x84];
	};
};

enum { MH_IF_AVI, MH_IF_SPD, MH_IF_AUDIO };

/* One instance slot: mi_hdmi opens id 0; a second open of any id takes the other. */
struct mh_ctx {
	bool used;
	s32 id;
};

#define MH_SLOTS	2
static struct mh_ctx mh_slots[MH_SLOTS];

/* ---- enumerations of the caller ---- */

static u8 color_from_mhal(u32 c)
{
	switch (c) {
	case 2:
		return HX_YUV444;
	case 4:
		return HX_YUV422;
	case 8:
		return HX_YUV420;
	default:
		return HX_RGB;
	}
}

static u8 depth_from_mhal(u32 d)
{
	return (d >= 1 && d <= 4) ? HX_CD_24 + d - 1 : HX_CD_NONE;
}

static u8 timing_from_mhal(u32 t)
{
	return t < HX_MT_COUNT ? hx_mhal_timing[t] : HX_T_COUNT;
}

/* ---- the clock ---- */

/*
 * Rate and gate through the clock framework; the CLKGEN register is
 * written only when the device tree names the clock.
 */
/* where the generator is the clock framework's: the transmitter's one hold of its clock, counted by itself */
static struct mhal_clk hx_clk;

static void clk_hold(bool on)
{
	if (!mhal_clk_taken(&hx_clk)) {
		struct device_node *np = of_find_compatible_node(NULL, NULL, "sstar,hdmitx");

		mhal_clk_get(&hx_clk, np, "disp_432");
		of_node_put(np);
	}
	mhal_clk_set(&hx_clk, 0, on);
}

void hx_clk_put(void)
{
	mhal_clk_put(&hx_clk);
}

static void clk_switch(bool on)
{
	struct device_node *np;
	struct clk *c;
	bool was_on;
	u8 mux;

	if (!mhal_clks_by_block()) {
		clk_hold(on);
		return;
	}
	np = of_find_compatible_node(NULL, NULL, "sstar,hdmitx");
	hx_clk_reg_read(&was_on, &mux);
	c = np ? of_clk_get(np, 0) : ERR_PTR(-ENOENT);
	if (IS_ERR(c))
		return;
	if (on) {
		clk_set_rate(c, clk_round_rate(c, CLK_RATE_HZ) + CLK_STEP_HZ);
		if (!was_on)
			clk_prepare_enable(c);
	} else if (was_on) {
		clk_disable_unprepare(c);
	}
	clk_put(c);
	hx_clk_reg(on, 0);
}

/* ---- instances ---- */

/* A new instance starts with the output silent: AV mute, no picture or sound, no link; no HDCP. */
static void output_silent(void)
{
	hx_lock();
	hx_set_avmute(true);
	hx_set_video(false);
	hx_set_audio(false);
	hx_set_tmds(false);
	hx.hdcp = false;
	hx.unhdcp_ctl = 2;		/* a sink refusing HDCP gets a blue screen */
	hx_unlock();
}

u8 MhalHdmitxCreateInstance(void **out, u32 id)
{
	struct mh_ctx *c = NULL;
	int i;

	if (!out) {
		pr_err("hdmitx: no handle to fill\n");
		return MH_CFGERR;
	}
	for (i = 0; i < MH_SLOTS; i++) {
		if (!mh_slots[i].used) {
			c = &mh_slots[i];
			break;
		}
	}
	if (!c) {
		pr_err("hdmitx: no free instance for id %u\n", id);
		*out = NULL;
		return MH_ERR;
	}
	memset(c, 0, sizeof(*c));
	c->used = true;
	c->id = id;
	clk_switch(true);
	if (!MApi_HDMITx_Init()) {
		c->used = false;
		*out = NULL;
		return MH_ERR;
	}
	output_silent();
	*out = c;
	return MH_OK;
}
EXPORT_SYMBOL(MhalHdmitxCreateInstance);

u8 MhalHdmitxGetInstance(void **out, u32 id)
{
	int i;

	if (!out)
		return MH_CFGERR;
	for (i = 0; i < MH_SLOTS; i++) {
		if (mh_slots[i].used && mh_slots[i].id == id) {
			*out = &mh_slots[i];
			return MH_OK;
		}
	}
	*out = NULL;
	return MH_ERR;
}
EXPORT_SYMBOL(MhalHdmitxGetInstance);

static struct mh_ctx *valid_ctx(void *h)
{
	int i;

	for (i = 0; i < MH_SLOTS; i++)
		if (h == &mh_slots[i] && mh_slots[i].used)
			return &mh_slots[i];
	return NULL;
}

u8 MhalHdmitxDestroyInstance(void *h)
{
	struct mh_ctx *c;

	if (!h)
		return MH_CFGERR;
	c = valid_ctx(h);
	if (!c)
		return MH_ERR;
	MApi_HDMITx_Exit();
	clk_switch(false);
	c->used = false;
	return MH_OK;
}
EXPORT_SYMBOL(MhalHdmitxDestroyInstance);

/* ---- attributes ---- */

u8 MhalHdmitxSetAttrBegin(void *h)
{
	if (!h)
		return MH_CFGERR;
	MApi_HDMITx_TurnOnOff(0);
	return MH_OK;
}
EXPORT_SYMBOL(MhalHdmitxSetAttrBegin);

u8 MhalHdmitxSetAttr(void *h, const struct mh_attr *a)
{
	struct mh_ctx *c = h;
	bool force_mode = true, force_color = true;
	u8 mode, out;

	if (!c || !a)
		return MH_CFGERR;
	if (a->video_en && (a->mode == HX_DVI_HDCP || a->mode == HX_HDMI_HDCP))
		return MH_NOTSUPPORT;

	if (a->mode > 3) {
		mode = HX_HDMI;
		force_mode = false;
	} else {
		mode = a->mode;
	}
	if (a->out_color == MH_AUTO_COLOR) {
		out = HX_YUV444;
		force_color = false;
	} else {
		out = color_from_mhal(a->out_color);
	}

	hx_lock();
	if (a->video_en) {
		hx.mode = mode;
		hx.force_mode = force_mode;
		hx.forced_mode = mode;
		hx.depth = depth_from_mhal(a->depth);
		hx.in_color = color_from_mhal(a->in_color);
		hx.out_color = out;
		hx_apply_mode();
		/* the timing's rate check and its AVI take the colour and depth above */
		if (timing_from_mhal(a->timing) < HX_T_COUNT) {
			hx.timing = timing_from_mhal(a->timing);
			hx_apply_timing();
		}
		/* the colour goes out under the force flag as it stood: until Exhibit a non-HDMI sink keeps it pending */
		hx_apply_color();
		hx.force_color = force_color;
		hx.forced_color = out;
	}
	if (a->audio_en) {
		hx.audio_rate = a->audio_rate;
		hx.audio_ch = a->audio_ch ? 8 : 2;
		hx.audio_coding = !!a->audio_coding;
		hx_apply_audio();
	}
	hx_unlock();
	return MH_OK;
}
EXPORT_SYMBOL(MhalHdmitxSetAttr);

u8 MhalHdmitxSetAttrEnd(void *h)
{
	unsigned int waited;

	if (!h)
		return MH_CFGERR;
	MApi_HDMITx_TurnOnOff(1);
	MApi_HDMITx_Exhibit();
	for (waited = 0; waited <= END_WAIT_MS; waited += END_POLL_MS) {
		if (MApi_HDMITx_GetFsmStatus() == 3)
			break;
		msleep(END_POLL_MS);
	}
	return MH_OK;
}
EXPORT_SYMBOL(MhalHdmitxSetAttrEnd);

/* ---- link, mutes ---- */

u8 MhalHdmitxSetSignal(void *h, const u8 *on)
{
	if (!h || !on)
		return MH_CFGERR;
	if (*on) {
		MApi_HDMITx_DisableTMDSCtrl(0);
		MApi_HDMITx_SetTMDSOnOff(1);
	} else {
		MApi_HDMITx_SetTMDSOnOff(0);
		MApi_HDMITx_DisableTMDSCtrl(1);
	}
	return MH_OK;
}
EXPORT_SYMBOL(MhalHdmitxSetSignal);

u8 MhalHdmitxSetMute(void *h, const struct mh_mute *m)
{
	if (!h || !m)
		return MH_CFGERR;
	if (m->mute) {
		if (m->what & MH_MUTE_VIDEO)
			MApi_HDMITx_SetVideoOnOff(0);
		if (m->what & MH_MUTE_AV) {
			MApi_HDMITx_SetAVMUTE(1);
			MApi_HDMITx_DisableAvMuteCtrl(1);
		}
		if (m->what & MH_MUTE_AUDIO)
			MApi_HDMITx_SetAudioOnOff(0);
	} else {
		if (m->what & MH_MUTE_AUDIO)
			MApi_HDMITx_SetAudioOnOff(1);
		if (m->what & MH_MUTE_VIDEO)
			MApi_HDMITx_SetVideoOnOff(1);
		if (m->what & MH_MUTE_AV) {
			MApi_HDMITx_DisableAvMuteCtrl(0);
			MApi_HDMITx_SetAVMUTE(0);
		}
	}
	return MH_OK;
}
EXPORT_SYMBOL(MhalHdmitxSetMute);

/* ---- the sink ---- */

/*
 * Wait for the sink's EDID: every 10 ms read it while a sink is connected;
 * give up past 200 ms. Answers MH_HPDERR when disconnected and MH_ERR when a
 * connected sink's EDID cannot be read.
 */
static u8 edid_wait(void)
{
	unsigned long end = jiffies + msecs_to_jiffies(EDID_WAIT_MS);
	bool rx = false;

	do {
		msleep(END_POLL_MS);
		hx_lock();
		rx = hx_rx_ok();
		if (rx && hx_edid_check()) {
			hx_unlock();
			return MH_OK;
		}
		hx_unlock();
	} while (time_before_eq(jiffies, end));
	return rx ? MH_ERR : MH_HPDERR;
}

/* Sink colour formats in the public mhal enum: 1 RGB444, 2 YUV444, 4 YUV422, 8 YUV420. */
static u32 sink_formats(u32 f)
{
	u32 m = 0;

	if (f & 1)
		m |= 1;
	if (f & 4)
		m |= 2;
	if (f & 2)
		m |= 4;
	if (f & 8)
		m |= 8;
	return m;
}

u8 MhalHdmitxGetSinkInfo(void *h, struct mh_sink *s)
{
	u32 f = 0;
	u8 rc;

	if (!h || !s)
		return MH_CFGERR;
	if (s->what <= 2 && !hx.edid_ready) {
		rc = edid_wait();
		if (rc != MH_OK)
			return rc;
	}
	switch (s->what) {
	case 0:
		return MApi_HDMITx_GetEDIDData(s->edid.data, s->edid.block) ? MH_OK : MH_ERR;
	case 1:
		return MApi_HDMITx_EDID_HDMISupport(&s->hdmi) ? MH_OK : MH_ERR;
	case 2:
		MApi_HDMITx_GetColorFormatFromEDID(timing_from_mhal(s->color.timing), &f);
		s->color.formats = sink_formats(f);
		return MH_OK;
	case 3:
		s->hpd = MApi_HDMITx_GetRxStatus();
		return MH_OK;
	default:
		return MH_ERR;
	}
}
EXPORT_SYMBOL(MhalHdmitxGetSinkInfo);

/* The AVI payload from the caller's fields; the mhal timing picks the format byte and the VIC. */
static void avi_image(const struct mh_infoframe *f, u8 pb[HX_AVI_LEN])
{
	u32 t = f->avi.timing;
	u8 tab = hx_mhal_avi[t].avi_cmr;
	u8 c = f->avi.colorimetry == 4 ? 1 : f->avi.colorimetry;
	u8 m = (tab & 0x30) ? (tab & 0x30) >> 4 : (f->avi.aspect & 3);
	u8 vic = hx_mhal_avi[t].vic;
	u8 y = color_from_mhal(f->avi.color);

	memset(pb, 0, HX_AVI_LEN);
	pb[0] = (f->avi.color == 1 ? 0 : y << 5) | (f->avi.a0 == 1 ? 0x10 : 0) | f->avi.scan;
	pb[1] = (c << 6) | (m << 4) | (f->avi.afd_on ? (f->avi.afd & 0xF) : (tab & 0xF));
	pb[2] = min_t(u32, f->avi.ext_colorimetry, 6) << 4;
	if (f->avi.color == 1 && f->avi.quant < 2)
		pb[2] |= (f->avi.quant + 1) << 2;
	if (f->avi.aspect == 2 && !(tab & 0x30))
		vic++;
	else if (f->avi.aspect == 3)
		vic = hx_wide_vic(vic, hx_mhal_timing[t]);
	pb[3] = vic;
}

/* A caller's infoframe takes over the packet; a disabled one gives it back to the transmitter. */
u8 MhalHdmitxSetInfoFrame(void *h, const struct mh_infoframe *f)
{
	static const u8 ids[] = { [MH_IF_AVI] = HX_PKT_AVI, [MH_IF_SPD] = HX_PKT_SPD, [MH_IF_AUDIO] = HX_PKT_AUD };
	u8 pb[HX_SPD_LEN];

	if (!h || !f)
		return MH_CFGERR;
	if (f->type > MH_IF_AUDIO) {
		pr_err("hdmitx: infoframe type %u unknown\n", f->type);
		return MH_CFGERR;
	}
	if (f->enable) {
		switch (f->type) {
		case MH_IF_AVI:
			if (f->avi.timing >= HX_MT_COUNT)
				return MH_CFGERR;
			avi_image(f, pb);
			MApi_HDMITx_PKT_Content_Define(HX_PKT_AVI, pb, HX_AVI_LEN);
			break;
		case MH_IF_SPD:
			memcpy(pb, f->spd.vendor, sizeof(f->spd.vendor));
			memcpy(pb + 8, f->spd.product, sizeof(f->spd.product));
			pb[24] = 0x01;
			MApi_HDMITx_PKT_Content_Define(HX_PKT_SPD, pb, HX_SPD_LEN);
			break;
		case MH_IF_AUDIO:
			if (f->audio.rate > 7)
				return MH_CFGERR;
			memset(pb, 0, 6);
			pb[0] = f->audio.coding ? 1 : 0;
			pb[2] = f->audio.channels << 4;
			pb[3] = hx_acr_tab[f->audio.rate].cs_rate;
			MApi_HDMITx_PKT_Content_Define(HX_PKT_AUD, pb, 6);
			break;
		}
	}
	MApi_HDMITx_PKT_User_Define(ids[f->type], f->enable, 1, 1);
	return MH_OK;
}
EXPORT_SYMBOL(MhalHdmitxSetInfoFrame);

u8 MhalHdmitxSetAnalogDrvCur(void *h, const u8 *cur)
{
	struct mh_ctx *c = h;

	if (!c || !cur)
		return MH_CFGERR;
	MApi_HDMITX_SetAnalogDrvCur(cur);
	return MH_OK;
}
EXPORT_SYMBOL(MhalHdmitxSetAnalogDrvCur);

u8 MhalHdmitxSetDebugLevel(void *h, u32 level)
{
	hx_mhal_dbg = level;
	MApi_HDMITx_SetDbgLevel(level);
	return MH_OK;
}
EXPORT_SYMBOL(MhalHdmitxSetDebugLevel);

u8 MhalHdmitxSetHpdConfig(void *h, const u8 *pin)
{
	if (!h || !pin)
		return MH_CFGERR;
	MApi_HDMITx_SetHPDGpioPin(*pin);
	return MH_OK;
}
EXPORT_SYMBOL(MhalHdmitxSetHpdConfig);

/* ---- for the sysfs nodes ---- */

void hx_clk_query(bool *on, u32 *rate)
{
	u8 mux;

	hx_clk_reg_read(on, &mux);
	*rate = mux == 0 ? CLK_RATE_HZ : 0;
}

void hx_clk_request(bool on, u32 rate)
{
	struct device_node *np;
	struct clk *c;

	if (!mhal_clks_by_block()) {
		clk_hold(on);
		return;
	}
	np = of_find_compatible_node(NULL, NULL, "sstar,hdmitx");
	c = np ? of_clk_get(np, 0) : ERR_PTR(-ENOENT);
	if (IS_ERR(c))
		return;
	if (on) {
		clk_set_rate(c, rate + CLK_STEP_HZ);
		clk_prepare_enable(c);
	} else {
		clk_disable_unprepare(c);
	}
	clk_put(c);
}
