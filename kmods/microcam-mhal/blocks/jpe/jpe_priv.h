/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * Internal definitions for the MJPEG encoder (JPE, bank 0x1620) block of
 * microcam-mhal on SigmaStar SSC8836 / Mercury6.
 *
 * Specification: docs/firmware/components/mhal-scl-jpe-cmdq.md §4,
 * mhal-core.md §3–§7, mi_venc.md §6–§7, ipl.md §7.3.
 */
#ifndef MHAL_JPE_PRIV_H
#define MHAL_JPE_PRIV_H

#include <linux/cdev.h>
#include <linux/clk.h>
#include <linux/device.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/platform_device.h>
#include <linux/types.h>

#include <mhal/cmdq_if.h>
#include <mhal/core.h>
#include <mhal/params.h>

/* MHAL JPE status codes. */
#define JPE_OK			0
#define JPE_ERR_FAIL		3
#define JPE_ERR_NO_JOB		5
#define JPE_ERR_NULL		6
#define JPE_ERR_UNSUP		8
#define JPE_ERR_NOT_IN_IRQ	9
#define JPE_ERR_SRAM		12
#define JPE_ERR_CMDQ_FULL	13
#define JPE_ERR_PARAM		17
#define JPE_ERR_MAX_CHAN	18

/* Hardware limits and constants. */
#define JPE_BANK_ID		0x1620U
#define JPE_OTP2_BANK		0x101FU
#define JPE_RIU_PA_TO_VA_DELTA	0x22000000U
#define JPE_MAX_CHANS		16U
/*
 * What each object adds to the shared codec_mem_count.  /proc shows
 * the counter, and its readers expect these steps, not our own allocation count.
 */
#define JPE_ALLOCS_PER_DEV	3
#define JPE_ALLOCS_PER_CHAN	4
#define JPE_MAX_JOBS		2U
#define JPE_DUMP_AREA_BYTES	0x100U	/* one job's result area in the internal buffer */
/* The smallest buffer StreamOn takes: the three areas QueryBufSize asks for; jobs use two. */
#define JPE_ALBUF_MIN_BYTES	0x300U
#define JPE_ALBUF_REQ_BYTES	0x1000U
#define JPE_CMDQ_BUF_BYTES	0x1800U
#define JPE_CMDQ_REC_CAP	1024U
#define JPE_CMDQ_BARRIER_NEED	15U
#define JPE_CMDQ_LAST_POLL	100U	/* polls for room are numbered from 0 */
#define JPE_CMDQ_WAIT_EVENT	21U
#define JPE_MAX_CLK_COUNT	6U
#define JPE_DEFAULT_CLK_HZ	480000000UL
#define JPE_OTP_PX_PER_SEC_MAX	0x09F60000ULL
#define JPE_MAX_WIDTH		8192U
#define JPE_MIN_DIM		16U
#define JPE_MAX_PIXELS		0x04000000ULL
#define JPE_MIU1_BASE		0x80000000ULL
#define JPE_USERDATA_MAX_IN	1024U
#define JPE_USERDATA_BUF_SIZE	0x804U
/* A header: its markers fit in 0x400 bytes, the user's COM comes on top. */
#define JPE_HDR_MAX_BYTES	(0x400U + JPE_USERDATA_BUF_SIZE)
#define JPE_DUMP_OUT_WINS	16U
#define JPE_STAT_WIN_COUNT	5U

/* Parameter IDs for GetDevConfig and SetParam/GetParam. */
#define JPE_CFG_IRQ		0x80030001U
#define JPE_CFG_CMDQ_LEN	0x80030002U
#define JPE_CFG_CAP_TBL		0x80030003U
#define JPE_CFG_STREAM_ON	0x80030004U
#define JPE_CFG_STREAM_OFF	0x80030005U
#define JPE_CFG_PARTIAL_NOTIFY	0x80030006U
#define JPE_CFG_FRAME_CFG	0x8003000CU
#define JPE_CFG_FLUSH_CB	0x8003000DU
#define JPE_CFG_RES_LIMIT	0x8003000EU
#define JPE_CFG_CLK		0x80030013U
#define JPE_CFG_DEV_CAP		0x8003001AU
#define JPE_CFG_SUPPORT_BOOL	0x80030024U
#define JPE_CFG_COMMON_MAX	0x80030025U

#define JPE_PAR_RES		0x80020001U
#define JPE_PAR_CROP		0x80020002U
#define JPE_PAR_RC		0x80020003U
#define JPE_PAR_RESTART		0x80020004U
#define JPE_PAR_HDR_OMIT	0x80020005U
#define JPE_PAR_USERDATA	0x80020006U

/* Pixel format codes on the API boundary. */
#define JPE_FMT_NV12		0U
#define JPE_FMT_NV21		1U
#define JPE_FMT_YUYV		2U
#define JPE_FMT_YVYU		3U

/* Rate-control mode identifiers. */
#define JPE_RC_API_FIXQP	0x0BU
#define JPE_RC_API_CBR		0x0CU
#define JPE_RC_MODE_FIXQP	0U
#define JPE_RC_MODE_CBR		1U

/* Input modes on the API boundary; the encoder takes a frame, ring 2 and IMI. */
#define JPE_IN_FRAME		0U
#define JPE_IN_RING1		1U
#define JPE_IN_RING2		2U
#define JPE_IN_IMI		3U
#define JPE_IN_EMI		4U

/* What an interrupt found, as GetEngStatus reports it. */
#define JPE_ENG_DONE		0U
#define JPE_ENG_OUT_FULL	1U
#define JPE_ENG_RST_PIECE	3U
#define JPE_ENG_IMI_OVF		4U
#define JPE_ENG_ERR		5U

/* Bank 0x1620 register indices (word offset = reg * 4 from bank base). */
#define JPE_REG_CTRL		0x00U
#define JPE_REG_PIC_W		0x01U
#define JPE_REG_PIC_H		0x02U
#define JPE_REG_TBC_MODE	0x03U
#define JPE_REG_Y_LO		0x06U
#define JPE_REG_Y_HI		0x07U
#define JPE_REG_C_LO		0x0AU
#define JPE_REG_C_HI		0x0BU
#define JPE_REG_RING_MODE	0x11U
#define JPE_REG_RING_Y_LO	0x12U
#define JPE_REG_RING_Y_HI	0x13U
#define JPE_REG_RING_C_LO	0x14U
#define JPE_REG_RING_C_HI	0x15U
#define JPE_REG_BUF_MODE	0x18U
#define JPE_REG_RING_REM	0x19U
#define JPE_REG_RING_LAST	0x1AU
#define JPE_REG_IRQ_CLR		0x1DU
#define JPE_REG_IRQ_STAT	0x1EU
#define JPE_REG_IRQ_FORCE	0x20U
#define JPE_REG_IRQ_MASK	0x22U
#define JPE_REG_IRQ_IP_CTL	0x23U
#define JPE_REG_IRQ_IP_CLR	0x26U
#define JPE_REG_Q_LAST		0x2CU
#define JPE_REG_MCU_COL		0x35U
#define JPE_REG_MCU_ROW		0x36U
#define JPE_REG_RST_LO		0x37U
#define JPE_REG_RST_HI		0x38U
#define JPE_REG_OUT_CTL		0x3BU
#define JPE_REG_OUT_ADDR_LO	0x3CU
#define JPE_REG_OUT_ADDR_HI	0x3DU
#define JPE_REG_OUT_STROBE	0x3EU
#define JPE_REG_OUT_BYTE_IDX	0x42U
#define JPE_REG_OUT_WP_LO	0x44U
#define JPE_REG_OUT_WP_HI	0x45U
#define JPE_REG_TBC_TRIG	0x48U
#define JPE_REG_TBC_CMD		0x49U
#define JPE_REG_TBC_WDATA	0x4AU
#define JPE_REG_TBC_RDATA	0x4BU
#define JPE_REG_DUMP_LO		0x52U
#define JPE_REG_DUMP_HI		0x53U
#define JPE_REG_PITCH_LO	0x5EU
#define JPE_REG_LOADER_CTL	0x5FU
#define JPE_REG_HS_CTL		0x61U
#define JPE_REG_PITCH_HI	0x62U
#define JPE_REG_PAD_WH		0x63U
#define JPE_REG_MISC_6A		0x6AU
#define JPE_REG_MIU_SEL		0x7CU
#define JPE_REG_MISC_7D		0x7DU
#define JPE_REG_JOB_TAG		0x7FU

/* Platform CamOs kernel exports for the interrupt context and the time. */

/* The codec group's symbols. */
extern int VcodecDumpBuffer(const char *path, u32 size, u64 phys_addr,
			    u32 va, u32 total_size);
extern int codec_mem_count;

/* Called by the codec group's platform driver. */
int jpe_probe(struct platform_device *pdev);
int jpe_remove(struct platform_device *pdev);

/* ---- Binary ABI structures shared with callers ---- */

typedef void (*jpe_flush_fn)(void *va, u32 size);

struct jpe_abi_hdr {
	u32 size;
	u32 ver;
};

struct jpe_res_abi {
	struct jpe_abi_hdr hdr;
	u32 width;
	u32 height;
	u32 fmt;
};

struct jpe_crop_abi {
	struct jpe_abi_hdr hdr;
	u32 enable;
	u32 x;
	u32 y;
	u32 w;
	u32 h;
};

struct jpe_rc_abi {
	struct jpe_abi_hdr hdr;
	u32 type;
	u32 qf_or_br;
	u8 q_luma[64];
	u8 q_chroma[64];
	u32 fps_num;
	u32 fps_den;
	u32 max_qf;
	u32 min_qf;
	u32 rsv[4];
};

struct jpe_restart_abi {
	struct jpe_abi_hdr hdr;
	u16 mcu_rows;
	u8 irq_flag;
	u8 pad;
};

struct jpe_hdromit_abi {
	struct jpe_abi_hdr hdr;
	u8 omit;
	u8 pad[3];
};

struct jpe_userdata_abi {
	struct jpe_abi_hdr hdr;
	u32 ptr;
	u32 len;
};

struct jpe_streamon_abi {
	struct jpe_abi_hdr hdr;
	u32 va;
	u32 pad0;
	u64 phys;
	u32 size;
	u8 rest[0xD8 - 0x1C];
};

struct jpe_framecfg_abi {
	struct jpe_abi_hdr hdr;
	s8 qf_step;
	u8 pad[3];
	u32 size_thr;
	u32 rsv;
};

struct jpe_flushcb_abi {
	struct jpe_abi_hdr hdr;
	u32 fn_ptr;
};

struct jpe_io_abi {
	struct jpe_abi_hdr hdr;		/* 0x00 */
	u32 rsv08[2];			/* 0x08 */
	u32 cmdq_ptr;			/* 0x10 */
	u32 rsv14;			/* 0x14 */
	u32 input_mode;			/* 0x18 */
	u16 ring_height;		/* 0x1C */
	u16 frame_idx;			/* 0x1E */
	u32 rsv20;			/* 0x20 */
	u16 ring_start;			/* 0x24 */
	u16 rsv26;			/* 0x26 */
	u64 y_phys;			/* 0x28 */
	u32 rsv30[2];			/* 0x30 */
	u32 y_size;			/* 0x38 */
	u32 pitch;			/* 0x3C */
	u64 c_phys;			/* 0x40 */
	u32 rsv48[2];			/* 0x48 */
	u32 c_size;			/* 0x50 */
	u32 rsv54;			/* 0x54 */
	u64 v_phys;			/* 0x58 */
	u32 rsv60[2];			/* 0x60 */
	u64 out_phys;			/* 0x68 */
	u32 out_va;			/* 0x70 */
	u32 rsv74;			/* 0x74 */
	u32 out_size;			/* 0x78 */
	u32 rsv7c[6];			/* 0x7C */
	u32 flush_cb;			/* 0x94 */
	u32 rsv98[12];			/* 0x98 */
	u32 imi_mode;			/* 0xC8 */
	u32 rsvcc;			/* 0xCC */
};

struct jpe_done_abi {
	struct jpe_abi_hdr hdr;		/* 0x00 */
	u32 flags;			/* 0x08 (0x800000 on drop) */
	u32 rsv0c[3];			/* 0x0C */
	u32 total_bytes;		/* 0x18 */
	u32 rsv1c;			/* 0x1C */
	u32 hdr_bytes;			/* 0x20 */
	u32 rsv24[13];			/* 0x24 */
};

/* Unversioned structs used by GetEngStatus and EncodeAddOutBuff. */
struct jpe_eng_status_abi {
	u32 status;
	u32 rsv;
	u64 in_y_phys;
	u64 out_phys;
	u32 chunk_bytes;
	u32 chan_handle;
};

struct jpe_addbuf_abi {
	u64 phys;
	u32 size;
	u32 va;
};

/* ---- Internal driver state ---- */

struct jpe_dev;
struct jpe_chan;

struct jpe_out_win {
	u64 phys;
	u32 size;
};

/* One command of a frame for the queue: a write, or with a mask a poll until (reg & mask) == val. */
struct jpe_cmd {
	u32 addr;
	u16 val;
	u16 poll_mask;
};

struct jpe_job {
	struct list_head node;
	struct jpe_chan *owner;
	bool in_use;
	bool via_cmdq;
	bool dropped;
	u8 tag;
	int area;		/* its result area in the internal buffer */

	u32 input_mode;
	u64 raw_y_phys;
	u32 in_bytes;		/* both planes' input bytes, for the input dump */
	u32 pitch_bytes;
	u32 hw_y_addr;
	u32 hw_c_addr;
	u32 ring_y_start;
	u32 ring_c_start;
	u16 ring_start_row;
	u16 ring_last_row;
	u8 frame_idx;
	bool miu1;

	u64 out_body_phys;
	u32 out_body_size;
	u64 cur_win_phys;

	u32 hdr_bytes;
	u32 accum_bytes;
	u32 used_qf;
	jpe_flush_fn flush_cb;
};

/* The settings a CBR model was opened with: jpe_rc shows them, and the same again keeps the model. */
struct jpe_rc_setup {
	u32 bitrate;
	u32 width;
	u32 height;
	u32 fps_num;
	u32 fps_den;
	u8 init_qf;
	u8 min_qf;
	u8 max_qf;
};

/* The CBR rate controller (jpe_rc.c). */
struct jpe_rc_model {
	bool ready;
	/* a frame's share of the bitrate */
	u32 share_bits;
	/* the scale, 1/256 percent, that gives the next frame its share; 0 until a frame came out */
	u32 scale;
	struct jpe_rc_setup cfg;
};

struct jpe_stat_bucket {
	u64 win_start_ns;
	u64 total_bytes;
	u32 frames;
	u64 sum_total_ns;
	u64 sum_fire_ns;
	u64 sum_isr_ns;
	u64 sum_isr_done_ns;
	u64 sum_done_ns;
	u64 sum_gap_ns;

	u32 last_kbps;
	u32 last_fps_x100;
	u32 last_total_us10;
	u32 last_fire_us10;
	u32 last_isr_us10;
	u32 last_isr_done_us10;
	u32 last_done_us10;
	u32 last_gap_us10;
};

/*
 * One /proc/jpe/dump_dbg request.  The count names the next file and goes down
 * by one at every result request: 0 is off, a negative count never runs out.
 */
struct jpe_dump_req {
	int count;
	char dir[128];
};

struct jpe_chan {
	struct jpe_dev *dev;
	u32 slot_id;
	struct mutex lock;

	/* Picture & crop settings. */
	u32 width;
	u32 height;
	u32 crop_x;
	u32 crop_y;
	u32 crop_w;
	u32 crop_h;
	u32 pix_fmt;
	bool crop_set;

	/* Rate-control & Q-table settings. */
	u32 rc_mode;
	u32 qfactor;
	u32 bitrate;
	u8 user_q_y[64];
	u8 user_q_c[64];
	u8 scaled_q_y[64];
	u8 scaled_q_c[64];
	u32 fps_num;
	u32 fps_den;
	u8 max_qf;
	u8 min_qf;
	u8 init_qf;
	u32 cur_qf;
	s8 pending_dqf;
	u32 frame_cfg_thr;
	bool hdr_dirty;
	bool rc_dirty;
	struct jpe_rc_model rc;

	/* Header, restart & user data. */
	u32 restart_mcu;
	u8 restart_irq;
	u8 hdr_omit;
	u8 *com_buf;
	u32 com_len;
	u8 *hdr_buf;
	u32 hdr_len;

	/* The internal buffer: asked by QueryBufSize, given by StreamOn, an area per job. */
	bool albuf_asked;
	void *albuf_va;
	u64 albuf_phys;
	bool albuf_miu1;
	bool area_busy[JPE_MAX_JOBS];

	/* Flush callback & CMDQ recorder. */
	jpe_flush_fn flush_cb;
	struct cq_iface *cmdq;
	bool cmdq_enabled;
	/* A frame's commands, kept until the queue has room for all of them. */
	struct jpe_cmd *cmdq_recs;
	u32 cmdq_total;

	/* Two-slot in-flight job queue; the MCU the engine was in at the last status look. */
	struct jpe_job jobs[JPE_MAX_JOBS];
	u32 inflight;
	u16 seen_col;
	u16 seen_row;

	/* The engine mutex is held from this channel's fire to its frame-done call. */
	bool engine_held;

	/* Counters, timings & debug dumps. */
	u32 frame_cnt;
	u32 last_input_mode;
	u32 last_out_bits;
	u32 cnt_fire;
	u32 cnt_barrier;
	u32 cnt_done;
	u32 cnt_cancel;
	u64 ts_fire_start_ns;
	u64 ts_fire_end_ns;
	u64 ts_isr_ns;
	u64 ts_done_end_ns;
	struct jpe_stat_bucket stat[JPE_STAT_WIN_COUNT];
	struct jpe_dump_req dump_in;
	struct jpe_dump_req dump_out;
	/* The output windows given while the output dump was on, in order (job_lock). */
	struct jpe_out_win dump_out_wins[JPE_DUMP_OUT_WINS];
	u32 dump_out_win_cnt;
};

/*
 * What the last interrupt that named a job found: GetEngStatus passes it on
 * for the states that carry a buffer.
 */
struct jpe_report {
	u64 in_y_phys;
	u64 win_phys;		/* output window the bytes are in */
	u64 body_phys;		/* the same job's first byte after the header */
	u32 bytes;
	int chan_slot;		/* -1: no job matched */
};

struct jpe_dev {
	u32 id;
	int refcnt;
	void __iomem *bank_va;
	u32 irq;
	u8 otp_cap;

	struct mutex chan_lock;
	struct mutex hw_lock;
	struct jpe_chan *chans[JPE_MAX_CHANS];

	/* Platform / clocks. */
	struct device_node *dt_node;
	struct clk *clks[JPE_MAX_CLK_COUNT];
	unsigned long clk_rate;
	bool clk_on;

	/* Active hardware job tracking. */
	u8 next_tag;
	bool fired_cmdq;	/* how the latest job was started */
	u32 isr_state;		/* JPE_ENG_* of the last interrupt */
	struct jpe_report report;
	u32 cnt_isr;
	u32 cnt_isr_done;
	u32 cnt_isr_ring_full;
	u32 cnt_isr_buf_full;

	/*
	 * Both job lists, the jobs on them and the report. GetEngStatus and
	 * EncodeAddOutBuff take it in the engine's interrupt, so it never sleeps.
	 */
	spinlock_t job_lock;
	struct list_head active_jobs;
	struct list_head done_jobs;
};

/* Global device & platform handle shared between jpe_api.c and jpe_sys.c. */
extern struct jpe_dev *jpe_active_dev;
extern struct mutex jpe_global_lock;

static inline bool jpe_fmt_is_422(u32 fmt)
{
	return fmt == JPE_FMT_YUYV || fmt == JPE_FMT_YVYU;
}

static inline bool jpe_fmt_chroma_swap(u32 fmt)
{
	return fmt == JPE_FMT_NV21 || fmt == JPE_FMT_YVYU;
}

/* jpe_hdr.c */
extern const u8 jpe_std_q_luma[64];
extern const u8 jpe_std_q_chroma[64];
void jpe_scale_qtables(struct jpe_chan *ch, u32 qf);
int jpe_pack_userdata(struct jpe_chan *ch, const u8 *src, u32 len);
int jpe_build_jfif_header(struct jpe_chan *ch, u64 out_phys, u32 qf);

/* jpe_rc.c */
void jpe_rc_init(struct jpe_rc_model *m);
void jpe_rc_configure(struct jpe_rc_model *m, const struct jpe_chan *ch);
u32 jpe_rc_pick_qf(struct jpe_rc_model *m);
void jpe_rc_finish_frame(struct jpe_rc_model *m, u32 real_bits, u32 used_qf);

/* jpe_hw.c */
void jpe_hw_set_bank(struct jpe_dev *dev, void __iomem *bank_va);
int jpe_hw_fire_job(struct jpe_dev *dev, struct jpe_chan *ch, struct jpe_job *job);
int jpe_hw_replay_cmdq(struct jpe_chan *ch);
int jpe_hw_barrier(struct jpe_chan *ch);
void jpe_hw_handle_isr(struct jpe_dev *dev, struct jpe_eng_status_abi *st);
int jpe_hw_add_outbuf(struct jpe_dev *dev, const struct jpe_addbuf_abi *b);
int jpe_hw_cancel(struct jpe_dev *dev);
u32 jpe_hw_check_chan_status(struct jpe_dev *dev, struct jpe_chan *ch);
struct jpe_job *jpe_hw_take_done_job(struct jpe_dev *dev, struct jpe_chan *ch);
bool jpe_hw_encoding(struct jpe_dev *dev);

/* Jobs on the two lists, of the whole device and of one channel (none for NULL). */
struct jpe_depth {
	u32 dev_encoding;
	u32 dev_done;
	u32 chan_encoding;
	u32 chan_done;
};

void jpe_hw_count_jobs(struct jpe_dev *dev, const struct jpe_chan *ch,
		       struct jpe_depth *d);

/* jpe_sys.c */
u8 jpe_read_otp_cap(void);
void jpe_clk_init_dev(struct jpe_dev *dev);
void jpe_clk_deinit_dev(struct jpe_dev *dev);
void jpe_clk_set_power(struct jpe_dev *dev, bool on);
void jpe_proc_attach(void);
void jpe_proc_detach(void);
u64 jpe_mono_ns(void);

/* jpe_api.c helpers used by jpe_sys.c */
int jpe_check_otp_budget(struct jpe_dev *dev, u32 w, u32 h, u32 fps_num, u32 fps_den);
void jpe_flush_mem(jpe_flush_fn fn, void *va, u32 size);
/* jpe_api.c helper used by jpe_hw.c; the caller holds the device's job_lock. */
void jpe_note_out_win(struct jpe_chan *ch, u64 phys, u32 size);

/* Exported MHAL_JPE_* symbols (16). */
int MHAL_JPE_CreateDevice(u32 dev_id, void **dev_out);
int MHAL_JPE_DestroyDevice(void *dev_h);
int MHAL_JPE_GetDevConfig(void *dev_h, u32 cfg_id, void *cfg);
int MHAL_JPE_CreateInstance(void *dev_h, void **inst_out);
int MHAL_JPE_DestroyInstance(void *inst_h);
int MHAL_JPE_SetParam(void *inst_h, u32 param_id, void *param);
int MHAL_JPE_GetParam(void *inst_h, u32 param_id, void *param);
int MHAL_JPE_EncodeOneFrame(void *inst_h, void *io_buf);
int MHAL_JPE_BarrierOneFrame(void *inst_h);
int MHAL_JPE_EncodeFrameDone(void *inst_h, void *res_buf);
int MHAL_JPE_QueryBufSize(void *inst_h, void *buf_cfg);
int MHAL_JPE_IsrProc(void *dev_h);
int MHAL_JPE_GetEngStatus(void *dev_h, void *status_out);
int MHAL_JPE_EncodeAddOutBuff(void *dev_h, void *add_buf);
int MHAL_JPE_EncodeCancel(void *inst_h);
int MHAL_JPE_CheckInstanceStatus(void *inst_h, u32 *status_out);

#endif /* MHAL_JPE_PRIV_H */
