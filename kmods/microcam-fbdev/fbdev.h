/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * microcam_fbdev: /dev/fb0 (and more framebuffers when fbdev.ini lists them) drawn by the display GOPs, plus the
 * hardware cursor driven through ioctls on the same node. Everything reaches the hardware through mhal's RGN and DISP
 * calls (rgn-gop.md §4.6, §5; mhal-disp.md §6.3).
 */
#ifndef MICROCAM_FBDEV_H
#define MICROCAM_FBDEV_H

#include <linux/fb.h>
#include <linux/types.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <linux/mutex.h>
#include <linux/atomic.h>

/* ---- mhal RGN: a display GOP is addressed by its MHAL id, 8 + layer (rgn-gop.md §4.6) ---- */
struct gop_rect { u32 x, y, w, h; };
int MHAL_RGN_GopInitByType(u32 type);
int MHAL_RGN_GopDeinitByType(u32 type);
int MHAL_RGN_GopSetOutputFormat(u32 gop, u32 yuv);
int MHAL_RGN_GopSetColorkey(u32 gop, u32 on, u8 r, u8 g, u8 b);
int MHAL_RGN_GopSetBaseWindow(u32 gop, struct gop_rect *src, struct gop_rect *dst);
int MHAL_RGN_GopGwinEnable(u32 gop, u32 gwin);
int MHAL_RGN_GopGwinDisable(u32 gop, u32 gwin);
int MHAL_RGN_GopSetAlphaType(u32 gop, u32 gwin, u32 per_pixel, u8 value);
int MHAL_RGN_GopSetArgb1555AlphaVal(u32 gop, u32 gwin, u32 which, u8 value);
int MHAL_RGN_GopSetAlphaZeroOpaque(u32 gop, u32 on, u32 const_alpha, u32 hwfmt);
int MHAL_RGN_GopGwinSetPixelFormat(u32 gop, u32 gwin, u32 hwfmt);
int MHAL_RGN_GopGwinSetWindow(u32 gop, u32 gwin, u32 w, u32 h, u32 pitch, u32 x, u32 y);
int MHAL_RGN_GopGwinSetBuffer(u32 gop, u32 gwin, u64 addr);
int MHAL_RGN_GopSetPalette(u32 gop, u8 a, u8 r, u8 g, u8 b, u8 index);
int MHAL_RGN_GetChipCapability(u32 cap, u32 hwfmt);

#define GOP_TYPE_DISPLAY	1
#define CAP_PITCH_ALIGN		5

/* the GOP's own pixel formats (rgn-gop.md §4.2) */
enum hwfmt { HW_ARGB1555, HW_ARGB4444, HW_I2, HW_I4, HW_I8, HW_RGB565, HW_ARGB8888, HW_YUV422, HW_NONE };

/* ---- mhal DISP (mhal-disp.md §6.3, §7) ---- */
struct disp_info {			/* DisplayInfo_t */
	u16 htotal, vtotal, hstart, vstart, width, height;
	u8 interlace, yuv;
};
struct disp_cfg {			/* DeviceConfig_t */
	u32 what;
	u8 bootlogo, color_id, gop_blend, pattern;
	u8 resets[8];
};
#define DISP_CFG_COLOR_ID	2
u8 MHAL_DISP_GetDevIrqById(u32 dev, u32 *irq);
u8 MHAL_DISP_DeviceGetInstance(u32 dev, void **ctx);
u8 MHAL_DISP_DeviceGetDisplayInfo(void *ctx, struct disp_info *info);
u8 MHAL_DISP_DeviceSetConfig(u32 dev, struct disp_cfg *cfg);

/* ---- mi_sys, mi_common ---- */
struct mmap_item { u8 rsv[2], miu, rsv2; u32 addr, size; };
int MI_SYSCFG_GetMmapInfo(const char *name, struct mmap_item **item);
int mi_sys_MMA_Alloc(const char *heap, const char *owner, u32 size, u64 *pa);
int mi_sys_MMA_Free(u64 pa);
void *mi_sys_Vmap(u64 pa, u32 size, u8 cached);
void mi_sys_UnVmap(void *va);
u64 mi_sys_Miu2Cpu_BusAddr(u64 pa);
int mi_sys_FreeMMAPReservedArea(const char *name);
int mi_sys_RecodeTimeStamp(u32 line, const char *what);

struct proc_dir_entry;
struct dbg;
typedef int (*dbg_print)(struct dbg h, const char *fmt, ...);
struct dbg { dbg_print print; void *file; };	/* passed by value */
typedef int (*dump_fn)(struct dbg h, u32 dev, void *usr);
struct dumps { dump_fn dev, chn, in_port, out_port, help; };
typedef int (*cmd_fn)(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);
void *mi_sys_RegisterDev(u32 *info, void *usr, struct dumps *dumps, struct proc_dir_entry *dir);
int mi_sys_UnRegisterDev(void *h);
int mi_sys_RegistCommand(const char *cmd, u32 argc, cmd_fn fn, void *h);
struct proc_dir_entry *MI_DEVICE_GetProcModuleDir(void);

/* ---- the 'F' ioctls' user structures (the SDK's sstarFb.h ABI, rgn-gop.md §5.3, §5.7, §5.8) ---- */
struct ufb_rect { u16 x, y, w, h; };
struct ufb_alpha {
	u8 on, per_pixel, zero_opaque, alpha0, alpha1, global, rsv;
};
struct ufb_key { u8 on, r, g, b; };
struct ufb_layer {
	u32 x, y, out_w, out_h, buf_w, buf_h, screen_w, screen_h;
	u8 premul;
	u32 fmt, out_yuv, dst, mask;
};
#define LA_POS		0x01
#define LA_OUT_SIZE	0x02
#define LA_BUF_SIZE	0x04
#define LA_SCREEN	0x08
#define LA_PREMUL	0x10
#define LA_FMT		0x20
#define LA_OUT_COLOR	0x40
#define LA_DST		0x80
struct ufb_cursor {
	u32 x, y, hot_x, hot_y;
	struct ufb_alpha alpha;
	struct ufb_key key;
	u8 shown;
	u32 w, h, pitch, fmt;
	const void __user *data;
	u16 mask;
};
#define CUR_ICON	0x01
#define CUR_POS		0x02
#define CUR_ALPHA	0x04
#define CUR_SHOW	0x08
#define CUR_HIDE	0x10
#define CUR_KEY		0x20

/* the framebuffer ABI's colour formats; code 7 is a 32-bit one the GOP cannot show, 12 takes no colour key */
enum ufmt { UF_RGB565 = 1, UF_ARGB4444 = 2, UF_I8 = 4, UF_ARGB8888 = 5, UF_ARGB1555 = 6, UF_7_32BPP = 7, UF_YUV422 = 9,
	    UF_RGBA5551 = 10, UF_NO_KEY = 12 };

/* ---- our state ---- */
#define MAX_PLANES	4
#define DISP_DEVS	2

struct vsync {				/* one per DISP device; the interrupt's cookie */
	atomic_t frames;
	u32 dev, irq;
	bool hooked;
	wait_queue_head_t wq;
	char name[24];			/* the interrupt's, kept while it is held */
};

/* a GWIN as programmed: format, size, pitch, address */
struct gwin_state { u32 fmt, w, h, line; u64 addr; };

/* a framebuffer: one GWIN of one display GOP, scaled to the output */
struct plane {
	struct fb_info *info;
	int index;
	/* from fbdev.ini; fmt and out_yuv are where every first open starts from */
	u8 layer, gwin, dst, ini_fmt, ini_out_yuv;
	u16 width, height;
	char mmap_name[32];
	/* memory */
	u64 pa;
	void *va;
	u32 size;
	bool from_mma;
	/* what is on the GOP */
	u32 gop;
	u8 fmt, out_yuv;
	int users;
	u8 shown, premul;		/* as the user gave them */
	bool set_up;			/* brought up on its GOP at least once */
	struct gwin_state scanned;
	struct gop_rect src, out;	/* the stretch window: source and its place on the output */
	struct gop_rect timing;		/* the output timing last read */
	struct ufb_alpha alpha;
	struct ufb_key key;
	u32 pseudo[16];
	/* following the output timing */
	bool follows;
	struct work_struct refit;
};

struct cursor_win { u32 w, h, x, y; u64 addr; };

struct cursor {
	bool configured, ready;		/* in fbdev.ini; set up on the GOP */
	u8 layer, gwin, dst, fmt, out_yuv;
	char mmap_name[32];
	u32 gop;
	u64 pa;				/* two icon buffers of ICON_BYTES each */
	void *va;
	int front;
	struct ufb_cursor now;		/* the last state set */
	u8 pixel_alpha;			/* the GOP blends by pixel alpha (the last alpha set that was on) */
	struct gop_rect src, out;
	u32 vis_x, vis_y, vis_w, vis_h, vis_off;
	struct cursor_win shown;	/* the window last programmed, addr 0: none */
	u64 icon_addr;			/* the icon as the dump names it (cursor_place) */
	int dump_buf;			/* the buffer CURSOR_DUMP writes (cursor_place) */
	struct mutex lock;
};
#define ICON_BYTES	0x10000
#define ICON_MAX	128

struct fbdev {
	struct plane planes[MAX_PLANES];
	int nplanes;
	struct cursor cur;
	struct vsync vs[DISP_DEVS];
	u8 gop_fmt[4];			/* per display GOP: the format it was last set up for, 0: none */
	void *sysdev;
	bool logo_kept;			/* the boot logo's reserved area not yet given back */
	bool pan_stamped;		/* the first pan since the load or the last resume time-stamped */
};
extern struct fbdev fbd;

/* gop.c */
u32 layer_gop(u8 layer);
u32 layer_dev(u8 layer);
bool layer_has_1555_alpha(u8 layer);
bool layer_scales_up(u8 layer);
u32 ufmt_hw(u32 ufmt);
u32 ufmt_bpp(u32 ufmt);
bool pitch_fits(u32 ufmt, u32 len);
void out_timing(u8 layer, struct gop_rect *t);
struct gop_rect screen_timing(u8 layer);
int wait_frame(u8 layer);
int vsync_hook(u8 layer);
void vsync_unhook(void);
void gop_show(u32 gop, u32 gwin, bool on);
void gop_key(u32 gop, const struct ufb_key *k);
void gop_alpha(u32 gop, u32 gwin, u8 layer, u32 ufmt, struct ufb_alpha *a);
void gop_1555_pair(u32 gop, u32 gwin, u8 layer, u8 alpha0, u8 alpha1);
void gop_base(u8 layer, u32 gop, u32 gwin, u32 out_yuv);
void plane_fit(struct plane *p);
void plane_scan(struct plane *p, const struct fb_var_screeninfo *var);
void gwin_program(struct plane *p, const struct gwin_state *g);
bool alpha_inverted(u8 layer, u32 fmt);
void plane_opaque(struct plane *p);
void plane_follow(struct plane *p, bool on);
void plane_set_fmt(struct plane *p);
void gwin_set_fmt(u8 layer, u32 gop, u32 gwin, u32 ufmt);
u32 gop_fmt(u8 layer);

/* fbops.c */
int plane_bring_up(struct plane *p);
void planes_suspend(void);
int planes_resume(void);
extern struct fb_ops plane_ops;
u32 var_ufmt(const struct fb_var_screeninfo *v);
u32 pixel_bytes(u32 bpp);
u32 depth_visual(u32 bpp);
void var_set_fmt(struct fb_var_screeninfo *v, u32 ufmt);

/* ioctl.c */
int plane_ioctl(struct fb_info *info, unsigned int cmd, unsigned long arg);

/* cursor.c */
int cursor_get(struct plane *p, struct ufb_cursor *c);
int cursor_set(struct plane *p, struct gop_rect timing, const struct ufb_cursor *c);
void cursor_show(bool on);
void cursor_drop(void);
const void *cursor_icon(u32 *bytes);

/* debug.c */
void debug_up(void);
void debug_down(void);

/* main.c */
extern char *default_reserved_mem_name;
void plane_reset(struct plane *p);

#endif
