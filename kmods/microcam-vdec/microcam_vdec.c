// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_vdec: our H.264 / H.265 decoder (Wave5 VPU) driver in place of the vendor mi_vdec.ko of the YIZHAN 4K camera
 * (SigmaStar SSC8836 / Mercury6). The vendor's module: docs/firmware/components/mi_jpd-mi_vdec.md §2 («spec»); the
 * decoder's side in mhal: mhal-vcodec.md §8, §9.
 *
 * Interface: the vendor one. `/dev/mi_vdec` takes the same 27 ioctls in the MI wrapper with the same payloads, checks and
 * MI error codes (spec §2.6), so libmi_vdec and any program written for it work unchanged. The decoder is an mi_sys device
 * (module 8, 32 channels, no input port, two output ports) fed by a ring of stream pieces per channel: the poll walks a
 * channel from stream on through the sequence header to decoding, one picture in the VPU at a time per channel, the
 * VPU's interrupt and a 33 ms timer wake it (spec §2.4, §2.7–§2.14).
 *
 * It behaves as the vendor's module does, its faults included, and stands on the vendor's mhal, mi_sys and mi_scl alone.
 * Not carried over: the debug switches that only print or time (setprint, flowdbg, setperf, flowstat, vpulog) with the
 * view's tables they feed, /customer/magic_book.cfg, and the debug_level / debug_file / debug_func / module_version_file
 * files, as microcam_jpd.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/wait.h>
#include <linux/jiffies.h>
#include <linux/proc_fs.h>
#include <linux/fcntl.h>
#include <linux/delay.h>
#include <linux/sched.h>
#include <microcam_linux.h>

MICROCAM_MEMZERO

/* ---- mhal VDEC (mhal.ko; mhal-vcodec.md §8) ---- */
struct vd_head { u32 size, version; };
struct vd_mem {			/* SetDevConfig 0x80020003: where mhal takes its memory */
	struct vd_head h;
	int (*alloc)(void *inst, const char *heap, const char *owner, u32 size, u64 *phy);
	int (*free)(void *inst, u64 phy);
	void *(*map)(u64 phy, u32 size, u8 cached);
	void (*unmap)(void *va);
	int (*flush)(void *va, u32 size);
	int (*heap)(char *name, u32 len, u32 kind, u32 size);
	int (*protect)(void *a, void *b, void *c, void *d);
};
struct vd_word { struct vd_head h; u32 v; };	/* {0xc, 1, word}; callbacks and one-word answers */
struct vd_seq {			/* SeqInit / CompletSeqInit / SeqChange {0x68, 2} */
	struct vd_head h;
	u32 w, ht, x, y, dw, dh;	/* the picture; its display window */
	u32 rsv0[10];
	u32 rd, wr;		/* the ES pointers after the header parse */
	u32 rsv1;
	u32 fbs, min_fbs;	/* frame buffers registered; the stream's minimum */
	u32 status;
	u32 rsv2[2];
};
struct vd_plane { u64 pa; u32 rsv, size, stride, rsv2; };
struct vd_dec {			/* DecodeOneFrame / UpdateSeqChange {0xd0, 2} */
	struct vd_head h;
	u8 tiled;
	u8 repeat;		/* the picture decoded again for a refresh, the references kept */
	u8 rsv0[2];
	u32 option;
	u32 rsv1[12];
	struct vd_plane y, c, cr;	/* +0x40, +0x58, +0x70 */
	u32 rsv2[2];
	u32 scale_w, scale_h;		/* +0x90 */
	u32 rsv3;
	u32 crop_x, crop_y, crop_w, crop_h;	/* +0x9c */
	u32 rsv4;
	u64 sram;			/* +0xb0 */
	u32 rsv5, sram_size, sram_mode;	/* +0xbc size, +0xc0 */
	u32 rsv6, imi;			/* +0xc8 */
	u32 rsv7;
};
struct vd_done {		/* DecodeFrameDone {0xb0, 1} */
	struct vd_head h;
	u32 status, seq_changed;
	u32 dec[4], disp[4];
	u32 dec_w, dec_h, disp_w, disp_h;
	u32 rd, wr;
	u64 y;
	u32 rsv0, y_size, stride, rsv1;
	u64 c;
	u32 rsv2, c_size, c_stride, rsv3;
	u64 cr;
	u32 rsv4[4];
	u32 nal;
	u8 longterm, rsv5[3];
	u32 err_mbs, mbs;
	u32 start, end;
	s32 idx_dec, idx_disp;
};
struct vd_bs { struct vd_head h; u64 pa; u32 size, rd, wr, room; u32 rsv[2]; };	/* Get / FlushBSBuffer {0x28, 1} */
struct vd_out {			/* SetParam 0x8002000a {0x2c, 1}: the output in mhal-buffer mode */
	struct vd_head h;
	u8 tiled, rsv0[3];
	u8 scale, rsv1[3];
	u32 scale_w, scale_h;
	u8 crop, rsv2[3];
	u32 crop_x, crop_y, crop_w, crop_h;
};
struct vd_stream_on { struct vd_head h; u32 rsv0[2]; u64 pa; u32 size; u32 rsv1[5]; u8 own_buffers, rsv2[3]; u32 refs, extra, rsv3; };
#define DEV_MEMORY	0x80020003
#define DEV_IRQ		0x80020008
#define DEV_POST_RESET	0x80020009
#define DEV_PRE_RESET	0x8002000b
#define DEV_RESET_CB	0x8002000c
#define DEV_SRAM	0x8002000d
#define PAR_DPB		0x80020001
#define PAR_INPUT	0x80020004
#define PAR_OUTPUT	0x8002000a
int MHAL_VDEC_CreateDevice(u32 id, void **hdev);
int MHAL_VDEC_DestroyDevice(void *hdev);
int MHAL_VDEC_SetDevConfig(void *hdev, u32 id, void *p);
int MHAL_VDEC_GetDevConfig(void *hdev, u32 id, void *p);
int MHAL_VDEC_CreateInstance(void *hdev, u32 codec, void **inst);
int MHAL_VDEC_DestroyInstance(void *inst);
int MHAL_VDEC_StreamOn(void *inst, void *p);
int MHAL_VDEC_StreamOff(void *inst);
int MHAL_VDEC_SeqInit(void *inst, void *p);
int MHAL_VDEC_CompletSeqInit(void *inst, void *p);
int MHAL_VDEC_SeqDeinit(void *inst);
int MHAL_VDEC_SeqChange(void *inst, void *p);
int MHAL_VDEC_UpdateSeqChange(void *inst, void *p);
int MHAL_VDEC_SetBSRdPtr(void *inst, u32 pa, u32 wr_too);
int MHAL_VDEC_GetBSBuffer(void *inst, void *p);
int MHAL_VDEC_UpdateBSBuffer(void *inst, u32 len);
int MHAL_VDEC_FlushBSBuffer(void *inst, void *p);
int MHAL_VDEC_ClearDispFlag(void *inst, u32 idx);
int MHAL_VDEC_SetParam(void *inst, u32 id, void *p);
int MHAL_VDEC_DecodeOneFrame(void *inst, void *p);
int MHAL_VDEC_DecodeFrameDone(void *inst, void *p);
int MHAL_VDEC_AddVlcBuffer(void *inst);

/* ---- mi_scl (mi_scl.ko; mi-capture.md §6.8): device 3 scales port 1's picture into port 0's buffer ---- */
struct scl_buf { u32 type, rsv0, fmt, w, h, rsv1; u64 pa[2]; u32 stride[2], size; u32 rsv2[13]; };
int mi_scl_Init(void);
int mi_scl_DeInit(void);
int mi_scl_CreateDevice(u32 dev, void *p);
int mi_scl_DestroyDevice(u32 dev);
int mi_scl_StretchBufByVdec(struct scl_buf *src, void *rect, struct scl_buf *dst, int (*done)(void *ctx, u32 result));

/* ---- mi_sys (mi_sys-1-engine.md §2, §10; mi_sys-2-interfaces.md §6, §8) ---- */
struct dbg;
typedef int (*dbg_print)(struct dbg h, const char *fmt, ...);
struct dbg {			/* MI_SYS_DEBUG_HANDLE_t, passed by value */
	dbg_print print;
	void *file;
};
typedef int (*dump_fn)(struct dbg h, u32 dev, void *usr);
struct dumps { dump_fn dev, chn, in_port, out_port, help; };

struct pass {			/* the pass callback table, 0x98 bytes (mi_sys-1-engine.md §2.3) */
	void *in_task[4];
	int (*out_meta)(void *cmdq, u32 *task, void *usr);
	int (*out_enqueue)(void *cmdq, u32 *task, void *usr);
	int (*out_barrier)(void *cmdq, u32 *task, void *usr);
	void *in_done[2];
	int (*out_check)(void *cmdq, u32 *task, u32 ms, void *usr);
	int (*out_dequeue)(void *cmdq, u32 *task, void *usr);
	int (*out_poll)(void *cmdq, u8 *conf, void *unused, void *usr);
	int (*own_thread)(void *mdev, void *pass, void *usr);
	void *graph[3];
	int (*in_caps)(void *mdev, u32 *self, u32 *peer, u32 *caps, void *usr);
	int (*out_caps)(void *mdev, u32 *self, u32 *peer, u32 *caps, void *usr);
	int (*bind_in)(void *mdev, u32 *self, u32 *peer, u32 *attr, void *usr);
	void *bind_in_after;
	int (*unbind_in)(void *mdev, u32 *self, u32 *peer, u32 *attr, void *usr);
	void *unbind_in_after;
	int (*bind_out)(void *mdev, u32 *self, u32 *peer, u32 *attr, void *usr);
	void *bind_out_after;
	int (*unbind_out)(void *mdev, u32 *self, u32 *peer, u32 *attr, void *usr);
	void *unbind_out_after;
	int (*released)(void *mdev, u32 *port, u8 *buf);
	void *more[4];
	int (*reorder)(void *usr);
	void *more2[3];
	u32 tasks;		/* in flight at once */
	u16 rsv, timeout_ms;	/* of an output task */
	void *reset;
};
struct dev_info {		/* the registration record, 0x298 bytes (mi_sys-1-engine.md §2.2) */
	u32 mod, dev, in_ports, out_ports, chns, passes;
	u8 chn_heap, rsv0[3];
	u32 priority;
	u8 wake_per_chn, rsv1[3];
	void *inter_in, *inter_out;
	int (*sram)(void *mdev, u32 dev, u8 *need, u32 *size, u8 *keep);
	int (*sram_preempt)(void);
	void *sram_move;
	struct pass pass[4];
};
struct rec {			/* a ring pool's content record, 0x50 bytes (mi_sys-1-engine.md §10.1) */
	u64 flags, pts, seq;
	u8 eos;
	u64 pa;
	void *va;
	u32 len;
	u8 rsv[0x20];
};
struct ext_conf { u16 stride, luma, chroma; u8 flag, rsv; };	/* an output port's buffer alignment */
void *mi_sys_RegisterDev(struct dev_info *info, void *usr, struct dumps *dumps, struct proc_dir_entry *dir);
int mi_sys_UnRegisterDev(void *h);
int mi_sys_EnableChannel(void *h, u32 chn);
int mi_sys_DisableChannel(void *h, u32 chn);
int mi_sys_EnableOutputPort(void *h, u32 chn, u32 pass, u32 port);
int mi_sys_DisableOutputPort(void *h, u32 chn, u32 pass, u32 port);
int mi_sys_SetOutputPortBufExtConf(void *h, u32 chn, u32 pass, u32 port, struct ext_conf *ext);
int mi_sys_NotifyWakeupISREventByChn(void *h, u32 pass, u32 chn);
int mi_sys_GetChnBufInfo(void *h, u32 chn, u32 pass, void *info);
int mi_sys_PrivateDevChnHeapAlloc(void *h, u32 chn, const char *heap, const char *owner, u32 size, u64 *phy, u8 top);
int mi_sys_PrivateDevChnHeapFree(void *h, u32 chn, u64 phy);
int mi_sys_GetModuleMMaHeapName(void *h, char *name, u32 len, u32 size);
int mi_sys_setMiuProtectMMa(void *a, void *b, void *c, void *d);
void *mi_sys_Vmap(u64 pa, u32 size, u8 cached);
void mi_sys_UnVmap(void *va);
int mi_sys_VFlushInvCache(void *va, u32 size);
int mi_sys_RegisterHwTimer(void *h, int (*fn)(void *arg), void *arg, u32 ms, u32 *slot);
int mi_sys_UnRegisterHwTimer(void *h, u32 slot);
int mi_sys_EnableTimer(void *h, u32 slot);
int mi_sys_DisableTimer(void *h, u32 slot);
int mi_sys_RingPool_Create(void *h, u32 chn, u32 unused, const char *owner, u32 *conf, void **pool);
int mi_sys_RingPool_Destroy(void *h, u32 chn, void *pool);
int mi_sys_RingPool_SetRecordMinAllocSize(void *pool, u32 size);
int mi_sys_RingPool_EnsureTailSpaceTimeout(void *pool, s32 ms, struct rec *out, struct rec *hint, u8 reset_empty);
int mi_sys_RingPool_AppendTailContentTailRecord(void *pool, u32 chn, u8 isr, u8 close, struct rec *r);
int mi_sys_RingPool_GetHeadRecordUnrelease(void *pool, u32 chn, struct rec *out, u8 unused, s32 ms);
int mi_sys_RingPool_ReleaseHeadRecord(void *pool, u32 chn, u8 isr);
int mi_sys_RingPool_GetRingPoolTotalSpace(void *pool, struct rec *out);
int mi_sys_Ringpool_GetRecordTotalNum(void *pool, u32 chn, u8 isr, u32 *n);
typedef int (*cmd_fn)(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);
int mi_sys_RegistCommand(const char *cmd, u32 argc, cmd_fn fn, void *h);

/* MI_SYS_BufInfo_t, as mi_sys hands a buffer over */
#define BUF_PTS(b)	(*(u64 *)((b) + 0x00))
#define BUF_SIDE(b)	(*(u32 *)((b) + 0x0c))	/* the sideband message's high word */
#define BUF_TYPE(b)	(*(u32 *)((b) + 0x10))
#define BUF_W(b)	(*(u16 *)((b) + 0x38))
#define BUF_H(b)	(*(u16 *)((b) + 0x3a))
#define BUF_PA(b, i)	(*(u64 *)((b) + 0x48 + 8 * (i)))
#define BUF_STRIDE(b, i) (*(u32 *)((b) + 0x60 + 4 * (i)))
#define BUF_SIZE(b)	(*(u32 *)((b) + 0x6c))
#define BUF_CROP(b)	((u16 *)((b) + 0x7c))
#define BUF_META(b)	(*(u32 **)((b) + 0x20))		/* a META buffer: its kernel mapping, its size at +0x30 */
#define BUF_META_SIZE(b) (*(u32 *)((b) + 0x30))
#define BUF_META_FROM(b) (*(u32 *)((b) + 0x38))
#define SIDE_TILES	2
#define SIDE_ACKED	0x10000000
#define TYPE_FRAME	1
#define TYPE_META	2

/* ---- the user ABI (spec §2.6, §2.20) ---- */
#define E(x) ((int)(0xA0082000u | (x)))
#define E_CHNID		E(0x02)
#define E_PARAM		E(0x03)
#define E_EXIST		E(0x04)
#define E_UNEXIST	E(0x05)
#define E_NULL		E(0x06)
#define E_NOT_CONFIG	E(0x07)
#define E_SUPPORT	E(0x08)
#define E_NOMEM		E(0x0C)
#define E_BUF_EMPTY	E(0x0E)
#define E_BUF_FULL	E(0x0F)
#define E_PENDING	E(0x10)
#define E_ES_PA		E(0x11)
#define E_BUSY		E(0x12)
#define E_NOT_STARTED	E(0x13)
#define E_NOT_STOPPED	E(0x14)
#define E_NOT_INIT	E(0x15)
#define E_INITED	E(0x16)
#define E_NOT_PAUSED	E(0x18)
#define E_STOPPED	E(0x1A)
#define E_NOTHING	E(0x1C)
#define E_FAILED	E(0x1F)
#define RING_FULL	((int)0xA009200C)

#define MOD_VDEC	8
#define CHNS		32
#define VPU_TASKS	3		/* tasks the VPU queues at once */
#define RING_MIN	0x20000		/* an ES ring's smallest size */
#define VPU_WAIT	(10 * HZ)	/* a picture's longest time in the VPU */
#define FLUSH_WAIT	(20 * HZ)	/* FlushChn's longest wait for the port's queue to empty: the vendor's 20000 steps */
#define SCLT		0x53434c54	/* task word 2 of a decoded picture waiting for its scaling */
#define END_PTS		0xfffffffffffffffeULL	/* SendStream's end marker: such a picture is never delivered */
#define HELD_MAX	4		/* display frames consumers may hold in mhal-buffer mode before decoding waits */

enum { S_CREATED = 1, S_STREAM = 2, S_SEQ = 3, S_DECODE = 5, S_STOPPED = 6 };	/* a channel's state */
enum { PLAY = 0, PAUSED = 1, REFRESH = 2, STEP = 3 };				/* its play mode */
enum { EV_DONE = 0, EV_UNDERRUN = 1, EV_TIMEOUT = 8, EV_SEQ = 9, EV_VLC = 10 };	/* VPU events */

struct u_attr {			/* MI_VDEC_ChnAttr_t, 0x24 bytes */
	u32 codec, ring, priority, w, h, video_mode, dpb, refs;
	u8 own_policy, err_mbs, own_buffers, rsv;
};

/* ---- state ---- */

/* a decoded picture's record in mhal-buffer mode: the PTS of its stream and mhal's answer */
struct held { u64 pts; struct vd_done r; };

struct chn {
	u32 id;
	bool started, port_on;
	bool bound[2];
	u16 depth[2];		/* the ports' user-side depth */
	u32 binds[2];
	struct u_attr attr;
	void *inst;		/* mhal instance */
	void *ring;		/* the ES ring pool */
	u64 ring_pa;
	void *ring_va;
	u32 ring_len;
	/* GetChnStat's block */
	u64 sent;
	u32 left, left_recs, sends, decoded, err, dropped;
	bool wait_idr, wait_ref;
	u32 display_mode;
	struct vd_dec dec;	/* the next picture's descriptor */
	u32 state;
	bool seq_done;
	struct vd_seq seq;	/* the sequence, from CompletSeqInit */
	bool too_big;		/* mhal-buffer mode: a sequence outside 176..4096 x 128..4096 */
	u32 seq_ev[3];		/* the sequence-init event's picture words */
	bool seq_change;
	u32 seq_sub;		/* mhal-buffer mode: the sequence change's steps (spec §2.11.6) */
	u32 *black;		/* mhal-buffer mode: the bridging black frame's record, and the last one let go */
	u32 *let_go;
	struct { bool on; u32 x, y, w, h; } crop_set, crop;	/* SetDestCrop's, and the one latched for decoding */
	bool crop_out;		/* the latched crop lies outside the picture: ignored */
	u32 es_rd, es_wr;	/* the ES pointers the VPU reported */
	struct { bool on; u32 pa, rd; } resume;	/* a record the VPU stopped inside */
	bool tiled, out_pending;
	u32 layout;		/* the layout mode applied */
	u32 tile_fmt;
	u32 sends_unstarted, checks_unstarted;
	unsigned long seq_at;	/* jiffies the sequence init was issued */
	struct { u32 count, code; unsigned long at; } errs[32];
	struct { bool on; u16 w, h; } port_set;	/* SetOutputPortAttr's */
	struct { bool on; u16 w, h; bool none; } scale;	/* latched for decoding */
	int in_flight, seq_queued;
	u32 play;
	bool paused;
	int refreshes, steps;
	u64 pts;		/* of the stream record that started the last decoded picture */
	int held_n;		/* mhal-buffer mode: display frames consumers hold */
	struct held held[32];
	u32 gen;		/* mhal-buffer mode: the frame buffers' generation */
	bool scale_retry;
	/* the read view (spec §2.18) */
	u32 v_dec_w, v_dec_h, v_disp_w, v_disp_h, v_w, v_h, v_stride, v_frames;
	u16 v_fps, v_in_window;
	unsigned long v_since;
	u32 n_start, n_get, n_got, n_done, n_drop, n_novcl, n_run, n_seqchg;
	u32 n_issue, n_complete, n_isr_seq, n_isr_vlc, n_isr_done, n_chk_seq, n_chk_vlc, n_chk_done, n_rst_cb, n_chk_rst;
	/* the dump commands (spec §2.16, §2.17) */
	bool dump_in, dump_fb, fb_all, fb_detile;
	char dump_path[0x80];
	u32 fb_count, fb_n;
	bool force_reset;
	u32 force_every, force_n;
};

/* the device record (spec §2.2) */
static struct {
	bool inited;
	void *sys, *hdev;
	u32 sram_max;
	u32 seq_mask, vlc_mask, done_mask;		/* VPU events per channel, from the interrupt */
	u32 isr[7];					/* all, seq init, vlc, frame done, underrun, timeout, other */
	bool pre_issued, wait_pre, reset_req, reset_pend, reset_run, late, need_reset, post_off, post_issued;
	u32 need_mask;
	unsigned long last_done;
	atomic_t started, vpu_tasks;
	u32 layout;
	u32 timer;
	bool timer_on;
	/* the one scaling job of SCL device 3 */
	u32 job_result;
	u32 *job_task;
	bool job_busy;
	bool drop_out;					/* dropoutbuf: decoded pictures are not delivered */
} d;

static DEFINE_MUTEX(api);	/* serialises the ioctls (the vendor's module mutex), but for SendStream's wait */
static DEFINE_MUTEX(lock);	/* the device and its channels, for the ioctls and mi_sys's callbacks */
static DEFINE_MUTEX(reset_lock);	/* a VPU reset step at a time */
static unsigned long sending;	/* channels whose SendStream waits for ring space, `api` let go */
static DECLARE_WAIT_QUEUE_HEAD(sending_q);
static DEFINE_SPINLOCK(irq);	/* the interrupt's masks and counters, the scaling job, the channel table */
static DECLARE_WAIT_QUEUE_HEAD(reset_q);	/* a VPU reset ended */
static struct chn *chns[CHNS];
static int users;		/* open files */
static struct proc_dir_entry *dir;


/* the channel whose mhal instance is `inst`, under `irq` */
static struct chn *chn_of_inst(void *inst)
{
	int i;

	for (i = 0; inst && i < CHNS; i++)
		if (chns[i] && chns[i]->inst == inst)
			return chns[i];
	return NULL;
}

static void wake(u32 id)
{
	if (d.sys)
		mi_sys_NotifyWakeupISREventByChn(d.sys, 0, id);
}

static u32 chn_bit(struct chn *c)
{
	return 1u << c->id;
}

/* ---- mhal's memory: a channel's or the device's private heap ---- */
static u32 heap_chn(void *inst)
{
	struct chn *c;
	unsigned long fl;
	u32 id = (u32)-1;

	spin_lock_irqsave(&irq, fl);
	c = chn_of_inst(inst);
	if (c)
		id = c->id;
	spin_unlock_irqrestore(&irq, fl);
	return id;
}

static int heap_alloc(void *inst, const char *heap, const char *owner, u32 size, u64 *phy)
{
	return mi_sys_PrivateDevChnHeapAlloc(d.sys, heap_chn(inst), heap, owner, size, phy, 0);
}

static int heap_free(void *inst, u64 phy)
{
	return mi_sys_PrivateDevChnHeapFree(d.sys, heap_chn(inst), phy);
}

static void heap_unmap(void *va)
{
	if (va)
		mi_sys_UnVmap(va);
}

static int heap_flush(void *va, u32 size)
{
	return va ? mi_sys_VFlushInvCache(va, size) : 0;
}

/* mhal's codec heap (mhal-vcodec.md §2.6): its name, mi_sys making it of `size` the first time; `kind` is always 0 */
static int heap_name(char *name, u32 len, u32 kind, u32 size)
{
	return mi_sys_GetModuleMMaHeapName(d.sys, name, len, size);
}

static struct vd_mem memory = {
	{ sizeof(struct vd_mem), 2 }, heap_alloc, heap_free, mi_sys_Vmap, heap_unmap, heap_flush, heap_name,
	mi_sys_setMiuProtectMMa,
};

/* ---- the ES ring (spec §2.7) ---- */

static u32 records(struct chn *c)
{
	u32 n = 0;

	if (c->ring)
		mi_sys_Ringpool_GetRecordTotalNum(c->ring, c->id, 0, &n);
	return n;
}

static int head(struct chn *c, struct rec *r)
{
	memset(r, 0, sizeof(*r));
	return mi_sys_RingPool_GetHeadRecordUnrelease(c->ring, c->id, r, 0, 0);
}

/* the head record, of `len` bytes, leaves the ring */
static void release_head(struct chn *c, u32 len)
{
	if (mi_sys_RingPool_ReleaseHeadRecord(c->ring, c->id, 0))
		return;
	c->left -= len;
	c->left_recs--;
}

static void drop_es(struct chn *c)
{
	struct rec r;

	while (records(c) && !head(c, &r))
		release_head(c, r.len);
}

/* the VPU's window: the `len` bytes at `pa` */
static int window(struct chn *c, u32 pa, u32 len)
{
	if (!c->inst)
		return E_UNEXIST;
	if (MHAL_VDEC_SetBSRdPtr(c->inst, pa, 1) || MHAL_VDEC_UpdateBSBuffer(c->inst, len))
		return E_FAILED;
	return 0;
}

/* the head record for the sequence header, in state 2 */
static int feed_header(struct chn *c)
{
	struct rec r;

	if (c->seq_queued >= 1)
		return E_BUSY;
	if (!records(c))
		return E_NOTHING;
	if (head(c, &r))
		return E_FAILED;
	if (!r.len)
		return E_FAILED;
	return window(c, (u32)r.pa, r.len);
}

/* the head record, or the rest of it the VPU left, for the next picture */
static int feed_picture(struct chn *c)
{
	struct rec r;
	u32 pa, len;
	bool rest;
	int ret;

	if (c->in_flight >= 1)
		return E_BUSY;
	if (!records(c))
		return E_BUF_EMPTY;
	if (head(c, &r) || !r.len)
		return E_FAILED;
	pa = (u32)r.pa;
	len = r.len;
	rest = c->resume.on && c->resume.pa == pa && pa < c->resume.rd && c->resume.rd < pa + len;
	if (rest) {
		len = pa + len - c->resume.rd;
		pa = c->resume.rd;
	}
	ret = window(c, pa, len);
	if (!ret && rest)
		memset(&c->resume, 0, sizeof(c->resume));
	return ret;
}

/* the records the VPU read past for decoding `r` leave the ring; the PTS of the one that started the picture into `pts`,
 * or the last one's when none did: true when one did */
static bool release_decoded(struct chn *c, struct vd_done *r, u64 *pts)
{
	struct rec h;
	u32 end;

	while (records(c)) {
		if (head(c, &h))
			return false;
		end = (u32)h.pa + h.len;
		if (end < r->rd && (u32)h.pa != r->start) {
			release_head(c, h.len);
			continue;
		}
		if (end == r->rd || (u32)h.pa == r->start) {
			if (pts) {
				*pts = h.pts;
				c->pts = h.pts;
			}
			release_head(c, h.len);
			return true;
		}
		if ((u32)h.pa < r->rd) {
			c->resume.on = true;
			c->resume.pa = (u32)h.pa;
			c->resume.rd = r->rd;
		}
		break;
	}
	if (pts)
		*pts = c->pts;
	return false;
}

/* after a sequence header was read: its record leaves the ring when the VPU read to or past its end. One at most,
 * as the vendor's loop stops on its first release (its records are never marked read). */
static void release_header(struct chn *c)
{
	struct rec h;

	if (!records(c) || head(c, &h))
		return;
	if (c->seq.rd >= (u32)h.pa + h.len)
		release_head(c, h.len);
}

/* ---- the VPU around a channel ---- */

static int stream_on(struct chn *c)
{
	struct vd_stream_on on;
	struct { struct vd_head h; u32 dpb, mode; } dpb = { { 0x10, 1 }, c->attr.dpb, 0x100 };
	struct vd_word input = { { 0xc, 1 }, 1 };

	c->state = S_CREATED;
	memset(&on, 0, sizeof(on));
	on.h = (struct vd_head){ sizeof(on), 2 };
	on.pa = c->ring_pa;
	on.size = c->ring_len;
	on.own_buffers = c->attr.own_buffers;
	on.refs = c->attr.refs;
	on.extra = 3;
	if (!c->inst)
		return E_UNEXIST;
	if (MHAL_VDEC_StreamOn(c->inst, &on))
		return E_FAILED;
	c->es_rd = c->es_wr = (u32)c->ring_pa;
	c->state = S_STREAM;
	if (MHAL_VDEC_SetParam(c->inst, PAR_DPB, &dpb) || MHAL_VDEC_SetParam(c->inst, PAR_INPUT, &input))
		return E_FAILED;
	memset(&c->seq, 0, sizeof(c->seq));
	c->seq.h = (struct vd_head){ sizeof(c->seq), 2 };
	c->seq_change = false;
	c->seq_done = false;
	return 0;
}

static void seq_completed(struct chn *c, struct vd_seq *s)
{
	c->seq = *s;
	release_header(c);
}

/* the stream off: a queued sequence init completed first, the frame buffers let go; BUSY while consumers hold
 * mhal-buffer frames */
static int stream_off(struct chn *c)
{
	struct vd_seq s;
	int r = 0;

	if (!(d.reset_req && d.reset_pend) && c->seq_queued > 0 && (c->state == S_STREAM || c->state == S_SEQ)) {
		memset(&s, 0, sizeof(s));
		s.h = (struct vd_head){ sizeof(s), 2 };
		r = MHAL_VDEC_CompletSeqInit(c->inst, &s);
		atomic_dec(&d.vpu_tasks);
		c->seq_queued--;
		c->n_complete++;
		seq_completed(c, &s);
		if (!r)
			c->seq_done = true;
	}
	if (c->inst && MHAL_VDEC_StreamOff(c->inst))
		return E_FAILED;
	c->es_rd = c->es_wr = (u32)c->ring_pa;
	if (c->seq_done) {
		if (c->attr.own_buffers && c->held_n > 0)
			return E_BUSY;
		if (c->inst && MHAL_VDEC_SeqDeinit(c->inst))
			r = E_FAILED;
		else
			c->seq_done = false;
	}
	spin_lock_irq(&irq);
	d.seq_mask &= ~chn_bit(c);
	spin_unlock_irq(&irq);
	memset(&c->seq, 0, sizeof(c->seq));
	c->seq.h = (struct vd_head){ sizeof(c->seq), 2 };
	c->seq_change = false;
	return r ? E_FAILED : 0;
}

/* a VPU reset of the device: every started channel off and its stream dropped */
static void all_off(void)
{
	int i;

	for (i = 0; i < CHNS; i++)
		if (chns[i] && chns[i]->started && !stream_off(chns[i]))
			drop_es(chns[i]);
}

/* the VPU's pre-reset; with `lock` let go, as mhal answers through reset_cb */
static int pre_reset(void)
{
	struct vd_word w = { { 0xc, 1 }, 0 };
	int r;

	mutex_lock(&reset_lock);
	r = MHAL_VDEC_SetDevConfig(d.hdev, DEV_PRE_RESET, &w);
	mutex_unlock(&reset_lock);
	if (r)
		return E_FAILED;
	if (w.v == 2) {
		mutex_lock(&lock);
		d.wait_pre = true;
		mutex_unlock(&lock);
	}
	return 0;
}

/* the VPU's post-reset (its software reset): 1 done, 2 still busy, <0 failed; `lock` let go */
static int post_reset(void)
{
	struct vd_word w = { { 0xc, 1 }, 0 };
	int r;

	mutex_lock(&reset_lock);
	r = MHAL_VDEC_SetDevConfig(d.hdev, DEV_POST_RESET, &w);
	mutex_unlock(&reset_lock);
	return r ? -1 : w.v;
}

/* ---- mhal's events ---- */

static void vpu_event(void *hdev, u32 *ev)
{
	unsigned long fl;
	struct chn *c;
	u32 id = 0, *mask = NULL, *count = NULL;

	spin_lock_irqsave(&irq, fl);
	d.isr[0]++;
	c = chn_of_inst((void *)ev[10]);
	switch (ev[0]) {
	case EV_DONE:
		mask = &d.done_mask;
		d.isr[3]++;
		if (c)
			count = &c->n_isr_done;
		break;
	case EV_SEQ:
		mask = &d.seq_mask;
		d.isr[1]++;
		if (c) {
			count = &c->n_isr_seq;
			memcpy(c->seq_ev, ev + 7, sizeof(c->seq_ev));
		}
		break;
	case EV_VLC:
		mask = &d.vlc_mask;
		d.isr[2]++;
		if (c)
			count = &c->n_isr_vlc;
		break;
	case EV_UNDERRUN:
		d.isr[4]++;
		break;
	case EV_TIMEOUT:
		d.isr[5]++;
		break;
	default:
		d.isr[6]++;
	}
	if (mask && c) {
		*mask |= chn_bit(c);
		(*count)++;
		id = c->id;
	}
	spin_unlock_irqrestore(&irq, fl);
	wake(id);
}

/* mhal's reset protocol (spec §2.10): ev[2] the step, ev[3] the instance */
static void reset_cb(void *hdev, u32 *ev)
{
	struct chn *c;
	u32 id = 0;

	switch (ev[2]) {
	case 0:
	case 1:
		mutex_lock(&lock);
		d.need_reset = ev[2];
		mutex_unlock(&lock);
		break;
	case 2:
		mutex_lock(&lock);
		spin_lock_irq(&irq);
		c = chn_of_inst((void *)ev[3]);
		spin_unlock_irq(&irq);
		d.need_reset = true;
		if (c) {
			d.need_mask |= chn_bit(c);
			c->n_rst_cb++;
			id = c->id;
		}
		mutex_unlock(&lock);
		wake(id);
		return;
	case 3:
		/* may a reset start: only with nothing of ours in the VPU */
		mutex_lock(&lock);
		if (!atomic_read(&d.vpu_tasks)) {
			ev[2] = 4;
			d.reset_run = true;
		} else {
			d.reset_pend = true;
		}
		mutex_unlock(&lock);
		break;
	case 4:
		mutex_lock(&lock);
		d.wait_pre = false;
		if (d.reset_run) {
			all_off();
			spin_lock_irq(&irq);
			d.vlc_mask = d.done_mask = d.seq_mask = 0;
			spin_unlock_irq(&irq);
		}
		mutex_unlock(&lock);
		break;
	case 5:
		mutex_lock(&lock);
		if (d.reset_run) {
			d.reset_run = false;
			wake_up_all(&reset_q);
		} else {
			d.late = true;
		}
		mutex_unlock(&lock);
		break;
	}
	wake(0);
}

static int timer_tick(void *arg)
{
	if (d.sys && atomic_read(&d.started))
		wake(0);
	return 0;
}

/* ---- the output: geometry (spec §2.8, §2.9, §2.11.4) ---- */

/* a scaled size's bound: an eighth of `n`, made even */
static u16 eighth(u32 n)
{
	return ((n >> 3) + 1) & 0xfffe;
}

/* the whole picture's side `n` when its crop's side `cut` is scaled to `to`, made even */
static u32 through_crop(u32 n, u32 to, u32 cut)
{
	return (n * to / cut + 1) & ~1u;
}

/* the crop of the delivered picture: the display window, cut by the latched crop, scaled with port 0 */
static void frame_crop(struct chn *c, struct vd_done *r, u16 *o)
{
	u32 dx = c->seq.x, dy = c->seq.y, dw = c->seq.dw, dh = c->seq.dh;
	bool crop = c->crop.on && !c->crop_out;
	u32 tw = c->scale.w, th = c->scale.h;
	u32 cx, cy, sw, sh, x0, y0, x1, y1;

	if (!c->scale.on || c->scale.none) {
		if (!crop) {
			o[0] = dx;
			o[1] = dy;
			o[2] = dw;
			o[3] = dh;
			return;
		}
		x0 = max(dx, c->crop.x);
		y0 = max(dy, c->crop.y);
		x1 = min(dx + dw, c->crop.x + c->crop.w);
		y1 = min(dy + dh, c->crop.y + c->crop.h);
		o[0] = dx > c->crop.x ? dx - c->crop.x : 0;
		o[1] = dy > c->crop.y ? dy - c->crop.y : 0;
		o[2] = x1 - x0;
		o[3] = y1 - y0;
		return;
	}
	if (!crop) {
		o[0] = dx * tw / r->dec_w;
		o[1] = dy * th / r->dec_h;
		o[2] = dw * tw / r->dec_w;
		o[3] = dh * th / r->dec_h;
		return;
	}
	cx = (c->crop.x * tw / c->crop.w) & 0xfff0;
	cy = (c->crop.y * th / c->crop.h) & 0xfffe;
	sw = through_crop(c->seq.w, tw, c->crop.w) & 0xffff;
	sh = through_crop(c->seq.ht, th, c->crop.h) & 0xffff;
	dx = dx * sw / r->dec_w;
	dy = dy * sh / r->dec_h;
	dw = c->seq.dw * sw / r->dec_w;
	dh = c->seq.dh * sh / r->dec_h;
	x0 = max(cx, dx);
	y0 = max(cy, dy);
	x1 = min(dx + dw, cx + (tw & ~15u));
	y1 = min(dy + dh, cy + th);
	o[0] = x0 - cx;
	o[1] = y0 - cy;
	o[2] = x1 - x0;
	o[3] = y1 - y0;
}

/* port 0's settings taken for the coming pictures: its size and SetDestCrop's crop */
static void latch_settings(struct chn *c)
{
	c->scale.on = c->port_set.on;
	c->scale.w = c->port_set.w;
	c->scale.h = c->port_set.h;
	c->crop = (typeof(c->crop)){ c->crop_set.on, c->crop_set.x, c->crop_set.y, c->crop_set.w, c->crop_set.h };
}

/* the latched crop lies in a `pw` x `ph` picture */
static bool crop_inside(struct chn *c, u32 pw, u32 ph)
{
	u32 x = c->crop.x, y = c->crop.y, w = c->crop.w, h = c->crop.h;

	return x <= pw && y <= ph && w <= pw && h <= ph && x + w <= pw && y + h <= ph;
}

/*
 * The latched crop `r` (x, y, w, h), scaled with port 0 when the port asks it and can have it: a scale larger than the
 * picture or the crop marks the scale none; one below an eighth of the crop is raised to it. Scaled, the crop's start
 * and width fall on 16 pixels and the scale's.
 */
static bool scale_crop(struct chn *c, u32 pw, u32 ph, u32 *r)
{
	u32 cw = c->crop.w, ch = c->crop.h;

	r[0] = c->crop.x;
	r[1] = c->crop.y;
	r[2] = cw;
	r[3] = ch;
	if (!c->scale.on)
		return false;
	if (c->scale.w > pw || c->scale.h > ph || c->scale.w > cw || c->scale.h > ch) {
		c->scale.none = true;
		return false;
	}
	if (c->scale.w < cw >> 3 || c->scale.h < ch >> 3) {
		c->scale.w = eighth(cw);
		c->scale.h = eighth(ch);
	}
	c->scale.none = false;
	r[0] = (r[0] * c->scale.w / cw) & ~15u;
	r[1] = (r[1] * c->scale.h / ch) & ~1u;
	r[2] = c->scale.w & ~15u;
	r[3] = c->scale.h;
	return true;
}

/* port 0's crop and scale latched for the coming picture of `pw` x `ph`, the buffer size it asks and its alignment */
static void latch_port0(struct chn *c, u32 pw, u32 ph, u16 *w, u16 *h, struct ext_conf *ext)
{
	u32 r[4];

	latch_settings(c);
	c->dec.crop_x = c->dec.crop_y = c->dec.crop_w = c->dec.crop_h = 0;
	if (c->crop.on) {
		c->crop_out = !crop_inside(c, pw, ph);
		if (c->crop_out)
			return;		/* the crop and the scale both left out */
		scale_crop(c, pw, ph, r);
		c->dec.crop_x = r[0];
		c->dec.crop_y = r[1];
		c->dec.crop_w = r[2];
		c->dec.crop_h = r[3];
		*w = r[2];
		*h = r[3];
		*ext = (struct ext_conf){ 16, 2, 2, 0 };
		return;
	}
	if (!c->scale.on)
		return;
	c->scale.none = pw < c->scale.w || ph < c->scale.h;
	if (c->scale.none)
		return;
	if (c->scale.w < pw >> 3 || c->scale.h < ph >> 3) {
		c->scale.w = eighth(pw);
		c->scale.h = eighth(ph);
	}
	*w = c->scale.w;
	*h = c->scale.h;
	*ext = (struct ext_conf){ 16, 4, 2, 0 };
}

/* the layout mode applied to the channel (SetOutputPortLayoutMode, spec §2.6 ioctl 0x16) */
static void apply_layout(struct chn *c)
{
	if (d.layout == 1) {
		c->layout = 1;
		c->tiled = false;
	} else if (d.layout == 2) {
		c->layout = 2;
		c->tiled = true;
	} else if (d.layout == 0) {
		c->layout = 0;
	}
}

/* mhal-buffer mode: the output config, once per sequence (spec §2.8) */
static int out_config(struct chn *c)
{
	u32 pw = c->seq_ev[0], ph = c->seq_ev[1], r[4];
	struct vd_out o;

	latch_settings(c);
	memset(&o, 0, sizeof(o));
	o.h = (struct vd_head){ sizeof(o), 1 };
	apply_layout(c);
	o.tiled = c->tiled;
	if (c->crop.on && crop_inside(c, pw, ph)) {
		c->crop_out = false;
		o.crop = 1;
		o.scale = scale_crop(c, pw, ph, r);
		o.crop_x = r[0];
		o.crop_y = r[1];
		o.crop_w = r[2];
		o.crop_h = r[3];
		if (o.scale) {
			o.scale_w = through_crop(pw, c->scale.w, c->crop.w);
			o.scale_h = through_crop(ph, c->scale.h, c->crop.h);
		}
	} else {
		if (c->crop.on)
			c->crop_out = true;
		if (c->scale.on && c->scale.w <= pw && c->scale.h <= ph) {
			if (c->scale.w < pw >> 3 || c->scale.h < ph >> 3) {
				/* the vendor's bound comes from the latched crop's size, also with no crop set (0 x 0: no
				 * picture); the picture's 1/8 gives none either, the VPU refuses that height in this mode */
				c->scale.w = eighth(c->crop.w);
				c->scale.h = eighth(c->crop.h);
			}
			c->scale.none = false;
			o.scale = 1;
			o.scale_w = c->scale.w;
			o.scale_h = c->scale.h;
		} else if (c->scale.on) {
			c->scale.none = true;
		}
	}
	return MHAL_VDEC_SetParam(c->inst, PAR_OUTPUT, &o) ? E_FAILED : 0;
}

/* the sequence init issued in state 3 has completed: state 5, else back to 2 */
static int seq_complete(struct chn *c)
{
	struct vd_seq s;
	bool seen;
	int r;

	spin_lock_irq(&irq);
	seen = d.seq_mask & chn_bit(c);
	d.seq_mask &= ~chn_bit(c);
	spin_unlock_irq(&irq);
	if (!seen) {
		if (time_before(jiffies, c->seq_at + VPU_WAIT))
			return E_PENDING;
	} else {
		c->n_chk_seq++;
	}
	memset(&s, 0, sizeof(s));
	s.h = (struct vd_head){ sizeof(s), 2 };
	if (c->attr.own_buffers) {
		if (c->attr.codec <= 1)
			c->too_big = c->seq_ev[0] - 176 > 3920 || c->seq_ev[1] - 128 > 3968;
		if (!c->too_big) {
			if (out_config(c)) {
				MHAL_VDEC_CompletSeqInit(c->inst, &s);
				atomic_dec(&d.vpu_tasks);
				c->seq_queued--;
				c->n_complete++;
				seq_completed(c, &s);
				c->state = S_STREAM;
				return E_FAILED;
			}
			c->out_pending = c->tiled;
		}
	}
	r = MHAL_VDEC_CompletSeqInit(c->inst, &s);
	if (c->seq_queued > 0) {
		atomic_dec(&d.vpu_tasks);
		c->seq_queued--;
	}
	c->n_complete++;
	seq_completed(c, &s);
	if (!r) {
		c->seq_done = true;
		return 0;
	}
	c->state = S_STREAM;
	return E_FAILED;
}

/* ---- the mi_sys device: the poll, the channel's state machine (spec §2.8) ---- */

/* a VPU reset in its steps (spec §2.10); true while it goes on */
static bool resetting(void)
{
	int i, r;

	if (!d.reset_req && !d.reset_pend)
		return false;
	if (d.wait_pre)
		return true;
	if (!d.pre_issued) {
		mutex_unlock(&lock);
		r = pre_reset();
		mutex_lock(&lock);
		if (!r)
			d.pre_issued = true;
		return true;
	}
	if (atomic_read(&d.vpu_tasks) > 0) {
		/* sequence inits the reset lost */
		for (i = 0; i < CHNS; i++)
			if (chns[i] && chns[i]->seq_queued > 0) {
				atomic_dec(&d.vpu_tasks);
				chns[i]->seq_queued--;
			}
		return true;
	}
	if (!d.post_off) {
		all_off();
		spin_lock_irq(&irq);
		d.seq_mask = d.vlc_mask = d.done_mask = 0;
		spin_unlock_irq(&irq);
		d.post_off = true;
	}
	if (!d.post_issued) {
		mutex_unlock(&lock);
		r = post_reset();
		mutex_lock(&lock);
		if (r < 0)
			return true;
		d.post_issued = true;
		if (r == 1)
			d.late = true;
	}
	if (!d.late)
		return true;
	d.late = d.post_off = d.post_issued = false;
	wake_up_all(&reset_q);
	d.reset_req = d.reset_pend = d.pre_issued = false;
	return false;
}

static void bufconf_frame(u8 *conf, u32 port, u16 w, u16 h)
{
	u8 *b = conf + 0x18 + 0x78 * port;

	conf[4 + port] = 1;
	*(u32 *)(b + 0x00) = TYPE_FRAME;
	*(u32 *)(b + 0x04) = 0;
	*(u64 *)(b + 0x08) = (u64)-1;
	*(u16 *)(b + 0x18) = w;
	*(u16 *)(b + 0x1a) = h;
	*(u32 *)(b + 0x1c) = 0;
	*(u32 *)(b + 0x20) = 0xb;	/* NV12 */
}

static int out_poll(void *cmdq, u8 *conf, void *unused, void *usr)
{
	u32 id = *(u32 *)conf, port;
	struct ext_conf ext;
	u8 info[0xbc];
	struct chn *c;
	int ret = E_NOTHING, any = 0;
	u16 w, h;

	if (id >= CHNS)
		return E_CHNID;
	if (!d.inited)
		return E_NOT_CONFIG;
	mutex_lock(&lock);
	if (resetting()) {
		ret = E_NOT_CONFIG;
		goto out;
	}
	if (d.need_reset) {
		ret = E(0x0D);
		goto out;
	}
	c = chns[id];
	if (!c || !c->ring)
		goto out;
	if (time_after_eq(jiffies, c->v_since + HZ)) {
		c->v_since = jiffies;
		c->v_fps = c->v_in_window;
		c->v_in_window = 0;
	}
	if (c->state < S_DECODE) {
		if (!records(c))
			goto out;
		if (c->state == S_STREAM) {
			struct vd_seq s;

			if ((d.seq_mask & chn_bit(c)) || atomic_read(&d.vpu_tasks) >= VPU_TASKS)
				goto states;
			if (c->seq_queued >= 1 || feed_header(c))
				goto states;
			memset(&s, 0, sizeof(s));
			s.h = (struct vd_head){ sizeof(s), 2 };
			if (MHAL_VDEC_SeqInit(c->inst, &s))
				goto states;
			atomic_inc(&d.vpu_tasks);
			c->seq_queued++;
			c->n_issue++;
			c->seq_at = jiffies;
			c->state = S_SEQ;
		} else if (c->state != S_SEQ) {
			goto states;
		}
		if (!seq_complete(c))
			c->state = S_DECODE;
	}
states:
	if (atomic_read(&d.vpu_tasks) == VPU_TASKS) {
		ret = E(0x0D);
		goto out;
	}
	if (!c->started || !c->port_on || c->state != S_DECODE || c->in_flight >= 1)
		goto out;
	c->dec.repeat = false;
	if (c->steps < 1) {
		if (c->refreshes >= 1)
			c->dec.repeat = true;
		else if (c->paused)
			goto out;
	}
	if (feed_picture(c))
		goto out;
	if (c->attr.own_buffers && !c->seq_change && c->held_n >= HELD_MAX)
		goto out;
	memset(info, 0, sizeof(info));
	if (!mi_sys_GetChnBufInfo(d.sys, id, 0, info)) {
		c->depth[0] = *(u16 *)(info + 0x7c);
		c->depth[1] = *(u16 *)(info + 0x7e);
	}
	for (port = 0; port < 2; port++) {
		if (!c->bound[port] && !c->depth[port])
			continue;
		*(u32 *)conf = id;
		ext = (struct ext_conf){ 16, 2, 2, 0 };
		if (!c->attr.own_buffers) {
			w = c->seq.w;
			h = c->seq.ht;
			if (port == 0)
				latch_port0(c, c->seq.w, c->seq.ht, &w, &h, &ext);
			bufconf_frame(conf, port, w, h);
			apply_layout(c);
			c->dec.tiled = c->tiled;
			if (c->tiled)
				ext = (struct ext_conf){ 0x80, 0x40, 0x40, 0 };
		} else if (c->seq_sub == 1) {
			bufconf_frame(conf, port, 32, 32);
			ext = (struct ext_conf){ 2, 2, 1, 0 };
		} else {
			u8 *b = conf + 0x18 + 0x78 * port;

			conf[4 + port] = 1;
			*(u32 *)(b + 0x00) = TYPE_META;
			*(u32 *)(b + 0x04) = 0x80000000;	/* mapped into the kernel */
			*(u64 *)(b + 0x08) = (u64)-1;
			*(u32 *)(b + 0x18) = 0x50;
			any++;
			continue;
		}
		mi_sys_SetOutputPortBufExtConf(d.sys, id, 0, port, &ext);
		any++;
	}
	ret = any ? 0 : E_NOTHING;
out:
	mutex_unlock(&lock);
	return ret;
}

/* ---- the enqueue: one picture into the VPU (spec §2.9) ---- */

/* the size the VPU writes the picture at: port 1's buffer when it decodes for port 1, else the sequence's, scaled as
 * port 0 latched it, through the crop when there is one */
static void dec_size(struct chn *c, u8 *port1)
{
	u32 w = c->seq.w, h = c->seq.ht;

	if (port1) {
		w = BUF_W(port1);
		h = BUF_H(port1);
	} else if (c->scale.on && !c->scale.none) {
		bool cut = c->crop.on && !c->crop_out;

		w = cut ? through_crop(c->seq.w, c->scale.w, c->crop.w) : c->scale.w;
		h = cut ? through_crop(c->seq.ht, c->scale.h, c->crop.h) : c->scale.h;
	}
	c->dec.scale_w = w;
	c->dec.scale_h = h;
}

/* the buffer `buf` takes the picture: a linear one's luma rows hold its width on 16 bytes; a tiled one's planes have
 * 128-byte rows and, at 64-row tiles, make the buffer's size (the planes' sizes set from them) */
static bool takes(struct chn *c, u8 *buf)
{
	bool cut = c->crop.on && !c->crop_out;
	u32 pitch = c->dec.y.stride, rows;

	if (!c->dec.tiled)
		return IS_ALIGNED(pitch, 16) && ALIGN(cut ? c->dec.crop_w : c->dec.scale_w, 16) <= pitch;
	if (!IS_ALIGNED(pitch, 128) || !IS_ALIGNED(c->dec.c.stride, 128))
		return false;
	rows = ALIGN(cut ? c->dec.crop_h : c->dec.scale_h, 64);
	c->dec.y.size = pitch * rows;
	c->dec.c.size = pitch * ALIGN(rows / 2, 64);
	return BUF_SIZE(buf) == c->dec.y.size + c->dec.c.size;
}

/* the picture's planes in mi_sys's buffer `buf`: their addresses and strides, the luma the span to the chroma, the
 * chroma the rest; false for an empty buffer */
static bool planes(struct chn *c, u8 *buf)
{
	struct vd_plane *p[3] = { &c->dec.y, &c->dec.c, &c->dec.cr };
	u32 size = BUF_SIZE(buf);
	int i;

	for (i = 0; i < 3; i++) {
		p[i]->pa = BUF_PA(buf, i);
		p[i]->stride = BUF_STRIDE(buf, i);
	}
	if (!size)
		return false;
	c->dec.y.size = max(c->dec.y.pa, c->dec.c.pa) - min(c->dec.y.pa, c->dec.c.pa);
	c->dec.c.size = size - c->dec.y.size;
	return true;
}

static int out_enqueue(void *cmdq, u32 *task, void *usr)
{
	u8 *buf0, *buf1, *buf;
	struct chn *c;
	u32 dpb;
	int r, ret = 3;
	bool was;

	if (!task)
		return 2;
	if (!d.inited)
		return 3;
	if (task[0] >= CHNS)
		return 3;
	mutex_lock(&lock);
	c = chns[task[0]];
	buf0 = (u8 *)task[0xd];
	buf1 = (u8 *)task[0xe];
	if (!buf0 && !buf1) {
		ret = 2;
		goto out;
	}
	buf = buf1 ? buf1 : buf0;
	if (!c)
		goto out;
	if (c->attr.own_buffers && BUF_TYPE(buf) == TYPE_META && BUF_META(buf))
		BUF_META(buf)[0x10] = buf1 ? (u32)-1 : 0;
	if (!c->started || c->state < S_DECODE || d.reset_req || d.reset_pend || d.need_reset)
		goto out;
	if (c->layout == 2) {
		BUF_SIDE(buf) |= SIDE_ACKED;
	} else if (c->layout == 0) {
		if (BUF_SIDE(buf) >> 29 == SIDE_TILES) {
			was = c->tiled;
			c->tiled = true;
			BUF_SIDE(buf) |= SIDE_ACKED;
			if (!was)
				goto out;	/* "Linear to tile": this buffer was made for linear */
		} else {
			c->tiled = false;
		}
	}
	if (!c->attr.own_buffers) {
		if (!planes(c, buf))
			goto out;
		dec_size(c, buf1);
		c->dec.tiled = c->tiled;
		if (!takes(c, buf))
			goto out;
	} else if (c->out_pending) {
		out_config(c);
	}
	if (task[0x1b])
		goto out;	/* no SRAM for the VPU's line buffers */
	c->dec.imi = 1;
	c->dec.sram = task[0x1c] | (u64)task[0x1d] << 32;
	c->dec.sram_size = task[0x1e];
	c->dec.sram_mode = 0x100;
	dpb = c->attr.dpb;
	if (dpb == 1 || dpb == 2)
		c->dec.option = dpb + 1 < c->seq.min_fbs;
	if (c->seq_change) {
		if (!c->attr.own_buffers) {
			if (MHAL_VDEC_UpdateSeqChange(c->inst, &c->dec))
				goto out;
			c->seq_change = false;
		} else if (c->seq_sub == 4) {
			if (out_config(c) || MHAL_VDEC_UpdateSeqChange(c->inst, &c->dec))
				goto out;
			c->seq_change = false;
			c->seq_sub = 0;
		} else {
			goto out;
		}
	} else {
		r = MHAL_VDEC_DecodeOneFrame(c->inst, &c->dec);
		if (r == 0x12) {
			ret = 2;
			goto out;
		}
		if (r)
			goto out;
		c->n_start++;
	}
	if (atomic_read(&d.vpu_tasks) >= VPU_TASKS)
		goto out;
	c->in_flight++;
	atomic_inc(&d.vpu_tasks);
	task[2] = jiffies == SCLT ? SCLT - 1 : jiffies;
	ret = 0;
out:
	mutex_unlock(&lock);
	return ret;
}

static int out_barrier(void *cmdq, u32 *task, void *usr)
{
	return 0;
}

/* ---- the scaling of port 1's picture into port 0 on SCL device 3 (spec §2.12) ---- */

static int scaled(void *ctx, u32 result)
{
	unsigned long fl;
	bool mine;

	spin_lock_irqsave(&irq, fl);
	d.job_result = result;
	mine = d.job_busy && result;
	if (mine)
		d.job_busy = false;
	spin_unlock_irqrestore(&irq, fl);
	if (mine)
		wake(0);
	return 0;
}

/* 0 running, 1 done, 2 retry later, 3 failed */
static int scale(struct chn *c, u32 *task)
{
	u8 *src = (u8 *)task[0xe], *dst = (u8 *)task[0xd];
	struct scl_buf s, t;
	u32 rect[2] = { 0, 0 };
	u16 *crop = BUF_CROP(dst), *in = BUF_CROP(src);
	int r;

	spin_lock_irq(&irq);
	if (d.job_busy) {
		spin_unlock_irq(&irq);
		c->scale_retry = true;
		return 2;
	}
	d.job_result = 2;
	d.job_task = task;
	d.job_busy = true;
	spin_unlock_irq(&irq);
	if (!c->scale.on) {
		memcpy(crop, in, 8);
	} else {
		crop[0] = in[0] * c->scale.w / (u16)c->seq.w;
		crop[1] = in[1] * c->scale.h / (u16)c->seq.ht;
		crop[2] = c->scale.w * in[2] / (u16)c->seq.w;
		crop[3] = c->scale.h * in[3] / (u16)c->seq.ht;
		BUF_W(dst) = c->scale.w;
		BUF_H(dst) = c->scale.h;
	}
	memset(&s, 0, sizeof(s));
	s.type = 1;
	s.fmt = *(u32 *)(src + 0x24);
	s.w = BUF_W(src);
	s.h = BUF_H(src);
	s.pa[0] = BUF_PA(src, 0);
	s.pa[1] = BUF_PA(src, 1);
	s.stride[0] = BUF_STRIDE(src, 0);
	s.stride[1] = BUF_STRIDE(src, 1);
	s.size = BUF_SIZE(src);
	memset(&t, 0, sizeof(t));
	t.type = 1;
	t.fmt = *(u32 *)(dst + 0x24);
	t.w = BUF_W(dst);
	t.h = BUF_H(dst);
	t.pa[0] = BUF_PA(dst, 0);
	t.pa[1] = BUF_PA(dst, 1);
	t.stride[0] = BUF_STRIDE(dst, 0);
	t.stride[1] = BUF_STRIDE(dst, 1);
	t.size = BUF_SIZE(dst);
	r = mi_scl_StretchBufByVdec(&s, rect, &t, scaled);
	if (r) {
		spin_lock_irq(&irq);
		d.job_busy = false;
		d.job_task = NULL;
		spin_unlock_irq(&irq);
	}
	c->scale_retry = r == 2;
	return r == 2 ? 2 : r ? 3 : 0;
}

/* ---- the check: a picture out of the VPU (spec §2.11) ---- */

/* a decoded picture delivered: its counts */
static void delivered(struct chn *c, u8 *buf)
{
	c->force_n++;
	c->n_done++;
	c->decoded++;
	d.last_done = jiffies;
	c->v_frames++;
	c->v_in_window++;
	if (buf && !c->attr.own_buffers) {
		c->v_w = BUF_W(buf);
		c->v_h = BUF_H(buf);
		c->v_stride = BUF_STRIDE(buf, 0);
	}
}

/* a decoded picture taken: its stream leaves the ring unless a refresh decodes it again; a step counted */
static bool taken(struct chn *c, struct vd_done *r, u64 *pts)
{
	bool found = false;

	if (c->dec.repeat) {
		c->dec.repeat = false;
		c->refreshes--;
	} else {
		found = release_decoded(c, r, pts);
	}
	if (c->play == STEP)
		c->steps--;
	return found;
}

/* a decoded picture dropped: its stream leaves the ring, also when a refresh decoded it */
static void dropped(struct chn *c, struct vd_done *r)
{
	release_decoded(c, r, NULL);
	if (c->dec.repeat) {
		c->dec.repeat = false;
		c->refreshes--;
		c->n_novcl++;
	} else if (c->play == STEP) {
		c->steps--;
	}
}

static void dump_frame(struct chn *c, struct vd_done *r, u8 *buf);

enum { KEEP, DROP, FAIL };	/* a decoded picture: delivered, dropped with its stream, failed with its stream kept */

/* the picture's eStatus, frame index, error counts and wait flags (spec §2.11.5), in the vendor's order */
static int verdict(struct chn *c, struct vd_done *r)
{
	u32 st = r->status;
	bool nonref = c->attr.codec == 0 ? r->nal == 1 : c->attr.codec == 1 && r->nal < 2;
	int i;

	if (st && st != 0x20005 && !(st & 0x1e)) {
		if (st == 0x20001) {
			if (!c->dec.repeat)
				c->n_novcl++;
			return DROP;
		}
		if (st & 0x60)
			return DROP;	/* over profile, over level */
		for (i = 0; i < 32; i++)
			if (!c->errs[i].code || c->errs[i].code == st)
				break;
		if (i < 32) {
			if (!c->errs[i].code)
				c->errs[i].at = jiffies;
			c->errs[i].code = st;
			c->errs[i].count++;
		}
		return DROP;
	}
	if (st & 0x60)
		return DROP;
	if (r->idx_dec < 0 && !c->seq_change)
		return r->idx_dec == -2 ? DROP : FAIL;	/* -1: no frame buffer free, the stream stays */
	if (r->idx_dec >= 0 && c->dec.option == 1)
		c->dec.option = 0;
	if (r->err_mbs && r->err_mbs * 100 > r->mbs * c->attr.err_mbs) {
		if ((c->attr.codec == 0 && r->nal == 5) || (c->attr.codec == 1 && r->nal == 19))
			c->wait_idr = true;
		else
			c->wait_ref = true;
		return DROP;
	}
	if (c->wait_idr) {
		if (nonref) {
			c->wait_ref = false;
			return DROP;
		}
		c->wait_idr = false;
	} else if (c->wait_ref) {
		if (nonref && r->longterm != 1)
			return DROP;
		c->wait_ref = false;
	}
	/* a picture decoded with reference errors; H.264's bit 18 alone passes */
	return st && (st & 0x1e) && st != 8 ? DROP : KEEP;
}

static int check_decode(struct chn *c, u32 *task)
{
	u8 *buf = (u8 *)(task[0xe] ? task[0xe] : task[0xd]);
	bool reset_after = false, ready;
	struct vd_done r;
	u32 *meta = NULL;
	u64 pts = 0;
	u32 bit = chn_bit(c);
	unsigned long since;

	if (!d.need_reset) {
		spin_lock_irq(&irq);
		ready = d.vlc_mask & bit;
		d.vlc_mask &= ~bit;
		spin_unlock_irq(&irq);
		if (ready) {
			if (MHAL_VDEC_AddVlcBuffer(c->inst))
				return 3;
			c->n_chk_vlc++;
			return 0;
		}
		if (c->force_reset && c->force_n && c->force_every && !(c->force_n % c->force_every)) {
			c->force_n = 0;
			goto reset;
		}
		spin_lock_irq(&irq);
		ready = d.done_mask & bit;
		d.done_mask &= ~bit;
		spin_unlock_irq(&irq);
		if (!ready) {
			since = time_after((unsigned long)task[2], d.last_done) ? task[2] : d.last_done;
			if (time_before(jiffies, since + VPU_WAIT))
				return 0;
			goto reset;
		}
		c->n_chk_done++;
	} else {
		if (!(d.need_mask & bit))
			return 0;
		d.need_mask = 0;
		c->n_chk_rst++;
		reset_after = true;
	}
	if (c->attr.own_buffers) {
		if (BUF_TYPE(buf) != TYPE_META || !BUF_META(buf))
			return 3;
		meta = BUF_META(buf);
		if (BUF_META_SIZE(buf) >= 0x50)
			memset(meta, 0, 0x50);
	}
	memset(&r, 0, sizeof(r));
	r.h = (struct vd_head){ sizeof(r), 1 };
	if (MHAL_VDEC_DecodeFrameDone(c->inst, &r))
		return 3;
	c->n_get++;
	c->n_got++;
	c->es_rd = r.rd;
	c->es_wr = r.wr;
	if (r.rd < (u32)c->ring_pa || r.rd > (u32)c->ring_pa + c->ring_len)
		c->es_rd = r.wr;
	if (reset_after) {
		mutex_unlock(&lock);
		post_reset();
		mutex_lock(&lock);
		d.last_done = jiffies;
		dropped(c, &r);
		return 3;
	}
	if (r.status == 0x20005) {
		mutex_unlock(&lock);
		post_reset();
		mutex_lock(&lock);
	} else if (r.seq_changed) {
		c->seq_change = true;
		c->n_seqchg++;
		if (!c->attr.own_buffers) {
			struct vd_seq s;

			memset(&s, 0, sizeof(s));
			s.h = (struct vd_head){ sizeof(s), 2 };
			/* the new sequence's size, its display window not given: the next pictures' crop is empty */
			if (!MHAL_VDEC_SeqChange(c->inst, &s) && s.w && s.ht)
				c->seq = s;
			c->n_drop++;
			return 3;
		}
		if (r.idx_disp < 0) {
			c->seq_sub = 1;
			return 3;
		}
	}
	switch (verdict(c, &r)) {
	case FAIL:
		c->n_drop++;
		return 3;
	case DROP:
		dropped(c, &r);
		return 3;
	}
	c->v_dec_w = r.dec_w;
	c->v_dec_h = r.dec_h;
	c->v_disp_w = r.disp_w;
	c->v_disp_h = r.disp_h;
	if (!c->attr.own_buffers) {
		if (BUF_PA(buf, 0) != r.y)
			return 3;
		frame_crop(c, &r, BUF_CROP(buf));
		/* a picture no stream record started keeps the time mi_sys gave its buffer */
		if (taken(c, &r, &pts))
			BUF_PTS(buf) = pts;
		else
			pts = BUF_PTS(buf);
	} else {
		u64 *at = r.idx_dec >= 0 && r.idx_dec < 32 ? &c->held[r.idx_dec].pts : NULL;

		if (at)
			c->held[r.idx_dec].r = r;
		taken(c, &r, at);
		if (r.idx_disp < 0 || r.idx_disp >= 32) {
			meta[0x10] = (u32)-1;
			return 3;
		}
		c->held_n++;
		c->v_w = r.disp_w;
		c->v_h = r.disp_h;
		c->v_stride = r.stride;
		meta[0] = c->tiled ? 6 : 0;
		meta[1] = 0xb;
		*(u64 *)(meta + 6) = r.y;
		*(u64 *)(meta + 8) = r.c;
		meta[10] = r.stride;
		meta[11] = r.stride;
		meta[12] = r.y_size;
		meta[13] = r.c_size;
		((u16 *)meta)[0x1c] = r.disp_w;
		((u16 *)meta)[0x1d] = r.disp_h;
		meta[0xf] = r.idx_disp;
		meta[0x10] = c->gen;
		frame_crop(c, &r, (u16 *)(meta + 0x11));
		BUF_META_FROM(buf) = 8;
		BUF_META_SIZE(buf) = 0x50;
		BUF_PTS(buf) = c->held[r.idx_disp].pts;
		pts = BUF_PTS(buf);
	}
	if (c->fb_n || c->dump_fb)
		dump_frame(c, &r, buf);
	if (d.drop_out || pts == END_PTS)
		return 3;
	task[2] = SCLT;
	if (task[0xe] && task[0xd])
		return -1;	/* to the scaling */
	delivered(c, buf);
	return 1;
reset:
	if (d.reset_pend)
		return 0;
	mutex_unlock(&lock);
	if (!pre_reset()) {
		mutex_lock(&lock);
		d.pre_issued = true;
		d.reset_req = true;
		return 0;
	}
	mutex_lock(&lock);
	return 0;
}

static int out_check(void *cmdq, u32 *task, u32 ms, void *usr)
{
	struct chn *c;
	int ret = 3;

	if (task[0] >= CHNS)
		return 3;
	mutex_lock(&lock);
	c = chns[task[0]];
	if (!c)
		goto out;
	if (!c->started) {
		c->checks_unstarted++;
		goto out;
	}
	if (c->state < S_DECODE)
		goto out;
	if (d.reset_req || d.reset_pend) {
		if (d.wait_pre) {
			ret = 0;
		} else if (!d.pre_issued) {
			mutex_unlock(&lock);
			if (!pre_reset()) {
				mutex_lock(&lock);
				d.pre_issued = true;
			} else {
				mutex_lock(&lock);
			}
			ret = 0;
		} else {
			ret = c->in_flight ? 3 : 0;
		}
		goto out;
	}
	if (task[2] != SCLT) {
		ret = check_decode(c, task);
		if (ret != -1)
			goto out;
	}
	/* the scaling step */
	if (d.job_busy && d.job_task != task) {
		c->scale_retry = true;
		ret = 0;
		goto out;
	}
	if (d.job_task == task && !c->scale_retry) {
		ret = d.job_result;
		if (ret == 1 || ret == 3) {
			d.job_task = NULL;
			if (ret == 1)
				delivered(c, (u8 *)task[0xd]);
		} else {
			ret = 0;
		}
		goto out;
	}
	ret = scale(c, task);
	ret = ret == 2 ? 0 : ret;
out:
	if (ret == 3 && c)
		c->dropped++;
	if (ret == 0 && c)
		c->n_run++;
	mutex_unlock(&lock);
	return ret;
}

static int out_dequeue(void *cmdq, u32 *task, void *usr)
{
	struct chn *c;
	int ret = 3;

	if (task[0] >= CHNS)
		return 3;
	mutex_lock(&lock);
	c = chns[task[0]];
	if (c) {
		if (c->in_flight > 0)
			c->in_flight--;
		if (atomic_read(&d.vpu_tasks) > 0)
			atomic_dec(&d.vpu_tasks);
		ret = c->started ? 1 : 3;
	}
	mutex_unlock(&lock);
	return ret;
}

/* nothing binds into the decoder */
static int in_caps(void *mdev, u32 *self, u32 *peer, u32 *caps, void *usr)
{
	return 0;
}

static int out_caps(void *mdev, u32 *self, u32 *peer, u32 *caps, void *usr)
{
	caps[3] = 1;	/* FRAME_BASE */
	return 0;
}

static int no_bind(void *mdev, u32 *self, u32 *peer, u32 *attr, void *usr)
{
	return 0;
}

/* self: {module, dev, chn, pass, port} */
static int bind_out(void *mdev, u32 *self, u32 *peer, u32 *attr, void *usr)
{
	struct chn *c;
	u32 port = self[4];

	if (self[2] >= CHNS)
		return E_CHNID;
	if (port > 1)
		return E_PARAM;
	mutex_lock(&lock);
	c = chns[self[2]];
	if (c) {
		c->bound[port] = true;
		if (port == 1 && !c->binds[1])
			mi_sys_EnableOutputPort(d.sys, c->id, 0, 1);
		c->binds[port]++;
	}
	mutex_unlock(&lock);
	return c ? 0 : E_UNEXIST;
}

static int unbind_out(void *mdev, u32 *self, u32 *peer, u32 *attr, void *usr)
{
	struct chn *c;
	u32 port = self[4];

	if (self[2] >= CHNS)
		return E_CHNID;
	if (port > 1)
		return E_PARAM;
	mutex_lock(&lock);
	c = chns[self[2]];
	if (c && c->binds[port]) {
		if (!--c->binds[port]) {
			c->bound[port] = false;
			if (port == 1 && c->started)
				mi_sys_DisableOutputPort(d.sys, c->id, 0, 1);
		}
	}
	mutex_unlock(&lock);
	return c ? 0 : E_UNEXIST;
}

/* a consumer let a frame go: in mhal-buffer mode its DPB buffer is the VPU's again */
static int released(void *mdev, u32 *port, u8 *buf)
{
	struct chn *c;
	u32 *meta;

	if (port[2] >= CHNS)
		return E_CHNID;
	mutex_lock(&lock);
	c = chns[port[2]];
	if (!c)
		goto out;
	wake(c->id);
	if (!c->attr.own_buffers || c->attr.codec == 2 || !buf || BUF_TYPE(buf) != TYPE_META)
		goto out;
	if (port[0] != MOD_VDEC || port[1] || port[4])
		goto out;
	meta = BUF_META(buf);
	if (!meta || meta[0x10] != c->gen || (s32)meta[0xf] < 0)
		goto out;
	c->held_n--;
	MHAL_VDEC_ClearDispFlag(c->inst, meta[0xf]);
	c->let_go = meta;
out:
	mutex_unlock(&lock);
	return 0;
}

/* SRAM for the VPU's line buffers: the size mhal asks for, on every task */
static int sram(void *mdev, u32 dev, u8 *need, u32 *size, u8 *keep)
{
	if (!d.inited || !d.sram_max)
		return E_NOT_CONFIG;
	*need = 1;
	*size = d.sram_max;
	*keep = 0;
	return 0;
}

static int sram_preempt(void)
{
	return 0;
}

static int reorder(void *usr)
{
	return 1;
}

static int own_thread(void *mdev, void *pass, void *usr)
{
	return 0;
}

/* ---- the dump commands (spec §2.16, §2.17): `echo "<command> <args>" > /proc/mi_modules/mi_vdec/mi_vdec0` ---- */

static const char *codec_name(struct chn *c)
{
	return c->attr.codec == 0 ? "h264" : c->attr.codec == 1 ? "h265" : "jpeg";
}

/* `len` bytes at `p` added to the end of the file `path`; non-zero when that fails */
static int file_add(const char *path, const void *p, u32 len)
{
	struct file *f = filp_open(path, O_WRONLY | O_CREAT | O_APPEND | O_SYNC, 0644);
	ssize_t n;

	if (IS_ERR(f))
		return 1;
	n = kernel_write(f, p, len, &(loff_t){ 0 });
	filp_close(f, NULL);
	return n != len;
}

/* `len` bytes at `p` written over the start of the file `path` */
static void file_put(const char *path, const void *p, u32 len)
{
	struct file *f;

	scoped_with_init_fs()
		f = filp_open(path, O_RDWR | O_CREAT, 0777);
	if (IS_ERR(f))
		return;
	kernel_write(f, p, len, &(loff_t){ 0 });
	filp_close(f, NULL);
}

/* the 128 x 64 tiles of a picture as linear rows of the same stride (spec §2.17) */
static void detile(u8 *dst, u8 *y, u8 *uv, u32 w, u32 h, u32 stride, u32 ly, u32 lc)
{
	u32 i, x, row, off;

	for (i = 0; i < ly + lc; i++) {
		bool luma = i < ly;
		u32 at = luma ? i : i - ly;

		x = at % stride;
		row = at / stride;
		if (x >= w || row >= (luma ? h : h / 2))
			continue;
		off = (x & ~0x7fu) * 64 + (row >> 6) * stride * 64 + ((row & 0x3e) >> 1) * 256 + ((x & 0x70) >> 4) * 32 +
		      (row & 1) * 16 + (x & 0xf);
		if (!luma && off >= lc)
			continue;
		dst[i] = luma ? y[off] : uv[off];
	}
}

/* under `lock`: a decoded picture into the channel's dumpfb files */
static void dump_frame(struct chn *c, struct vd_done *r, u8 *buf)
{
	u32 *meta = c->attr.own_buffers ? BUF_META(buf) : NULL;
	u32 ly, lc, size, stride, h64;
	u64 y;
	u8 *va, *lin = NULL;
	char name[0x140];

	if (!c->dump_fb || c->fb_n > c->fb_count - 1) {
		c->fb_n = 0;
		c->dump_fb = c->fb_all = c->fb_detile = false;
		return;
	}
	if (c->attr.codec > 1 || !r->y || !r->c)
		return;
	if (meta) {
		y = *(u64 *)(meta + 6);
		stride = meta[10];
		ly = meta[12];
		lc = meta[13];
		if (c->tiled) {
			h64 = ALIGN(((u16 *)meta)[0x1d], 64);
			ly = meta[10] * h64;
			lc = meta[11] * (((h64 / 2 + 63) >> 6) * 64);
		}
		size = ly + lc;
	} else {
		y = BUF_PA(buf, 0);
		stride = BUF_STRIDE(buf, 0);
		size = BUF_SIZE(buf);
		ly = BUF_PA(buf, 1) - y;
		lc = c->tiled ? y + size - BUF_PA(buf, 1) : ly / 2;
	}
	va = mi_sys_Vmap(y, ALIGN(size, PAGE_SIZE), 0);
	if (!va)
		return;
	if (c->fb_all) {
		snprintf(name, sizeof(name), "%s/dump_chn%02d_%d_%d_%d_%d_luma.yuv", c->dump_path, c->id, r->disp_w,
			 r->disp_h, stride, c->fb_n);
		file_put(name, va, ly);
		snprintf(name, sizeof(name), "%s/dump_chn%02d_%d_%d_%d_%d_chroma.yuv", c->dump_path, c->id, r->disp_w,
			 r->disp_h, stride, c->fb_n);
		file_put(name, va + ly, lc);
	}
	if (meta)
		snprintf(name, sizeof(name), "%s/dump_chn%02d_%s_%d_%d_%d_%d.yuv", c->dump_path, c->id, codec_name(c),
			 r->disp_w, r->disp_h, stride, c->fb_n);
	else
		snprintf(name, sizeof(name), "%s/dump_chn%02d_%s_src_%d_%d_dst_%d_%d_%d_%d.yuv", c->dump_path, c->id,
			 codec_name(c), r->dec_w, r->dec_h, r->disp_w, r->disp_h, stride, c->fb_n);
	if (c->fb_detile) {
		lin = vmalloc(size);
		if (lin) {
			detile(lin, va, va + ly, r->disp_w, r->disp_h, stride, ly, lc);
			file_put(name, lin, size);
			vfree(lin);
		}
	} else {
		file_put(name, va, size);
	}
	mi_sys_UnVmap(va);
	c->fb_n++;
}

/* the channel argv[1] names, or NULL */
static struct chn *cmd_chn(char **argv, u32 *id)
{
	if (kstrtouint(argv[1], 0, id) || *id >= CHNS)
		return NULL;
	return chns[*id];
}

static bool word_off(const char *s)
{
	return !strncasecmp(s, "off", 3);
}

/* dumpbs <chn> <path|off>: every piece SendStream puts into the channel's ring, added to one file */
static int cmd_dumpbs(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct chn *c;
	u32 id;

	mutex_lock(&lock);
	c = cmd_chn(argv, &id);
	if (id >= CHNS) {
		mutex_unlock(&lock);
		return E_FAILED;
	}
	if (c) {
		c->dump_in = !word_off(argv[2]);
		if (c->dump_in)
			strscpy(c->dump_path, argv[2], sizeof(c->dump_path));
	}
	mutex_unlock(&lock);
	return 0;
}

/* dumpbsb <chn> <path>: the channel's whole ES ring, as it is, into one file now */
static int cmd_dumpbsb(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	char name[0x140];
	struct chn *c;
	u32 id;

	mutex_lock(&lock);
	c = cmd_chn(argv, &id);
	if (id >= CHNS) {
		mutex_unlock(&lock);
		return E_FAILED;
	}
	if (c && c->started) {
		snprintf(name, sizeof(name), "%s/chn_%d_dump_vdec_bitstream_buf.%s", argv[2], id, codec_name(c));
		file_put(name, c->ring_va, c->ring_len);
	}
	mutex_unlock(&lock);
	return 0;
}

/* dumpfb <chn> <path|off> <frames> <all> <detile>: decoded pictures into files, `frames` of them (0: until off) */
static int cmd_dumpfb(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct chn *c;
	u32 id, n = 3, all = 0, de = 0;

	mutex_lock(&lock);
	c = cmd_chn(argv, &id);
	if (id >= CHNS) {
		mutex_unlock(&lock);
		return E_FAILED;
	}
	if (c) {
		if (word_off(argv[2])) {
			c->dump_fb = false;
		} else {
			c->dump_fb = true;
			strscpy(c->dump_path, argv[2], sizeof(c->dump_path));
			if (*argv[3] && kstrtouint(argv[3], 0, &n))
				n = 0;
			c->fb_count = n;
		}
		if (kstrtouint(argv[4], 0, &all))
			all = 0;
		if (kstrtouint(argv[5], 0, &de))
			de = 0;
		c->fb_all = all & 0xff;
		c->fb_detile = de & 0xff;
	}
	mutex_unlock(&lock);
	return 0;
}

/* dropoutbuf <on|off>: decoded pictures are thrown away, not delivered */
static int cmd_dropoutbuf(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	if (argc < 2)
		return E_FAILED;
	mutex_lock(&lock);
	d.drop_out = !word_off(argv[1]);
	mutex_unlock(&lock);
	return 0;
}

/* force_reset <chn> <on|off> <frames>: a VPU reset every `frames` decoded pictures of the channel */
static int cmd_force_reset(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct chn *c;
	u32 id, n = 0;

	mutex_lock(&lock);
	c = cmd_chn(argv, &id);
	if (id >= CHNS) {
		mutex_unlock(&lock);
		return E_FAILED;
	}
	if (c) {
		c->force_reset = !word_off(argv[2]) && strcmp(argv[2], "0");
		if (argc > 3 && !kstrtouint(argv[3], 0, &n))
			c->force_every = n;
	}
	mutex_unlock(&lock);
	return 0;
}

/* ---- /proc/mi_modules/mi_vdec/mi_vdec0, read (after mi_sys's part; spec §2.18) ---- */
static int dump_dev(struct dbg h, u32 dev, void *usr)
{
	h.print(h, "\n==================================Private Vdec%u Info====================================\n", dev);
	h.print(h, "------------------------------------DEV Info--------------------------------------------\n");
	h.print(h, "%5s%16s%11s%11s\n", "DevID", "UUID", "MaxChnNum", "TotEnqCnt");
	h.print(h, "%5d%16llx%11d%11d\n", dev, 0ULL, CHNS, atomic_read(&d.vpu_tasks));
	return 0;
}

static const char *y_n(bool b)
{
	return b ? "Y" : "N";
}

static int dump_chn(struct dbg h, u32 dev, void *usr)
{
	static const char *const codecs[] = { "H264", "H265", "JPEG" };
	static const char *const dpbs[] = { "NORMAL", "INPLACE1", "INPLACE2" };
	char codec[12], mode[12];
	struct chn *c;
	int i;

	mutex_lock(&lock);
	h.print(h, "\n------------------------------------CHN ATTR Info---------------------------------------\n");
	h.print(h, "%5s  %9s  %5s  %6s  %8s  %9s  %10s  %9s\n", "ChnID", "CodecType", "Width", "Height", "BufSize",
		"VideoMode", "DpbBufMode", "RefFrmNum");
	for (i = 0; i < CHNS; i++) {
		if (!(c = chns[i]))
			continue;
		if (c->attr.codec < 3)
			strscpy(codec, codecs[c->attr.codec], sizeof(codec));
		else
			snprintf(codec, sizeof(codec), "%d", c->attr.codec);
		if (c->attr.video_mode < 2)
			strscpy(mode, c->attr.video_mode ? "FRAME" : "STREAM", sizeof(mode));
		else
			snprintf(mode, sizeof(mode), "%d", c->attr.video_mode);
		snprintf(codec + 6, 6, "%d", c->attr.refs);
		h.print(h, "%5u  %9s  %5u  %6u  %8u  %9s  %10s  %9s\n", i, codec, c->attr.w, c->attr.h, c->attr.ring, mode,
			c->attr.dpb < 3 ? dpbs[c->attr.dpb] : "INVALID", c->attr.codec == 2 ? "NA" : codec + 6);
	}
	h.print(h, "\n------------------------------------CHN PARAM Info--------------------------------------\n");
	h.print(h, "%5s  %10s  %13s  %11s  %18s\n", "ChnID", "bCusPolicy", "ErrMBDropThrd", "DisplayMode",
		"bDisableLowLatency");
	for (i = 0; i < CHNS; i++) {
		if (!(c = chns[i]))
			continue;
		if (c->attr.own_policy < 2)
			strscpy(codec, y_n(c->attr.own_policy), sizeof(codec));
		else
			snprintf(codec, sizeof(codec), "%d", c->attr.own_policy);
		if (c->display_mode < 2)
			strscpy(mode, c->display_mode ? "PLAYBACK" : "PREVIEW", sizeof(mode));
		else
			snprintf(mode, sizeof(mode), "%d", c->display_mode);
		h.print(h, "%5u  %10s  %13d  %11s  %18d\n", i, codec, c->attr.err_mbs, mode, c->attr.own_buffers);
	}
	h.print(h, "\n------------------------------------Crop & Scale Info-----------------------------------\n");
	h.print(h, "%5s  %5s  %5s  %5s  %5s  %5s  %6s  %6s  %6s\n", "ChnID", "bCrop", "CropX", "CropY", "CropW", "CropH",
		"bScale", "ScaleW", "ScaleH");
	for (i = 0; i < CHNS; i++)
		if ((c = chns[i]))
			h.print(h, "%5u  %5s  %5u  %5u  %5u  %5u  %6s  %6d  %6d\n", i, y_n(c->crop.on), c->crop.x, c->crop.y,
				c->crop.w, c->crop.h, y_n(c->scale.on), c->scale.w, c->scale.h);
	h.print(h, "\n------------------------------------Decode Frame Info-----------------------------------\n");
	h.print(h, "%5s  %4s  %4s  %5s  %5s  %12s  %12s\n", "ChnID", "DecW", "DecH", "DispW", "DispH", "RefRecFrmCnt",
		"LinearFrmCnt");
	for (i = 0; i < CHNS; i++)
		if ((c = chns[i]))
			h.print(h, "%5u  %4d  %4d  %5d  %5d  %12u  %12u\n", i, c->v_dec_w, c->v_dec_h, c->v_disp_w,
				c->v_disp_h, c->seq.min_fbs, c->seq.fbs);
	h.print(h, "\n------------------------------------Output Frame Info-----------------------------------\n");
	h.print(h, "%5s  %9s  %10s  %5s  %6s  %6s  %8s\n", "ChnID", "bTileMode", "TileFormat", "Width", "Height", "Stride",
		"PixelFmt");
	/* differs: the vendor's tile columns come from the last channel slot, the same on every row */
	for (i = 0; i < CHNS; i++) {
		u32 f;

		if (!(c = chns[i]))
			continue;
		f = c->tile_fmt;
		h.print(h, "%5u  %9s  %10s  %5d  %6d  %6d  %8s\n", i, y_n(c->tiled), !c->tiled ? "NA" : f == 4 ? "32x32" :
			f == 5 ? "128x32" : f == 6 ? "128x64" : "Invalid", c->v_w, c->v_h, c->v_stride, "YUV420SP");
	}
	h.print(h, "\n------------------------------------CHN STATE-------------------------------------------\n");
	h.print(h, "%5s  %6s  %8s  %10s  %12s  %13s  %10s  %11s  %5s\n", "ChnID", "bStart", "DecState", "SendCnt",
		"SendStrmSize", "LeftStrmBytes", "LeftCnt", "DecFrmCnt", "fps");
	for (i = 0; i < CHNS; i++)
		if ((c = chns[i]))
			h.print(h, "%5u  %6s  %8d  %10u  %12llu  %13u  %10u  %11u  %5d\n", i, y_n(c->started), c->state,
				c->sends, c->sent, c->left, c->left_recs, c->v_frames, c->v_fps);
	h.print(h, "\n%5s%11s%11s%11s%11s%11s%11s%11s%11s\n", "ChnID", "Start", "Get", "GetOK", "Done", "Drop",
		"DropNoVCL", "Run", "SeqChange");
	for (i = 0; i < CHNS; i++)
		if ((c = chns[i]) && c->started)
			h.print(h, "%5d%11d%11d%11d%11d%11d%11d%11d%11d\n", i, c->n_start, c->n_get, c->n_got, c->n_done,
				c->n_drop, c->n_novcl, c->n_run, c->n_seqchg);
	h.print(h, "\n%5s%11s%11s%11s%11s%11s%11s%13s%11s%11s%11s\n", "ChnID", "Issue", "Complete", "InitSeq",
		"VlcInsuff", "FrmDone", "ChkInitSeq", "ChkVlcInsuff", "ChkFrmDone", "RcvRstCB", "ChkRstCB");
	for (i = 0; i < CHNS; i++)
		if ((c = chns[i]) && c->started)
			h.print(h, "%5d%11d%11d%11d%11d%11d%11d%13d%11d%11d%11d\n", i, c->n_issue, c->n_complete,
				c->n_isr_seq, c->n_isr_vlc, c->n_isr_done, c->n_chk_seq, c->n_chk_vlc, c->n_chk_done,
				c->n_rst_cb, c->n_chk_rst);
	h.print(h, "\n------------------------------------ISR STATE-------------------------------------------\n");
	h.print(h, "%12s  %10s  %10s  %10s  %10s  %10s  %10s\n", "IsrCnt", "InitSeq", "VlcInsuff", "FrmDone", "UnderRun",
		"HwTimeout", "Other");
	h.print(h, "%12u  %10u  %10u  %10u  %10u  %10u  %10u\n", d.isr[0], d.isr[1], d.isr[2], d.isr[3], d.isr[4],
		d.isr[5], d.isr[6]);
	mutex_unlock(&lock);
	return 0;
}

static int dump_none(struct dbg h, u32 dev, void *usr)
{
	return 0;
}

static int dump_help(struct dbg h, u32 dev, void *usr)
{
	h.print(h, "dumpbs [chn] [path]: each stream piece the channel is sent added to a file in [path]; off stops\n");
	h.print(h, "dumpfb [chn] [path] [frmcnt] [bDumpAll] [bDetile]: decoded pictures into files in [path]\n");
	h.print(h, "dumpbsb [chn] [path]: the channel's whole stream buffer into a file in [path]\n");
	h.print(h, "dropoutbuf [on/off]: decoded pictures thrown away\n");
	h.print(h, "force_reset [chn] [on/off] [frmintvl]: a VPU reset every [frmintvl] decoded pictures\n");
	return 0;
}

static struct dumps dumps = { dump_dev, dump_chn, dump_none, dump_none, dump_help };

/* ---- the device (spec §2.5) ---- */

static struct dev_info info;

static int sys_register(void)
{
	memset(&info, 0, sizeof(info));
	info.mod = MOD_VDEC;
	info.out_ports = 2;
	info.chns = CHNS;
	info.passes = 1;
	info.wake_per_chn = 1;
	info.sram = sram;
	info.sram_preempt = sram_preempt;
	info.pass[0] = (struct pass){
		.out_enqueue = out_enqueue, .out_barrier = out_barrier, .out_check = out_check,
		.out_dequeue = out_dequeue, .out_poll = out_poll, .own_thread = own_thread, .in_caps = in_caps,
		.out_caps = out_caps, .bind_in = no_bind, .unbind_in = no_bind, .bind_out = bind_out,
		.unbind_out = unbind_out, .released = released, .reorder = reorder, .tasks = VPU_TASKS,
		.timeout_ms = 10000,
	};
	d.sys = mi_sys_RegisterDev(&info, &info, &dumps, dir);
	if (!d.sys)
		return E_NOT_CONFIG;
	mi_sys_RegistCommand("dumpbs", 3, cmd_dumpbs, d.sys);
	mi_sys_RegistCommand("dumpfb", 6, cmd_dumpfb, d.sys);
	mi_sys_RegistCommand("dumpbsb", 3, cmd_dumpbsb, d.sys);
	mi_sys_RegistCommand("dropoutbuf", 1, cmd_dropoutbuf, d.sys);
	mi_sys_RegistCommand("force_reset", 3, cmd_force_reset, d.sys);
	return 0;
}

static int dev_deinit(void);

static int dev_init(void)
{
	struct vd_word w;
	u32 scl = 0x20;
	int r;

	if (d.inited)
		return E_INITED;
	memset(&d, 0, sizeof(d));
	d.last_done = jiffies;
	if (sys_register())
		return E_NOT_CONFIG;
	d.inited = true;
	if (MHAL_VDEC_SetDevConfig(NULL, DEV_MEMORY, &memory) || MHAL_VDEC_CreateDevice(0, &d.hdev)) {
		dev_deinit();
		return E_FAILED;
	}
	w = (struct vd_word){ { 0xc, 1 }, 0 };
	if (MHAL_VDEC_GetDevConfig(d.hdev, DEV_SRAM, &w)) {
		dev_deinit();
		return E_FAILED;
	}
	d.sram_max = w.v;
	w = (struct vd_word){ { 0xc, 1 }, (u32)vpu_event };
	r = MHAL_VDEC_SetDevConfig(d.hdev, DEV_IRQ, &w);
	w = (struct vd_word){ { 0xc, 1 }, (u32)reset_cb };
	if (r || MHAL_VDEC_SetDevConfig(d.hdev, DEV_RESET_CB, &w)) {
		dev_deinit();
		return E_FAILED;
	}
	mi_scl_Init();
	if (mi_scl_CreateDevice(3, &scl) || mi_sys_RegisterHwTimer(d.sys, timer_tick, NULL, 33, &d.timer) ||
	    mi_sys_EnableTimer(d.sys, d.timer)) {
		dev_deinit();
		return E_FAILED;
	}
	d.timer_on = true;
	return 0;
}

static int chn_stop(struct chn *c);
static int chn_destroy(struct chn *c);

static int dev_deinit(void)
{
	int i, r = 0;

	if (!d.inited)
		return E_NOT_INIT;
	if (d.timer_on) {
		mi_sys_DisableTimer(d.sys, d.timer);
		mi_sys_UnRegisterHwTimer(d.sys, d.timer);
		d.timer_on = false;
	}
	mi_scl_DestroyDevice(3);
	if (mi_scl_DeInit())
		return E_FAILED;
	for (i = 0; i < CHNS; i++)
		if (chns[i] && chns[i]->started)
			chn_stop(chns[i]);
	for (i = 0; i < CHNS; i++)
		if (chns[i])
			chn_destroy(chns[i]);
	if (d.hdev && MHAL_VDEC_DestroyDevice(d.hdev))
		r = E_NOT_CONFIG;
	d.hdev = NULL;
	if (d.sys && mi_sys_UnRegisterDev(d.sys))
		r = E_NOT_CONFIG;
	d.sys = NULL;
	d.layout = 0;
	d.inited = false;
	return r;
}

/* ---- the channel calls, under `api` ---- */

static int chn_create(u32 id, struct u_attr *a)
{
	u32 conf[8] = { max(a->ring, (u32)RING_MIN), 0x1000, 1, 0, 0, 0, 1, 0 };
	struct chn *c;
	struct rec all;
	char name[24];
	int r;

	if (!d.inited) {
		r = dev_init();
		if (r)
			return r;
	}
	if (a->codec > 1)
		return E_PARAM;
	if (a->w - 176 > 3920 || a->h - 128 > 3968 || (a->w | a->h) & 1 || a->dpb > 2 ||
	    (a->dpb == 0 && a->refs - 1 > 15))
		return E_PARAM;
	if (a->own_policy && a->err_mbs > 100)
		return E_PARAM;
	if (chns[id])
		return E_EXIST;
	c = kzalloc(sizeof(*c), GFP_KERNEL);
	if (!c)
		return E_NOMEM;
	c->id = id;
	c->attr = *a;
	if (!a->own_policy)
		c->attr.err_mbs = 30;
	snprintf(name, sizeof(name), "vdec-esBuf%u", id);
	memset(&all, 0, sizeof(all));
	if (mi_sys_RingPool_Create(d.sys, id, 0, name, conf, &c->ring) ||
	    mi_sys_RingPool_GetRingPoolTotalSpace(c->ring, &all)) {
		if (c->ring)
			mi_sys_RingPool_Destroy(d.sys, id, c->ring);
		kfree(c);
		return E_NOMEM;
	}
	c->ring_pa = all.pa;
	c->ring_va = all.va;
	c->ring_len = all.len;
	if (MHAL_VDEC_CreateInstance(d.hdev, a->codec, &c->inst)) {
		mi_sys_RingPool_Destroy(d.sys, id, c->ring);
		kfree(c);
		return E_FAILED;
	}
	c->state = S_CREATED;
	c->v_since = jiffies;
	mutex_lock(&lock);
	spin_lock_irq(&irq);
	chns[id] = c;
	spin_unlock_irq(&irq);
	mutex_unlock(&lock);
	return 0;
}

static int chn_destroy(struct chn *c)
{
	if (c->started)
		return E_NOT_STOPPED;
	mutex_lock(&lock);
	if (c->inst)
		MHAL_VDEC_DestroyInstance(c->inst);
	spin_lock_irq(&irq);
	chns[c->id] = NULL;
	spin_unlock_irq(&irq);
	mutex_unlock(&lock);
	mi_sys_VFlushInvCache(c->ring_va, c->ring_len);
	mi_sys_RingPool_Destroy(d.sys, c->id, c->ring);
	kfree(c);
	return 0;
}

static bool reset_quiet(void)
{
	return !d.reset_req && !d.reset_pend && !d.reset_run;
}

static int chn_start(struct chn *c)
{
	int r;

	if (!reset_quiet())
		wait_event_timeout(reset_q, reset_quiet(), VPU_WAIT);
	mutex_lock(&lock);
	if (c->started) {
		mutex_unlock(&lock);
		return E_NOT_STOPPED;
	}
	r = stream_on(c);
	if (r) {
		mutex_unlock(&lock);
		return r;
	}
	if (d.sys) {
		mi_sys_EnableOutputPort(d.sys, c->id, 0, 0);
		mi_sys_EnableChannel(d.sys, c->id);
		c->port_on = true;
	}
	c->started = true;
	atomic_inc(&d.started);
	if (c->attr.own_buffers) {
		c->held_n = 0;
		c->gen = 1;
	}
	c->tiled = true;
	c->out_pending = false;
	c->tile_fmt = 6;
	c->wait_idr = c->wait_ref = false;
	c->layout = 0;
	c->n_start = c->n_get = c->n_got = c->n_done = c->n_drop = c->n_novcl = c->n_run = c->n_seqchg = 0;
	c->n_issue = c->n_complete = c->n_isr_seq = c->n_isr_vlc = c->n_isr_done = 0;
	c->n_chk_seq = c->n_chk_vlc = c->n_chk_done = c->n_rst_cb = c->n_chk_rst = 0;
	c->v_dec_w = c->v_dec_h = c->v_disp_w = c->v_disp_h = c->v_w = c->v_h = c->v_stride = c->v_frames = 0;
	c->v_fps = c->v_in_window = 0;
	c->v_since = jiffies;
	memset(&c->resume, 0, sizeof(c->resume));
	c->sent = 0;
	c->left = c->left_recs = c->sends = c->decoded = c->dropped = 0;
	c->play = PLAY;
	c->paused = false;
	c->scale_retry = false;
	c->err = 9;
	c->refreshes = c->steps = 0;
	memset(&c->dec, 0, sizeof(c->dec));
	c->dec.h = (struct vd_head){ sizeof(c->dec), 2 };
	c->pts = 0;
	mutex_unlock(&lock);
	return 0;
}

/* until no picture of the channel is in flight, `lock` let go between looks */
static void wait_idle(struct chn *c)
{
	while (c->in_flight) {
		mutex_unlock(&lock);
		msleep(1);
		mutex_lock(&lock);
	}
}

static int chn_stop(struct chn *c)
{
	int r;

	mutex_lock(&lock);
	if (!c->started) {
		mutex_unlock(&lock);
		return E_NOT_STARTED;
	}
	mutex_unlock(&lock);
	mi_sys_DisableChannel(d.sys, c->id);
	mi_sys_DisableOutputPort(d.sys, c->id, 0, 0);
	mutex_lock(&lock);
	c->port_on = false;
	wait_idle(c);
	if (!reset_quiet()) {
		mutex_unlock(&lock);
		wait_event_timeout(reset_q, reset_quiet(), VPU_WAIT);
		mutex_lock(&lock);
	}
	r = stream_off(c);
	if (r == E_BUSY) {
		mutex_unlock(&lock);
		return r;
	}
	drop_es(c);
	c->started = false;
	c->state = S_STOPPED;
	c->sent = 0;
	c->left = c->left_recs = c->sends = c->decoded = c->dropped = 0;
	memset(c->errs, 0, sizeof(c->errs));
	c->play = PLAY;
	c->paused = false;
	c->tiled = true;
	c->layout = 0;
	c->err = 9;
	atomic_dec(&d.started);
	if (c->attr.own_buffers) {
		c->held_n = 0;
		c->gen = 0;
	}
	mutex_unlock(&lock);
	return 0;
}

static int chn_stat(struct chn *c, u32 *o)
{
	u8 info[0xbc];

	mutex_lock(&lock);
	o[0] = c->attr.codec;
	*(u8 *)(o + 6) = c->started;
	if (!c->started) {
		o[1] = o[2] = o[3] = o[4] = o[5] = 0;
		o[7] = 9;
	} else {
		o[1] = c->left;
		o[2] = c->left_recs;
		o[4] = c->sends;
		o[5] = c->decoded;
		o[7] = c->err;
		memset(info, 0, sizeof(info));
		o[3] = mi_sys_GetChnBufInfo(d.sys, c->id, 0, info) ? 0 :
		       (u32)*(u16 *)(info + 0xac) - *(u16 *)(info + 0x6c);
	}
	mutex_unlock(&lock);
	return 0;
}

/* SendStream (spec §2.7): one closed ring record, under `api`, let go while the ring has no room (wait_sending) */
static int send(struct chn *c, u32 *s, s32 ms)
{
	struct rec r;
	u32 len = s[1];
	int ret;

	mutex_lock(&lock);
	if (!c->started) {
		c->sends_unstarted++;
		mutex_unlock(&lock);
		return E_NOT_STARTED;
	}
	if (!c->ring) {
		c->sends_unstarted++;
		mutex_unlock(&lock);
		return E_NOT_CONFIG;
	}
	if (len > c->ring_len) {
		mutex_unlock(&lock);
		return E_PARAM;
	}
	mi_sys_RingPool_SetRecordMinAllocSize(c->ring, len);
	mutex_unlock(&lock);
	memset(&r, 0, sizeof(r));
	set_bit(c->id, &sending);
	mutex_unlock(&api);
	ret = mi_sys_RingPool_EnsureTailSpaceTimeout(c->ring, ms, &r, NULL, 1);
	mutex_lock(&api);
	clear_bit(c->id, &sending);
	wake_up_all(&sending_q);
	mutex_lock(&lock);
	if (ret || r.len < len) {
		ret = E_BUF_FULL;
		goto out;
	}
	if (copy_from_user(r.va, (void __user *)(uintptr_t)s[0], len)) {
		ret = E_FAILED;
		goto out;
	}
	mi_sys_VFlushInvCache(r.va, len);
	r.len = len;
	r.pts = *(u64 *)(s + 2);
	if (mi_sys_RingPool_AppendTailContentTailRecord(c->ring, c->id, 0, 1, &r)) {
		ret = E_NOMEM;
		goto out;
	}
	c->left += len;
	c->sends++;
	c->sent += len;
	c->left_recs++;
	if (c->dump_in) {
		char name[0x140];

		snprintf(name, sizeof(name), "%s/chn_%d_%s_dump_vdec.es", c->dump_path, c->id, codec_name(c));
		if (file_add(name, r.va, len))
			c->dump_in = false;
	}
	ret = 0;
out:
	if (!atomic_read(&d.vpu_tasks))
		wake(c->id);
	mutex_unlock(&lock);
	return ret;
}

/* FlushChn (spec §2.6 ioctl 8): the ring and the VPU's stream emptied; the channel stays started */
static int chn_flush(struct chn *c)
{
	struct vd_bs bs;
	u8 info[0xbc];
	unsigned long end;
	int i, n;

	mutex_lock(&lock);
	if (!c->started) {
		mutex_unlock(&lock);
		return E_STOPPED;
	}
	if (c->seq_change) {
		mutex_unlock(&lock);
		return E_BUSY;
	}
	c->port_on = false;
	/* until nothing is in flight and no picture waits in the port's queue. differs: the vendor's waits however long,
	 * so a picture its caller never takes keeps the call in the kernel; ours gives up after FLUSH_WAIT with the
	 * channel as it was, its pictures kept, and answers BUSY: the caller takes them and flushes again */
	for (end = jiffies + FLUSH_WAIT;;) {
		memset(info, 0, sizeof(info));
		mi_sys_GetChnBufInfo(d.sys, c->id, 0, info);
		if (!c->in_flight && c->seq_queued <= 0 && *(u16 *)(info + 0xac) == *(u16 *)(info + 0x6c))
			break;
		if (time_after(jiffies, end)) {
			c->port_on = true;
			wake(c->id);
			mutex_unlock(&lock);
			return E_BUSY;
		}
		mutex_unlock(&lock);
		msleep(1);
		mutex_lock(&lock);
	}
	if (c->attr.own_buffers) {
		mutex_unlock(&lock);
		mi_sys_DisableOutputPort(d.sys, c->id, 0, 0);
		for (n = 0; n < 20 && READ_ONCE(c->held_n) > 0; n++)
			msleep(1);
		mi_sys_EnableOutputPort(d.sys, c->id, 0, 0);
		mutex_lock(&lock);
	}
	for (i = 0; i < c->seq.fbs; i++)
		MHAL_VDEC_ClearDispFlag(c->inst, i);
	memset(&bs, 0, sizeof(bs));
	bs.h = (struct vd_head){ sizeof(bs), 1 };
	bs.pa = c->ring_pa;
	bs.size = c->ring_len;
	if (MHAL_VDEC_FlushBSBuffer(c->inst, &bs)) {
		c->port_on = true;
		mutex_unlock(&lock);
		return E_FAILED;
	}
	drop_es(c);
	MHAL_VDEC_SetBSRdPtr(c->inst, (u32)c->ring_pa, 1);
	c->es_rd = c->es_wr = (u32)c->ring_pa;
	c->pts = 0;
	c->dec.option = 0;
	memset(c->held, 0, sizeof(c->held));
	c->port_on = true;
	mutex_unlock(&lock);
	return 0;
}

/* ResetChn (spec §2.6 ioctl 9): the stream off and on again, its records kept */
static int chn_reset(struct chn *c)
{
	bool port1;
	int r;

	mutex_lock(&lock);
	if (!c->started) {
		mutex_unlock(&lock);
		return 0;
	}
	port1 = c->bound[1];
	mutex_unlock(&lock);
	mi_sys_DisableChannel(d.sys, c->id);
	mi_sys_DisableOutputPort(d.sys, c->id, 0, 0);
	if (port1)
		mi_sys_DisableOutputPort(d.sys, c->id, 0, 1);
	mutex_lock(&lock);
	wait_idle(c);
	stream_off(c);
	r = stream_on(c);
	if (r) {
		c->started = false;
		mutex_unlock(&lock);
		return r;
	}
	c->started = true;
	mutex_unlock(&lock);
	mi_sys_EnableOutputPort(d.sys, c->id, 0, 0);
	if (port1)
		mi_sys_EnableOutputPort(d.sys, c->id, 0, 1);
	mi_sys_EnableChannel(d.sys, c->id);
	mutex_lock(&lock);
	c->port_on = true;
	mutex_unlock(&lock);
	return 0;
}

/* Pause, Refresh, Resume, Step (spec §2.6 ioctls 0xd–0x10), under `lock` */
static int chn_pause(struct chn *c)
{
	if (!c->started)
		return E_STOPPED;
	if (c->play != REFRESH && c->play != STEP)
		c->play = PAUSED;
	c->paused = true;
	return 0;
}

/* a refresh or step may go: the ring holds a record and nothing is pending */
static int one_more(struct chn *c)
{
	if (!c->started)
		return E_STOPPED;
	if (!records(c))
		return E_BUF_EMPTY;
	if (c->refreshes > 0 || c->steps > 0)
		return E_BUSY;
	return 0;
}

static int chn_refresh(struct chn *c)
{
	int r;

	if (!c->started)
		return E_STOPPED;
	if (!c->paused)
		return E_NOT_PAUSED;
	r = one_more(c);
	if (r)
		return r;
	c->play = REFRESH;
	c->refreshes++;
	wake(c->id);
	return 0;
}

static int chn_resume(struct chn *c)
{
	u32 was = c->play;

	if (!c->started)
		return E_STOPPED;
	if (c->refreshes > 0 || c->steps > 0)
		return E_BUSY;
	c->dec.repeat = false;
	c->play = PLAY;
	c->paused = false;
	if (was == REFRESH)
		wake(c->id);
	return 0;
}

static int chn_step(struct chn *c)
{
	int r = one_more(c), n;

	if (r)
		return r;
	if (c->play == REFRESH) {
		c->play = STEP;
		c->paused = true;
		c->steps++;
		wake(c->id);
		for (n = 0; n < 50 && c->steps > 0; n++) {
			mutex_unlock(&lock);
			msleep(1);
			mutex_lock(&lock);
		}
		c->play = REFRESH;
		c->refreshes++;
	} else {
		c->play = STEP;
		c->steps++;
	}
	c->paused = true;
	wake(c->id);
	return 0;
}

/* ---- the device file: the MI ioctl wrapper (mi-user-abi.md §3.1) ---- */

struct wrap {
	u32 len, pad;
	u64 ptr;
};

/* the calls that take a created channel at k[0] and keep to `lock` */
static int chn_call(unsigned int nr, struct chn *c, u32 *k)
{
	switch (nr) {
	case 4:
		memcpy(k + 1, &c->attr, sizeof(c->attr));
		return 0;
	case 0xd: return chn_pause(c);
	case 0xe: return chn_refresh(c);
	case 0xf: return chn_resume(c);
	case 0x10: return chn_step(c);
	case 0x12:
		if (k[1] >= 2)
			return E_PARAM;
		c->display_mode = k[1];
		return 0;
	case 0x13:
		k[1] = c->display_mode;
		return 0;
	case 0x14:
		c->port_set.on = true;
		c->port_set.w = k[1] & 0xffff;
		c->port_set.h = k[1] >> 16;
		return 0;
	case 0x15:
		k[1] = c->port_set.w | (u32)c->port_set.h << 16;
		return 0;
	case 0x18: {
		u16 *p = (u16 *)(k + 1);

		c->crop_set.on = *(u8 *)p;
		c->crop_set.x = p[1];
		c->crop_set.y = p[2];
		c->crop_set.w = p[3];
		c->crop_set.h = p[4];
		return 0;
	}
	case 0x19: {
		u16 *p = (u16 *)(k + 1);

		*(u8 *)p = c->crop_set.on;
		p[1] = c->crop_set.x;
		p[2] = c->crop_set.y;
		p[3] = c->crop_set.w;
		p[4] = c->crop_set.h;
		return 0;
	}
	case 0x1a:
		c->attr.own_policy = *(u8 *)(k + 1);
		c->attr.err_mbs = *((u8 *)(k + 1) + 1);
		return 0;
	}
	return -EIO;
}

/* differs: a call on channel `id` (-1: on the whole device) waits, `api` let go, while a SendStream of that channel
 * (of any channel) waits for ring space. The vendor's holds its module mutex across that wait, so every call waits;
 * here other channels' calls go on, and the waiting channel and its ring stay as they are until the wait ends. */
static void wait_sending(int id)
{
	while (id < 0 ? READ_ONCE(sending) : test_bit(id, &sending)) {
		mutex_unlock(&api);
		wait_event(sending_q, id < 0 ? !READ_ONCE(sending) : !test_bit(id, &sending));
		mutex_lock(&api);
	}
}

static int dispatch(unsigned int nr, u32 *k, u32 len)
{
	u16 *p = (u16 *)(k + 1);
	struct chn *c;
	u32 id = k[0];
	int r;

	if (nr <= 1 || nr == 0x16)
		wait_sending(-1);
	switch (nr) {
	case 0: return dev_init();
	case 1: return dev_deinit();
	case 0x16:
		if (k[0] >= 3)
			return E_PARAM;
		if (!d.inited && dev_init())
			return E_FAILED;
		if (atomic_read(&d.started))
			return E_BUSY;
		d.layout = k[0];
		return 0;
	case 0x17:
		if (!d.inited)
			return E_NOT_INIT;
		k[0] = d.layout;
		return 0;
	}
	if (id >= CHNS)
		return E_CHNID;
	wait_sending(id);
	switch (nr) {
	case 2: return chn_create(id, (struct u_attr *)(k + 1));
	case 0xa:
	case 0xb:
	case 0x11:
		return E_SUPPORT;
	case 0x14:
		if (p[0] - 8 > 4088 || p[1] - 8 > 4088 || (p[0] | p[1]) & 1)
			return E_PARAM;
		break;
	case 0x18:
		if (*(u8 *)p && (p[1] > 4080 || p[2] > 4094 || p[3] - 16 > 4080 || p[4] - 2 > 4094 ||
				 (p[1] | p[3]) & 15 || (p[2] | p[4]) & 1))
			return E_PARAM;
		break;
	}
	c = chns[id];
	if (!c)
		return E_UNEXIST;
	switch (nr) {
	case 3: return chn_destroy(c);
	case 5: return chn_start(c);
	case 6: return chn_stop(c);
	case 7: return chn_stat(c, k + 1);
	case 8: return chn_flush(c);
	case 9: return chn_reset(c);
	case 0xc: return send(c, k + 2, (s32)k[8]);
	}
	mutex_lock(&lock);
	r = chn_call(nr, c, k);
	mutex_unlock(&lock);
	return r;
}

/* the largest payload: GetUserData's */
#define PAYLOAD_MAX	0x80c

static long vdec_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	unsigned int nr = _IOC_NR(cmd);
	struct wrap w;
	u32 *k;
	long ret;

	if (_IOC_TYPE(cmd) != 'i' || nr > 0x1a)
		return -EIO;
	if (!arg)
		return -EINVAL;
	if (copy_from_user(&w, (void __user *)arg, sizeof(w)))
		return -EFAULT;
	if (w.len > _IOC_SIZE(cmd) || !(_IOC_DIR(cmd) & (_IOC_READ | _IOC_WRITE)) || ((_IOC_DIR(cmd) & _IOC_WRITE) && !w.len))
		return -EINVAL;
	k = kzalloc(max_t(u32, ALIGN(w.len, 8), 0x40), GFP_KERNEL);
	if (!k)
		return -ENOMEM;
	if ((_IOC_DIR(cmd) & _IOC_WRITE) && copy_from_user(k, (void __user *)(uintptr_t)w.ptr, w.len)) {
		kfree(k);
		return -EFAULT;
	}
	mutex_lock(&api);
	ret = dispatch(nr, k, w.len);
	mutex_unlock(&api);
	if ((_IOC_DIR(cmd) & _IOC_READ) && copy_to_user((void __user *)(uintptr_t)w.ptr, k, w.len))
		ret = -EFAULT;
	kfree(k);
	return ret;
}

/* the device frame takes a file open for reading and writing only */
static int vdec_open(struct inode *i, struct file *f)
{
	if ((f->f_flags & O_ACCMODE) != O_RDWR)
		return -EACCES;
	mutex_lock(&api);
	users++;
	mutex_unlock(&api);
	return 0;
}

/* the last close takes the device down */
static int vdec_release(struct inode *i, struct file *f)
{
	mutex_lock(&api);
	wait_sending(-1);
	if (users > 0)
		users--;
	if (!users && d.inited)
		dev_deinit();
	mutex_unlock(&api);
	return 0;
}

static const struct file_operations vdec_fops = {
	.owner = THIS_MODULE,
	.open = vdec_open,
	.unlocked_ioctl = vdec_ioctl,
	.release = vdec_release,
};

static struct miscdevice vdec_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "mi_vdec",
	.fops = &vdec_fops,
	.mode = 0660,
};

static int __init microcam_vdec_init(void)
{
	int r;

	BUILD_BUG_ON(sizeof(struct vd_mem) != 0x24 || sizeof(struct vd_word) != 0xc);
	BUILD_BUG_ON(sizeof(struct vd_seq) != 0x68 || offsetof(struct vd_seq, rd) != 0x48 ||
		     offsetof(struct vd_seq, fbs) != 0x54 || offsetof(struct vd_seq, status) != 0x5c);
	BUILD_BUG_ON(sizeof(struct vd_dec) != 0xd0 || offsetof(struct vd_dec, y) != 0x40 ||
		     offsetof(struct vd_dec, c) != 0x58 || offsetof(struct vd_dec, scale_w) != 0x90 ||
		     offsetof(struct vd_dec, crop_x) != 0x9c || offsetof(struct vd_dec, sram) != 0xb0 ||
		     offsetof(struct vd_dec, sram_size) != 0xbc || offsetof(struct vd_dec, imi) != 0xc8);
	BUILD_BUG_ON(sizeof(struct vd_done) != 0xb0 || offsetof(struct vd_done, rd) != 0x40 ||
		     offsetof(struct vd_done, y) != 0x48 || offsetof(struct vd_done, c) != 0x60 ||
		     offsetof(struct vd_done, cr) != 0x78 || offsetof(struct vd_done, nal) != 0x90 ||
		     offsetof(struct vd_done, start) != 0xa0 || offsetof(struct vd_done, idx_disp) != 0xac);
	BUILD_BUG_ON(sizeof(struct vd_bs) != 0x28 || sizeof(struct vd_out) != 0x2c ||
		     sizeof(struct vd_stream_on) != 0x40 || offsetof(struct vd_stream_on, own_buffers) != 0x30);
	BUILD_BUG_ON(sizeof(struct held) != 0xb8 || sizeof(struct u_attr) != 0x24);
	BUILD_BUG_ON(sizeof(struct pass) != 0x98 || offsetof(struct pass, out_poll) != 0x2c ||
		     offsetof(struct pass, own_thread) != 0x30 || offsetof(struct pass, released) != 0x68 ||
		     offsetof(struct pass, reorder) != 0x7c || offsetof(struct pass, tasks) != 0x8c);
	BUILD_BUG_ON(sizeof(struct dev_info) != 0x298 || offsetof(struct dev_info, wake_per_chn) != 0x20);
	BUILD_BUG_ON(sizeof(struct rec) != 0x50 || offsetof(struct rec, pa) != 0x20 || offsetof(struct rec, len) != 0x2c);
	BUILD_BUG_ON(sizeof(struct scl_buf) != 0x68 || offsetof(struct scl_buf, pa) != 0x18 ||
		     offsetof(struct scl_buf, size) != 0x30);
	/* mi_sys puts the device's file in it */
	dir = proc_mkdir("mi_modules/mi_vdec", NULL);
	if (!dir)
		return -ENOENT;
	r = misc_register(&vdec_dev);
	if (r) {
		proc_remove(dir);
		return r;
	}
	return 0;
}

static void __exit microcam_vdec_exit(void)
{
	misc_deregister(&vdec_dev);
	mutex_lock(&api);
	if (d.inited)
		dev_deinit();
	mutex_unlock(&api);
	proc_remove(dir);
}

module_init(microcam_vdec_init);
module_exit(microcam_vdec_exit);
MODULE_LICENSE("Dual MIT/GPL");
MODULE_DESCRIPTION("microcam: H.264 / H.265 decoder (Wave5 VPU) driver in place of mi_vdec");
