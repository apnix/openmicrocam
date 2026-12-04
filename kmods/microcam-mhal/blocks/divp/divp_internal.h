/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * DIVP (DIP DRAM-to-DRAM scaler / rotator) block for the YIZHAN 4K microscope
 * camera (SigmaStar SSC8836 / Mercury6).
 *
 * Specification: docs/firmware/components/mhal-core.md §8.
 */
#ifndef MHAL_DIVP_INTERNAL_H
#define MHAL_DIVP_INTERNAL_H

#include <linux/types.h>

#include <mhal/cmdq_if.h>

#define DIP_DEV_LIMIT		1U	/* one DIP engine on Mercury6 */
#define DIP_CHAN_LIMIT		34U
#define DIP_CMDQ_DONE_EVENT	0x11U
#define DIP_LUMA_STEP_LIMIT	0x0017FDA8U

/* RIU bank bases owned or shared by the DIP path. */
#define DIP_BANK_TOP		0x1210U
#define DIP_BANK_Y2R		0x1211U
#define DIP_BANK_RDMA		0x1213U
#define DIP_BANK_CROP		0x1219U
#define DIP_BANK_HVSP		0x121FU
#define DIP_BANK_WDMA		0x1225U
#define DIP_BANK_ROT		0x1226U

/* Build a 24-bit RIU byte address (bank << 8 | byte_off). */
#define DIP_REG(bank, byte_off)	(((u32)(bank) << 8) | ((u32)(byte_off) & 0xFFU))

/*
 * The pixel formats the block takes, in our own numbering. YUYV is 0: a channel
 * that has had no frame shows it in /proc/divp/info, as the stock driver's does.
 * NONE stands for a caller code the block does not take.
 */
enum dip_fmt {
	DIP_FMT_YUYV,
	DIP_FMT_UYVY,
	DIP_FMT_YVYU,
	DIP_FMT_VYUY,
	DIP_FMT_NV12,
	DIP_FMT_NV21,
	DIP_FMT_TILED420,
	DIP_FMT_RGB565,
	DIP_FMT_ARGB8888,
	DIP_FMT_ABGR8888,
	DIP_FMT_NONE,
	DIP_FMT_COUNT,
};

enum dip_attr_kind {
	DIP_ATTR_TNR      = 0,
	DIP_ATTR_DI       = 1,
	DIP_ATTR_ROTATE   = 2,
	DIP_ATTR_CROP     = 3,
	DIP_ATTR_MIRROR   = 4,
	DIP_ATTR_SRC      = 5,
};

enum dip_rot_angle {
	DIP_ROT_0   = 0,
	DIP_ROT_90  = 1,
	DIP_ROT_180 = 2,
	DIP_ROT_270 = 3,
};

/* Caller-side ABI structures (Infinity2 MHAL_DIVP layout). */
struct dip_rect {
	u16 x;
	u16 y;
	u16 w;
	u16 h;
};

struct dip_input_desc {
	u64 buf_addr[3];	/* +0x00..+0x17 */
	u32 reserved_18;	/* +0x18 */
	u16 width;		/* +0x1c */
	u16 height;		/* +0x1e */
	u16 stride[3];		/* +0x20..+0x25 */
	u16 reserved_26;	/* +0x26 */
	u32 reserved_28[2];	/* +0x28..+0x2f */
	u32 pix_fmt;		/* +0x30 */
	u32 reserved_34[2];	/* +0x34..+0x3b */
	struct dip_rect crop;	/* +0x3c..+0x43 */
};

struct dip_output_desc {
	u64 buf_addr[3];	/* +0x00..+0x17 */
	u32 reserved_18;	/* +0x18 */
	u16 width;		/* +0x1c */
	u16 height;		/* +0x1e */
	u16 stride[3];		/* +0x20..+0x25 */
	u16 reserved_26;	/* +0x26 */
	u32 pix_fmt;		/* +0x28 */
};

struct dip_mirror_desc {
	u8 horiz;
	u8 vert;
};

/* One buffer of a frame: its size, its planes and its format. */
struct dip_surface {
	u16 width;
	u16 height;
	u16 pitch;
	u32 addr[3];
	u32 fmt;	/* enum dip_fmt */
};

/*
 * A scaling step: the size it takes and gives, and per axis whether it scales
 * and by which step. 64 bits: with a forced DDA output the HVSP step leaves 32.
 */
struct dip_scaler {
	u16 in_w;
	u16 in_h;
	u16 out_w;
	u16 out_h;
	u8 h_on;
	u8 v_on;
	u64 h_step;
	u64 v_step;
};

/* The HVSP filter choice: the line-buffer mode and the filter per axis and plane. */
struct dip_filter {
	u32 luma_limit;		/* a luma step above it takes the second filter */
	u8 wide;
	u8 h_luma;
	u8 h_chroma;
	u8 v_luma;
	u8 v_chroma;
};

/* What SetAttr sets on a channel; each frame takes a copy. */
struct dip_settings {
	u32 rotate;	/* enum dip_rot_angle */
	u32 source;	/* 0 = DRAM, 1..3 = the live sources */
	u8 mirror;
	u8 flip;
};

/* A frame as ProcessDramData last took it; /proc/divp/info shows it. */
struct dip_job {
	struct dip_settings set;
	u8 rot90;
	u8 irq;
	u8 crop_on;
	struct dip_rect crop;
	struct dip_surface src;
	struct dip_surface dst;
	struct cq_iface *cmdq;
	struct dip_scaler dda;
	struct dip_scaler hvsp;
	struct dip_filter filt;
};

/* A channel; its address is the handle MHAL_DIVP_CreateInstance gives. */
struct dip_chan {
	u8 open;
	u16 frames;		/* the frames it accepted */
	struct dip_settings next;	/* for the next frame */
	struct dip_job job;
};

/* The engine's own record. */
struct dip_engine {
	u8 inited;
	bool clk_held;		/* Init holds one clock enable */
	u8 open_cnt;
	u8 last_chan;
	u16 isr_clears;
};

/* Shared block state defined in divp_api.c. */
extern struct dip_engine dip_eng;
extern struct dip_chan dip_chans[DIP_CHAN_LIMIT];
extern u32 dip_dbg_mask;
extern u8 dip_force_dipr;
extern u32 dip_dda_override_w;
extern u32 dip_dda_override_h;
extern u8 dip_clk_rate_en;
extern u8 dip_irq_en_global;

/* Device tree, clock and register access (divp_os.c). */
void dip_os_clock_on(bool *held);
void dip_os_clock_off(bool *held);
void dip_os_put_node(void);
int dip_os_query_irq(u32 *irq_out);

void dip_reg_wr_direct(u32 riu_addr, u16 val, u16 mask);
u16 dip_reg_rd_direct(u32 riu_addr);
void dip_reg_wr(struct cq_iface *cmdq, u32 riu_addr, u16 val, u16 mask);
void dip_hw_load_hvsp_sram(void);

/* Engine control and frame programming (divp_hw.c). */
void dip_hw_init(void);
void dip_hw_deinit(void);
void dip_hw_force_dipr(void);
void dip_hw_clear_isr(struct cq_iface *cmdq);
int dip_hw_check(const struct dip_job *job);
void dip_hw_run(struct dip_job *job);
u32 dip_fmt_bpp(u32 fmt);

/* Exported MHAL_DIVP and proc lifecycle API (14 symbols). */
void DRV_DIVP_PROC_Init(void);
void DRV_DIVP_PROC_DeInit(void);

s32 MHAL_DIVP_Init(u32 dev_id);
s32 MHAL_DIVP_DeInit(u32 dev_id);
s32 MHAL_DIVP_GetChipCapbility(u32 dev_id, u32 *caps_out);
s32 MHAL_DIVP_CreateInstance(u32 dev_id, u16 max_w, u16 max_h,
			     void *alloc_cb, void *free_cb, u32 chn_id,
			     void **ctx_out);
s32 MHAL_DIVP_DestroyInstance(void *ctx);
s32 MHAL_DIVP_CaptureTiming(void *ctx, void *in_cfg, void *out_cfg,
			    struct cq_iface *cmdq);
s32 MHAL_DIVP_ProcessDramData(void *ctx, const struct dip_input_desc *in_desc,
			      const struct dip_output_desc *out_desc,
			      struct cq_iface *cmdq);
s32 MHAL_DIVP_SetAttr(void *ctx, u32 attr_kind, const void *param);
s32 MHAL_DIVP_EnableFrameDoneIsr(u8 enable);
s32 MHAL_DIVP_CleanFrameDoneIsr(void);
s32 MHAL_DIVP_WaitCmdQFrameDone(struct cq_iface *cmdq, u32 event_id);
s32 MHAL_DIVP_GetIrqNum(u32 *irq_out);

#endif /* MHAL_DIVP_INTERNAL_H */
