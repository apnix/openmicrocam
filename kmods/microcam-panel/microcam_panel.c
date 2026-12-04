// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_panel: display panel driver in place of mi_panel.ko for the YIZHAN 4K microscope camera
 * (SigmaStar SSC8836 / Mercury6). Specification: docs/firmware/components/panel-mipitx.md §3, §4.8
 * and config_tool.md §5.2.
 *
 * Interface: /dev/mi_panel accepts the 16-byte MI ioctl wrapper (type 'i', nr 0x00..0x12, slots
 * 0x0f..0x11 absent), and /proc/mi_modules/mi_panel/mi_panel0 exposes the active panel state and
 * six text commands (pattern, setssc, settiming, setmipidsi, dumpmipicmd, dumpmcucmd).
 * Closing any open /dev/mi_panel descriptor tears down all panel instances.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/string.h>
#include <linux/io.h>
#include <microcam_linux.h>

MICROCAM_MEMZERO

/* ---- mhal PNL interface (panel-mipitx.md §4): 1 is success, 0 is failure ---- */
int MhalPnlCreateInstanceEx(void **ctx, u32 link, u16 id);
int MhalPnlDestroyInstance(void *ctx);
int MhalPnlSetUnifiedParamConfig(void *ctx, void *cfg);
int MhalPnlSetParamConfig(void *ctx, void *cfg);
int MhalPnlSetMipiDsiConfig(void *ctx, void *cfg);
int MhalPnlGetMipiDsiConfig(void *ctx, void *cfg);
int MhalPnlSetSscConfig(void *ctx, void *cfg);
int MhalPnlSetTimingConfig(void *ctx, void *cfg);
int MhalPnlSetPowerConfig(void *ctx, void *cfg);
int MhalPnlGetPowerConfig(void *ctx, void *cfg);
int MhalPnlSetBackLightOnOffConfig(void *ctx, void *cfg);
int MhalPnlGetBackLightOnOffConfig(void *ctx, void *cfg);
int MhalPnlSetBackLightLevelConfig(void *ctx, void *cfg);
int MhalPnlGetBackLightLevelConfig(void *ctx, void *cfg);
int MhalPnlSetDrvCurrentConfig(void *ctx, void *cfg);
int MhalPnlSetTestPatternConfig(void *ctx, void *cfg);

/* ---- mi_sys interface (mi_sys-1-engine.md §2; mi_sys-2-interfaces.md §6) ---- */
struct dbg;
typedef int (*dbg_print)(struct dbg h, const char *fmt, ...);
struct dbg {
	dbg_print print;
	void *file;
};
typedef int (*dump_fn)(struct dbg h, u32 dev, void *usr);
struct dumps { dump_fn dev, chn, in_port, out_port, help; };
typedef int (*cmd_fn)(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);

void *mi_sys_RegisterDev(u32 *info, void *usr, struct dumps *dumps, struct proc_dir_entry *dir);
int mi_sys_UnRegisterDev(void *h);
int mi_sys_RegistCommand(const char *cmd, u32 argc, cmd_fn fn, void *h);
u8 *MI_SYSCFG_GetPanelInfo(u32 link, u32 timing);

/* ---- Constants and byte-offset helpers ---- */
#define MOD_PANEL	0x19
#define CALLS		0x13
#define MAX_SLOTS	100
#define ERR_FAIL	0x1f
#define UNIFIED_SZ	0xd4
#define PARAM_SZ	0x90
#define MHAL_PARAM_SZ	0x94
#define DSI_SZ		0x4c
#define TIMING_SZ	0x1a
#define PAYLOAD_MAX	0x94

static inline u8 rd8(const u8 *b, u32 off)
{
	return b[off];
}

static inline u16 rd16(const u8 *b, u32 off)
{
	return (u16)(b[off] | ((u16)b[off + 1] << 8));
}

static inline u32 rd32(const u8 *b, u32 off)
{
	return (u32)rd16(b, off) | ((u32)rd16(b, off + 2) << 16);
}

static inline void wr16(u8 *b, u32 off, u16 v)
{
	b[off] = (u8)v;
	b[off + 1] = (u8)(v >> 8);
}

static inline void wr32(u8 *b, u32 off, u32 v)
{
	wr16(b, off, (u16)v);
	wr16(b, off + 2, (u16)(v >> 16));
}

static bool valid_link(u32 v)
{
	switch (v) {
	case 0:
	case 1:
	case 0xb:
	case 0xc:
	case 0xe:
	case 0xf:
	case 0x10:
	case 0x11:
		return true;
	}
	return false;
}

static u32 clamp_link(u32 v)
{
	return valid_link(v) ? v : 0;
}

/*
 * The MIPI-DSI controller's clock: clkgen 1038.5E, bit 8 set = gated. The display path opens it when its output is
 * MIPI-DSI; mhal's DSI bring-up writes the controller's registers without looking. With the clock gated (the camera's
 * HDMI output) the stock module's Init of a DSI panel reset the camera, so ours refuses it.
 */
#define DSI_CLK_REG	0x1F207178
#define DSI_CLK_GATED	0x0100

static bool dsi_clock_on(void)
{
	void __iomem *r = ioremap(DSI_CLK_REG, 2);
	u16 v;

	if (!r)
		return false;
	v = readw(r);
	iounmap(r);
	return !(v & DSI_CLK_GATED);
}

/* ---- State ---- */
struct panel_slot {
	void *ctx;
	u32 intf;
	u8 power_on;
	u8 bl_on;
	u16 bl_duty;
	u16 bl_period;
	u8 ssc_en;
	u16 ssc_step;
	u16 ssc_span;
	u8 dsi_cfg[DSI_SZ];
	u8 timing_cfg[TIMING_SZ];
	u16 drv_cur;
	u8 pattern[8];
	u8 param_cfg[PARAM_SZ];
	u8 unified[UNIFIED_SZ];
};

static DEFINE_MUTEX(panel_gate);
static struct panel_slot *panel_slots[MAX_SLOTS];
static void *panel_sys;
static struct proc_dir_entry *panel_dir;

static struct panel_slot *find_slot(u32 intf)
{
	unsigned int i;

	for (i = 0; i < MAX_SLOTS; i++) {
		if (panel_slots[i] && panel_slots[i]->intf == intf)
			return panel_slots[i];
	}
	return NULL;
}

/* ---- SYSCFG 0x170-byte record -> 0xd4-byte MhalPnlUnifiedParamConfig_t ---- */
static void record_to_unified(const u8 *rec, u8 *u)
{
	u32 v, i;

	memset(u, 0, UNIFIED_SZ);
	*(const u8 **)u = rec + 2;
	wr32(u, 0x04, clamp_link(rd32(rec, 0x84)));

	if (rd8(rec, 0x8c)) {
		u[0x08] = rd8(rec, 0x8c);
		memcpy(u + 0x18, rec + 0x9c, 0x10);
		wr16(u, 0x28, rd16(rec, 0xae));
		wr16(u, 0x2a, rd16(rec, 0xb4));
		wr32(u, 0x2c, rd32(rec, 0xbc));
	}
	if (rd8(rec, 0x8d)) {
		u[0x09] = rd8(rec, 0x8d);
		wr32(u, 0x34, rd32(rec, 0xc4));
	}
	if (rd8(rec, 0x8e)) {
		u[0x0a] = rd8(rec, 0x8e);
		v = rd8(rec, 0xc8);
		u[0x38] = (v == 1 || v == 2) ? v : 3;
		v = rd8(rec, 0xc9);
		u[0x39] = (v == 1 || v == 3) ? v : 2;
		v = rd8(rec, 0xca);
		u[0x3a] = (v >= 1 && v <= 3) ? v : 1;
		u[0x3b] = rd8(rec, 0xcb);
	}
	if (rd8(rec, 0x90)) {
		u[0x0b] = rd8(rec, 0x90);
		v = rd32(rec, 0xd0);
		wr32(u, 0x3c, v > 3 ? 2 : v);
	}
	if (rd8(rec, 0x91)) {
		u[0x0c] = rd8(rec, 0x91);
		wr32(u, 0x40, rd32(rec, 0xd4));
	}
	if (rd8(rec, 0x8f)) {
		u[0x0d] = rd8(rec, 0x8f);
		wr32(u, 0x46, rd32(rec, 0xcc));
	}
	if (rd8(rec, 0x92)) {
		u[0x0e] = rd8(rec, 0x92);
		wr16(u, 0x4a, rd16(rec, 0xd8));
	}
	if (rd8(rec, 0x94)) {
		u[0x13] = rd8(rec, 0x94);
		u[0x74] = rd8(rec, 0x164);
		wr32(u, 0x78, rd32(rec, 0x160));
	}
	if (rd8(rec, 0x95)) {
		u[0x14] = rd8(rec, 0x95);
		wr32(u, 0x7c, rd32(rec, 0x168));
		wr32(u, 0x80, rd32(rec, 0x16c));
	}
	if (rd8(rec, 0x93)) {
		u[0x15] = rd8(rec, 0x93);
		for (i = 0; i < 14; i++)
			u[0x84 + i] = rd8(rec, 0x104 + 2 * i);
		for (i = 0; i < 5; i++)
			wr32(u, 0x92 + 4 * i, rd32(rec, 0x120 + 4 * i));
		v = rd32(rec, 0x134);
		wr32(u, 0xa8, (v >= 1 && v <= 4) ? v : 1);
		v = rd32(rec, 0x138);
		wr32(u, 0xac, v > 3 ? 3 : v);
		v = rd32(rec, 0x13c);
		wr32(u, 0xb0, v > 3 ? 1 : v);
		wr32(u, 0xb4, rd32(rec, 0x140));
		wr32(u, 0xb8, rd32(rec, 0x144));
		u[0xbc] = rd8(rec, 0x148);
		for (i = 0; i < 4; i++)
			wr32(u, 0xbe + 4 * i, rd32(rec, 0x14a + 4 * i));
		wr16(u, 0xce, rd16(rec, 0x15a));
		v = rd32(rec, 0x15c);
		wr32(u, 0xd0, v <= 1 ? v : 0);
	}
	if (rd8(rec, 0x99)) {
		u[0x0f] = rd8(rec, 0x96);
		u[0x10] = rd8(rec, 0x97);
		u[0x11] = rd8(rec, 0x98);
		u[0x12] = rd8(rec, 0x99);
		wr16(u, 0x4c, rd16(rec, 0xda));
		u[0x4e] = rd8(rec, 0xdc);
		wr32(u, 0x50, rd32(rec, 0xe0));
		wr32(u, 0x54, rd32(rec, 0xe4));
		wr16(u, 0x58, rd16(rec, 0xe8));
		u[0x5a] = rd8(rec, 0xea);
		v = rd32(rec, 0xec);
		wr32(u, 0x5c, v <= 1 ? v : 0);
		v = rd32(rec, 0xf0);
		wr32(u, 0x60, v > 0x12 ? 0 : v);
		for (i = 0; i < 4; i++)
			wr32(u, 0x64 + 4 * i, rd32(rec, 0xf4 + 4 * i));
	}
}

/* ---- Procfs declarations ---- */
static int panel_show(struct dbg h, u32 dev, void *usr);
static int panel_help(struct dbg h, u32 dev, void *usr);
static int cmd_pattern(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);
static int cmd_setssc(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);
static int cmd_settiming(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);
static int cmd_setmipidsi(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);
static int cmd_dumpmipicmd(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);
static int cmd_dumpmcucmd(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);

static struct dumps panel_dumps = {
	.dev = panel_show,
	.help = panel_help,
};

static void register_sys_dev(void)
{
	static u32 info[0x298 / 4];
	static const struct { const char *name; u32 args; cmd_fn fn; } cmds[] = {
		{ "pattern",     3, cmd_pattern },
		{ "setssc",      3, cmd_setssc },
		{ "settiming",   4, cmd_settiming },
		{ "setmipidsi",  2, cmd_setmipidsi },
		{ "dumpmipicmd", 0, cmd_dumpmipicmd },
		{ "dumpmcucmd",  0, cmd_dumpmcucmd },
	};
	unsigned int i;

	if (panel_sys)
		return;
	memset(info, 0, sizeof(info));
	info[0] = MOD_PANEL;
	info[5] = 1; /* 1 pass */
	panel_sys = mi_sys_RegisterDev(info, NULL, &panel_dumps, panel_dir);
	if (!panel_sys)
		return;
	for (i = 0; i < ARRAY_SIZE(cmds); i++)
		mi_sys_RegistCommand(cmds[i].name, cmds[i].args, cmds[i].fn, panel_sys);
}

/* ---- Core operations ---- */

static int op_init(u32 intf)
{
	u32 link = clamp_link(intf);
	struct panel_slot *s;
	const u8 *rec;
	unsigned int free_idx;

	/* BT656 (12) and BT1120 (14) are configured by mi_disp directly. */
	if ((intf & ~2u) == 0xc)
		return 0;
	if (find_slot(intf))
		return 0;
	for (free_idx = 0; free_idx < MAX_SLOTS && panel_slots[free_idx]; free_idx++)
		;
	if (free_idx == MAX_SLOTS)
		return ERR_FAIL;
	if (link == 0xb && !dsi_clock_on()) {
		pr_err("mi_panel: MIPI-DSI Init refused, the DSI controller's clock is off\n");
		return ERR_FAIL;
	}

	s = kzalloc(sizeof(*s), GFP_KERNEL);
	if (!s)
		return ERR_FAIL;

	rec = MI_SYSCFG_GetPanelInfo(link, 0x38);
	if (!rec) {
		kfree(s);
		return ERR_FAIL;
	}
	if (!MhalPnlCreateInstanceEx(&s->ctx, link, rd16(rec, 0))) {
		kfree(s);
		return ERR_FAIL;
	}

	s->intf = intf;
	panel_slots[free_idx] = s;
	record_to_unified(rec, s->unified);
	MhalPnlSetUnifiedParamConfig(s->ctx, s->unified);
	register_sys_dev();
	return 0;
}

static int op_deinit(void)
{
	unsigned int i;

	if (panel_sys) {
		mi_sys_UnRegisterDev(panel_sys);
		panel_sys = NULL;
	}
	for (i = 0; i < MAX_SLOTS; i++) {
		if (!panel_slots[i])
			continue;
		if (!MhalPnlDestroyInstance(panel_slots[i]->ctx))
			return ERR_FAIL;
		kfree(panel_slots[i]);
		panel_slots[i] = NULL;
	}
	return 0;
}

static int op_set_power(u32 intf, const u8 *cfg)
{
	struct panel_slot *s = find_slot(intf);
	u8 en;

	if (!s)
		return 0;
	en = cfg[0] != 0;
	if (!MhalPnlSetPowerConfig(s->ctx, &en))
		return ERR_FAIL;
	s->power_on = cfg[0];
	return 0;
}

static int op_get_power(u32 intf, u8 *cfg)
{
	struct panel_slot *s = find_slot(intf);
	u8 en = 0;

	if (!s)
		return 0;
	if (!MhalPnlGetPowerConfig(s->ctx, &en))
		return ERR_FAIL;
	cfg[0] = en;
	return 0;
}

static int op_set_bl(u32 intf, const u8 *cfg)
{
	struct panel_slot *s = find_slot(intf);
	u8 en;

	if (!s)
		return 0;
	en = cfg[0] != 0;
	if (!MhalPnlSetBackLightOnOffConfig(s->ctx, &en))
		return ERR_FAIL;
	s->bl_on = cfg[0];
	return 0;
}

static int op_get_bl(u32 intf, u8 *cfg)
{
	struct panel_slot *s = find_slot(intf);
	u8 en = 0;

	if (!s)
		return 0;
	if (!MhalPnlGetBackLightOnOffConfig(s->ctx, &en))
		return ERR_FAIL;
	cfg[0] = en;
	return 0;
}

static int op_set_bl_level(u32 intf, const u8 *cfg)
{
	struct panel_slot *s = find_slot(intf);
	u16 lv[2];

	if (!s)
		return 0;
	lv[0] = rd16(cfg, 2);
	lv[1] = rd16(cfg, 4);
	if (!MhalPnlSetBackLightLevelConfig(s->ctx, lv))
		return ERR_FAIL;
	s->bl_duty = lv[0];
	s->bl_period = lv[1];
	return 0;
}

static int op_get_bl_level(u32 intf, u8 *cfg)
{
	struct panel_slot *s = find_slot(intf);
	u16 lv[2] = { 0, 0 };

	if (!s)
		return 0;
	if (!MhalPnlGetBackLightLevelConfig(s->ctx, lv))
		return ERR_FAIL;
	wr16(cfg, 2, lv[0]);
	wr16(cfg, 4, lv[1]);
	return 0;
}

static int op_set_ssc(u32 intf, const u8 *cfg)
{
	struct panel_slot *s = find_slot(intf);
	struct {
		u8 en;
		u8 pad;
		u16 step;
		u16 span;
		u16 mod;
		u16 dev;
	} mhal_ssc = { 0 };

	if (!s)
		return 0;
	mhal_ssc.en = cfg[0] != 0;
	mhal_ssc.step = rd16(cfg, 2);
	mhal_ssc.span = rd16(cfg, 4);
	if (!MhalPnlSetSscConfig(s->ctx, &mhal_ssc))
		return ERR_FAIL;
	s->ssc_en = cfg[0];
	s->ssc_step = mhal_ssc.step;
	s->ssc_span = mhal_ssc.span;
	return 0;
}

static int op_set_mipi_dsi(u32 intf, const u8 *cfg)
{
	struct panel_slot *s = find_slot(intf);
	u8 mhal_dsi[DSI_SZ];
	u32 lanes, fmt, ctrl, cmd_sz, cmd_uptr;
	void *kbuf = NULL;
	int ok;

	if (!s)
		return 0;
	memset(mhal_dsi, 0, sizeof(mhal_dsi));
	memcpy(mhal_dsi, cfg, 0x22);

	lanes = rd32(cfg, 0x24);
	wr32(mhal_dsi, 0x24, lanes <= 3 ? lanes : 4);
	fmt = rd32(cfg, 0x28);
	wr32(mhal_dsi, 0x28, fmt <= 2 ? fmt : 3);
	ctrl = rd32(cfg, 0x2c);
	wr32(mhal_dsi, 0x2c, ctrl <= 2 ? ctrl : 3);

	cmd_uptr = rd32(cfg, 0x30);
	cmd_sz = rd32(cfg, 0x34);
	if (cmd_sz) {
		kbuf = kmalloc(cmd_sz, GFP_KERNEL);
		if (!kbuf)
			return 0;
		if (copy_from_user(kbuf, (void __user *)(uintptr_t)cmd_uptr, cmd_sz)) {
			kfree(kbuf);
			return ERR_FAIL;
		}
	}
	*(void **)(mhal_dsi + 0x30) = kbuf;
	wr32(mhal_dsi, 0x34, cmd_sz);
	mhal_dsi[0x38] = cfg[0x38];
	memcpy(mhal_dsi + 0x3a, cfg + 0x3a, 0x0d);
	wr32(mhal_dsi, 0x48, rd32(cfg, 0x48) == 1 ? 1 : 0);

	ok = MhalPnlSetMipiDsiConfig(s->ctx, mhal_dsi);
	kfree(kbuf);
	if (!ok)
		return ERR_FAIL;
	memcpy(s->dsi_cfg, cfg, DSI_SZ);
	return 0;
}

static int op_set_timing(u32 intf, const u8 *cfg)
{
	struct panel_slot *s = find_slot(intf);
	u16 mhal_t[13];
	unsigned int i;

	if (!s)
		return 0;
	for (i = 0; i < 13; i++)
		mhal_t[i] = rd16(cfg, i * 2);
	/* User struct has Height at +0x10 and Width at +0x12; mhal expects HActive then VActive. */
	mhal_t[8] = rd16(cfg, 0x12);
	mhal_t[9] = rd16(cfg, 0x10);
	if (!MhalPnlSetTimingConfig(s->ctx, mhal_t))
		return ERR_FAIL;
	memcpy(s->timing_cfg, cfg, TIMING_SZ);
	return 0;
}

static int op_set_drv_cur(u32 intf, const u8 *cfg)
{
	struct panel_slot *s = find_slot(intf);
	u16 cur;

	if (!s)
		return 0;
	cur = rd16(cfg, 0);
	if (!MhalPnlSetDrvCurrentConfig(s->ctx, &cur))
		return ERR_FAIL;
	s->drv_cur = cur;
	return 0;
}

static int op_set_pattern(u32 intf, const u8 *cfg)
{
	struct panel_slot *s = find_slot(intf);
	struct {
		u8 en;
		u8 pad;
		u16 r, g, b;
	} tp = { 0 };

	if (!s)
		return 0;
	tp.en = cfg[0] != 0;
	tp.r = rd16(cfg, 2);
	tp.g = rd16(cfg, 4);
	tp.b = rd16(cfg, 6);
	if (!MhalPnlSetTestPatternConfig(s->ctx, &tp))
		return ERR_FAIL;
	memcpy(s->pattern, cfg, sizeof(s->pattern));
	return 0;
}

static int op_set_param(u32 intf, const u8 *cfg)
{
	struct panel_slot *s = find_slot(intf);
	u8 mhal_p[MHAL_PARAM_SZ];
	u32 v;

	if (!s)
		return 0;
	memset(mhal_p, 0, sizeof(mhal_p));
	wr32(mhal_p, 0x00, rd32(cfg, 0x00));
	mhal_p[0x06] = cfg[0x04];
	wr32(mhal_p, 0x08, clamp_link(rd32(cfg, 0x08)));
	memcpy(mhal_p + 0x0c, cfg + 0x0c, 0x46);

	v = rd32(cfg, 0x54);
	wr32(mhal_p, 0x54, (v == 0 || v == 1) ? v : 2);
	wr16(mhal_p, 0x58, rd16(cfg, 0x58));
	v = rd32(cfg, 0x5c);
	wr32(mhal_p, 0x5c, (v == 0 || v == 2) ? v : 3);
	v = rd32(cfg, 0x60);
	wr32(mhal_p, 0x60, (v == 0 || v == 1 || v == 3) ? v : 2);
	memcpy(mhal_p + 0x64, cfg + 0x64, 5);
	wr32(mhal_p, 0x6c, rd32(cfg, 0x6c));
	wr32(mhal_p, 0x70, rd32(cfg, 0x70));
	v = rd32(cfg, 0x74);
	wr32(mhal_p, 0x74, (v == 0 || v == 1) ? v : 2);
	mhal_p[0x78] = cfg[0x78];
	memcpy(mhal_p + 0x7c, cfg + 0x7c, 20);

	if (!MhalPnlSetParamConfig(s->ctx, mhal_p))
		return ERR_FAIL;
	memcpy(s->param_cfg, cfg, PARAM_SZ);
	if (rd16(cfg, 0x4a) || rd16(cfg, 0x4c)) {
		s->ssc_en = 1;
		s->ssc_step = rd16(cfg, 0x4a);
		s->ssc_span = rd16(cfg, 0x4c);
	}
	return 0;
}

static int op_get_param(u32 intf, u8 *out)
{
	struct panel_slot *s = find_slot(intf);
	const u8 *u;
	u32 dclk;

	if (!s)
		return ERR_FAIL;
	u = s->unified;
	wr32(out, 0x00, rd32(u, 0x00));
	wr16(out, 0x28, rd16(u, 0x18));
	wr16(out, 0x2a, rd16(u, 0x1a));
	wr16(out, 0x2c, rd16(u, 0x1c));
	wr16(out, 0x2e, rd16(u, 0x1e));
	wr16(out, 0x30, rd16(u, 0x20));
	wr16(out, 0x32, rd16(u, 0x22));
	wr16(out, 0x34, rd16(u, 0x24));
	wr16(out, 0x36, rd16(u, 0x26));
	wr16(out, 0x3a, rd16(u, 0x28));
	wr16(out, 0x40, rd16(u, 0x2a));
	/* The SDK's u16DCLK is in MHz; the record's clock comes in MHz or in Hz. */
	dclk = rd32(u, 0x2c);
	wr16(out, 0x46, dclk < 1000000 ? dclk : dclk / 1000000);
	return 0;
}

/* The panels made by Init and not yet taken down. */
static int op_get_total_num(u8 *out)
{
	u32 n = 0;
	int i;

	for (i = 0; i < MAX_SLOTS; i++)
		n += panel_slots[i] != NULL;
	wr32(out, 0, n);
	return 0;
}

/* ---- Procfs views and commands ---- */

static const char *link_label(u32 v)
{
	static const char *const tbl[] = {
		[0] = "TTL", [1] = "LVDS", [2] = "RSDS", [3] = "MINILVDS",
		[4] = "ANALOG_MINILVDS", [5] = "DIGITAL_MINILVDS", [6] = "MFC",
		[7] = "DAC_I", [8] = "DAC_P", [9] = "PDPLVDS", [10] = "EXT",
		[11] = "MIPI_DSI", [12] = "BT656", [14] = "BT1120",
		[15] = "MCU_TYPE", [16] = "SRGB", [17] = "TTL_SPI",
	};

	return v < ARRAY_SIZE(tbl) && tbl[v] ? tbl[v] : "UNKNOWN";
}

static const char *out_fmt_label(u32 v)
{
	static const char *const tbl[] = { "10BIT", "6BIT", "8BIT", "565BIT" };

	return v < ARRAY_SIZE(tbl) ? tbl[v] : "UNKNOWN";
}

static const char *lane_label(u32 v)
{
	static const char *const tbl[] = { NULL, "1lane", "2lane", "3lane", "4lane" };

	return v < ARRAY_SIZE(tbl) && tbl[v] ? tbl[v] : "UNKNOWN";
}

static const char *dsi_fmt_label(u32 v)
{
	static const char *const tbl[] = { "rgb565", "rgb666", "loosely_rgb666", "rgb888" };

	return v < ARRAY_SIZE(tbl) ? tbl[v] : "UNKNOWN";
}

static const char *dsi_ctrl_label(u32 v)
{
	static const char *const tbl[] = { "cmd_mode", "sync_pulse", "sync_event", "burst_mode" };

	return v < ARRAY_SIZE(tbl) ? tbl[v] : "UNKNOWN";
}

static const char *mcu_bus_label(u32 v)
{
	static const char *const tbl[] = {
		"RGB565_BUS16", "RGB444_BUS16", "RGB666_BUS16", "RBG888_BUS8",
		"RGB332_BUS8", "RGB444_BUS8", "RGB666_BUS8", "RGB565_BUS8",
		"RGB666_BUS18", "RGB666_BUS18_9_9", "RGB666_BUS18_2_16", "RGB666_BUS18_16_2",
		"RGB24_BUS18_16_8", "RGB24_BUS18_8_16", "RGB18_BUS8_2_8_8", "RGB666_BUS8_2_7",
		"RGB444_B12_EXT_B16", "RGB444_B15_4", "RGBB9_9_17",
	};

	return v < ARRAY_SIZE(tbl) ? tbl[v] : "UNKNOWN";
}

static int panel_show(struct dbg h, u32 dev, void *usr)
{
	unsigned int i;

	h.print(h, "===================================dump panel config====================================\n");
	for (i = 0; i < MAX_SLOTS; i++) {
		struct panel_slot *s = panel_slots[i];
		const u8 *u;
		u32 link, dclk, eff_dclk, denom, fps, fdclk;
		u16 hspw, hbp, vspw, vbp, hstart, vstart, w, ht, htot, vtot;
		int hfp, vfp;

		if (!s)
			continue;
		u = s->unified;
		link = rd32(u, 0x04);
		hspw = rd16(u, 0x18);
		hbp = rd16(u, 0x1a);
		vspw = rd16(u, 0x1c);
		vbp = rd16(u, 0x1e);
		hstart = rd16(u, 0x20);
		vstart = rd16(u, 0x22);
		w = rd16(u, 0x24);
		ht = rd16(u, 0x26);
		htot = rd16(u, 0x28);
		vtot = rd16(u, 0x2a);
		dclk = rd32(u, 0x2c);
		fdclk = rd32(u, 0x40);
		eff_dclk = dclk < 1000000 ? dclk * 1000000 : dclk;
		denom = (u32)htot * (u32)vtot;
		fps = denom ? eff_dclk / denom : 0;
		hfp = (int)htot - (int)(hspw + hbp) - (int)w;
		vfp = (int)vtot - (int)(vspw + vbp) - (int)ht;

		h.print(h, "\n===========================================================================\n");
		h.print(h, "PANEL_NAME:%s LINK_TYPE:%s\n", *(const char *const *)u, link_label(link));
		h.print(h, "-----------------------tgen timing--------------------\n");
		h.print(h, "%10s%15s%15s%15s%15s%15s\n", "H_Total", "V_Total", "Width", "Height", "H_Start", "V_Start");
		h.print(h, "%10d%15d%15d%15d%15d%15d\n", htot, vtot, w, ht, hstart, vstart);
		h.print(h, "%10s%15s%15s%15s%15s%15s%15s%15s%15s\n",
			"hbp", "hspw", "hfp", "vbp", "vspw", "vfp", "dclk", "fdclk", "fps");
		h.print(h, "%10d%15d%15d%15d%15d%15d%15d%15d%15d\n",
			hbp, hspw, hfp, vbp, vspw, vfp, dclk, fdclk, fps);
		h.print(h, "-----------------------tgen polarity------------------\n");
		h.print(h, "%10s%15s%15s%15s\n", "INV_DCLK", "INV_DE", "InvHSync", "InvVSync");
		h.print(h, "%10d%15d%15d%15d\n", u[0x34], u[0x35], u[0x36], u[0x37]);
		h.print(h, "-----------------------tgen ssc------------------\n");
		h.print(h, "%10s%15s\n", "SSC_Step", "SSC_Span");
		h.print(h, "%10d%15d\n", rd16(u, 0x46), rd16(u, 0x48));
		h.print(h, "-----------------------tgen rgb swap------------------\n");
		h.print(h, "%10s%15s%15s%15s\n", "chnR", "chnG", "chnB", "ML_swap");
		h.print(h, "%10d%15d%15d%15d\n", u[0x38], u[0x39], u[0x3a], u[0x3b]);
		h.print(h, "-----------------------tgen out format------------------\n");
		h.print(h, "%15s\n", "OutPutFormat");
		h.print(h, "%15s\n", out_fmt_label(rd32(u, 0x3c)));
		h.print(h, "-----------------------srgb-----------------------------\n");
		h.print(h, "%15s%15s%15s%15s\n", "RgbDtype", "RgbDswap", "OddLine", "EvenLine");
		h.print(h, "%15d%15d%15d%15d\n", rd32(u, 0x78), u[0x74], rd32(u, 0x7c), rd32(u, 0x80));

		if (link == 0xb) {
			u32 pkt = rd32(u, 0xd0);

			h.print(h, "-----------------------mipi dsi------------------\n");
			h.print(h, "%10s%15s%15s%15s%15s%15s\n",
				"HsTrail", "HsPrpr", "HsZero", "ClkHsPrpr", "ClkHsExit", "ClkTrail");
			h.print(h, "%10d%15d%15d%15d%15d%15d\n",
				u[0x84], u[0x85], u[0x86], u[0x87], u[0x88], u[0x89]);
			h.print(h, "%10s%15s%15s%15s%15s%15s\n",
				"ClkZero", "ClkHsPost", "DaHsExit", "ContDet", "Lpx", "TaGet");
			h.print(h, "%10d%15d%15d%15d%15d%15d\n",
				u[0x8a], u[0x8b], u[0x8c], u[0x8d], u[0x8e], u[0x8f]);
			h.print(h, "%10s%15s%15s%15s%15s%15s\n",
				"TaSure", "TaGo", "Hactive", "Hpw", "Hbp", "Hfp");
			h.print(h, "%10d%15d%15d%15d%15d%15d\n",
				u[0x90], u[0x91], rd16(u, 0x92), rd16(u, 0x94), rd16(u, 0x96), rd16(u, 0x98));
			h.print(h, "%10s%15s%15s%15s%15s%15s\n",
				"Vactive", "Vpw", "Vbp", "Vfp", "Bllp", "Fps");
			h.print(h, "%10d%15d%15d%15d%15d%15d\n",
				rd16(u, 0x9a), rd16(u, 0x9c), rd16(u, 0x9e), rd16(u, 0xa0), rd16(u, 0xa2), rd16(u, 0xa4));
			h.print(h, "%10s%15s%15s%15s%15s%15s%15s%15s\n",
				"lanemode", "format", "ctrlmode", "SyncCalibrate",
				"VirHsyncSt", "VirHsyncEnd", "VsyncRef", "DataClkSkew");
			h.print(h, "%10s%15s%15s%15d%15d%15d%15d%15d\n",
				lane_label(rd32(u, 0xa8)), dsi_fmt_label(rd32(u, 0xac)), dsi_ctrl_label(rd32(u, 0xb0)),
				u[0xbc], rd16(u, 0xbe), rd16(u, 0xc0), rd16(u, 0xc2), rd16(u, 0xc4));
			h.print(h, "%10s%15s%15s%15s%15s%15s\n",
				"ClkLane", "DataLane0", "DataLane1", "DataLane2", "DataLane3", "PacketType");
			h.print(h, "%10d%15d%15d%15d%15d%15s\n",
				u[0xcb], u[0xcc], u[0xcd], u[0xce], u[0xcf],
				pkt == 0 ? "DCS" : pkt == 1 ? "GENERIC" : "UNKNOWN");
			h.print(h, "%10s%15s%15s%15s%15s\n", "PolCh0", "PolCh1", "PolCh2", "PolCh3", "PolCh4");
			h.print(h, "%10d%15d%15d%15d%15d\n", u[0xc6], u[0xc7], u[0xc8], u[0xc9], u[0xca]);
		}
		if (link == 0xf) {
			u32 mtype = rd32(u, 0x5c);

			h.print(h, "-----------------------mcu------------------\n");
			if (u[0x0f])
				h.print(h, "%15s", "McuPhase");
			if (u[0x10])
				h.print(h, "%15s", "McuPolarity");
			if (u[0x11])
				h.print(h, "%15s\n", "McuRsPolarity");
			if (u[0x0f])
				h.print(h, "%15d", u[0x4c]);
			if (u[0x10])
				h.print(h, "%15d", u[0x4d]);
			if (u[0x11])
				h.print(h, "%15d\n", u[0x4e]);
			h.print(h, "%10s%15s%15s%20s%20s%15s%20s\n",
				"HActive", "VActive", "WRCycleCnt", "CSLeadWRCycleCnt",
				"RSLeadCSCycleCnt", "McuType", "McuDataBusCfg");
			h.print(h, "%10d%15d%15d%20d%20d%15s%20s\n",
				rd32(u, 0x50), rd32(u, 0x54), u[0x58], u[0x59], u[0x5a],
				mtype == 0 ? "68SYS" : mtype == 1 ? "80SYS" : "UNKNOWN",
				mcu_bus_label(rd32(u, 0x60)));
		}
		h.print(h, "===========================================================================\n");
	}
	return 0;
}

static int panel_help(struct dbg h, u32 dev, void *usr)
{
	h.print(h, "-----------------------------------panel procfs help info--------------------------------\n");
	h.print(h, "CatModuleInfo: cat /proc/mi_modules/mi_panel/mi_panel%d\n", dev);
	h.print(h, "pattern: echo pattern [r] [g] [b] > /proc/mi_modules/mi_panel/mi_panel%d\n", dev);
	h.print(h, "pattern: echo setssc [enable/disable] [span] [step] > /proc/mi_modules/mi_panel/mi_panel%d\n", dev);
	h.print(h, "pattern: echo settiming [hbp] [hbp_value] [htotal] [htotal_value] > /proc/mi_modules/mi_panel/mi_panel%d\n", dev);
	h.print(h, "pattern: echo setmipidsi [hbp] [hbp_value] > /proc/mi_modules/mi_panel/mi_panel%d\n", dev);
	h.print(h, "pattern: echo dumpmcucmd > /proc/mi_modules/mi_panel/mi_panel%d\n", dev);
	h.print(h, "pattern: echo dumpmipicmd > /proc/mi_modules/mi_panel/mi_panel%d\n", dev);
	return 0;
}

static u32 parse_u32(const char *s)
{
	return (u32)simple_strtoul(s, NULL, 10);
}

static u32 sel_to_intf(const char *arg)
{
	u32 v = parse_u32(arg);

	if (v == 1)
		return 0xb;
	if (v == 2)
		return 0x11;
	return 0;
}

static int cmd_pattern(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct panel_slot *s;
	struct {
		u8 en;
		u8 pad;
		u16 r, g, b;
	} tp = { 0 };

	if (argc != 5)
		return ERR_FAIL;
	s = find_slot(sel_to_intf(argv[1]));
	if (!s)
		return 0;
	tp.en = 1;
	tp.r = (u16)parse_u32(argv[2]);
	tp.g = (u16)parse_u32(argv[3]);
	tp.b = (u16)parse_u32(argv[4]);
	if (!MhalPnlSetTestPatternConfig(s->ctx, &tp))
		return ERR_FAIL;
	s->pattern[0] = tp.en;
	wr16(s->pattern, 2, tp.r);
	wr16(s->pattern, 4, tp.g);
	wr16(s->pattern, 6, tp.b);
	return 0;
}

static int cmd_setssc(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct panel_slot *s;
	struct {
		u8 en;
		u8 pad;
		u16 step;
		u16 span;
		u16 mod;
		u16 dev;
	} ssc = { 0 };

	if (argc != 5)
		return ERR_FAIL;
	s = find_slot(sel_to_intf(argv[1]));
	if (!s)
		return 0;
	if (!strcmp(argv[2], "enable"))
		ssc.en = 1;
	else if (!strcmp(argv[2], "disable"))
		ssc.en = 0;
	else
		return ERR_FAIL;
	ssc.span = (u16)parse_u32(argv[3]);
	ssc.step = (u16)parse_u32(argv[4]);
	if (!MhalPnlSetSscConfig(s->ctx, &ssc))
		return ERR_FAIL;
	s->ssc_en = ssc.en;
	s->ssc_step = ssc.step;
	s->ssc_span = ssc.span;
	return 0;
}

static int cmd_settiming(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	static const struct { const char *key; u16 off; } fields[] = {
		{ "width",  0x34 }, { "height", 0x36 }, { "hpw",    0x28 },
		{ "hbp",    0x2a }, { "htotal", 0x3a }, { "vpw",    0x2c },
		{ "vbp",    0x2e }, { "vtotal", 0x40 }, { "hstart", 0x30 },
		{ "vstart", 0x32 }, { "dclk",   0x46 },
	};
	u8 local[PARAM_SZ];
	struct panel_slot *s;
	u32 intf, i, j;

	if (argc < 4)
		return ERR_FAIL;
	intf = sel_to_intf(argv[1]);
	s = find_slot(intf);
	if (!s)
		return 0;
	memcpy(local, s->param_cfg, PARAM_SZ);
	for (i = 2; i < argc; i += 2) {
		if (i + 1 >= argc)
			return ERR_FAIL;
		for (j = 0; j < ARRAY_SIZE(fields); j++) {
			if (!strcmp(argv[i], fields[j].key)) {
				wr16(local, fields[j].off, (u16)parse_u32(argv[i + 1]));
				break;
			}
		}
		if (j == ARRAY_SIZE(fields))
			return ERR_FAIL;
	}
	return op_set_param(intf, local) ? ERR_FAIL : 0;
}

static int cmd_setmipidsi(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	static const struct { const char *key; u16 off; u8 wide; } fields[] = {
		{ "width",   0x0e, 2 }, { "hpw",     0x10, 2 }, { "hbp",     0x12, 2 },
		{ "hfp",     0x14, 2 }, { "height",  0x16, 2 }, { "vpw",     0x18, 2 },
		{ "vbp",     0x1a, 2 }, { "vfp",     0x1c, 2 }, { "lanenum", 0x24, 4 },
		{ "format",  0x28, 4 }, { "ctlmode", 0x2c, 4 },
	};
	u8 local[DSI_SZ];
	struct panel_slot *s;
	unsigned int j;
	u32 val;

	if (argc != 4)
		return ERR_FAIL;
	s = find_slot(sel_to_intf(argv[1]));
	if (!s)
		return 0;
	memset(local, 0, sizeof(local));
	if (!MhalPnlGetMipiDsiConfig(s->ctx, local))
		return ERR_FAIL;
	for (j = 0; j < ARRAY_SIZE(fields); j++) {
		if (!strcmp(argv[2], fields[j].key)) {
			val = parse_u32(argv[3]);
			if (fields[j].wide == 2) {
				wr16(local, fields[j].off, (u16)val);
				wr16(s->dsi_cfg, fields[j].off, (u16)val);
			} else {
				wr32(local, fields[j].off, val);
				wr32(s->dsi_cfg, fields[j].off, val);
			}
			break;
		}
	}
	if (j == ARRAY_SIZE(fields)) {
		printk("mi_panel: setmipidsi knows no field %s\n", argv[2]);
		return ERR_FAIL;
	}
	/* mhal's own configuration with the one field edited: the edit reaches the panel. */
	if (!MhalPnlSetMipiDsiConfig(s->ctx, local))
		return ERR_FAIL;
	return 0;
}

static int cmd_dumpmipicmd(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct panel_slot *s;
	const u8 *buf;
	u32 sz, pos = 0;

	if (argc == 0)
		return ERR_FAIL;
	s = find_slot(0xb);
	if (!s)
		return 0;
	buf = *(const u8 *const *)(s->unified + 0xb4);
	sz = rd32(s->unified, 0xb8);
	if (!buf)
		return 0;
	printk("mipi dsi cmdbuff size:%d\n", sz);
	printk("mipi dsi cmdbuff:\n");
	while (pos + 1 < sz) {
		u8 cmd = buf[pos];
		u8 cnt = buf[pos + 1];
		u32 k;

		if (cmd == 0xfe && cnt == 0xfe) {
			pos += 3;
			continue;
		}
		if (cmd == 0xff && cnt == 0xff)
			break;
		printk("[0x%x]:", cmd);
		if (cnt == 0) {
			pos += 3;
		} else {
			for (k = 0; k < cnt && pos + 2 + k < sz; k++)
				printk("0x%x ", buf[pos + 2 + k]);
			pos += 2 + cnt;
		}
		printk("\n");
	}
	return 0;
}

static void dump_mcu_array(const char *kind, const u32 *arr, u32 count)
{
	u32 i;

	if (!arr)
		return;
	printk("mcu %s cmdbuff size:%d\n", kind, count);
	printk("mcu %s cmdbuff:\n", kind);
	for (i = 0; i + 1 < count; i += 2)
		printk("[0x%x]:%d\n", arr[i], arr[i + 1]);
	printk("\n");
}

static int cmd_dumpmcucmd(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct panel_slot *s;

	if (argc == 0)
		return ERR_FAIL;
	s = find_slot(0xf);
	if (!s)
		return 0;
	dump_mcu_array("auto", *(const u32 *const *)(s->unified + 0x6c), rd32(s->unified, 0x70));
	dump_mcu_array("init", *(const u32 *const *)(s->unified + 0x64), rd32(s->unified, 0x68));
	return 0;
}

/* ---- Ioctl dispatch and misc device ---- */

static int run_call(unsigned int nr, u8 *p)
{
	u32 intf;

	if (nr == 0x01)
		return op_deinit();
	if (!p)
		return ERR_FAIL;
	if (nr == 0x02)
		return op_get_total_num(p);
	intf = rd32(p, 0);
	switch (nr) {
	case 0x00: return op_init(intf);
	case 0x03: return op_set_power(intf, p + 4);
	case 0x04: return op_get_power(intf, p + 4);
	case 0x05: return op_set_bl(intf, p + 4);
	case 0x06: return op_get_bl(intf, p + 4);
	case 0x07: return op_set_bl_level(intf, p + 4);
	case 0x08: return op_get_bl_level(intf, p + 4);
	case 0x09: return op_set_ssc(intf, p + 4);
	case 0x0a: return op_set_mipi_dsi(intf, p + 4);
	case 0x0b: return op_set_timing(intf, p + 4);
	case 0x0c: return op_set_drv_cur(intf, p + 4);
	case 0x0d: return op_set_pattern(intf, p + 4);
	case 0x0e: return op_set_param(intf, p + 4);
	case 0x12: return op_get_param(intf, p + 4);
	}
	return -EIO;
}

struct mi_wrap {
	u32 len, pad;
	u64 ptr;
};

static long panel_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	unsigned int nr = _IOC_NR(cmd), dir = _IOC_DIR(cmd);
	void __user *user;
	struct mi_wrap w;
	u8 *p;
	long r;

	if (_IOC_TYPE(cmd) != 'i' || nr >= CALLS || (nr >= 0x0f && nr <= 0x11))
		return -EIO;
	if (!arg) {
		mutex_lock(&panel_gate);
		r = run_call(nr, NULL);
		mutex_unlock(&panel_gate);
		return r;
	}
	if (copy_from_user(&w, (void __user *)arg, sizeof(w)))
		return -EFAULT;
	if (w.len > _IOC_SIZE(cmd) || !(dir & (_IOC_READ | _IOC_WRITE)) || ((dir & _IOC_WRITE) && !w.len))
		return -EINVAL;
	p = kzalloc(max_t(size_t, w.len, PAYLOAD_MAX), GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	user = (void __user *)(uintptr_t)w.ptr;
	if ((dir & _IOC_WRITE) && copy_from_user(p, user, w.len)) {
		kfree(p);
		return -EFAULT;
	}
	mutex_lock(&panel_gate);
	r = run_call(nr, p);
	mutex_unlock(&panel_gate);
	if ((dir & _IOC_READ) && copy_to_user(user, p, w.len))
		r = -EFAULT;
	kfree(p);
	return r;
}

static int panel_open(struct inode *ino, struct file *f)
{
	if ((f->f_flags & O_ACCMODE) != O_RDWR)
		return -EACCES;
	return 0;
}

static int panel_release(struct inode *ino, struct file *f)
{
	mutex_lock(&panel_gate);
	op_deinit();
	mutex_unlock(&panel_gate);
	return 0;
}

static const struct file_operations panel_fops = {
	.owner = THIS_MODULE,
	.open = panel_open,
	.unlocked_ioctl = panel_ioctl,
	.release = panel_release,
};

static struct miscdevice panel_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "mi_panel",
	.fops = &panel_fops,
	.mode = 0660,
};

static int __init microcam_panel_init(void)
{
	int r;

	panel_dir = proc_mkdir("mi_modules/mi_panel", NULL);
	if (!panel_dir)
		return -ENOENT;
	r = misc_register(&panel_misc);
	if (r)
		proc_remove(panel_dir);
	return r;
}

static void __exit microcam_panel_exit(void)
{
	misc_deregister(&panel_misc);
	mutex_lock(&panel_gate);
	op_deinit();
	mutex_unlock(&panel_gate);
	proc_remove(panel_dir);
}

module_init(microcam_panel_init);
module_exit(microcam_panel_exit);
MODULE_LICENSE("Dual MIT/GPL");
MODULE_DESCRIPTION("microcam: display panel driver in place of mi_panel");
