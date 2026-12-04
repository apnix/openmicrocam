/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * Internal definitions for the RGN (GOP, OSD blender, cover) mhal block
 * on the YIZHAN 4K microscope camera (SigmaStar SSC8836 / Mercury6).
 *
 * Specification: docs/firmware/components/rgn-gop.md §4.
 */
#ifndef MHAL_RGN_PRIV_H
#define MHAL_RGN_PRIV_H

#include <linux/types.h>

/* Hardware counts on SSC8836 / Mercury6. */
#define RGN_CMDQ_SLOTS		4U
#define RGN_CMDQ_DIRECT		4U
#define RGN_CMDQ_BATCH_CAP	32U

#define RGN_GOP_HW_COUNT	10U
#define RGN_GOP_UNBOUND		10U
#define RGN_GOP_SCL_COUNT	6U
#define RGN_GOP_MAX_GWINS	8U

#define RGN_OSD_COUNT		12U
#define RGN_COVER_COUNT		7U
#define RGN_COVER_LAYERS	4U

/* Valid GOP-to-OSD routing bitmasks (only HAL GOP 5 ownership changes). */
#define RGN_ROUTE_DIP		0xF5FUL
#define RGN_ROUTE_LDC		0xF6FUL
#define RGN_ROUTE_VPE5		0xFCFUL

/* Active subsystem reference bits. */
#define RGN_ACTIVE_COVER	BIT(0)
#define RGN_ACTIVE_GOP0		BIT(1)
#define RGN_ACTIVE_GOP1		BIT(2)
#define RGN_ACTIVE_ANY_GOP	(RGN_ACTIVE_GOP0 | RGN_ACTIVE_GOP1)

/* Public pixel formats (0..7). */
enum rgn_pixfmt {
	RGN_FMT_ARGB1555 = 0,
	RGN_FMT_ARGB4444 = 1,
	RGN_FMT_I2       = 2,
	RGN_FMT_I4       = 3,
	RGN_FMT_I8       = 4,
	RGN_FMT_RGB565   = 5,
	RGN_FMT_ARGB8888 = 6,
	RGN_FMT_UV8Y8    = 7,
	RGN_FMT_COUNT    = 8,
};

/* ABI structs passed through MHAL_RGN_* exports. */
struct rgn_rect_u32 {
	u32 x;
	u32 y;
	u32 w;
	u32 h;
};

struct rgn_rect_u16 {
	u16 x;
	u16 y;
	u16 w;
	u16 h;
};

struct rgn_timing_cfg {
	u16 htotal;
	u16 vtotal;
	u16 hde_start;
	u16 vde_start;
	u16 width;
	u16 height;
	u8 interlace;
	u8 yuv_out;
};

struct rgn_csc_cfg {
	u32 mode;
	u8 coef_cnt;
	u16 *coef;
};

/* Cached per-GWIN state (read by setters and /proc/mrgn/gop). */
struct rgn_gwin_state {
	u8 enabled;
	u8 pixfmt;		/* enum rgn_pixfmt */
	u8 alpha_mode;		/* 0 = constant, 1 = pixel */
	u8 const_alpha;		/* shared with ARGB1555 alpha-0 */
	u8 argb1555_a1;
	u16 xoff;
	struct rgn_rect_u16 win;
	u32 pitch;
	u32 base_addr;
};

/* Cached per-GOP hardware state (indexed by HAL GOP 0..9). */
struct rgn_gop_state {
	u8 out_yuv;
	u8 ck_en;
	u8 ck_r;
	u8 ck_g;
	u8 ck_b;
	struct rgn_rect_u16 src_win;
	struct rgn_rect_u16 dst_win;
	struct rgn_gwin_state gwins[RGN_GOP_MAX_GWINS];
};

/* Cached per-cover-layer state (indexed by HAL cover 0..6, layer 0..3). */
struct rgn_cover_layer {
	u8 enabled;
	u8 c0;
	u8 c1;
	u8 c2;
	struct rgn_rect_u16 win;
};

struct rgn_cover_state {
	struct rgn_cover_layer layers[RGN_COVER_LAYERS];
};

/* Shared refcount bitmask (bits 0..2). */
extern u32 rgn_active_bits;

/* Bus / CMDQ helpers (rgn_bus.c). */
void rgn_bus_init(void);
void rgn_bus_deinit(void);
void rgn_bus_flush(void);

u16 HalRgnRead2Byte(u32 addr24);
void HalRgnWrite2Byte(u32 addr24, u16 val, u32 cmdq_ch);
void HalRgnWrite2ByteMsk(u32 addr24, u16 val, u16 mask, u32 cmdq_ch);
int MHAL_RGN_SetupCmdQ(void *iface, u32 ch);

/* State for /proc/mrgn and its csc command (rgn_gop.c, rgn_cover.c). */
const struct rgn_gop_state *rgn_gop_get_state(u32 hw_gop);
const struct rgn_cover_state *rgn_cover_get_state(u32 hw_cover);
u32 rgn_route_get_hw_gop(u32 mhal_id);
u8 rgn_osd_get_enabled(u32 mhal_id);
int MHAL_RGN_GopSetCscConfig(u32 gop_id, const struct rgn_csc_cfg *cfg);

/* start and stop, called by the module's load and unload */
void RgnSysfsInit(void);
void RgnSysfsDeInit(void);

/* rgn_cover.c */
int MHAL_RGN_CoverInit(void);
int MHAL_RGN_CoverDeinit(void);
int MHAL_RGN_CoverSetColor(u32 cover_id, u32 layer, u32 color);
int MHAL_RGN_CoverSetWindow(u32 cover_id, u32 layer, u32 x, u32 y, u32 w, u32 h);
int MHAL_RGN_CoverEnable(u32 cover_id, u32 layer);
int MHAL_RGN_CoverDisable(u32 cover_id, u32 layer);
int MHAL_RGN_CoverCheckAvailable(u32 cover_id);

/* rgn_gop.c */
int MHAL_RGN_SetGopBindOsd(u32 mask);
int MHAL_RGN_GetGopBindOsd(u32 *mask_out);
int MHAL_RGN_GopInit(void);
int MHAL_RGN_GopDeinit(void);
int MHAL_RGN_GopInitByType(u32 group);
int MHAL_RGN_GopDeinitByType(u32 group);
int MHAL_RGN_GopSetPalette(u32 gop_id, u8 a, u8 r, u8 g, u8 b, u8 idx);
int MHAL_RGN_GopSetBaseWindow(u32 gop_id, const struct rgn_rect_u32 *src, const struct rgn_rect_u32 *dst);
int MHAL_RGN_GopSetMirFlip(u32 gop_id, u32 mode);
int MHAL_RGN_GopGwinSetPixelFormat(u32 gop_id, u32 gwin, u32 fmt);
int MHAL_RGN_GopGwinSetWindow(u32 gop_id, u32 gwin, u32 w, u32 h, u32 stride, u32 x, u32 y);
int MHAL_RGN_GopGwinSetBufferXoffset(u32 gop_id, u32 gwin, u16 xoff);
int MHAL_RGN_GopGwinSetBuffer(u32 gop_id, u32 gwin, u64 phy_addr);
int MHAL_RGN_GopGwinEnable(u32 gop_id, u32 gwin);
int MHAL_RGN_GopGwinDisable(u32 gop_id, u32 gwin);
int MHAL_RGN_GopSetColorkey(u32 gop_id, u8 en, u8 r, u8 g, u8 b);
int MHAL_RGN_GopSetAlphaType(u32 gop_id, u32 gwin, u32 alpha_mode, u8 const_val);
int MHAL_RGN_GopSetArgb1555AlphaVal(u32 gop_id, u32 gwin, u32 which, u8 val);
int MHAL_RGN_GopSetAlphaZeroOpaque(u32 gop_id, u8 en, u8 const_alpha, u32 fmt);
int MHAL_RGN_GopSetOutputFormat(u32 gop_id, u32 yuv);
int MHAL_RGN_GopCheckAvailable(u32 gop_id);
int MHAL_RGN_GetChipCapability(u32 cap_type, u32 fmt);
int MHAL_RGN_GopSetVideoTimingInfo(u32 gop_id, const struct rgn_timing_cfg *cfg);
int MHAL_RGN_GopSetColorInverseEnable(u32 gop_id, u8 en);
int MHAL_RGN_GopSetColorInverseParam(u32 gop_id, u32 ae_id, const void *cfg);
int MHAL_RGN_GopSetColorInverseUpdate(u32 gop_id);
int MHAL_RGN_GopWriteColorInverseData(u32 gop_id, u32 ae_id, u32 len, const u32 *data);
int MHAL_RGN_GopReadColorInverseData(u32 gop_id, u32 ae_id, u32 len, u32 *data);

#endif /* MHAL_RGN_PRIV_H */
