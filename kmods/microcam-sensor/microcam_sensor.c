// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_sensor: our sensor-pad driver in place of the vendor mi_sensor.ko of the YIZHAN 4K camera (SigmaStar SSC8836 /
 * Mercury6). The vendor's module: docs/firmware/components/mi-capture.md §2 («spec»); mhal's sensor side under it:
 * mhal-csi-snr.md §3 («snr»).
 *
 * Interface: the vendor one. `/dev/mi_sensor` takes the same 17 ioctls in the MI wrapper with the same payloads, checks
 * and MI error codes (spec §2.2), so libmi_sensor and any program written for it work unchanged. Each call goes to the
 * matching `MHal_SNR_*` and its answer is laid out as the MI structures want it (spec §2.3); what came back is kept per
 * pad for `/proc/mi_modules/mi_sensor/mi_sensor0`, whose two views and two commands (setmirrorflip, setfps) are the
 * vendor's (spec §2.5). The first open registers the pad set with mi_sys; the last close switches every enabled pad off.
 *
 * It behaves as the vendor's module does, its faults included but the one whose comment says how ours differs, and stands
 * on the vendor's mhal and mi_sys alone. Not carried over, as in our other MI modules: the debug_level / debug_file /
 * debug_func files and the log lines they gate.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/fcntl.h>
#include <linux/proc_fs.h>
#include <linux/string.h>
#include <microcam_linux.h>

MICROCAM_MEMZERO

/* ---- mhal's sensor calls (snr §3.3): 0 done, anything else refused ---- */
struct snr_info {		/* what MHal_SNR_GetInfo fills, 0x50 bytes */
	u32 intf, hdr, planes;
	u32 attr[9];		/* the interface's attributes */
	u8 early;
	u8 rsv[0x1f];
};
struct snr_plane {		/* MHal_SNR_GetPlaneInfo's, 0x48 bytes */
	u16 x, y, w, h;
	u32 fmt;		/* mhal's data-type code: 0x2a + the Bayer order for Bayer planes */
	u32 precision;
	u32 id, hdr_src;
	char name[32];
	u32 shutter, gain, comp_gain;
	u32 rsv;
};
struct snr_res {		/* MHal_SNR_GetRes's, 0x40 bytes; the geometry in 32-bit slots */
	u32 crop_w, crop_h, max_fps, min_fps, crop_x, crop_y, out_w, out_h;
	char desc[32];
};
struct snr_anadec { u32 a, b, c, d, e, f; };	/* analog decoders' source, 0x18 bytes */

int MHal_SNR_SensorEnable(u32 pad);
int MHal_SNR_SensorDisable(u32 pad);
int MHal_SNR_GetInfo(u32 pad, struct snr_info *i);
int MHal_SNR_GetPlaneInfo(u32 pad, u32 plane, struct snr_plane *p);
int MHal_SNR_GetFPS(u32 pad, u32 *fps);
int MHal_SNR_SetFPS(u32 pad, u32 fps);
int MHal_SNR_GetAnadecSrcAttr(u32 pad, u32 plane, struct snr_anadec *a);
int MHal_SNR_SetAnadecSrcAttr(u32 pad, u32 plane, struct snr_anadec *a);
int MHal_SNR_QueryResCount(u32 pad, u32 *n);
int MHal_SNR_GetRes(u32 pad, u32 idx, struct snr_res *r);
int MHal_SNR_GetCurRes(u32 pad, u8 *idx, struct snr_res *r);
int MHal_SNR_SetRes(u32 pad, u32 idx);
int MHal_SNR_SetOrien(u32 pad, u32 mirror, u32 flip);
int MHal_SNR_GetOrien(u32 pad, u8 *mirror, u8 *flip);
int MHal_SNR_SetPlaneMode(u32 pad, u32 on);
int MHal_SNR_CustFunction(u32 pad, u32 cmd, void *data);

/* ---- mi_sys (mi_sys-1-engine.md §2; mi_sys-2-interfaces.md §6, §10) ---- */
struct dbg;
typedef int (*dbg_print)(struct dbg h, const char *fmt, ...);
struct dbg {			/* MI_SYS_DEBUG_HANDLE_t, passed by value */
	dbg_print print;
	void *file;
};
#define P(...) h.print(h, __VA_ARGS__)
typedef int (*dump_fn)(struct dbg h, u32 dev, void *usr);
struct dumps { dump_fn dev, chn, in_port, out_port, help; };
typedef int (*cmd_fn)(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);
struct dev_info {		/* the registration record, 0x298 bytes; the pad set fills only the counts */
	u32 mod, dev, in_ports, out_ports, chns, passes;
	u8 rest[0x298 - 0x18];
};

void *mi_sys_RegisterDev(struct dev_info *info, void *usr, struct dumps *dumps, struct proc_dir_entry *dir);
int mi_sys_UnRegisterDev(void *h);
int mi_sys_RegistCommand(const char *cmd, u32 argc, cmd_fn fn, void *h);

/* ---- the user ABI (spec §2.2; mi-user-abi.md §4) ---- */
#define E(x) ((int)(0xA01B2000u | (x)))
#define E_PAD		E(0x01)		/* setmirrorflip / setfps on a pad not enabled */
#define E_PARAM		E(0x03)
#define E_NULL		E(0x06)
#define E_PADID		E(0x08)
#define E_NOMEM		E(0x09)
#define E_FAILED	E(0x1F)
#define MOD_SENSOR	0x1b

#define PADS		4
#define NO_PAD		PADS		/* what a pad past the last becomes: mhal refuses it */
#define PLANES		4
#define BAYER_BASE	0x2a		/* mhal's first Bayer code; MI's Bayer order counts from it */
#define BAYER_NONE	0xc

struct u_plane {		/* MI_SNR_PlaneInfo_t, 0x48 bytes */
	u32 id;
	char name[32];
	u16 x, y, w, h;
	u32 bayer, precision, hdr_src, shutter, gain, comp_gain, pixel;
};
struct u_res {			/* MI_SNR_Res_t, packed: 0x34 bytes */
	u16 crop_x, crop_y, crop_w, crop_h;
	u16 out_w, out_h;
	u32 max_fps, min_fps;
	char desc[32];
} __packed;
struct u_pad {			/* MI_SNR_PADInfo_t, 0x34 bytes */
	u32 planes, intf, hdr;
	u32 attr[9];
	u8 early, rsv[3];
};
struct u_anadec {		/* MI_SNR_Anadec_SrcAttr_t, 0x14 bytes */
	u32 a, b, c;
	u16 d, e;
	u32 f;
};

/* ---- what each pad's calls brought back (spec §2.4) ---- */
struct pad {
	bool on;
	u32 fps;
	struct { struct u_plane info; struct u_anadec anadec; } planes[PLANES];
	struct u_pad info;
	u32 res_count;
	struct u_res res;	/* the resolution in use */
	u8 res_idx, res_set;
	u8 mirror, flip;
	u8 plane_mode;
};

static DEFINE_MUTEX(api);	/* every ioctl, one at a time (the device frame's) */
static struct pad pads[PADS];
static u8 openers;
static void *sys;		/* the pad set as an mi_sys device */
static struct proc_dir_entry *snr_dir;

static u32 pad_of(u32 pad)
{
	return pad < PADS ? pad : NO_PAD;
}

/* where a pad's answers are kept; mhal refuses every pad past the last, so nothing reaches the sink but by a fault */
static struct pad *kept(u32 pad)
{
	static struct pad sink;

	return pad < PADS ? &pads[pad] : &sink;
}

/* ---- the calls (spec §2.2) ---- */

static int snr_enable(u32 pad)
{
	pad = pad_of(pad);
	if (MHal_SNR_SensorEnable(pad))
		return E_FAILED;
	kept(pad)->on = true;
	return 0;
}

static int snr_disable(u32 pad)
{
	pad = pad_of(pad);
	if (pad == NO_PAD)
		return E_FAILED;
	if (!pads[pad].on)
		return 0;
	if (MHal_SNR_SensorDisable(pad))
		return E_FAILED;
	pads[pad].on = false;
	return 0;
}

static int snr_pad_info(u32 pad, struct u_pad *o)
{
	struct snr_info i;

	pad = pad_of(pad);
	memset(&i, 0, sizeof(i));
	if (MHal_SNR_GetInfo(pad, &i))
		return E_FAILED;
	o->planes = i.planes;
	o->intf = i.intf;
	o->hdr = i.hdr;
	memcpy(o->attr, i.attr, sizeof(o->attr));
	o->early = i.early;
	kept(pad)->info = *o;
	return 0;
}

static int snr_plane_info(u32 pad, u32 plane, struct u_plane *o)
{
	struct snr_plane p;

	pad = pad_of(pad);
	if (pad == NO_PAD || plane >= PLANES)
		return E_FAILED;
	memset(&p, 0, sizeof(p));
	if (MHal_SNR_GetPlaneInfo(pad, plane, &p))
		return E_FAILED;
	o->id = p.id;
	memcpy(o->name, p.name, sizeof(o->name));
	o->x = p.x;
	o->y = p.y;
	o->w = p.w;
	o->h = p.h;
	o->bayer = p.fmt - BAYER_BASE < BAYER_NONE ? p.fmt - BAYER_BASE : BAYER_NONE;
	o->precision = p.precision;
	o->hdr_src = p.hdr_src;
	o->shutter = p.shutter;
	o->gain = p.gain;
	o->comp_gain = p.comp_gain;
	o->pixel = p.fmt;
	pads[pad].planes[plane].info = *o;
	return 0;
}

/* GetFps and SetFps hand mhal the pad as the caller named it */
static int snr_get_fps(u32 pad, u32 *fps)
{
	u32 v = 0;

	if (MHal_SNR_GetFPS(pad, &v))
		return E_FAILED;
	*fps = v;
	kept(pad)->fps = v;
	return 0;
}

static int snr_set_fps(u32 pad, u32 fps)
{
	if (MHal_SNR_SetFPS(pad, fps))
		return E_FAILED;
	kept(pad)->fps = fps;
	return 0;
}

static int snr_get_anadec(u32 pad, u32 plane, struct u_anadec *o)
{
	struct snr_anadec a;

	pad = pad_of(pad);
	if (pad == NO_PAD || plane >= PLANES)
		return E_FAILED;
	memset(&a, 0, sizeof(a));
	if (MHal_SNR_GetAnadecSrcAttr(pad, plane, &a))
		return E_FAILED;
	o->a = a.a;
	o->b = a.b;
	o->c = a.c;
	o->d = a.d;
	o->e = a.e;
	o->f = a.f;
	pads[pad].planes[plane].anadec = *o;
	return 0;
}

static int snr_set_anadec(u32 pad, u32 plane, struct u_anadec *in)
{
	struct snr_anadec a = { in->a, in->b, in->c, in->d, in->e, in->f };

	pad = pad_of(pad);
	if (pad == NO_PAD || plane >= PLANES)
		return E_FAILED;
	if (MHal_SNR_SetAnadecSrcAttr(pad, plane, &a))
		return E_FAILED;
	pads[pad].planes[plane].anadec = *in;
	return 0;
}

static int snr_res_count(u32 pad, u32 *n)
{
	u32 v = 0;

	pad = pad_of(pad);
	if (MHal_SNR_QueryResCount(pad, &v))
		return E_FAILED;
	*n = v;
	kept(pad)->res_count = v;
	return 0;
}

static void res_out(const struct snr_res *r, struct u_res *o)
{
	o->crop_x = r->crop_x;
	o->crop_y = r->crop_y;
	o->crop_w = r->crop_w;
	o->crop_h = r->crop_h;
	o->out_w = r->out_w;
	o->out_h = r->out_h;
	o->max_fps = r->max_fps;
	o->min_fps = r->min_fps;
	memcpy(o->desc, r->desc, sizeof(o->desc));
}

static int snr_get_res(u32 pad, u32 idx, struct u_res *o)
{
	struct snr_res r;

	memset(&r, 0, sizeof(r));
	if (MHal_SNR_GetRes(pad_of(pad), idx, &r))
		return E_FAILED;
	res_out(&r, o);
	return 0;
}

static int snr_cur_res(u32 pad, u8 *idx, struct u_res *o)
{
	struct snr_res r;
	u8 i = 0;

	pad = pad_of(pad);
	memset(&r, 0, sizeof(r));
	if (MHal_SNR_GetCurRes(pad, &i, &r))
		return E_FAILED;
	*idx = i;
	res_out(&r, o);
	kept(pad)->res_idx = i;
	kept(pad)->res = *o;
	return 0;
}

static int snr_set_res(u32 pad, u8 idx)
{
	pad = pad_of(pad);
	if (MHal_SNR_SetRes(pad, idx))
		return E_FAILED;
	kept(pad)->res_set = idx;
	return 0;
}

static int snr_set_orien(u32 pad, u8 mirror, u8 flip)
{
	pad = pad_of(pad);
	if (MHal_SNR_SetOrien(pad, mirror, flip))
		return E_FAILED;
	kept(pad)->mirror = mirror;
	kept(pad)->flip = flip;
	return 0;
}

static int snr_get_orien(u32 pad, u8 *mirror, u8 *flip)
{
	u8 m = 0, f = 0;

	pad = pad_of(pad);
	if (MHal_SNR_GetOrien(pad, &m, &f))
		return E_FAILED;
	*mirror = m;
	*flip = f;
	kept(pad)->mirror = m;
	kept(pad)->flip = f;
	return 0;
}

static int snr_set_plane_mode(u32 pad, u8 on)
{
	pad = pad_of(pad);
	if (MHal_SNR_SetPlaneMode(pad, on))
		return E_FAILED;
	kept(pad)->plane_mode = on;
	return 0;
}

static int snr_get_plane_mode(u32 pad, u8 *on)
{
	pad = pad_of(pad);
	if (pad == NO_PAD)
		return E_FAILED;
	*on = pads[pad].plane_mode;
	return 0;
}

/*
 * A driver-defined call: `size` bytes at the caller's `data` go to the driver, and come back when `dir` is 1. A call the
 * driver refuses is answered FAILED, nothing copied back; a `dir` past 1 is answered
 * ILLEGAL_PARAM, after the call.
 */
static int snr_cust(u32 pad, u32 cmd, u32 size, u32 data, u32 dir)
{
	void __user *u = (void __user *)(uintptr_t)data;
	unsigned long left;
	void *buf;

	pad = pad_of(pad);
	if (!data)
		return E_NULL;
	buf = kmalloc(size, GFP_KERNEL | __GFP_NOWARN);
	if (!buf)
		return E_NOMEM;
	left = copy_from_user(buf, u, size);
	if (left)
		memset(buf + size - left, 0, left);
	if (MHal_SNR_CustFunction(pad, cmd, buf)) {
		pr_err("sensor: pad %u function %#x refused\n", pad, cmd);
		kfree(buf);
		return E_FAILED;
	}
	if (dir == 1 && copy_to_user(u, buf, size))
		pr_err("sensor: pad %u function %#x not copied back\n", pad, cmd);
	kfree(buf);
	return dir < 2 ? 0 : E_PARAM;
}

/* ---- the views and commands of /proc/mi_modules/mi_sensor/mi_sensor0 (spec §2.5) ---- */

static const char *intf_name(u32 i)
{
	static const char *const names[] = { "BT656", "DIG_CAM", "BT1120_ST", "BT1120_INTE", "MIPI", "MAX" };

	return i < ARRAY_SIZE(names) ? names[i] : "ERROR";
}

static const char *bayer_name(u32 b)
{
	static const char *const names[] = { "RG", "GR", "BG", "GB", "R0", "G0", "B0", "G1", "G2", "I0", "G3", "I1",
					     "MAX" };

	return b < ARRAY_SIZE(names) ? names[b] : "ERROR";
}

static const char *precision_name(u32 p)
{
	static const char *const names[] = { "8BPP", "10BPP", "12BPP", "14BPP", "16BPP", "MAX" };

	return p < ARRAY_SIZE(names) ? names[p] : "ERROR";
}

static void res_row(struct dbg h, const char *label, const struct u_res *r)
{
	if (label)
		P("%10s%18s", label, r->desc);
	else
		P("%28s", r->desc);
	P("%7d%7d%7d%7d", r->crop_x, r->crop_y, r->crop_w, r->crop_h);
	P("%6d%6d%8d%8d\n", r->out_w, r->out_h, r->max_fps, r->min_fps);
}

/* each enabled pad: its state, its interface's attributes, its resolutions and the one in use — mhal asked again */
static int view_pads(struct dbg h, u32 dev, void *usr)
{
	struct u_pad info;
	struct u_res r, now;	/* zeroed once: a read mhal refuses shows the one before */
	u32 fps, n, i;
	u8 m, f, cur;
	u32 p;

	BUG_ON(!h.print);
	memset(&r, 0, sizeof(r));
	memset(&now, 0, sizeof(now));
	P("\r\n-------------------------- start dump Pad info --------------------------------\n");
	P("%7s%11s%9s%9s%7s%5s%8s%10s%9s%10s\n", "PadId", "PlaneMode", "bEnable", "bmirror", "bflip", "fps", "ResCnt",
	  "intfmode", "hdrmode", "planecnt");
	for (p = 0; p < PADS; p++) {
		struct pad *s = &pads[p];
		const u32 *a = s->info.attr;

		if (!s->on)
			continue;
		snr_pad_info(p, &info);
		snr_get_fps(p, &fps);
		n = 0;
		snr_res_count(p, &n);
		snr_get_orien(p, &m, &f);
		P("%7d%11d%9d%9d%7d%5d%8d", p, s->plane_mode, s->on, s->mirror, s->flip, s->fps, s->res_count);
		P("%10s%9d%10d\n", intf_name(s->info.intf), s->info.hdr, s->info.planes);
		if (s->info.intf == 4) {
			P("%15s%11s%9s%11s%11s%9s%11s%11s%10s\n", "MipiAttr", "HdrHwMode", "DataFmt", "HdrVchNum",
			  "HsyncMode", "LaneNum", "LPackType0", "LPackType1", "samDelay");
			P("%26d%9d%11d%11d%9d%11d%11d%10d\n", a[4], a[1], a[5], a[2], a[0], a[6], a[7], a[3]);
		} else if (s->info.intf == 0) {
			P("%16s%9s%9s%10s%6s%7s%6s%8s%8s%9s\n", "BT656Attr", "BitSwap", "ClkEdge", "Multinum", "VPol",
			  "PcPol", "HPol", "HDelay", "VDelay", "PcDelay");
			P("%25d%9d%10d%6d%7d%6d%8d%8d%9d\n", a[8], a[7], a[0], a[2], a[3], a[1], a[5], a[4], a[6]);
		} else {
			P("%19s%6s%7s%6s%8s%8s%9s\n", "ParallelAttr", "VPol", "PcPol", "HPol", "HDelay", "VDelay",
			  "PcDelay");
			P("%25d%7d%6d%8d%8d%9d\n", a[1], a[2], a[0], a[4], a[3], a[5]);
		}
		P("%10s%18s%7s%7s%7s%7s%6s%6s%8s%8s\n", "Res", "strResDesc", "CropX", "CropY", "CropW", "CropH", "OutW",
		  "OutH", "MaxFps", "MinFps");
		for (i = 0; i < n && i < 256; i++) {
			snr_get_res(p, i, &r);
			res_row(h, NULL, &r);
		}
		snr_cur_res(p, &cur, &now);
		res_row(h, "Cur", &now);
	}
	P("-------------------------- End dump Pad  info --------------------------------\n");
	return 0;
}

/* planes 0..2 of each enabled pad, as mhal gives them now */
static int view_planes(struct dbg h, u32 dev, void *usr)
{
	struct u_plane q;
	u32 p, i;

	BUG_ON(!h.print);
	P("\r\n-------------------------- start dump plane info --------------------------------\n");
	P("%7s%9s%20s%9s%10s%9s%7s%7s%7s%7s\n", "Padid", "Planeid", "SnrName", "BayerId", "ePixPrec", "eHdrSrc",
	  "CropX", "CropY", "CropW", "CropH");
	for (p = 0; p < PADS; p++) {
		if (!pads[p].on)
			continue;
		for (i = 0; i < 3; i++) {
			memset(&q, 0, sizeof(q));
			snr_plane_info(p, i, &q);
			P("%7d%9d%20s%9s%10s%9d", p, q.id, q.name, bayer_name(q.bayer), precision_name(q.precision),
			  q.hdr_src);
			P("%7d%7d%7d%7d\n", q.x, q.y, q.w, q.h);
		}
	}
	return 0;
}

static int view_help(struct dbg h, u32 dev, void *usr)
{
	BUG_ON(!h.print);
	P("\r\n setmirrorflip      [PadId, bMirror, bFlip];\n");
	P("\r\n setfps             [Padid, fps];\n");
	return 0;
}

static struct dumps views = { view_pads, view_planes, NULL, NULL, view_help };

static u32 num(const char *s)
{
	unsigned long v = 0;

	if (kstrtoul(s, 10, &v))
		v = simple_strtoul(s, NULL, 10);
	return v;
}

/* the pad a command names, switched on; or the refusal printed */
static int cmd_pad(struct dbg h, u32 pad)
{
	if (pad >= PADS) {
		P("not support Padid %d\n", pad);
		return E_PADID;
	}
	if (!pads[pad].on) {
		P("eSnrPadId %d, not enable\n", pad);
		return E_PAD;
	}
	return 0;
}

/* setmirrorflip <pad> <mirror> <flip>: the orientation, kept as the driver reads it back (0 whether or not it took) */
static int cmd_mirrorflip(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	u32 pad = num(argv[1]);
	u8 m = num(argv[2]), f = num(argv[3]);
	int r = cmd_pad(h, pad);

	if (r)
		return r;
	if (MHal_SNR_SetOrien(pad, m, f))
		pr_err("sensor: pad %u orientation %u %u refused\n", pad, m, f);
	m = f = 0;
	if (MHal_SNR_GetOrien(pad, &m, &f))
		pr_err("sensor: pad %u orientation not read\n", pad);
	pads[pad].mirror = m;
	pads[pad].flip = f;
	return 0;
}

/* setfps <pad> <fps> */
static int cmd_fps(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	u32 pad = num(argv[1]), fps = num(argv[2]);
	int r = cmd_pad(h, pad);

	if (r)
		return r;
	if (snr_set_fps(pad, fps)) {
		P("eSnrPadId %d, setfps %d fail\n", pad, fps);
		return E_FAILED;
	}
	return 0;
}

/* ---- the openers: the first registers the pad set, the last switches the pads off (spec §2.1) ---- */

static void snr_init(void)
{
	struct dev_info info = { .mod = MOD_SENSOR, .out_ports = 1, .chns = 1, .passes = 1 };

	if (openers++)
		return;
	sys = mi_sys_RegisterDev(&info, NULL, &views, snr_dir);
	mi_sys_RegistCommand("setmirrorflip", 3, cmd_mirrorflip, sys);
	mi_sys_RegistCommand("setfps", 2, cmd_fps, sys);
}

static void snr_deinit(void)
{
	u32 p;

	if (!openers || --openers)
		return;
	for (p = 0; p < PADS; p++)
		if (pads[p].on) {
			snr_disable(p);
			pads[p].on = false;
		}
	mi_sys_UnRegisterDev(sys);
	sys = NULL;
	memset(pads, 0, sizeof(pads));
}

/* ---- /dev/mi_sensor (spec §2.2) ---- */

struct wrap { u32 len, pad; u64 ptr; };

static int dispatch(unsigned int nr, u32 *k)
{
	u8 *b = (u8 *)k;

	switch (nr) {
	case 0x0: return snr_enable(k[0]);
	case 0x1: return snr_disable(k[0]);
	case 0x2: return snr_pad_info(k[0], (struct u_pad *)(k + 1));
	case 0x3: return snr_plane_info(k[0], k[1], (struct u_plane *)(k + 2));
	case 0x4: return snr_get_fps(k[0], &k[1]);
	case 0x5: return snr_set_fps(k[0], k[1]);
	case 0x6: return snr_get_anadec(k[0], k[1], (struct u_anadec *)(k + 2));
	case 0x7: return snr_set_anadec(k[0], k[1], (struct u_anadec *)(k + 2));
	case 0x8: return snr_res_count(k[0], &k[1]);
	case 0x9: return snr_get_res(k[0], b[4], (struct u_res *)(k + 2));
	case 0xa: return snr_cur_res(k[0], &b[4], (struct u_res *)(k + 2));
	case 0xb: return snr_set_res(k[0], b[4]);
	case 0xc: return snr_set_orien(k[0], b[4], b[5]);
	case 0xd: return snr_get_orien(k[0], &b[4], &b[5]);
	case 0xe: return snr_set_plane_mode(k[0], b[4]);
	case 0xf: return snr_get_plane_mode(k[0], &b[4]);
	case 0x10: return snr_cust(k[0], k[1], k[2], k[3], k[4]);
	}
	return -EIO;
}

#define PAYLOAD_MAX	0x50	/* GetPlaneInfo's */

static long snr_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	unsigned int nr = _IOC_NR(cmd);
	struct wrap w;
	u32 *k;
	long ret;

	if (_IOC_TYPE(cmd) != 'i' || nr > 0x10)
		return -EIO;
	if (!arg)
		return -EINVAL;
	if (copy_from_user(&w, (void __user *)arg, sizeof(w)))
		return -EFAULT;
	if (w.len > _IOC_SIZE(cmd) || !(_IOC_DIR(cmd) & (_IOC_READ | _IOC_WRITE)) || ((_IOC_DIR(cmd) & _IOC_WRITE) && !w.len))
		return -EINVAL;
	k = kzalloc(max_t(u32, ALIGN(w.len, 8), PAYLOAD_MAX), GFP_KERNEL);
	if (!k)
		return -ENOMEM;
	if ((_IOC_DIR(cmd) & _IOC_WRITE) && copy_from_user(k, (void __user *)(uintptr_t)w.ptr, w.len)) {
		kfree(k);
		return -EFAULT;
	}
	mutex_lock(&api);
	ret = dispatch(nr, k);
	mutex_unlock(&api);
	if ((_IOC_DIR(cmd) & _IOC_READ) && copy_to_user((void __user *)(uintptr_t)w.ptr, k, w.len))
		ret = -EFAULT;
	kfree(k);
	return ret;
}

/* the device frame takes a file open for reading and writing only */
static int snr_open(struct inode *i, struct file *f)
{
	if ((f->f_flags & O_ACCMODE) != O_RDWR)
		return -EACCES;
	mutex_lock(&api);
	snr_init();
	mutex_unlock(&api);
	return 0;
}

static int snr_release(struct inode *i, struct file *f)
{
	mutex_lock(&api);
	snr_deinit();
	mutex_unlock(&api);
	return 0;
}

static const struct file_operations snr_fops = {
	.owner = THIS_MODULE,
	.open = snr_open,
	.unlocked_ioctl = snr_ioctl,
	.release = snr_release,
};

static struct miscdevice snr_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "mi_sensor",
	.fops = &snr_fops,
	.mode = 0660,
};

/* ---- the module ---- */

static int __init microcam_sensor_init(void)
{
	int r;

	BUILD_BUG_ON(sizeof(struct snr_info) != 0x50 || offsetof(struct snr_info, early) != 0x30);
	BUILD_BUG_ON(sizeof(struct snr_plane) != 0x48 || offsetof(struct snr_plane, shutter) != 0x38);
	BUILD_BUG_ON(sizeof(struct snr_res) != 0x40 || sizeof(struct snr_anadec) != 0x18);
	BUILD_BUG_ON(sizeof(struct u_plane) != 0x48 || offsetof(struct u_plane, bayer) != 0x2c);
	BUILD_BUG_ON(sizeof(struct u_res) != 0x34 || offsetof(struct u_res, desc) != 0x14);
	BUILD_BUG_ON(sizeof(struct u_pad) != 0x34 || sizeof(struct u_anadec) != 0x14);
	BUILD_BUG_ON(sizeof(struct dev_info) != 0x298);
	snr_dir = proc_mkdir("mi_modules/mi_sensor", NULL);
	if (!snr_dir)
		return -ENOENT;
	r = misc_register(&snr_misc);
	if (r) {
		proc_remove(snr_dir);
		return r;
	}
	return 0;
}

static void __exit microcam_sensor_exit(void)
{
	misc_deregister(&snr_misc);
	mutex_lock(&api);
	while (openers)
		snr_deinit();
	mutex_unlock(&api);
	proc_remove(snr_dir);
}

module_init(microcam_sensor_init);
module_exit(microcam_sensor_exit);
MODULE_LICENSE("Dual MIT/GPL");
MODULE_DESCRIPTION("microcam: sensor pad driver in place of mi_sensor");
