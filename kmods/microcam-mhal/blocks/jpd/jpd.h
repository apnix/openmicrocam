/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * JPD block of mhal.ko: the NJPD JPEG decoder of the SigmaStar SSC8836 / Mercury6 (YIZHAN 4K microscope camera) and
 * the JPEG header reading and progressive decoding the CPU does for it.
 * Specification: docs/firmware/components/mhal-jpd.md.
 */
#ifndef MHAL_JPD_H
#define MHAL_JPD_H

#include <linux/types.h>
#include <linux/mutex.h>

/* ---- the interface mi_jpd sees ---- */

struct mhal_jpd_input {			/* one picture in memory, possibly in two pieces */
	void *va1;
	u64 phys1;
	u32 size1;
	void *va2;
	u64 phys2;
	u32 size2;
};

struct mhal_jpd_frame {			/* one decode */
	u32 decode_mode;		/* not read */
	struct mhal_jpd_input in;
	void *out_va[3];
	u64 out_phys[3];
	u32 out_stride[3];
	u32 ring[4];
	u32 out_size;
	u32 param4;
	u32 out_mode;
};

struct mhal_jpd_mma {			/* the caller's memory services */
	int (*alloc)(u32 dev, const char *heap, const char *name, u32 size, u64 *phys);
	int (*free)(u32 dev, u64 phys);
	void *(*map)(u64 phys, u32 size, u32 cached);
	int (*unmap)(void *va);
	int (*flush)(void *va, u32 size);
};

typedef void (*mhal_jpd_isr_fn)(void *dev, u32 status);

/* ---- the engine's registers (bank of the DT node, 16-bit each) ---- */

enum {
	NJ_CFG0 = 0x00,		/* sampling, reset, restart, ROI, table count */
	NJ_CFG1 = 0x01,		/* scale-down, run-length input, table reloads, IMI output */
	NJ_CFG2 = 0x02,		/* bit-stream handling */
	NJ_RST_INTV = 0x05,
	NJ_WIDTH8 = 0x06,
	NJ_HEIGHT8 = 0x07,
	NJ_TRIG = 0x08,		/* write-one-to-trigger */
	NJ_ROI_X = 0x09,
	NJ_ROI_Y = 0x0a,
	NJ_ROI_W = 0x0b,
	NJ_ROI_H = 0x0c,
	NJ_CLK_GATE = 0x0d,
	NJ_RD_START = 0x10,	/* + 1: high half */
	NJ_RD0_FIRST = 0x12,
	NJ_RD0_LAST = 0x14,
	NJ_RD1_FIRST = 0x16,
	NJ_RD1_LAST = 0x18,
	NJ_WR_START = 0x1a,
	NJ_HTAB = 0x20,
	NJ_GTAB = 0x22,
	NJ_QTAB = 0x24,
	NJ_HTAB_LEN = 0x26,
	NJ_BURST = 0x28,
	NJ_EV_CLEAR = 0x29,
	NJ_EV_MASK = 0x2b,
	NJ_EV_STATUS = 0x2c,
	NJ_DBG_SEL = 0x32,
	NJ_SPARE0 = 0x48,
	NJ_RING = 0x4a,
	NJ_WP_UPPER = 0x58,
	NJ_WP_LOWER = 0x5a,
	NJ_CRC_MODE = 0x6d,
	NJ_ARB_RESET = 0x74,
};

/* NJ_TRIG */
#define NJ_GO			0x01
#define NJ_LOAD_TABLES		0x02
#define NJ_HALF0_READY		0x08
#define NJ_HALF1_READY		0x10
#define NJ_LAST_HALF		0x20

/* events (NJ_EV_STATUS / NJ_EV_CLEAR) */
#define NJ_EV_DONE		0x001
#define NJ_EV_HALF0_EMPTY	0x040
#define NJ_EV_HALF1_EMPTY	0x080
#define NJ_EV_WRITE_GUARD	0x100
#define NJ_EV_FAULTS		0xa3e	/* bits 1-5, 9, 11 */

/* answers of the decode-status queries and the interrupt callback */
#define JPD_ST_DONE		1
#define JPD_ST_ERROR		2
#define JPD_ST_BUSY		3

/* output kinds (SetParam 8) and the modes they give */
#define JPD_KIND_PROTECTED	9
#define JPD_KIND_IMI		0xd
#define JPD_KIND_RING		0xe
#define JPD_MODE_FRAME		0
#define JPD_MODE_IMI		3
#define JPD_MODE_RING		4

/* table area offsets (from the table base) */
#define JPD_TAB_GROUPS		0x000
#define JPD_TAB_SYMBOLS		0x400
#define JPD_TAB_QUANT		0x800

#define JPD_DEVS		2
#define JPD_CTX_SLOTS		16

/* picture errors (the codes a reader of the debug view sees) */
enum {
	JE_DHT_COUNT = -200, JE_DHT_INDEX = -201, JE_DHT_LENGTH = -202, JE_DQT_LENGTH = -203, JE_DQT_INDEX = -204,
	JE_PRECISION = -205, JE_HEIGHT = -206, JE_WIDTH = -207, JE_COMPONENTS = -208, JE_SOF_LENGTH = -209,
	JE_SEGMENT_LENGTH = -210, JE_DRI_LENGTH = -211, JE_SOS_LENGTH = -212, JE_SOS_COMPONENT = -213, JE_UNSUPPORTED = -215,
	JE_MARKER = -216, JE_NO_EOI = -217, JE_NOT_JPEG = -218, JE_DQT_SHORT = -219,
	JE_NO_QUANT = -222, JE_BAD_HUFF = -223, JE_LAYOUT = -225, JE_SAMPLING = -226, JE_DECODE = -227, JE_BAD_RESTART = -228,
	JE_TOO_WIDE = -229, JE_BAD_SCAN = -230, JE_BAD_REFINE = -231, JE_NO_MEMORY = -233,
	JE_APP1_LENGTH = -235, JE_ENGINE = 0x5566,
};
#define JPD_QUIET	1		/* a failure that leaves no error code */
#define JPD_REFUSED	2		/* a picture the engine does not take: the read fails, the code in ctx->err */

#define JPD_POOL_START	0x10080		/* the progressive decoder's memory in the intermediate buffer */

/* ---- the picture as the header reading leaves it ---- */

struct jpd_huff {			/* one Huffman table, as DHT gave it and what is derived from it */
	u8 present;
	u8 count[17];			/* codes of each length, [0] unused */
	u8 sym[256];
	u8 first[17];			/* index in sym[] of the first symbol of each length */
	u16 lead[17];			/* derived for a scan: first code of each length, 0 for a length without codes */
};

/* the software decoder's view of one table: the largest code and the symbol offset per length */
struct jpd_fast {
	s32 maxcode[18];
	s32 valoff[17];
};

struct jpd_coefs {			/* one component's coefficients, a block grid */
	s16 *data;			/* blocks of 1 (DC) or 64 (AC) */
	u16 bw, bh;
	u16 per_block;
};

struct jpd_pic {
	/* reading */
	const u8 *p1, *p2;		/* next byte of the first / second piece */
	u32 left;			/* bytes left in both */
	u32 left2;			/* bytes in the second piece */
	u8 eoi_phase;			/* past the end: FF, D9, FF, D9 ... */
	u32 acc;			/* software decoder's bits, the oldest of the avail lowest ones first */
	u8 avail;

	u8 ids[3];			/* component ids taken as Y, Cb, Cr */
	u8 seen;			/* JPD_SEEN_* */
	u8 progressive;
	u8 three_tables;		/* Cb and Cr use different Huffman tables */

	/* frame */
	u16 width, height;		/* as coded */
	u8 ncomp;
	u8 cid[4], hs[4], vs[4], tq[4];
	u8 dc_tab[4], ac_tab[4];	/* per frame component, as table indexes 0-3 / 4-7 */
	u16 restart;			/* DRI */

	/* scan */
	u8 nscan;
	u8 scan[4];			/* frame component indexes */
	u8 ss, se, ah, al;

	struct jpd_huff huff[8];	/* DC 0-3, AC 4-7 */

	/* geometry */
	u8 layout;			/* 0 gray, 1 4:4:4, 2 4:2:2, 3 4:4:0, 4 4:2:0, 5 4:1:1 */
	u8 mcu_blocks;
	u8 scale;			/* 0: 1:1, 1: 1/2, 2: 1/4, 3: 1/8 */
	u16 aligned_w, aligned_h;
	u16 pitch_w;			/* aligned width cut to the scaled pitch */
	u16 out_w, out_h;		/* what ExtractJpgInfo reports */
	u16 view_w, view_h, view_line;	/* the debug view's picture size */
	u8 ratio;			/* 1, 2, 4, 8 once the scale is chosen */
	u8 qt_present[4];
	u8 qt[4][64];			/* the picture's quantisers, natural order, the low byte of each */

	/* progressive decoding */
	bool decoded;			/* the decode reached the scans: the engine is fed, also after a failed scan */
	bool scan_failed;		/* a scan stopped the decode: the feed walks that scan's components */
	u16 rst_left;
	u8 rst_next;
	u16 eob_run;
	s16 dc_last[4];
	struct jpd_fast fast[8];
	struct jpd_coefs dcs[4], acs[4];
	u32 pool_used;
};

#define JPD_SEEN_DQT	0x01
#define JPD_SEEN_DHT	0x02

/* ---- devices and instances ---- */

struct jpd_ctx;

struct jpd_feed {			/* run-length words on their way to the engine */
	u32 *buf;
	u32 cap;			/* bytes */
	u32 n;				/* words in the buffer */
	bool started;
	int prev_dc[4];
	int err;
};

struct jpd_buf {			/* memory from the caller's services */
	u32 size;
	u64 phys;
	u8 *va;
};

struct jpd_dev {
	u32 id;
	u16 bank;			/* RIU bank of this engine */
	struct device_node *np;
	struct clk *clk[2];
	bool clk_on;
	int irq;
	bool want_eoi;			/* DT "EOI": demand FF D9 at the input's end */
	mhal_jpd_isr_fn isr_fn;		/* told of each finished decode */
	struct jpd_buf work;		/* the intermediate buffer: Exif copy, tables in IMI mode, progressive coefficients */
	struct mutex lock;
	struct jpd_ctx *ctx[JPD_CTX_SLOTS];
	u32 nctx;
};

struct jpd_ctx {
	struct jpd_dev *dev;
	u32 slot;
	struct mutex lock;

	/* settings */
	u16 max_w, max_h;		/* SetParam 0 */
	u16 pmax_w, pmax_h;		/* SetParam 1 */
	u32 param4;
	u32 kind;			/* SetParam 8 */
	u8 lines;			/* SetParam 9 */
	u8 fpga;			/* SetParam 10 */
	u8 dbg;				/* never set */

	struct mhal_jpd_input in;
	struct mhal_jpd_frame frame;
	void *out_va;
	u32 mode;			/* output mode used */
	bool started;
	int err;

	struct jpd_pic pic;
	struct jpd_feed feed;
};

/* ---- between the block's files ---- */

/* jpd_glue.c */
extern struct mhal_jpd_mma jpd_mma;
extern u8 jpd_dbg_level;
#define JPD_NO_PHYS	0xffffffffULL	/* a buffer without memory */
int jpd_dev_find_bank(u32 id, u16 *bank, struct device_node **np);
void jpd_clock_start(struct jpd_dev *dev);
void jpd_set_rate(unsigned long hz);
void jpd_clock_stop(struct jpd_dev *dev);
int jpd_buf_get(u32 dev, struct jpd_buf *b, const char *name);
void jpd_buf_put(u32 dev, struct jpd_buf *b);
void jpd_proc_add(struct jpd_dev *dev);
void jpd_proc_remove(struct jpd_dev *dev);

/* jpd_hw.c */
u16 nj_rd(u16 bank, u8 reg);
void nj_wr(u16 bank, u8 reg, u16 val);
void nj_reset(u16 bank);
void nj_reset_outputs(u16 bank);
int jpd_program(struct jpd_ctx *ctx, u32 in_size);
void jpd_debug_bus(u16 bank);
void jpd_feed_half(u16 bank, bool last, bool both);

/* jpd_parse.c */
void jpd_pic_reset(struct jpd_ctx *ctx);
int jpd_read_header(struct jpd_ctx *ctx);
int jpd_finish_header(struct jpd_ctx *ctx);
void jpd_pic_free(struct jpd_pic *p);
int jpd_scan_tables(struct jpd_pic *p);
int jpd_next_byte(struct jpd_pic *p);
void *jpd_pool_get(struct jpd_ctx *ctx, u32 size);
int jpd_find_scan(struct jpd_ctx *ctx);
int jpd_take(struct jpd_pic *p);

/* jpd_prog.c */
int jpd_prog_decode(struct jpd_ctx *ctx);
int jpd_prog_feed(struct jpd_ctx *ctx, u32 in_size);

/* jpd_api.c */
extern volatile u32 jpd_events;

/* jpd_api.c */
int MHAL_JPD_Init(void *unused);
int MHAL_JPD_SetDebugLvl(void *inst);
int MHAL_JPD_Decodetimes(void);
int MHAL_JPD_CreateDevice(u32 id, void **out);
int MHAL_JPD_DestroyDevice(void *handle);
int MHAL_JPD_ResetDev(void *handle);
int MHAL_JPD_RegisterIsrCallback(void *handle, mhal_jpd_isr_fn fn);
int MHAL_JPD_UnRegisterIsrCallback(void *handle);
int MHAL_JPD_CreateInstance(void *handle, void **out);
int MHAL_JPD_DestroyInstance(void *inst);
int MHAL_JPD_SetParam(void *inst, u32 id, void *param);
int MHAL_JPD_GetParam(void *inst, u32 id, void *param);
int MHAL_JPD_ExtractJpgInfo(void *inst, struct mhal_jpd_input *in, u16 *info);
int MHAL_JPD_StartDecodeOneFrame(void *inst, struct mhal_jpd_frame *frame);
int MHAL_JPD_CheckDecodeStatus(void *inst, u32 *status);

#endif /* MHAL_JPD_H */
