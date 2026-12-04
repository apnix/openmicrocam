// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_hdmi: our HDMI transmitter driver in place of the vendor mi_hdmi.ko of the YIZHAN 4K camera (SigmaStar
 * SSC8836 / Mercury6). The vendor's module: docs/firmware/components/mi_disp-mi_hdmi.md §2 («spec»); the transmitter's
 * side in mhal: mhal-hdmitx.md §2.
 *
 * Interface: the vendor one. `/dev/mi_hdmi` takes the same 14 ioctls in the same 16-byte wrapper with the same payloads,
 * checks and MI error codes (spec §2.3, §3.1), so libmi_hdmi and any program written for it work unchanged; the device
 * file /proc/mi_modules/mi_hdmi/mi_hdmi0 shows and takes the same (spec §2.6). Opening the device file brings the
 * module up, closing any of its files takes it down, HDMI stopped (spec §2.1). Nothing reaches the transmitter before
 * Start: SetAttr only keeps the attributes.
 *
 * It behaves as the vendor's module does, its faults included, and stands on the vendor's mhal and mi_sys alone, but
 * where noted «differs».
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/delay.h>
#include <linux/proc_fs.h>
#include <microcam_linux.h>

MICROCAM_MEMZERO

/* ---- mhal's HDMI-TX API (mhal-hdmitx.md §2): 0 is success ---- */
struct tx_attr {		/* MhalHdmitxAttrConfig_t */
	u8 video;
	u32 in_colour, out_colour, depth, mode, timing;
	u8 audio;
	u32 rate, channels, coding, format;
};
struct tx_mute { u8 on; u32 what; };	/* MhalHdmitxMuteConfig_t */
struct tx_sink {		/* MhalHdmitxSinkInfoConfig_t */
	u32 kind;
	union {
		struct { u8 block, data[128]; } __packed edid;
		u8 plugged;
	};
	u8 rsv[3];
};
struct tx_frame {		/* MhalHdmitxInfoFrameConfig_t: the first 0x30 bytes carry every kind */
	u8 on;
	u32 kind;
	u32 word[10];
	u8 rest[0x5c];
};
enum { SINK_EDID = 0, SINK_PLUG = 3 };
enum { MUTE_PICTURE_SOUND = 3, MUTE_GCP = 4 };
int MhalHdmitxCreateInstance(void **h, u32 id);
int MhalHdmitxDestroyInstance(void *h);
int MhalHdmitxSetDebugLevel(void *h, u32 level);
int MhalHdmitxSetAttrBegin(void *h);
int MhalHdmitxSetAttr(void *h, struct tx_attr *a);
int MhalHdmitxSetAttrEnd(void *h);
int MhalHdmitxSetSignal(void *h, u8 *on);
int MhalHdmitxSetMute(void *h, struct tx_mute *m);
int MhalHdmitxGetSinkInfo(void *h, struct tx_sink *s);
int MhalHdmitxSetInfoFrame(void *h, struct tx_frame *f);
int MhalHdmitxSetAnalogDrvCur(void *h, u8 *drive);

/* ---- mi_sys (mi_sys-1-engine.md §2; mi_sys-2-interfaces.md §6, §10) ---- */
struct dbg;
typedef int (*dbg_print)(struct dbg h, const char *fmt, ...);
struct dbg {			/* MI_SYS_DEBUG_HANDLE_t, passed by value */
	dbg_print print;
	void *file;
};
typedef int (*dump_fn)(struct dbg h, u32 dev, void *usr);
struct dumps { dump_fn dev, chn, in_port, out_port, help; };
typedef int (*cmd_fn)(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);
void *mi_sys_RegisterDev(u32 *info, void *usr, struct dumps *dumps, struct proc_dir_entry *dir);
int mi_sys_UnRegisterDev(void *h);
int mi_sys_RegistCommand(const char *cmd, u32 argc, cmd_fn fn, void *h);

/* ---- the user ABI (spec §2.2, §2.3, §3.1) ---- */
#define E(x) ((int)(0xA00B2000u | (x)))
#define E_DEVID		E(0x001)
#define E_PARAM		E(0x003)
#define E_NOT_INIT	E(0x015)
#define E_FAILED	E(0x01F)
#define E_RATE		E(0x1E5)	/* not returned: what an unknown sample rate becomes on its way to mhal */
#define BAD		0x1F		/* a proc command's bare failure */

#define MOD_HDMI	0xB
#define CALLS		14
#define TIMINGS		0x30		/* MI_HDMI_TimingType_e: 1 … 47 */
#define SW_VERSION	0x210
#define SETTLE_MS	200		/* Start and Stop wait it between the signal and the GCP mute */
#define MUTE_MS		100		/* SetAvMute waits it after muting */

struct video { u8 on, rsv[3]; u32 timing, mode, out_colour, in_colour, depth; };
struct audio { u8 on, multi, rsv[2]; u32 rate, bits, coding; };
struct attr {			/* MI_HDMI_Attr_t */
	u8 connected, rsv[3];
	struct video v;
	struct audio a;
	u8 avi_on, audio_on, spd_on, rsv2;
};
struct avi {			/* the AVI infoframe as the caller gives it */
	u8 afd_overwrite, a0;
	u16 rsv;
	u32 colour, colorimetry, ext_colorimetry, quant, timing, afd_ratio, scan, aspect;
};
struct audio_frame { u32 channels, coding, rate; };
struct spd { u8 vendor[8], product[16]; };
struct frame {			/* MI_HDMI_InfoFrame_t */
	u32 kind;
	union {
		struct avi avi;
		struct audio_frame audio;
		struct spd spd;
	};
};
enum { FRAME_AVI = 0, FRAME_SPD = 1, FRAME_AUDIO = 2 };
struct edid { u8 valid, rsv[3]; u32 len; u8 bytes[0x200]; };

/* the payloads: the device id, then the call's arguments */
struct attr_args { u32 dev; struct attr a; };
struct mute_args { u32 dev; u8 on; };
struct edid_args { u32 dev; struct edid e; };
struct set_frame_args { u32 dev; struct frame f; };
struct get_frame_args { u32 dev, kind; struct frame f; };
struct drive_args { u32 dev; u8 drive[11]; };
struct timing_args { u32 rsv, timing; u8 ok; };
#define PAYLOAD_MAX	sizeof(struct edid_args)

/* ---- the MI values towards mhal (spec §2.4) ---- */

/* colour: RGB444, YUV422, YUV444, YUV420, AUTO */
static const u32 tx_colours[] = { 1, 4, 2, 8, 0x10 };
/* output mode: HDMI, HDMI with HDCP, DVI, DVI with HDCP, AUTO */
static const u32 tx_modes[] = { 2, 3, 0, 1, 4 };
/* deep colour: 24, 30, 36, 48 bit, then mhal's «none» */
static const u32 tx_depths[] = { 1, 2, 3, 4, 0 };
/* MI timing → mhal timing; 30 is mhal's «none» */
static const u8 tx_timings[TIMINGS] = {
	0, 0, 1, 1, 3, 2, 7, 7, 8, 8, 6, 5, 4, 11, 27, 28, 30, 21, 30, 30, 30, 30, 30, 30,
	10, 30, 13, 9, 12, 30, 30, 30, 30, 30, 30, 30, 14, 18, 16, 20, 17, 15, 19, 26, 25, 24, 23, 29,
};

/* what an index past a table becomes: a value mhal does not know */
static u32 pick(const u32 *t, unsigned int n, u32 i, u32 none)
{
	return i < n ? t[i] : none;
}

static u32 tx_timing(u32 t)
{
	return t < TIMINGS ? tx_timings[t] : 30;
}

/* the timings the module says it can send (SupportTimimg, the proc command Timing) */
static bool sendable(u32 t)
{
	switch (t) {
	case 1: case 3: case 4: case 5: case 7: case 9 ... 15: case 17: case 24: case 36 ... 42:
		return true;
	}
	return false;
}

/* ---- the names the device file prints (spec §2.6) ---- */
static const char *const timing_names[TIMINGS] = {
	[1] = "720x480P@60", [3] = "720x576P@50", [4] = "1280x720P@50", [5] = "1280x720P@60",
	[7] = "1920x1080P@50", [9] = "1920x1080P@60", [10] = "1920x1080P@30", [11] = "1920x1080P@25",
	[12] = "1920x1080P@24", [13] = "4k@30", [14] = "2560x1440@50", [15] = "2560x1440@60",
	[17] = "2560x1440@30", [24] = "4k@25", [36] = "1024x768@60", [37] = "1280x1024@60", [38] = "1440x900@60",
	[39] = "1600x1200@60", [40] = "1280x800@60", [41] = "1366x768@60", [42] = "1680x1050@60",
	[43] = "1920x1080@59.94", [44] = "1920x1080@29.97", [45] = "1280x720@59.94", [46] = "1280x720@29.97",
	[47] = "3840x2160@29.97",
};
static const char *const colour_names[] = { "RGB444", "YUV422", "YUV444", "YUV420", "AUTO" };
static const char *const mode_names[] = { "HDMI", "HDMI_HDCP", "DVI", "DVI_HDCP", "AUTO" };
static const char *const depth_names[] = { "24Bit", "30Bit", "36Bit", "48Bit" };
static const char *const rate_names[] = { NULL, "32K", "44K", "48K", "88K", "96K", "176K", "196K" };

static const char *timing_name(u32 t)
{
	return t < TIMINGS && timing_names[t] ? timing_names[t] : "UnKown";
}

static const char *name(const char *const *t, unsigned int n, u32 i)
{
	return i < n && t[i] ? t[i] : "Unkown";
}

static const char *bits_name(u32 b)
{
	switch (b) {
	case 8: return "8Bit";
	case 16: return "16Bit";
	case 18: return "18Bit";
	case 20: return "20Bit";
	case 24: return "24Bit";
	case 32: return "32Bit";
	}
	return "Unkown";
}

/* ---- state (spec §2.2) ---- */

static DEFINE_MUTEX(gate);	/* every call, and a file's open and close; the device file's commands run without it */

static struct {
	bool up;		/* Init done and no DeInit since */
	void *tx;		/* mhal's instance */
	void *sys;		/* the mi_sys device: /proc/mi_modules/mi_hdmi/mi_hdmi0 */
	bool opened, started;
	bool gcp_muted, av_on, signal_on;	/* what mhal was told last */
	struct attr a;
	struct avi avi;
	struct audio_frame audio;
	struct spd spd;
} hd;

static struct proc_dir_entry *dir;

static int ready(u32 dev)
{
	if (!hd.up)
		return E_NOT_INIT;
	return dev ? E_DEVID : 0;
}

/* ---- the transmitter's switches: each told to mhal only when it changes ---- */

static void signal_set(bool on)
{
	u8 v = on;

	if (hd.signal_on == on)
		return;
	MhalHdmitxSetSignal(hd.tx, &v);
	hd.signal_on = on;
}

static void picture_set(bool on)
{
	struct tx_mute m = { !on, MUTE_PICTURE_SOUND };

	if (hd.av_on == on)
		return;
	MhalHdmitxSetMute(hd.tx, &m);
	hd.av_on = on;
}

static void gcp_set(bool muted)
{
	struct tx_mute m = { muted, MUTE_GCP };

	if (hd.gcp_muted == muted)
		return;
	MhalHdmitxSetMute(hd.tx, &m);
	hd.gcp_muted = muted;
}

/* the kept attributes to mhal, between SetAttrBegin and SetAttrEnd */
static void program(void)
{
	struct attr *a = &hd.a;
	struct tx_attr t = {
		.video = a->v.on,
		.in_colour = pick(tx_colours, ARRAY_SIZE(tx_colours), a->v.in_colour, 0x1e1),
		.out_colour = pick(tx_colours, ARRAY_SIZE(tx_colours), a->v.out_colour, 0x1e1),
		.depth = pick(tx_depths, ARRAY_SIZE(tx_depths), a->v.depth, 0x1e2),
		.mode = pick(tx_modes, ARRAY_SIZE(tx_modes), a->v.mode, 0x1e3),
		.timing = tx_timing(a->v.timing),
		.audio = a->a.on,
		.rate = a->a.rate <= 7 ? a->a.rate : (u32)E_RATE,
		.channels = a->a.multi == 1,
		.coding = a->a.coding == 1,
	};

	MhalHdmitxSetAttr(hd.tx, &t);
}

static int sink_edid(u8 block, u8 *out)
{
	struct tx_sink s = { .kind = SINK_EDID, .edid.block = block };
	int r = MhalHdmitxGetSinkInfo(hd.tx, &s);

	if (!r)
		memcpy(out, s.edid.data, sizeof(s.edid.data));
	return r;
}

/* ---- the calls (spec §2.3) ---- */

static void defaults(void)
{
	hd.a.v.on = 1;
	hd.a.v.timing = 9;
	hd.a.v.mode = 0;
	hd.a.v.out_colour = 2;
	hd.a.v.depth = 1;
	hd.a.a.on = 1;
	hd.a.a.multi = 0;
	hd.a.a.rate = 3;
	hd.a.a.bits = 0x10;
	hd.a.a.coding = 0;
	hd.a.avi_on = hd.a.audio_on = hd.a.spd_on = 0;
	hd.opened = hd.started = false;
	hd.gcp_muted = true;
	hd.signal_on = false;
}

static int show(struct dbg h, u32 dev, void *usr);
static int help(struct dbg h, u32 dev, void *usr);
static int cmd_getcap(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);
static int cmd_edid(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);
static int cmd_mode(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);
static int cmd_signal(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);
static int cmd_mute(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);
static int cmd_get_frame(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);
static int cmd_set_frame(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);
static int cmd_timing(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);

static struct dumps dumps = { .dev = show, .help = help };

static int hdmi_init(void)
{
	static u32 rec[0x298 / 4];	/* mi_sys's device record: the module and the device, no channels or ports */
	static const struct { const char *word; u32 most; cmd_fn fn; } cmds[] = {
		{ "getCap", 0, cmd_getcap }, { "getEdid", 1, cmd_edid }, { "setHdmiMode", 1, cmd_mode },
		{ "setSignal", 1, cmd_signal }, { "setMute", 1, cmd_mute }, { "getInfoFrame", 1, cmd_get_frame },
		{ "setInfoFrame", 3, cmd_set_frame }, { "Timing", 2, cmd_timing },
	};
	unsigned int i;

	if (hd.up)
		return 0;
	defaults();
	memset(rec, 0, sizeof(rec));
	rec[0] = MOD_HDMI;
	hd.sys = mi_sys_RegisterDev(rec, NULL, &dumps, dir);
	if (!hd.sys)
		return E_FAILED;
	for (i = 0; i < ARRAY_SIZE(cmds); i++)
		mi_sys_RegistCommand(cmds[i].word, cmds[i].most, cmds[i].fn, hd.sys);
	MhalHdmitxCreateInstance(&hd.tx, 0);
	MhalHdmitxSetDebugLevel(hd.tx, 3);
	hd.up = true;
	return 0;
}

static int hdmi_stop(u32 dev);

static int hdmi_close(u32 dev)
{
	int err = ready(dev);

	if (err)
		return err;
	if (hd.started)
		hdmi_stop(0);
	hd.opened = false;
	return 0;
}

/* a failure of mhal or mi_sys leaves the module up, as the vendor's does */
static int hdmi_deinit(void)
{
	int r;

	if (!hd.up)
		return 0;
	if (hd.started)
		hdmi_stop(0);
	if (hd.opened)
		hdmi_close(0);
	r = MhalHdmitxDestroyInstance(hd.tx);
	if (r)
		return r;
	r = mi_sys_UnRegisterDev(hd.sys);
	if (r)
		return r;
	memset(&hd, 0, sizeof(hd));
	return 0;
}

static int hdmi_open(u32 dev)
{
	int err = ready(dev);

	if (!err)
		hd.opened = true;
	return err;
}

/* kept only; the video part only when the call enables video, the audio part only when it enables audio, a value out
 * of its range leaves the kept one. Differs: the sink is not asked for its colour formats — the vendor's asks, reads
 * EDID block 1 and only logs the answers. */
static int hdmi_set_attr(u32 dev, struct attr *a)
{
	int err = ready(dev);

	if (err)
		return err;
	if (!hd.opened)
		return E_NOT_INIT;
	hd.a.v.on = a->v.on;
	if (a->v.on == 1) {
		struct video *v = &hd.a.v;

		v->timing = a->v.timing < TIMINGS ? a->v.timing : v->timing;
		v->mode = a->v.mode;
		v->out_colour = a->v.out_colour < 5 ? a->v.out_colour : v->out_colour;
		v->in_colour = a->v.in_colour < 5 ? a->v.in_colour : v->in_colour;
		v->depth = 0;	/* 24 bit only */
		hd.a.avi_on = a->avi_on;
		hd.a.audio_on = a->audio_on;
		hd.a.spd_on = a->spd_on;
	}
	hd.a.a.on = a->a.on;
	if (a->a.on == 1) {
		struct audio *s = &hd.a.a;

		s->multi = a->a.multi;
		s->rate = a->a.rate < 8 ? a->a.rate : s->rate;
		s->bits = a->a.bits <= 32 ? a->a.bits : s->bits;
		s->coding = a->a.coding < 2 ? a->a.coding : s->coding;
	}
	return 0;
}

/* the kept attributes, with the plug state mhal reports now */
static int hdmi_get_attr(u32 dev, struct attr *a)
{
	struct tx_sink s = { .kind = SINK_PLUG };
	int err = ready(dev);

	if (err)
		return err;
	hd.a.connected = MhalHdmitxGetSinkInfo(hd.tx, &s) ? 0 : s.plugged;
	*a = hd.a;
	return 0;
}

static int hdmi_start(u32 dev)
{
	int err = ready(dev);

	if (err)
		return err;
	if (!hd.opened)
		return E_NOT_INIT;
	if (hd.started)
		return E_FAILED;
	MhalHdmitxSetAttrBegin(hd.tx);
	program();
	MhalHdmitxSetAttrEnd(hd.tx);
	picture_set(true);
	signal_set(true);
	msleep(SETTLE_MS);
	gcp_set(false);
	hd.started = true;
	return 0;
}

/* the vendor's leaves its SetAttrBegin without SetAttrEnd: the transmitter stays off until the next Start */
static int hdmi_stop(u32 dev)
{
	int err = ready(dev);

	if (err)
		return err;
	if (!hd.opened)
		return E_NOT_INIT;
	if (hd.started) {
		gcp_set(true);
		msleep(SETTLE_MS);
		signal_set(false);
		MhalHdmitxSetAttrBegin(hd.tx);
		picture_set(false);
		hd.started = false;
	}
	return 0;
}

/* HDMI mutes with the GCP and then the picture, DVI the picture only */
static int hdmi_av_mute(u32 dev, u8 mute)
{
	int err = ready(dev);

	if (err)
		return err;
	if (!hd.opened || !hd.started)
		return E_NOT_INIT;
	if (hd.a.v.mode != 0) {
		picture_set(!mute);
	} else if (mute) {
		gcp_set(true);
		picture_set(false);
	} else {
		picture_set(true);
		gcp_set(false);
		return 0;
	}
	if (mute == 1)
		msleep(MUTE_MS);
	return 0;
}

/* EDID blocks 0 and 1 */
static int hdmi_edid(u32 dev, struct edid *e)
{
	int err = ready(dev);

	if (err)
		return err;
	if (sink_edid(0, e->bytes) || sink_edid(1, e->bytes + 0x80))
		return E_FAILED;
	e->valid = 1;
	e->len = 0x100;
	return 0;
}

/* kept, marked on in the attributes and sent; the kept frame stays also when mhal refuses it */
static int hdmi_set_frame(u32 dev, struct frame *f)
{
	struct tx_frame t;
	struct avi *a = &hd.avi;
	int err = ready(dev);

	if (err)
		return err;
	memset(&t, 0, sizeof(t));
	t.on = 1;
	t.kind = f->kind;
	switch (f->kind) {
	case FRAME_AVI:
		hd.avi = f->avi;
		hd.a.avi_on = 1;
		t.word[0] = a->scan;
		t.word[1] = a->a0;
		t.word[2] = pick(tx_colours, ARRAY_SIZE(tx_colours), a->colour, 0x1e1);
		t.word[3] = a->afd_overwrite != 0;
		t.word[4] = a->afd_ratio;
		t.word[5] = a->aspect;
		t.word[6] = a->colorimetry;
		t.word[7] = a->ext_colorimetry;
		t.word[8] = tx_timing(a->timing);
		t.word[9] = a->quant;
		break;
	case FRAME_SPD:
		hd.spd = f->spd;
		hd.a.spd_on = 1;
		memcpy(t.word, &hd.spd, sizeof(hd.spd));
		break;
	case FRAME_AUDIO:
		/* differs: the vendor's passes a rate past 7 on as E_RATE, which mhal takes as a table index and stops the
		 * kernel; ours refuses it, the kept frame left as it was */
		if (f->audio.rate > 7)
			return E_PARAM;
		hd.audio = f->audio;
		hd.a.audio_on = 1;
		t.word[0] = hd.audio.channels;
		t.word[1] = hd.audio.coding == 1;
		t.word[2] = hd.audio.rate;
		break;
	default:
		return E_PARAM;
	}
	return MhalHdmitxSetInfoFrame(hd.tx, &t) ? E_FAILED : 0;
}

static int hdmi_get_frame(u32 dev, u32 kind, struct frame *f)
{
	int err = ready(dev);

	if (err)
		return err;
	switch (kind) {
	case FRAME_AVI:
		f->avi = hd.avi;
		break;
	case FRAME_SPD:
		f->spd = hd.spd;
		break;
	case FRAME_AUDIO:
		f->audio = hd.audio;
		break;
	default:
		return E_PARAM;
	}
	return 0;
}

/* mhal's own answer */
static int hdmi_drive(u32 dev, u8 *drive)
{
	int err = ready(dev);

	return err ? err : MhalHdmitxSetAnalogDrvCur(hd.tx, drive);
}

/* the call `nr` with its payload `p`, under `gate` */
static int run(unsigned int nr, void *p)
{
	u32 dev = p ? *(u32 *)p : 0;

	/* differs: a call without its payload is refused; the vendor's handler reads address 0 */
	if (!p && nr > 1)
		return E_PARAM;
	switch (nr) {
	case 0:
		return hdmi_init();
	case 1:
		return hdmi_deinit();
	case 2:
		return hdmi_open(dev);
	case 3:
		return hdmi_close(dev);
	case 4:
		return hdmi_set_attr(dev, &((struct attr_args *)p)->a);
	case 5:
		return hdmi_get_attr(dev, &((struct attr_args *)p)->a);
	case 6:
		return hdmi_start(dev);
	case 7:
		return hdmi_stop(dev);
	case 8:
		return hdmi_av_mute(dev, ((struct mute_args *)p)->on);
	case 9:
		return hdmi_edid(dev, &((struct edid_args *)p)->e);
	case 0xa:
		return hdmi_set_frame(dev, &((struct set_frame_args *)p)->f);
	case 0xb:
		return hdmi_get_frame(dev, ((struct get_frame_args *)p)->kind, &((struct get_frame_args *)p)->f);
	case 0xc:
		return hdmi_drive(dev, ((struct drive_args *)p)->drive);
	case 0xd:
		((struct timing_args *)p)->ok = sendable(((struct timing_args *)p)->timing);
		return 0;
	}
	return -EIO;
}

static int locked(unsigned int nr, void *p)
{
	int r;

	mutex_lock(&gate);
	r = run(nr, p);
	mutex_unlock(&gate);
	return r;
}

/* ---- /proc/mi_modules/mi_hdmi/mi_hdmi0 (spec §2.6) ---- */

static int report(struct dbg h, u32 dev)
{
	struct attr *a = &hd.a;

	h.print(h, "\n--------------------------------------- HDMI%d Dev Info -------------------------------------\n",
		dev);
	h.print(h, "Hdmi Module swVerion = 0x%x\n\n", SW_VERSION);
	/* as the vendor's: reading the file stores the kept attributes again, forcing 24 bit */
	hdmi_set_attr(dev, a);
	h.print(h, "%8s %13s %10s %10s %12s %9s\n", "InitFlag", "bHdmiTxRuning", "PowerOnOff", "bSignalOnOff",
		"IsbAvMute", "bAvOnOff");
	/* bAvOnOff shows the GCP mute, as the vendor's */
	h.print(h, "%8s %13s %10s %10s %12s %9s\n\n", hd.up ? "Init" : "UnInit", hd.opened ? "Open" : "Close",
		hd.started ? "On" : "Off", hd.signal_on ? "On" : "Off", hd.gcp_muted ? "Mute" : "UnMute",
		hd.gcp_muted ? "On" : "Off");
	h.print(h, "%11s %12s %10s %7s %8s %14s\n", "EnableVideo", "TimingType", "OutputMode", "InColor", "OutColor",
		"DeepColorMode");
	h.print(h, "%11s %12s %10s %7s %8s %14s\n\n", a->v.on ? "Enable" : "Disable", timing_name(a->v.timing),
		name(mode_names, 5, a->v.mode), name(colour_names, 5, a->v.in_colour),
		name(colour_names, 5, a->v.out_colour), name(depth_names, 4, a->v.depth));
	h.print(h, "%11s %14s %8s %8s %11s\n", "EnableAudio", "IsMultiChannel", "BitDepth", "CodeType", "SampleRate");
	h.print(h, "%11s %14s %8s %8s %11s\n\n", a->a.on ? "Enable" : "Disable", a->a.multi ? "Yes" : "No",
		bits_name(a->a.bits), a->a.coding == 0 ? "PCM" : a->a.coding == 1 ? "NON_PCM" : "Unkown",
		name(rate_names, 8, a->a.rate));
	h.print(h, "%22s %22s %22s\n", "bEnableAviInfoFrame", "bEnableAudInfoFrame", "bEnableSpdInfoFrame");
	h.print(h, "%22s %22s %22s\n", a->avi_on ? "true" : "false", a->audio_on ? "true" : "false",
		a->spd_on ? "true" : "false");
	return 0;
}

static int show(struct dbg h, u32 dev, void *usr)
{
	report(h, dev);
	return 0;
}

static int cmd_getcap(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	return report(h, dev);
}

static int help(struct dbg h, u32 dev, void *usr)
{
	static const char *const lines[][2] = {
		{ "GetCap", "getCap" }, { "GetEdid", "getEdid blockId[0/1]" }, { "SetHdmiMode", "setHdmiMode hdmi/dvi" },
		{ "SetSiganal", "setSignal On/Off" }, { "SetMute", "setMute On/Off" },
		{ "GetInfoFrame", "getInfoFrame avi/audio/spd" },
		{ "SetInfoFrame", "setInfoFrame avi/audio/spd (offset) value" },
		{ "Timing", "Timing list/(change timmingId)" },
	};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(lines); i++) {
		h.print(h, "%s: \n", lines[i][0]);
		h.print(h, "    echo %s > /proc/mi_modules/mi_hdmi/mi_hdmi%d\n", lines[i][1], dev);
	}
	return 0;
}

static u32 number(const char *s)
{
	return simple_strtoul(s, NULL, 10);
}

static int cmd_edid(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	u8 block[128];
	char row[128];
	u32 sum = 0, i;
	u16 id;
	int err = ready(dev);

	if (err)
		return err;
	if (argc < 2)
		return BAD;
	id = number(argv[1]);
	if (sink_edid(id, block))
		return E_FAILED;
	h.print(h, ">>>> MI HDMI EDID Block: %d\n", id);
	h.print(h, "-----00-01-02-03-04-05-06-07-08-09-0A-0B-0C-0D-0E-0F\n");
	for (i = 0; i < sizeof(block); i++) {
		if (i % 16 == 0) {
			if (i)
				h.print(h, "%s\n", row);
			snprintf(row, sizeof(row), "%02xh:", i);
		}
		snprintf(row + strlen(row), sizeof(row) - strlen(row), " %02x", block[i]);
		sum += block[i];
	}
	h.print(h, "%s\n", row);
	h.print(h, "u32Sum: %#x, check %s\n", sum, sum & 0xff ? "NOK" : "OK");
	return 0;
}

/* without the module being up, as the vendor's; the whole programming without Start's waits */
static int cmd_mode(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	if (dev)
		return E_DEVID;
	if (argc < 2)
		return BAD;
	gcp_set(true);
	signal_set(false);
	picture_set(false);
	MhalHdmitxSetAttrBegin(hd.tx);
	if (!strcmp(argv[1], "hdmi"))
		hd.a.v.mode = 0;
	else if (!strcmp(argv[1], "dvi"))
		hd.a.v.mode = 2;
	program();
	MhalHdmitxSetAttrEnd(hd.tx);
	signal_set(true);
	picture_set(true);
	gcp_set(false);
	return 0;
}

static int on_off(const char *s)
{
	return !strcmp(s, "On") ? 1 : !strcmp(s, "Off") ? 0 : -1;
}

/* without the open or started check */
static int cmd_signal(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	int err = ready(dev), on;

	if (err)
		return err;
	on = argc < 2 ? -1 : on_off(argv[1]);
	if (on < 0)
		return BAD;
	signal_set(on);
	return 0;
}

/* SetAvMute's answer is not passed on */
static int cmd_mute(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	int on = argc < 2 ? -1 : on_off(argv[1]);

	if (on < 0)
		return BAD;
	hdmi_av_mute(0, on);
	return 0;
}

static int cmd_get_frame(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	static const char rule[] = "\n----------------------------------------- %s -------------------------------------------\n";
	const char *what = argc > 1 ? argv[1] : "";

	if (!strcmp(what, "avi")) {
		struct avi *a = &hd.avi;

		h.print(h, rule, "AviInfoFrame");
		h.print(h, "\n");
		h.print(h, "%19s %7s %10s %12s\n", "bEnableAfdOverWrite", "A0Value", "eColorType", "eColorimetry");
		h.print(h, "%19d %7d %10d %12d\n", a->afd_overwrite, a->a0, a->colour, a->colorimetry);
		h.print(h, "%15s %14s %12s\n", "eExtColorimetry", "eYccQuantRange", "eTimingType");
		h.print(h, "%15d %14d %12d\n", a->ext_colorimetry, a->quant, a->timing);
		h.print(h, "%9s %9s %12s\n", "eAfdRatio", "eScanInfo", "eAspectRatio");
		h.print(h, "%9d %9d %12d\n", a->afd_ratio, a->scan, a->aspect);
		h.print(h, rule, "AviInfoFrame");
	} else if (!strcmp(what, "audio")) {
		h.print(h, rule, "AudioInfoFrame");
		h.print(h, "\n");
		h.print(h, "%15s %14s %11s\n", "u32ChannelCount", "eAudioCodeType", "eSampleRate");
		h.print(h, "%15d %14d %11d\n", hd.audio.channels, hd.audio.coding, hd.audio.rate);
		h.print(h, rule, "AudioInfoFrame");
	} else if (!strcmp(what, "spd")) {
		u8 *v = hd.spd.vendor, *p = hd.spd.product;
		static const char eight[] = "   0x%x 0x%x 0x%x 0x%x 0x%x 0x%x 0x%x 0x%x\n";

		h.print(h, rule, "SpdInfoFrame");
		h.print(h, "\n");
		h.print(h, "au8VendorName:\n");
		h.print(h, eight, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7]);
		h.print(h, "au8ProductDescription:\n");
		h.print(h, eight, p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7]);
		h.print(h, eight, p[8], p[9], p[10], p[11], p[12], p[13], p[14], p[15]);
		h.print(h, rule, "SpdInfoFrame");
	} else {
		return BAD;
	}
	return 0;
}

/* one field of a kept frame replaced and the frame sent; SetInfoFrame's answer is not passed on. The vendor's spd form
 * needs four arguments, which mi_sys never passes, and writes no product byte (spec §2.6). */
static int cmd_set_frame(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	static const char *const avi_fields[] = {
		"eColorType", "eColorimetry", "eExtColorimetry", "eYccQuantRange", "eTimingType", "eAfdRatio",
		"eScanInfo", "eAspectRatio",
	};
	static const char *const audio_fields[] = { "u32ChannelCount", "eAudioCodeType", "eSampleRate" };
	struct frame f = { };
	unsigned int i;
	u16 v;

	if (argc < 4)
		return BAD;
	v = number(argv[3]);
	if (!strcmp(argv[1], "avi")) {
		u32 *words = &f.avi.colour;

		f.kind = FRAME_AVI;
		f.avi = hd.avi;
		if (!strcmp(argv[2], "bEnableAfdOverWrite")) {
			f.avi.afd_overwrite = v;
		} else if (!strcmp(argv[2], "A0Value")) {
			f.avi.a0 = v;
		} else {
			for (i = 0; i < ARRAY_SIZE(avi_fields) && strcmp(argv[2], avi_fields[i]); i++)
				;
			if (i == ARRAY_SIZE(avi_fields))
				return BAD;
			words[i] = v;
		}
	} else if (!strcmp(argv[1], "audio")) {
		u32 *words = &f.audio.channels;

		f.kind = FRAME_AUDIO;
		f.audio = hd.audio;
		for (i = 0; i < ARRAY_SIZE(audio_fields) && strcmp(argv[2], audio_fields[i]); i++)
			;
		if (i == ARRAY_SIZE(audio_fields))
			return BAD;
		words[i] = v;
	} else if (!strcmp(argv[1], "spd")) {
		u32 at;

		f.kind = FRAME_SPD;
		f.spd = hd.spd;
		if (argc != 5)
			return BAD;
		at = number(argv[3]) & 0xffff;
		if (!strcmp(argv[2], "au8VendorName")) {
			if (at - 1 > 6)
				return BAD;
			f.spd.vendor[at] = number(argv[4]);
		} else if (strcmp(argv[2], "au8ProductDescription") || at - 1 > 15) {
			return BAD;
		}
	} else {
		return BAD;
	}
	hdmi_set_frame(0, &f);
	return 0;
}

static int cmd_timing(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	u32 t;

	h.print(h, "Argc %d\n", argc);
	if (argc < 2 || argc > 3)
		return BAD;
	if (!strcmp(argv[1], "list")) {
		h.print(h, "Support Timing: \n");
		h.print(h, "%-4s: %-10s   \n", "Id", "Timing");
		for (t = 1; t < TIMINGS; t++)
			if (sendable(t))
				h.print(h, "%-4d : %-10s \n", t, timing_name(t));
		return 0;
	}
	if (strcmp(argv[1], "change"))
		return BAD;
	if (argc != 3) {
		h.print(h, "Invalid Arguments\n");
		return 0;
	}
	t = number(argv[2]);
	if (!sendable(t)) {
		h.print(h, "Not Support Such Timing Id: %d\n", t);
		return 0;
	}
	{
		struct attr a = hd.a;

		a.v.timing = t;
		hdmi_stop(dev);
		hdmi_set_attr(dev, &a);
		hdmi_start(dev);
	}
	h.print(h, "Change To Timing : %s\n", timing_name(t));
	return 0;
}

/* ---- the device file: the MI ioctl wrapper (mi-user-abi.md §3.1, mi_sys-2-interfaces.md §1.3) ---- */

struct wrap {
	u32 len, pad;
	u64 ptr;
};

static long hdmi_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	unsigned int nr = _IOC_NR(cmd), dir = _IOC_DIR(cmd);
	void __user *user;
	struct wrap w;
	void *p;
	long r;

	if (_IOC_TYPE(cmd) != 'i' || nr >= CALLS)
		return -EIO;
	if (!arg)
		return locked(nr, NULL);
	if (copy_from_user(&w, (void __user *)arg, sizeof(w)))
		return -EFAULT;
	if (w.len > _IOC_SIZE(cmd) || !(dir & (_IOC_READ | _IOC_WRITE)) || ((dir & _IOC_WRITE) && !w.len))
		return -EINVAL;
	/* differs: never shorter than the call's payload, and zeroed past what the caller wrote; the vendor's gives back
	 * its stack's bytes where a Get leaves its answer unwritten */
	p = kzalloc(max_t(size_t, w.len, PAYLOAD_MAX), GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	user = (void __user *)(uintptr_t)w.ptr;
	if ((dir & _IOC_WRITE) && copy_from_user(p, user, w.len)) {
		kfree(p);
		return -EFAULT;
	}
	r = locked(nr, p);
	if ((dir & _IOC_READ) && copy_to_user(user, p, w.len))
		r = -EFAULT;
	kfree(p);
	return r;
}

/* each open brings the module up; each close takes it down (spec §2.1) */
static int hdmi_file_open(struct inode *i, struct file *f)
{
	if ((f->f_flags & O_ACCMODE) != O_RDWR)
		return -EACCES;
	locked(0, NULL);
	return 0;
}

static int hdmi_file_release(struct inode *i, struct file *f)
{
	locked(1, NULL);
	return 0;
}

static const struct file_operations hdmi_fops = {
	.owner = THIS_MODULE,
	.open = hdmi_file_open,
	.unlocked_ioctl = hdmi_ioctl,
	.release = hdmi_file_release,
};

static struct miscdevice hdmi_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "mi_hdmi",
	.fops = &hdmi_fops,
	.mode = 0660,
};

/* ---- load ---- */

static int __init microcam_hdmi_init(void)
{
	int r;

	BUILD_BUG_ON(sizeof(struct attr) != 0x30 || offsetof(struct attr, a) != 0x1c || offsetof(struct attr, avi_on) != 0x2c);
	BUILD_BUG_ON(sizeof(struct frame) != 0x28 || sizeof(struct avi) != 0x24 || sizeof(struct edid) != 0x208);
	BUILD_BUG_ON(sizeof(struct attr_args) != 0x34 || sizeof(struct get_frame_args) != 0x30 ||
		     sizeof(struct set_frame_args) != 0x2c || sizeof(struct drive_args) != 0x10 ||
		     sizeof(struct timing_args) != 0xc || sizeof(struct edid_args) != 0x20c);
	BUILD_BUG_ON(sizeof(struct tx_attr) != 0x2c || sizeof(struct tx_mute) != 8 || sizeof(struct tx_sink) != 0x88 ||
		     sizeof(struct tx_frame) != 0x8c || offsetof(struct tx_frame, word) != 8);
	dir = proc_mkdir("mi_modules/mi_hdmi", NULL);
	if (!dir)
		return -ENOENT;
	r = misc_register(&hdmi_dev);
	if (r)
		proc_remove(dir);
	return r;
}

/* no open file is left: each holds the module */
static void __exit microcam_hdmi_exit(void)
{
	misc_deregister(&hdmi_dev);
	proc_remove(dir);
}

module_init(microcam_hdmi_init);
module_exit(microcam_hdmi_exit);
MODULE_LICENSE("Dual MIT/GPL");
MODULE_DESCRIPTION("microcam: HDMI transmitter driver in place of mi_hdmi");
