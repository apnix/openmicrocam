/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * microcam_venc: what its parts share — the vendor's mhal and mi_sys calls it stands on, the user ABI, and the module's
 * state. The vendor's module: docs/firmware/components/mi_venc.md («spec»); mhal's side: mhal-vcodec.md §7, §9 (H.264 /
 * H.265 on the Wave5 core) and mhal-scl-jpe-cmdq.md §4 (JPEG).
 */
#ifndef MICROCAM_VENC_H
#define MICROCAM_VENC_H

#include <linux/types.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/wait.h>
#include <linux/timer.h>
#include <linux/ktime.h>
#include <linux/atomic.h>
#include <linux/proc_fs.h>
#include <linux/irqreturn.h>
#include <microcam_linux.h>

/* ---- mhal: the three engines behind one table of operations (spec §1.5) ---- */
struct mhal_ops {
	int (*create_dev)(u32 core, void **hdev);
	int (*destroy_dev)(void *hdev);
	int (*set_dev)(void *hdev, u32 id, void *p);
	int (*get_dev)(void *hdev, u32 id, void *p);
	int (*isr)(void *hdev);
	int (*create_inst)(void *hdev, void **inst);
	int (*destroy_inst)(void *inst);
	int (*set)(void *inst, u32 id, void *p);
	int (*get)(void *inst, u32 id, void *p);
	int (*encode)(void *inst, void *desc);
	int (*done)(void *inst, void *res);
	int (*cancel)(void *inst);
	int (*add_out)(void *hdev, void *buf);
	int (*query_buf)(void *inst, void *q);
	int (*eng_status)(void *hdev, u32 *st);
	int (*inst_status)(void *inst, u32 *st);
	int (*barrier_frame)(void *inst);
};
enum { ENG_MFE = 0, ENG_MHE = 1, ENG_JPE = 2 };	/* an engine's type: the codec less 2 */
extern const struct mhal_ops *const mhal[3];

struct vhead { u32 size, version; };
struct vword { struct vhead h; u32 v; };	/* {0xc, 1, word}: callbacks, flags and one-word answers */

/* mhal ids (mhal-vcodec.md §7.3, §7.8, §7.9; mhal-scl-jpe-cmdq.md §4.5) */
#define ID_RES(t)	(0x80000000 + 0x10000 * (t))	/* RESOLUTION; JPEG 0x80020001 */
#define DEV_IRQ		0x80030001
#define DEV_CMDQ	0x80030002
#define DEV_ALIGN	0x80030003
#define PAR_STREAM_ON	0x80030004
#define PAR_STREAM_OFF	0x80030005
#define PAR_IDR_ENABLE	0x80030007
#define PAR_REENCODE	0x8003000b
#define PAR_FRAME_CFG	0x8003000c
#define PAR_FLUSH_FN	0x8003000d
#define DEV_SPEC	0x8003000e
#define PAR_RING_REF	0x8003000f
#define PAR_INTRA_REF	0x80030010
#define PAR_HEIGHT16	0x80030012
#define DEV_MEMORY	0x80030014
#define PAR_INPUT_SRC	0x80030015
#define DEV_MAX_RES	0x80030016
#define PAR_CUST_MAP	0x80030018
#define DEV_FW_PATH	0x80030019
#define DEV_CAPS	0x8003001a
#define PAR_SMART_DET	0x8003001b
#define DEV_EVENT_CB	0x8003001c
#define DEV_POST_RESET	0x8003001d
#define DEV_QP_LIMITS	0x8003001e
#define DEV_PRE_RESET	0x8003001f
#define DEV_RESET_CB	0x80030021
#define DEV_SRAM	0x80030023
#define DEV_SUPPORTED	0x80030024
#define PAR_FRC		0x80030025

/* the mhal input descriptor, version 6 (spec §7.4) */
struct enc_desc {
	struct vhead h;
	u32 rsv0[2];
	void *cmdq;			/* +0x10 */
	u8 force_idr, rsv1[3];		/* +0x14 */
	u32 mode;			/* +0x18 */
	u16 ring_h, slot;		/* +0x1c */
	u32 seq;			/* +0x20 */
	u16 ring_start, lines;		/* +0x24 */
	u64 y;				/* +0x28 */
	u64 y_end;			/* +0x30 */
	u32 y_size, y_stride;		/* +0x38 */
	u64 c;				/* +0x40 */
	u64 c_end;			/* +0x48 */
	u32 c_size, c_stride;		/* +0x50 */
	u64 v;				/* +0x58 */
	u32 rsv2, v_stride;		/* +0x60 */
	u64 out;			/* +0x68 */
	void *out_va;			/* +0x70 */
	u32 rsv3, out_len;		/* +0x74 */
	u32 rsv4[6];
	int (*flush)(void *va, u32 size);	/* +0x94 */
	u32 rsv5, gradient;		/* +0x98 */
	u32 rsv6;
	u8 qp, rsv7[3];			/* +0xa4 */
	u32 rsv8[2];
	u64 sram;			/* +0xb0 */
	u32 rsv9, sram_size, sram_flag;	/* +0xb8 */
	u32 rsv10, imi;			/* +0xc4 */
	u32 rsv11;
};

/* EncodeFrameDone's result (mhal-vcodec.md §7.10) */
struct enc_done {
	struct vhead h;
	u32 status, rsv0;
	u64 start;
	u32 bytes, rsv1, rsv2[2], rsv3[2], dist[2];
	u32 rsv4, intra, merge_skip, skip, merge;
	u32 ref, poc;
	u8 qp, rsv5[3];
};
#define DONE_NOTHING	2
#define DONE_OVERFLOW	0x800000

/* ---- mi_sys (mi_sys-1-engine.md, mi_sys-2-interfaces.md) ---- */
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
struct pass {			/* the pass callback table, 0x98 bytes (mi_sys-1-engine.md §2.3) */
	int (*in_pre)(void *cmdq, u32 *task, u8 *meta, void *usr);
	void *in_meta;
	int (*in_enqueue)(void *cmdq, u32 *task, void *out, void *usr);
	int (*in_barrier)(void *cmdq, u32 *task, u32 zero, void *usr);
	void *out_meta;
	void *out_enqueue;
	void *out_barrier;
	int (*in_check)(void *cmdq, u32 *task, u32 ms, void *usr);
	int (*in_dequeue)(void *cmdq, u32 *task, void *usr);
	int (*out_check)(void *cmdq, u32 *task, u32 ms, void *usr);
	int (*out_dequeue)(void *cmdq, u32 *task, void *usr);
	void *out_poll;
	int (*own_thread)(void *mdev, void *graph, void *usr);
	u8 (*reject_cmdq)(void *pass, u32 id, u32 *size, void *usr);
	void *barrier_bypass;
	void *rsv;
	int (*in_caps)(void *mdev, u32 *self, u32 *peer, u32 *caps, void *usr);
	int (*out_caps)(void *mdev, u32 *self, u32 *peer, u32 *caps, void *usr);
	int (*bind_in)(void *mdev, u32 *self, u32 *peer, u32 *attr, void *usr);
	void *bind_in_after;
	void *unbind_in;
	int (*unbind_in_after)(void *mdev, u32 *self, u32 *peer, void *usr);
	int (*bind_out)(void *mdev, u32 *self, u32 *peer, u32 *attr, void *usr);
	void *bind_out_after;
	int (*unbind_out)(void *mdev, u32 *self, u32 *peer, u32 *attr, void *usr);
	void *unbind_out_after;
	void *more[6];
	int (*frc_changed)(void *mdev, u32 *port, u32 *frc, void *usr);
	void *more2[2];
	u32 tasks;		/* in flight at once */
	u16 thread_ms, timeout_ms;
	void *reset;
};
struct dev_info {		/* the registration record, 0x298 bytes (mi_sys-1-engine.md §2.2) */
	u32 mod, dev, in_ports, out_ports, chns, passes;
	u8 chn_heap, rsv0[3];
	u32 priority;
	u8 wake_per_chn, rsv1[3];
	void *inter_in, *inter_out;
	int (*sram)(void *mdev, u32 dev, u8 *need, u32 *size, u8 *keep);
	u8 (*sram_preempt)(void *mdev, u32 dev);
	void *sram_move;
	struct pass pass[4];
};
struct ext_conf { u16 stride_align, luma_align, chroma_align; u8 flag, rsv; };

/* MI_SYS_BufInfo_t as this build lays it out (spec §7.4) */
struct buf_info {
	u64 pts;
	u64 sideband;
	u32 kind;		/* 1 FRAME */
	u8 eos, rsv0[3];
	u32 seq;
	u8 drop, rsv1[3];
	u32 tile, fmt, compress, scan, field, layout;
	u16 w, h;
	void *va[3];
	u64 phy[3];
	u32 stride[3], size;
	u16 ring_start, ring_h;
	u32 isp_kind, gradient;
	u16 crop_x, crop_y, crop_w, crop_h;
};
#define BUF_FRAME	1
#define FMT_YUYV	0
#define FMT_NV12	0xb
#define FMT_NV21	0xc
enum { LAYOUT_REALTIME = 0, LAYOUT_RING = 1, LAYOUT_NORMAL = 2 };
enum { BIND_FRAME = 1, BIND_REALTIME = 4, BIND_AUTOSYNC = 8, BIND_RING = 0x10 };
#define MOD_SCL		0x22

/* a ring pool's content record, 0x50 bytes (mi_sys-1-engine.md §10.1); +0x30… are ours, copied through */
struct rec {
	u64 flags, pts, seq;
	u8 eos, rsv0[7];
	u64 pa;
	void *va;
	u32 len;
	u8 qp, rsv1[3];
	s32 poc;
	u32 gradient;
	u32 chn;
	u32 in[3];		/* the input task's last three words: its time stamp (ns) and a lag (us) */
	u32 rsv2;
};

void *mi_sys_RegisterDev(struct dev_info *info, void *usr, struct dumps *dumps, struct proc_dir_entry *dir);
int mi_sys_UnRegisterDev(void *h);
int mi_sys_RegistCommand(const char *cmd, u32 argc, cmd_fn fn, void *h);
int mi_sys_EnableChannel(void *h, u32 chn);
int mi_sys_DisableChannel(void *h, u32 chn);
int mi_sys_EnableInputPort(void *h, u32 chn, u32 pass, u32 port);
int mi_sys_DisableInputPort(void *h, u32 chn, u32 pass, u32 port);
int mi_sys_SetInputPortBufExtConf(void *h, u32 chn, u32 pass, u32 port, struct ext_conf *ext);
int mi_sys_GetChnBufInfo(void *h, u32 chn, u32 pass, void *info);
int mi_sys_NotifyWakeupISREvent(void *h, u32 pass);
int mi_sys_PrivateDevChnHeapAlloc(void *h, u32 chn, const char *heap, const char *owner, u32 size, u64 *phy, u8 top);
int mi_sys_PrivateDevChnHeapFree(void *h, u32 chn, u64 phy);
int mi_sys_GetModuleMMaHeapName(void *h, char *name, u32 len, u32 size);
int mi_sys_setMiuProtectMMa(void *a, void *b, void *c, void *d);
int mi_sys_GetChnMMAConf(u32 mod, u32 dev, u32 chn, char *heap, u32 len);
int mi_sys_IsMmuMma(u8 *on);
void *mi_sys_Vmap(u64 pa, u32 size, u8 cached);
void mi_sys_UnVmap(void *va);
int mi_sys_VFlushInvCache(void *va, u32 size);
int mi_sys_GetCurPts(u64 *pts);
int mi_sys_RecodeTimeStamp(u32 line, const char *name);
int mi_sys_RingPool_Create(void *h, u32 chn, const char *heap, const char *owner, u32 *conf, void **pool);
int mi_sys_RingPool_Destroy(void *h, u32 chn, void *pool);
int mi_sys_RingPool_SetRecordMinAllocSize(void *pool, u32 size);
int mi_sys_RingPool_EnsureTailSpaceTimeout(void *pool, s32 ms, struct rec *out, struct rec *hint, u8 reset_empty);
int mi_sys_RingPool_EnsureTailSpaceInISR(void *pool, struct rec *out, struct rec *hint, u8 reset_empty);
int mi_sys_RingPool_AppendTailContentTailRecord(void *pool, u32 chn, u8 isr, u8 close, struct rec *r);
int mi_sys_RingPool_CancelUnFinishedTailRecord(void *pool, struct rec *r, u8 isr, u8 lock);
int mi_sys_RingPool_GetHeadRecordTimeout(void *pool, u32 chn, struct rec *out, u8 mark_read, s32 ms);
int mi_sys_RingPool_ReleaseHeadRecord(void *pool, u32 chn, u8 isr);
int mi_sys_RingPool_GetRingPoolTotalSpace(void *pool, struct rec *out);
int mi_sys_RingPool_DumpRecordInfo(void *pool);
int mi_sys_Ringpool_GetRecordTotalNum(void *pool, u32 chn, u8 isr, u32 *n);
int mi_sys_Ringpool_GetRecordUnreadNum(void *pool, u32 chn, u8 isr, u32 *n);
int mi_sys_Ringpool_GetHeadRecordTotalNum(void *pool, u32 chn, u8 isr, u32 *n);
struct mmap_info { u32 rsv, base, size; };
int MI_SYSCFG_GetMmapInfo(const char *name, struct mmap_info **info);

/* /dev/mi_poll's objects (mi_sys-2-interfaces.md §4): the first word of one is its owner */
int MI_COMMON_CreatePoll(void **slot, u32 (*state)(void **obj), void (*release)(void **obj));
int MI_COMMON_PollRelease(void **slot);
int MI_COMMON_WakeUpClient(void *obj);

/* ---- the user ABI (spec §5, §13) ---- */
#define E(x) ((int)(0xA0022000u | (x)))
#define E_DEVID		E(0x01)
#define E_CHNID		E(0x02)
#define E_PARAM		E(0x03)
#define E_EXIST		E(0x04)
#define E_UNEXIST	E(0x05)
#define E_NULL		E(0x06)
#define E_NOT_CONFIG	E(0x07)
#define E_SUPPORT	E(0x08)
#define E_NOT_PERM	E(0x09)
#define E_NOMEM		E(0x0C)
#define E_NOBUF		E(0x0D)
#define E_BUF_FULL	E(0x0F)
#define E_SYS_NOTREADY	E(0x10)
#define E_BADADDR	E(0x11)
#define E_BUSY		E(0x12)
#define E_NOT_STARTED	E(0x13)
#define E_NOT_STOPPED	E(0x14)
#define E_FAILED	E(0x1F)

#define MOD_VENC	2
#define DEVS		10
#define CHNS		33		/* channel ids 0..32 */
#define SLOTS		17		/* channels a device holds at once */
#define ROIS		16
#define USER_DATA_MAX	0x400
#define TASKS_MAX	4
#define TASK_TIMER	60		/* ms: a task's timer wakes the work thread */
#define WIN_LEN		8		/* the smoothing windows' length */
#define STAT_N		33

/* the codecs (MI_VENC_ModType_e) and RC modes (MI_VENC_RcMode_e) */
enum { H264 = 2, H265 = 3, JPEG = 4 };
enum {
	RC_H264CBR = 1, RC_H264VBR, RC_H264ABR, RC_H264FIXQP, RC_H264AVBR, RC_MJPEGCBR, RC_MJPEGFIXQP,
	RC_H265CBR, RC_H265VBR, RC_H265FIXQP, RC_H265AVBR,
};

/* MI_VENC_ChnAttr_t as 19 words: [0] codec, [1…9] the codec's attr, [10] RC mode, [11…17] its attr, [18] pointer */
struct u_attr { u32 w[19]; };
#define A_TYPE		0
#define A_MAXW		1
#define A_MAXH		2
#define A_BUFSIZE	3
#define A_RC		10

/* a smoothing window: the mean of the last WIN_LEN values */
struct win { u32 mean, sum; u8 idx, count; u32 v[WIN_LEN]; };

struct rate_win { ktime_t at; u32 frames, bytes; };

/* a statistic record (spec §12.2) */
struct lat { u64 count, prev, cur, last, min, max, sum, avg; };

/* a task slot (spec §7.1) */
struct venc_chn;
struct venc_task {
	struct list_head chn_link, dev_link;
	struct venc_chn *chn;
	bool used;
	u32 status;
	struct rec rec;		/* the record being built: the reserved ring region, then the piece to commit */
	void *pool;		/* the pool written */
	u32 committed;		/* bytes already committed as slice records */
	u64 in_y;		/* the input's Y address, the engine's events name it */
	u32 in_size;
	struct timer_list timer;
	ktime_t start;
	struct win psize, isize, etime;	/* kept across the slot's reuse */
};
enum { T_ENCODING = 1, T_DONE = 2, T_FAILED = 3, T_NO_SPACE = 4, T_HUNG = 5, T_FRAME_SEEN = 6 };

/* an entry of the output dump: a piece the event handler saw */
struct out_piece { struct list_head link; void *va; u32 len; };

struct venc_dev;
struct venc_chn {
	u32 id;
	struct venc_dev *dev;
	bool created, started, streaming;
	u32 type;		/* engine type, codec − 2 */
	struct u_attr attr;
	u32 *pic_w, *pic_h, *max_w, *max_h;	/* inside attr */
	u8 by_frame;
	u32 fmt;		/* the input's pixel format */
	u32 align;		/* the alignment word sent to SCL */
	void *inst;		/* mhal instance */
	u8 stream_on[0xd8];	/* QueryBufSize's answer, then STREAM_ON's buffer */
	/* the bitstream rings */
	void *pool;
	u32 closed, unread, max_streams;
	atomic_t held;		/* streams the user holds */
	/* IDR */
	bool force_idr, idr_enable, idr_pending, drop_out, drop_records;
	/* pending settings, applied with the next frame */
	bool reconfig, re_veattr, re_rc, re_rcparam, re_jpeg, re_vui, re_ref, re_crop, re_map;
	u8 *user_data;
	u32 user_len;
	u8 *tamper;
	u32 tamper_len;
	u32 rc_param[14];	/* MI_VENC_RcParam_t */
	struct { u32 base, enhance; u8 pred; } ref;
	struct { u32 on, x, y, w, h; } crop;
	struct { u32 q; u8 y[64], c[64]; u32 mcu; } jpeg;
	u32 rc_priority;
	u32 ring_size, min_rec, min_rec_now;
	u32 total_bytes, last_size, sf_step;
	bool unconfigured, roi_used;
	u32 roi[ROIS][10];	/* mhal ROI entries {0x28, 2, mode, idx, en, abs, qp, x, y, w, h} as words */
	u16 roi_mask;
	u32 vui264[0x1c], vui265[0x48];
	struct { u32 mode, i, p, b; } sf;
	struct { u8 open; u32 thr, mode, gaps; u32 i_fig, t, n, s, s_last; u8 over; u32 slot[32], sum; u16 idx; s16 skip; } fl;
	u32 gop, bitrate, fps_num, fps_den;
	u64 seq;
	u32 n_in, n_in_drop, n_in_block, n_out, n_out_drop, n_reenc;
	u32 isr_full[2], isr_ring, isr_reenc;
	u32 mb_rate;
	u32 kbps1, kbps10;
	u16 fps1[2], fps10[2];
	struct rate_win w1, w10;
	u32 attr_updates, n_query, n_get, n_release, n_poll_ready, n_poll_fail;
	u16 lines;
	bool bound;
	u32 bind;
	u32 ring_h;
	void *poll;
	u32 input_mode;
	/* the proc commands' state (spec §12.1) */
	s32 drop_after_bind;
	int dump_in_n, dump_big_n, dump_out_n, dump_map_n;
	char dump_in_path[0x80], dump_big_path[0x80], dump_out_path[0x80], dump_map_path[0x80];
	u32 dump_big_bytes;
	struct list_head out_pieces;
	bool drop_in;
	struct lat getstream;
	u8 force_reset;
	u32 force_period, force_count;
	u8 histo, qp_map, abs_qp, mode_map;
	u32 done_count, last_intra, last_merge, last_skip;
	struct { u64 pa; void *va; bool applied; atomic_t busy; } map[2];
	u32 map_size;
	wait_queue_head_t map_q;
	/* tasks */
	u8 n_tasks;
	atomic_t in_flight;
	struct venc_task *tasks;
	struct list_head flight;
	bool task_timeout;
	u8 recompute_min;
	bool slice_split;
	u32 restart;
	u32 gop_pos;
	u32 frc[3];		/* the input rate's last change: num, den, times seen */
	/* the last input's geometry (spec §2.2) */
	u16 g_slot, g_w, g_h, g_stride, g_cw, g_ch, g_start, g_total;
	u32 g_ysize, g_bufsize, g_gradient;
	/* private buffers (QueryBufSize) */
	struct { u64 pa; void *va; u32 size; } ref_mem, al_mem;
};

/* the device record (spec §2.1) */
struct venc_dev {
	u32 id;			/* its word is the mhal handle before the device exists (spec §1.5) */
	bool mi_created, running, inited;
	void *sys;		/* mi_sys device */
	u32 eng[3];		/* the engine type of each slot */
	bool eng_on[3];
	u32 mb_rate;		/* the channels' MB rates summed */
	u32 slots;
	struct venc_chn *slot[SLOTS];
	struct venc_chn *chns[CHNS];
	void *hdev[3];		/* mhal devices */
	u32 align[3][25];	/* DEV_ALIGN's answer, {100, 2} */
	u32 spec[3][6];		/* DEV_SPEC's, {0x18, 1}: min W, min H, max W, max pixels */
	u8 caps[3][0x18];	/* DEV_CAPS's, {0x18, 2} */
	u32 qp[3][6];		/* DEV_QP_LIMITS' */
	u32 supported[3][3];	/* DEV_SUPPORTED's */
	void *cmdq;		/* the CMDQ interface of the last pre-process */
	u32 cmdq_size;
	u8 reject_cmdq;
	u32 tasks_max;		/* in flight per device */
	atomic_t in_flight, realtime_binds;
	u32 ring_chns;		/* channels on a ring input */
	u64 last_pts;		/* of the last engine event */
	u32 isr[9];		/* total, frame done, buffer full (2), slice done, ring full, re-encode, timeout, other */
	int irq_line;		/* the JPEG engine's interrupt; 0 none */
	bool hw_timeout, recovered, reset_pending, pre_reset, reset_idle, peer_reset, post_retry, peer_busy;
	u16 sram_flags;		/* byte 0 present, byte 1 busy */
	u8 sram_preempt;
	u32 sram_size;
	u32 max_w, max_h;
	struct list_head flight;
	/* the read view's figures */
	u16 fps[2];
	u16 util_hw, util_mi, peak_hw, peak_mi;
	struct { ktime_t at; u32 frames; u64 hw_ns, mi_ns; } meter;
	/* from here on the record outlives InitDev */
	struct mutex lock;	/* the device and its channels: the vendor's device and channel semaphores */
	wait_queue_head_t reset_q;	/* a codec reset ended */
	/* per-device hang settings (spec §10) */
	u8 run_sh, en_recover;
	char sh_path[0x80];
};

extern struct venc_dev devs[DEVS];
extern struct mutex api;
extern spinlock_t irq;
extern struct proc_dir_entry *venc_dir;
extern bool inited, exiting;
extern u8 show_all;

/* module parameters (spec §4) */
extern int max_h26x_width, max_h26x_height, max_jpe_width, max_jpe_height, max_h26x_task, max_jpe_task;
extern int use_ring_ref, max_ring_pool_size, frm_lost_win, discard_max_cnt, discard_dqp, reencode_max_cnt;
extern int reencode_dqp, thread_priority;
extern bool h264_height_16x, mi_timeout_reset, jpeg_timeout_reset, use_anti_tamper;
extern char *fw_path, *mock_in;

/* venc_dev.c */
int dev_init(u32 id, u32 w, u32 h);
int dev_deinit(u32 id);
void venc_deinit(void);
int dev_get(struct venc_dev *d, u32 t, u32 id, void *p);
int dev_set(struct venc_dev *d, u32 t, u32 id, void *p);
int mhal_set(struct venc_chn *c, u32 id, void *p);
int mhal_get(struct venc_chn *c, u32 id, void *p);
int pre_reset(struct venc_dev *d);
void stream_on_all(struct venc_dev *d);
void stream_off_all(struct venc_dev *d);
struct venc_chn *chn_of_inst(struct venc_dev *d, void *inst);
void wake_worker(struct venc_dev *d);

/* venc_chn.c */
int chn_lookup(u32 dev, u32 chn, struct venc_chn **c);
int chn_create(u32 dev, u32 id, struct u_attr *a);
int chn_destroy(u32 dev, u32 id);
int chn_start(u32 dev, u32 id);
int ring_check(struct venc_chn *c, const char *step);
int chn_stop(u32 dev, u32 id);
int chn_dispatch(unsigned int nr, u32 *k, u32 len);
void wait_reading(int dev, int chn);
int stream_on(struct venc_chn *c);
int config_veattr(struct venc_chn *c);
int config_instance(struct venc_chn *c);
int set_max_res(struct venc_chn *c);
int alloc_buf(struct venc_chn *c);
void free_chn_memory(struct venc_chn *c);
int get_res(struct u_attr *a, u32 *w, u32 *h);
int validate_res(struct u_attr *a, struct venc_dev *d);
void update_poll(struct venc_chn *c);
void set_ext_conf(struct venc_chn *c);
void lat_add(struct lat *s, u64 v);

/* venc_param.c */
int param_dispatch(unsigned int nr, struct venc_chn *c, u32 *k);
int apply_rc(struct venc_chn *c);
int config_instance_rc(struct venc_chn *c, int (*res)(struct venc_chn *c));
int send_rc_param(struct venc_chn *c);
int send_jpeg(struct venc_chn *c);
int send_vui(struct venc_chn *c);
int send_roi(struct venc_chn *c, int i);
int send_restart(struct venc_chn *c);
int verify_fps(struct u_attr *a);
void reset_roi(struct venc_chn *c);
void free_cust_map(struct venc_chn *c);

/* venc_task.c */
extern struct pass venc_pass;
int on_config_sram(void *mdev, u32 dev, u8 *need, u32 *size, u8 *keep);
u8 on_preempt_sram(void *mdev, u32 dev);
void venc_event(void *hdev, u32 *ev);
void venc_reset_cb(void *hdev, u32 *ev);
irqreturn_t jpeg_isr(int line, void *id);
int tasks_init(struct venc_chn *c);
void tasks_free(struct venc_chn *c);
void win_add(struct win *w, u32 v);

/* venc_proc.c */
extern struct dumps venc_dumps;
void proc_register(struct venc_dev *d);
void dump_out_pieces(struct venc_chn *c, bool write, void *va, u32 len);
void dump_input(struct venc_chn *c, struct buf_info *b, const char *path);
void meter_frame(struct venc_chn *c, u32 bytes);
void meter_dev(struct venc_dev *d, ktime_t hw, ktime_t mi);
int write_file(const char *name, void *va, u32 len);

#endif
