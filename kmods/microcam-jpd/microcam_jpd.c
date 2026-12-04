// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_jpd: our JPEG decoder (NJPD) driver in place of the vendor mi_jpd.ko of the YIZHAN 4K camera (SigmaStar
 * SSC8836 / Mercury6). The vendor's module: docs/firmware/components/mi_jpd-mi_vdec.md §1 («spec»); the engine's side
 * in mhal: mhal-jpd.md.
 *
 * Interface: the vendor one. `/dev/mi_jpd` takes the same 16 ioctls in the same 16-byte wrapper with the same payloads,
 * checks and MI error codes (spec §1.5, §1.6), so libmi_jpd and any program written for it work unchanged. The decoder
 * is an mi_sys device (module 0x20, 16 channels, no input port, one output port bound FRAME_BASE or REALTIME) fed by a
 * ring of JPEGs per channel, as the vendor's (spec §1.3, §1.7, §1.8).
 *
 * It behaves as the vendor's module does, its faults included, and stands on the vendor's mhal and mi_sys alone, but
 * where noted «differs»: the engine's read window ends on a 16-byte boundary; a direct decode that times out resets the
 * engine, decodes into the caller's frame also after a REALTIME ring decode, and refuses an output smaller than the
 * picture, and copies no input that already lies on the block it names; a header the engine gives up late in its parse
 * is refused; GetStreamBuf's wait for ring space holds up the
 * calls of its own channel only; PutStreamBuf commits a reservation once and within its length; a ring pool handle is
 * checked against the channels.
 */
#include <linux/bitops.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/wait.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/proc_fs.h>
#include <linux/fcntl.h>
#include <linux/delay.h>
#include <linux/mm.h>
#include <linux/sched.h>
#include <microcam_linux.h>

MICROCAM_MEMZERO

/* ---- mhal JPD (mhal.ko; mhal-jpd.md §3) ---- */
struct jpd_in {			/* MHAL_JPD_InputBuf_t: the JPEG, a second segment when it wraps in a ring */
	void *va;
	u64 phy;
	u32 size;
	void *va2;
	u64 phy2;
	u32 size2;
};
struct jpd_frame {		/* MHAL_JPD_JpgFrame_t: one decode */
	u32 mode;
	struct jpd_in in;
	void *va[3];
	u64 phy[3];
	u32 stride[3];
	u32 rsv[4];
	u32 size;		/* of the output, which mhal maps for the decoder's tables */
	u32 p4;
	u32 kind;
};
struct jpd_mem {		/* MHAL_JPD_MMA_CB_t: where mhal takes its memory */
	int (*alloc)(u32 dev, const char *heap, const char *name, u32 size, u64 *phy);
	int (*free)(u32 dev, u64 phy);
	void *(*map)(u64 phy, u32 size, u8 cached);
	void (*unmap)(void *va);
	int (*flush)(void *va, u32 size);
};
enum { P_MAX = 0, P_MAX_PROGRESSIVE = 1, P_INPUT = 6, P_KIND = 8, P_LINES = 9, P_MEMORY = 0xb };	/* SetParam ids */
enum { G_PICTURE = 3 };										/* GetParam ids */
enum { K_FRAME = 0, K_IMI = 0xd, K_EMI = 0xe };							/* output kinds */
enum { S_DONE = 1, S_DECODING = 3 };								/* decode status */
int MHAL_JPD_Init(u32 unused);
int MHAL_JPD_CreateDevice(u32 dev, void **hdev);
int MHAL_JPD_DestroyDevice(void *hdev);
int MHAL_JPD_CreateInstance(void *hdev, void **inst);
int MHAL_JPD_DestroyInstance(void *inst);
int MHAL_JPD_SetParam(void *inst, u32 id, void *p);
int MHAL_JPD_GetParam(void *inst, u32 id, void *p);
int MHAL_JPD_ExtractJpgInfo(void *inst, struct jpd_in *in, u32 *wh);
int MHAL_JPD_StartDecodeOneFrame(void *inst, struct jpd_frame *f);
int MHAL_JPD_ResetDev(void *hdev, u32 unused);
int MHAL_JPD_RegisterIsrCallback(void *hdev, void (*fn)(void *hdev, u32 status));
int MHAL_JPD_UnRegisterIsrCallback(void *hdev);

/* ---- mi_sys (mi_sys-1-engine.md §2, §10; mi_sys-2-interfaces.md §6) ---- */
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
	void *graph[4];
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
	int (*released)(void *mdev, u32 *port, void *buf);
	void *more[8];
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
void *mi_sys_RegisterDev(struct dev_info *info, void *usr, struct dumps *dumps, struct proc_dir_entry *dir);
int mi_sys_UnRegisterDev(void *h);
int mi_sys_EnableChannel(void *h, u32 chn);
int mi_sys_DisableChannel(void *h, u32 chn);
int mi_sys_EnableOutputPort(void *h, u32 chn, u32 pass, u32 port);
int mi_sys_DisableOutputPort(void *h, u32 chn, u32 pass, u32 port);
int mi_sys_NotifyWakeupISREvent(void *h, u32 pass);
int mi_sys_GetChnBufInfo(void *h, u32 chn, u32 pass, void *info);
int mi_sys_MMA_Alloc(const char *heap, const char *owner, u32 size, u64 *phy);
int mi_sys_MMA_Free(u64 phy);
void *mi_sys_Vmap(u64 pa, u32 size, u8 cached);
void mi_sys_UnVmap(void *va);
int mi_sys_VFlushInvCache(void *va, u32 size);
u64 mi_sys_Miu2Cpu_BusAddr(u64 miu);
int mi_sys_RingPool_Create(void *h, u32 chn, u32 unused, const char *owner, u32 *conf, void **pool);
int mi_sys_RingPool_Destroy(void *h, u32 chn, void *pool);
int mi_sys_RingPool_SetRecordMinAllocSize(void *pool, u32 size);
int mi_sys_RingPool_EnsureTailSpaceTimeout(void *pool, s32 ms, struct rec *out, struct rec *hint, u8 reset_empty);
int mi_sys_RingPool_AppendTailContentTailRecord(void *pool, u32 chn, u8 isr, u8 close, struct rec *r);
int mi_sys_RingPool_GetHeadRecordTimeout(void *pool, u32 chn, struct rec *out, u8 mark, s32 ms);
int mi_sys_RingPool_ReleaseHeadRecord(void *pool, u32 chn, u8 isr);
int mi_sys_RingPool_GetRingPoolTotalSpace(void *pool, struct rec *out);
int mi_sys_Ringpool_GetRecordTotalNum(void *pool, u32 chn, u8 isr, u32 *n);
typedef int (*cmd_fn)(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);
int mi_sys_RegistCommand(const char *cmd, u32 argc, cmd_fn fn, void *h);
int mi_sys_GetCurPts(u64 *pts);

/* ---- the user ABI (spec §1.5, §1.6, §1.12) ---- */
#define E(x) ((int)(0xA0202000u | (x)))
#define E_DEVID		E(0x01)
#define E_CHNID		E(0x02)
#define E_PARAM		E(0x03)
#define E_EXIST		E(0x04)
#define E_UNEXIST	E(0x05)
#define E_NOT_CONFIG	E(0x07)
#define E_SUPPORT	E(0x08)
#define E_PERM		E(0x09)
#define E_BUF_FULL	E(0x0F)
#define E_NOT_STARTED	E(0x13)
#define E_NOT_STOPPED	E(0x14)
#define E_NOTHING	E(0x1C)
#define E_FAILED	E(0x1F)

#define MOD_JPD		0x20
#define CHNS		16
#define BIND_REALTIME	4
#define FRAME_REALTIME	0	/* MI_SYS_FrameData_PhySignalType */
#define FRAME_NORMAL	2
#define SMOOTH		8	/* decode times the async timeout is taken from */
#define DIRECT_WAIT	(HZ / 5)	/* a direct decode's time, and the slices a waiter for the engine sleeps */

struct u_attr { u32 ring, word1, max_w, max_h; };
struct u_stream { u32 va; u64 phy; u32 len; u32 va2; u64 phy2; u32 len2, content; };	/* MI_JPD_StreamBuf_t */
struct u_in { u32 va; u64 phy; u32 len; };						/* MI_JPD_DirectInputBuf_t */
struct u_info { u32 w, h, fmt, buf_w, buf_h; };						/* MI_JPD_StreamInfo_t */
struct u_out { u32 fmt, w, h, stride[2]; u64 phy[2]; };					/* MI_JPD_DirectOutputBuf_t */

/* ---- state ---- */

/* a rate of pictures: per second, and the time between two (ms) */
struct rate {
	u32 count;			/* pictures */
	unsigned long since;		/* jiffies the current second began */
	u32 in_second, fps;
	u64 n, prev, now, diff, min, max, sum, avg;
};

struct chn {
	u32 id;
	bool started;
	struct u_attr attr;
	void *inst;		/* mhal instance */
	void *ring;		/* mi_sys ring pool, when attr.ring */
	u64 ring_pa;
	void *ring_va;
	u32 ring_len;
	u32 min_alloc;		/* the ring's smallest record, as last set */
	struct rec tail;	/* the space GetStreamBuf reserved last */
	bool reserved;		/* GetStreamBuf gave `granted` bytes at tail.pa and no PutStreamBuf took them yet */
	u32 granted;
	u32 pic_w, pic_h;	/* the last picture's own size */
	u32 buf_w, buf_h;	/* what it decodes into: MCU-aligned, scaled down */
	u32 bind;		/* the output port's bind type */
	bool rt_ready;		/* bound REALTIME and not unbound since */
	int tasks;		/* ring decodes in flight (0 or 1) */
	u32 t_start, t_end;	/* of the last decode, ms */
	u32 smooth[SMOOTH], smooth_sum, smooth_ms;
	u8 smooth_at, smooth_n;
	u64 frames;		/* direct decodes done */
	/* what the read view shows (spec §1.9) */
	struct rate in, out;
	u32 sent_bytes, rewinds, enqueued, in_dropped, in_direct;
	s32 left;		/* bytes committed and not decoded */
	u32 out_dropped, out_direct, isr_done, isr_other;
	u32 t_poll, t_enqueue, t_isr, t_check, t_dequeue;
	char dump_in[0x80];	/* dumpbs: the file each committed picture is added to, "" off */
	char dump_out[0x80];	/* dumpfb: the file each ring decode's frame is added to, "" off */
};

static DEFINE_MUTEX(api);	/* serialises the ioctls (the vendor's module mutex), but for GetStreamBuf's wait */
static DEFINE_MUTEX(lock);	/* the channels, for the ioctls and mi_sys's callbacks; not held across a wait */
static struct chn *chns[CHNS];
static bool inited;		/* the mhal device is up */
static void *hdev;
static void *sys;		/* the mi_sys device */
static struct proc_dir_entry *dir;
static int realtime;		/* channels bound REALTIME */
static u32 rt_width;		/* the picture width of the last REALTIME decode: its SRAM rows */
static unsigned long getting;	/* channels whose GetStreamBuf waits for ring space, `api` let go */
static DECLARE_WAIT_QUEUE_HEAD(getting_q);

/* the engine: one decode at a time; whose it is, from the ISR's side; its status per channel */
static atomic_t working = ATOMIC_INIT(0);
static DEFINE_SPINLOCK(eng);
static int running = -1;
static bool running_ring;
static atomic_t status[CHNS];
static DECLARE_WAIT_QUEUE_HEAD(engine_q);	/* the engine freed, or a direct decode's end */

static u32 now_ms(void)
{
	return (u32)ktime_to_ms(ktime_get());
}

/* the engine taken for one decode, or false when it works */
static bool engine_take(void)
{
	return atomic_cmpxchg(&working, 0, 1) == 0;
}

static void engine_give(void)
{
	atomic_dec(&working);
	wake_up_all(&engine_q);
}

/* the decode now starting is channel `id`'s, from its ring or direct */
static void engine_for(u32 id, bool ring)
{
	unsigned long fl;

	spin_lock_irqsave(&eng, fl);
	running = id;
	running_ring = ring;
	spin_unlock_irqrestore(&eng, fl);
	atomic_set(&status[id], S_DECODING);
}

static struct chn *chn_of(u32 id)
{
	return id < CHNS ? chns[id] : NULL;
}

static void isr(void *h, u32 st)
{
	struct chn *c;
	int id;
	bool ring;

	spin_lock(&eng);
	id = running;
	ring = running_ring;
	spin_unlock(&eng);
	if (id < 0)
		return;
	atomic_set(&status[id], st);
	c = chns[id];
	if (c) {
		if (st == S_DONE)
			c->isr_done++;
		else
			c->isr_other++;
		c->t_isr = now_ms();
	}
	if (sys)
		mi_sys_NotifyWakeupISREvent(sys, 0);
	if (!ring)
		wake_up_all(&engine_q);
}

/* one picture more through `r` (spec §1.9: the second's count and the time since the one before) */
static void rate_step(struct rate *r)
{
	u64 t = ktime_to_ms(ktime_get());

	r->count++;
	r->in_second++;
	if (time_after(jiffies, r->since + HZ)) {
		r->fps = r->in_second;
		r->in_second = 0;
		r->since = jiffies;
	}
	r->prev = r->now;
	r->now = t;
	if (!r->prev)
		return;
	r->diff = t - r->prev;
	r->min = min(r->min, r->diff);
	r->max = max(r->max, r->diff);
	r->sum += r->diff;
	r->n++;
	r->avg = div64_u64(r->sum, r->n);
}

static void rate_init(struct rate *r)
{
	memset(r, 0, sizeof(*r));
	r->min = (u64)-1;
	r->since = jiffies;
}

/* the decode that started at `t_start` ended now: its time into the last SMOOTH */
static void decode_ended(struct chn *c)
{
	c->t_end = now_ms();
	if (c->t_end <= c->t_start)
		return;
	c->smooth_sum -= c->smooth[c->smooth_at];
	c->smooth[c->smooth_at] = c->t_end - c->t_start;
	c->smooth_sum += c->smooth[c->smooth_at];
	c->smooth_at = (c->smooth_at + 1) % SMOOTH;
	if (c->smooth_n < SMOOTH)
		c->smooth_n++;
	c->smooth_ms = c->smooth_sum / c->smooth_n;
}

/* differs: the window the engine reads ends on a 16-byte boundary, the end of the unit holding the input's last byte.
 * The engine reads in 16-byte units and may never finish when the window ends inside one (mhal-jpd.md §4.3); the
 * vendor's ends at the last byte. A unit never crosses a page, so the window stays in the input's block. */
static u32 window(u64 pa, u32 len)
{
	return (u32)(ALIGN(pa + len, 16) - pa);
}

/* the header of the JPEG at `va` / `pa`, `len` bytes, read on channel `c`'s instance: the size it decodes into */
static int parse(struct chn *c, void *va, u64 pa, u32 len, u32 *wh)
{
	struct jpd_in in = { .va = va, .phy = pa, .size = len, .va2 = va + len, .phy2 = pa + len };
	int r = MHAL_JPD_SetParam(c->inst, P_INPUT, &in);

	*wh = 0;
	return r ? r : MHAL_JPD_ExtractJpgInfo(c->inst, &in, wh);
}

/* ---- mhal's memory, from the media heap ---- */
static int heap_alloc(u32 dev, const char *heap, const char *name, u32 size, u64 *phy)
{
	return mi_sys_MMA_Alloc(heap, name, size, phy);
}

static int heap_free(u32 dev, u64 phy)
{
	return mi_sys_MMA_Free(phy);
}

static void *heap_map(u64 phy, u32 size, u8 cached)
{
	return mi_sys_Vmap(phy, size, cached);
}

static void heap_unmap(void *va)
{
	mi_sys_UnVmap(va);
}

static int heap_flush(void *va, u32 size)
{
	return mi_sys_VFlushInvCache(va, size);
}

static struct jpd_mem memory = { heap_alloc, heap_free, heap_map, heap_unmap, heap_flush };

/* ---- the dump commands (spec §1.10): `echo "<command> <args>" > /proc/mi_modules/mi_jpd/mi_jpd0` ---- */

/* `len` bytes at `p` added to the end of the file `path`; non-zero when that fails */
static int dump_add(const char *path, const void *p, u32 len)
{
	struct file *f;
	ssize_t n;

	scoped_with_init_fs()
		f = filp_open(path, O_WRONLY | O_CREAT | O_APPEND | O_SYNC, 0644);
	if (IS_ERR(f))
		return 1;
	n = kernel_write(f, p, len, &(loff_t){ 0 });
	filp_close(f, NULL);
	return n != len;
}

/* under `lock`: a ring decode's frame added to the channel's dumpfb file */
static void dump_frame(struct chn *c, u8 *buf)
{
	u32 size = *(u32 *)(buf + 0x6c);
	void *va;

	if (!c->dump_out[0])
		return;
	va = mi_sys_Vmap(*(u64 *)(buf + 0x48), ALIGN(size, PAGE_SIZE), 0);
	if (!va || dump_add(c->dump_out, va, size))
		c->dump_out[0] = 0;
	if (va)
		mi_sys_UnVmap(va);
}

/* under `lock`: the created channel argv[1] names, or NULL */
static struct chn *cmd_chn(u32 dev, char **argv)
{
	u32 id;

	if (dev || kstrtouint(argv[1], 0, &id))
		return NULL;
	return chn_of(id);
}

static u64 now_pts(void)
{
	u64 pts = 0;

	mi_sys_GetCurPts(&pts);
	return pts;
}

/* dumpsb <chn> <dir>: the channel's whole input ring, as it is, into one file now */
static int cmd_ring(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	char path[0x80];
	struct chn *c;
	int r = E_FAILED;

	if (argc < 3) {
		h.print(h, "dumpsb <chn> <dir>: the channel's input ring, whole, into <dir> now\n");
		return E_FAILED;
	}
	mutex_lock(&lock);
	c = cmd_chn(dev, argv);
	if (c) {
		snprintf(path, sizeof(path), "%s/chn%u_stream_buffer_pts%llu.jpg", argv[2], c->id, now_pts());
		r = dump_add(path, c->ring_va, c->ring_len) ? 0x1f : 0;
	}
	mutex_unlock(&lock);
	return r;
}

/* dumpbs <chn> <0|1> <dir>: every picture committed to the ring from now on, added to one file */
static int cmd_input(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct chn *c;
	u32 on = 0;

	if (argc < 4) {
		h.print(h, "dumpbs <chn> <0|1> <dir>: each JPEG put into the channel's ring added to a file in <dir>\n");
		return E_FAILED;
	}
	mutex_lock(&lock);
	c = cmd_chn(dev, argv);
	if (c) {
		if (kstrtouint(argv[2], 0, &on))
			on = 0;
		c->dump_in[0] = 0;
		if (on)
			snprintf(c->dump_in, sizeof(c->dump_in), "%s/chn%u_bitstream_pts%llu.jpg", argv[3], c->id, now_pts());
	}
	mutex_unlock(&lock);
	return c ? 0 : E_FAILED;
}

/* dumpfb <chn> <0|1> <dir>: every frame a ring decode of the channel writes from now on, added to one file */
static int cmd_output(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct chn *c;
	u32 on = 0;

	if (argc < 4) {
		h.print(h, "dumpfb <chn> <0|1> <dir>: each frame the channel's ring decodes added to a file in <dir>\n");
		return E_FAILED;
	}
	mutex_lock(&lock);
	c = cmd_chn(dev, argv);
	if (c) {
		if (kstrtouint(argv[2], 0, &on))
			on = 0;
		c->dump_out[0] = 0;
		if (on)
			snprintf(c->dump_out, sizeof(c->dump_out), "%s/output_res_%ux%u_format0_chn%u_pts%llu.yuv", argv[3],
				 c->pic_w, c->pic_h, c->id, now_pts());
	}
	mutex_unlock(&lock);
	return c ? 0 : E_FAILED;
}

/* ---- the mi_sys device: the ring path (spec §1.3, §1.7) ---- */

/* a channel with a picture in its ring and the engine free: the picture's output buffer is asked for */
static int out_poll(void *cmdq, u8 *conf, void *unused, void *usr)
{
	u32 id = *(u32 *)conf, n = 0, wh, sof = 0;
	struct chn *c;
	struct rec r;
	int ret = E_NOTHING;

	if (id >= CHNS)
		return E_CHNID;
	mutex_lock(&lock);
	c = chns[id];
	if (!c || !c->started || atomic_read(&working) || c->tasks || !c->ring)
		goto out;
	if (mi_sys_Ringpool_GetRecordTotalNum(c->ring, id, 0, &n) || !n)
		goto out;
	memset(&r, 0, sizeof(r));
	if (mi_sys_RingPool_GetHeadRecordTimeout(c->ring, id, &r, 0, 0))
		goto out;
	if (parse(c, r.va, r.pa, r.len, &wh) || !(wh & 0xffff) || !(wh >> 16) ||
	    MHAL_JPD_GetParam(c->inst, G_PICTURE, &sof)) {
		/* not a picture the engine reads: it leaves the ring */
		mi_sys_RingPool_ReleaseHeadRecord(c->ring, id, 0);
		goto out;
	}
	c->buf_w = wh & 0xffff;
	c->buf_h = wh >> 16;
	c->pic_w = sof & 0xffff;
	c->pic_h = sof >> 16;
	/* port 0 wants a YUYV frame (format 0) of the decode's size, no target time (MI_SYS_BufConf_t at +0x18) */
	conf[4] = 1;
	*(u32 *)(conf + 0x18) = 1;
	*(u32 *)(conf + 0x1c) = 0;
	*(u64 *)(conf + 0x20) = (u64)-1;
	*(u16 *)(conf + 0x30) = c->buf_w;
	*(u16 *)(conf + 0x32) = c->buf_h;
	*(u32 *)(conf + 0x34) = 0;
	*(u32 *)(conf + 0x38) = 0;
	if (c->bind == BIND_REALTIME)
		rt_width = c->buf_w;
	c->t_poll = now_ms();
	ret = 0;
out:
	mutex_unlock(&lock);
	return ret;
}

/* the frame shows the picture's own size; a REALTIME consumer takes it in 16-row slices */
static int out_meta(void *cmdq, u32 *task, void *usr)
{
	u8 *buf = (u8 *)task[0xd];
	struct chn *c;

	mutex_lock(&lock);
	c = chn_of(task[0]);
	if (c && buf) {
		*(u16 *)(buf + 0x80) = c->pic_w;	/* MI_SYS_BufInfo_t frame: content window */
		*(u16 *)(buf + 0x82) = c->pic_h;
		if (c->bind == BIND_REALTIME)
			*(u16 *)(buf + 0x72) = 16;
	}
	mutex_unlock(&lock);
	return c && buf ? 0 : 2;
}

/* 0 started, 2 later (the engine works), 3 dropped */
static int out_enqueue(void *cmdq, u32 *task, void *usr)
{
	u32 id = task[0], kind, lines = 16, n;
	u8 *buf = (u8 *)task[0xd];
	struct jpd_frame f;
	struct chn *c;
	struct rec r;
	int ret = 3;

	mutex_lock(&lock);
	c = chn_of(id);
	if (!c)
		goto out;
	if (c->tasks || !engine_take()) {
		c->rewinds++;
		ret = 2;
		goto out;
	}
	if (!c->started || (c->bind == BIND_REALTIME && !c->rt_ready))
		goto drop;
	if (!buf) {
		c->rewinds++;
		engine_give();
		ret = 2;
		goto out;
	}
	memset(&r, 0, sizeof(r));
	if (mi_sys_RingPool_GetHeadRecordTimeout(c->ring, id, &r, 0, 0))
		goto drop;
	memset(&f, 0, sizeof(f));
	n = window(r.pa, r.len);
	f.in = (struct jpd_in){ .va = r.va, .phy = r.pa, .size = n, .va2 = r.va + n, .phy2 = r.pa + n };
	if (*(u32 *)(buf + 0x34) == FRAME_NORMAL) {
		kind = K_FRAME;
		f.phy[0] = *(u64 *)(buf + 0x48);
		f.size = *(u32 *)(buf + 0x6c);
	} else {
		/* rows to SCL through on-chip SRAM, or a DRAM ring when mi_sys gave none (task words 0x1b–0x1e) */
		if (MHAL_JPD_SetParam(c->inst, P_LINES, &lines))
			goto drop;
		kind = task[0x1b] ? K_EMI : K_IMI;
		f.phy[0] = task[0x1c] | (u64)task[0x1d] << 32;
		f.size = task[0x1e];
	}
	if (MHAL_JPD_SetParam(c->inst, P_KIND, &kind))
		goto drop;
	c->t_start = now_ms();
	engine_for(id, true);
	if (MHAL_JPD_StartDecodeOneFrame(c->inst, &f))
		goto drop;
	c->tasks++;
	c->enqueued++;
	c->t_enqueue = now_ms();
	ret = 0;
	goto out;
drop:
	c->in_dropped++;
	engine_give();
out:
	mutex_unlock(&lock);
	return ret;
}

static int out_barrier(void *cmdq, u32 *task, void *usr)
{
	return 0;
}

/* 0 still decoding, 1 done, 3 failed (the engine reset) */
static int out_check(void *cmdq, u32 *task, u32 ms, void *usr)
{
	u32 id = task[0];
	struct chn *c;
	int st, ret = 3;

	mutex_lock(&lock);
	c = chn_of(id);
	if (!c)
		goto out;
	st = atomic_read(&status[id]);
	if (c->started && st == S_DONE) {
		rate_step(&c->out);
		dump_frame(c, (u8 *)task[0xd]);
		c->t_check = now_ms();
		ret = 1;
	} else if (c->started && st == S_DECODING && ms < max(200u, 2 * c->smooth_ms)) {
		ret = 0;
	} else {
		MHAL_JPD_ResetDev(hdev, 0);
		c->out_dropped++;
	}
out:
	mutex_unlock(&lock);
	return ret;
}

/* the picture leaves the ring, the engine is free */
static int out_dequeue(void *cmdq, u32 *task, void *usr)
{
	u32 id = task[0];
	struct chn *c;
	struct rec r;
	int ret = 3;

	mutex_lock(&lock);
	c = chn_of(id);
	if (!c) {
		mutex_unlock(&lock);
		return 3;
	}
	if (!c->started) {
		c->out_dropped++;
	} else {
		c->t_dequeue = now_ms();
		decode_ended(c);
		c->frames++;
		ret = 1;
	}
	memset(&r, 0, sizeof(r));
	if (c->ring && !mi_sys_RingPool_GetHeadRecordTimeout(c->ring, id, &r, 0, 0)) {
		c->left -= r.len;
		mi_sys_RingPool_ReleaseHeadRecord(c->ring, id, 0);
	}
	if (c->tasks)
		c->tasks--;
	mutex_unlock(&lock);
	engine_give();
	return ret;
}

/* nothing binds into the decoder */
static int in_caps(void *mdev, u32 *self, u32 *peer, u32 *caps, void *usr)
{
	return 0;
}

static int out_caps(void *mdev, u32 *self, u32 *peer, u32 *caps, void *usr)
{
	caps[3] = 1 | BIND_REALTIME;	/* FRAME_BASE, REALTIME */
	return 0;
}

static int bind_in(void *mdev, u32 *self, u32 *peer, u32 *attr, void *usr)
{
	return 0;
}

/* self: {module, dev, chn, …}; attr: {…, type at 3} */
static struct chn *bound_chn(u32 *self, int *err)
{
	*err = self[1] ? E_DEVID : self[2] >= CHNS ? E_CHNID : !chns[self[2]] ? E_UNEXIST : 0;
	return *err ? NULL : chns[self[2]];
}

static int bind_out(void *mdev, u32 *self, u32 *peer, u32 *attr, void *usr)
{
	struct chn *c;
	int err;

	mutex_lock(&lock);
	c = bound_chn(self, &err);
	if (c) {
		c->bind = attr[3];
		if (c->bind == BIND_REALTIME) {
			realtime++;
			c->rt_ready = true;
		}
	}
	mutex_unlock(&lock);
	return err;
}

static int unbind_out(void *mdev, u32 *self, u32 *peer, u32 *attr, void *usr)
{
	struct chn *c;
	int err;

	mutex_lock(&lock);
	c = bound_chn(self, &err);
	if (c && c->bind == BIND_REALTIME) {
		realtime--;
		c->rt_ready = false;
	}
	mutex_unlock(&lock);
	return err;
}

/* a consumer let a frame go: the next picture may have its buffer */
static int released(void *mdev, u32 *port, void *buf)
{
	if (port[1])
		return E_DEVID;
	if (port[2] >= CHNS)
		return E_CHNID;
	if (!chns[port[2]])
		return E_UNEXIST;
	mi_sys_NotifyWakeupISREvent(sys, 0);
	return 0;
}

/* SRAM rows for a REALTIME bind: 16 YUYV rows of the picture */
static int sram(void *mdev, u32 dev, u8 *need, u32 *size, u8 *keep)
{
	if (READ_ONCE(realtime) > 0 && READ_ONCE(rt_width)) {
		*need = 1;
		*size = READ_ONCE(rt_width) * 32;
		*keep = 0;
	}
	return 0;
}

static int sram_preempt(void)
{
	return 1;
}

/* ---- /proc/mi_modules/mi_jpd/mi_jpd0, read (after mi_sys's part; spec §1.10) ---- */
static int dump_dev(struct dbg h, u32 dev, void *usr)
{
	h.print(h, "\n==================================Private Jpd%u Info====================================\n", dev);
	h.print(h, "------------------------------------DEV Info--------------------------------------------\n");
	h.print(h, "%6s%15s\n", "DevId", "WorkingTaskCnt");
	h.print(h, "%6d%15d\n", dev, atomic_read(&working));
	return 0;
}

static void dump_intervals(struct dbg h, struct rate *r[CHNS])
{
	int i;

	h.print(h, "%6s %10s %10s %10s %10s %10s\n", "ChnId", "MinIntvl", "MaxIntvl", "SumIntvl", "AvgIntvl", "Diff");
	for (i = 0; i < CHNS; i++)
		if (r[i])
			h.print(h, "%6d %10llu %10llu %10llu %10llu %10llu\n", i, r[i]->min, r[i]->max, r[i]->sum,
				r[i]->avg, r[i]->diff);
}

static int dump_chn(struct dbg h, u32 dev, void *usr)
{
	struct rate *r[CHNS] = { NULL };
	struct chn *c;
	u32 n;
	int i, ret = 0;

	mutex_lock(&lock);
	h.print(h, "\n------------------------------------CHN Info---------------------------------------\n");
	h.print(h, "%6s %6s %9s %6s %7s %6s %7s %14s %14s %15s %11s %12s\n", "ChnId", "Start", "DecState", "Width",
		"Height", "BufW", "BufH", "StreamBufSize", "MinAllocSize", "WorkingTaskCnt", "IsrDoneCnt", "IsrOtherCnt");
	for (i = 0; i < CHNS; i++)
		if ((c = chns[i]))
			h.print(h, "%6d %6d %9d %6d %7d %6d %7d %14d %14d %15d %11d %12d\n", i, c->started, 0, c->pic_w,
				c->pic_h, c->buf_w, c->buf_h, c->attr.ring, c->min_alloc, c->tasks, c->isr_done, c->isr_other);
	h.print(h, "\n%5s %10s %10s %10s %10s %10s\n", "ChnId", "Poll", "Enque", "Isr", "Check", "Dequeue");
	for (i = 0; i < CHNS; i++)
		if ((c = chns[i]))
			h.print(h, "%5d %10d %10d %10d %10d %10d\n", i, c->t_poll, c->t_enqueue, c->t_isr, c->t_check,
				c->t_dequeue);
	h.print(h, "\n%5s %8s %8s %8s %8s %8s %18s\n", "ChnID", "P->E", "E->I", "I->C", "C->D", "P->D", "SmoothDecodeTime");
	for (i = 0; i < CHNS; i++)
		if ((c = chns[i]))
			h.print(h, "%5d %8d %8d %8d %8d %8d %18d\n", i, c->t_enqueue - c->t_poll, c->t_isr - c->t_enqueue,
				c->t_check - c->t_isr, c->t_dequeue - c->t_check, c->t_dequeue - c->t_poll, c->smooth_ms);
	h.print(h, "\n------------------------------------CHN INPUT Info-------------------------------------------\n");
	h.print(h, "%6s %8s %8s %15s %16s %11s %10s %8s %10s %5s\n", "ChnId", "SendCnt", "LeftCnt", "SendStreamSize",
		"LeftStreamBytes", "EnqueueCnt", "DirectCnt", "DropCnt", "RewindCnt", "ifps");
	for (i = 0; i < CHNS; i++) {
		if (!(c = chns[i]))
			continue;
		n = 0;
		if (c->ring && mi_sys_Ringpool_GetRecordTotalNum(c->ring, i, 0, &n))
			ret = E_FAILED;
		h.print(h, "%6d %8d %8d %15u %16d %11d %10d %8d %10d %5d\n", i, c->in.count, n, c->sent_bytes, c->left,
			c->enqueued, c->in_direct, c->in_dropped, c->rewinds, c->in.fps);
		r[i] = &c->in;
	}
	dump_intervals(h, r);
	h.print(h, "\n------------------------------------CHN OUTPUT Info-------------------------------------------\n");
	h.print(h, "%6s %7s %10s %8s %5s\n", "ChnId", "DecCnt", "DirectCnt", "DropCnt", "ofps");
	for (i = 0; i < CHNS; i++) {
		r[i] = NULL;
		if (!(c = chns[i]))
			continue;
		h.print(h, "%6d %7d %10d %8d %5d\n", i, c->out.count, c->out_direct, c->out_dropped, c->out.fps);
		r[i] = &c->out;
	}
	dump_intervals(h, r);
	mutex_unlock(&lock);
	return ret;
}

static int dump_none(struct dbg h, u32 dev, void *usr)
{
	return 0;
}

static struct dumps dumps = { dump_dev, dump_chn, NULL, dump_none, dump_none };

/* ---- the device (spec §1.4) ---- */

static int sys_register(void)
{
	static struct dev_info info;

	if (sys)
		return 0;
	memset(&info, 0, sizeof(info));
	info.mod = MOD_JPD;
	info.out_ports = 1;
	info.chns = CHNS;
	info.passes = 1;
	info.sram = sram;
	info.sram_preempt = sram_preempt;
	info.pass[0] = (struct pass){
		.out_meta = out_meta, .out_enqueue = out_enqueue, .out_barrier = out_barrier, .out_check = out_check,
		.out_dequeue = out_dequeue, .out_poll = out_poll, .in_caps = in_caps, .out_caps = out_caps,
		.bind_in = bind_in, .unbind_in = bind_in, .bind_out = bind_out, .unbind_out = unbind_out,
		.released = released, .tasks = 1, .timeout_ms = 200,
	};
	sys = mi_sys_RegisterDev(&info, &info, &dumps, dir);
	if (!sys)
		return E_NOT_CONFIG;
	mi_sys_RegistCommand("dumpsb", 3, cmd_ring, sys);
	mi_sys_RegistCommand("dumpbs", 4, cmd_input, sys);
	mi_sys_RegistCommand("dumpfb", 4, cmd_output, sys);
	return 0;
}

static int dev_init(void)
{
	if (inited)
		return E_PERM;
	if (sys_register())
		return E_NOT_CONFIG;
	printk("create mi dev0\n");
	MHAL_JPD_Init(0);
	if (MHAL_JPD_SetParam(NULL, P_MEMORY, &memory) || MHAL_JPD_CreateDevice(0, &hdev))
		return E_NOT_CONFIG;
	if (MHAL_JPD_RegisterIsrCallback(hdev, isr)) {
		MHAL_JPD_DestroyDevice(hdev);
		return E_NOT_CONFIG;
	}
	printk("create mhal dev0\n");
	inited = true;
	return 0;
}

static int chn_stop(struct chn *c);
static int chn_destroy(struct chn *c);

static void chn_free(struct chn *c)
{
	chns[c->id] = NULL;
	kfree(c);
}

static int dev_deinit(void)
{
	int i, r;

	if (!inited)
		return E_PERM;
	for (i = 0; i < CHNS; i++)
		if (chns[i] && chns[i]->started)
			chn_stop(chns[i]);
	for (i = 0; i < CHNS; i++)
		if (chns[i])
			chn_destroy(chns[i]);
	printk("stop mi dev0\n");
	mutex_lock(&lock);
	MHAL_JPD_UnRegisterIsrCallback(hdev);
	MHAL_JPD_ResetDev(hdev, 0);
	r = MHAL_JPD_DestroyDevice(hdev);
	mutex_unlock(&lock);
	if (r)
		return E_FAILED;
	printk("destroy mhal dev0\n");
	hdev = NULL;
	if (sys)
		mi_sys_UnRegisterDev(sys);
	sys = NULL;
	mutex_lock(&lock);
	for (i = 0; i < CHNS; i++)
		if (chns[i])
			chn_free(chns[i]);
	mutex_unlock(&lock);
	printk("destroy mi dev0\n");
	inited = false;
	return 0;
}

/* ---- the channel calls, under `api` ---- */

/* differs: a call on channel `id` (-1: on the whole device) waits, `api` let go, while a GetStreamBuf of that channel
 * (of any channel) waits for ring space. The vendor's holds its module mutex across that wait, so every call waits;
 * here other channels' calls go on, and the waiting channel and its ring stay as they are until the wait ends. */
static void wait_getting(int id)
{
	while (id < 0 ? READ_ONCE(getting) : test_bit(id, &getting)) {
		mutex_unlock(&api);
		wait_event(getting_q, id < 0 ? !READ_ONCE(getting) : !test_bit(id, &getting));
		mutex_lock(&api);
	}
}

static int chn_create(u32 id, struct u_attr *a)
{
	/* the ring: a's size, records of at least 0x400 bytes on 32-byte boundaries, one ring */
	u32 conf[8] = { a->ring, 0x400, 0x20, 0, 0, 0, 1, 0 };
	u16 max[2] = { a->max_w, a->max_h };
	struct chn *c;
	struct rec all;
	char name[24];
	int r;

	if (chns[id])
		return E_EXIST;
	if (!inited) {
		r = dev_init();
		if (r)
			return r;
	}
	c = kzalloc(sizeof(*c), GFP_KERNEL);
	if (!c)
		return E_FAILED;
	c->id = id;
	c->attr = *a;
	if (a->ring) {
		c->min_alloc = 0x400;
		snprintf(name, sizeof(name), "jpd-out-D0C%u", id);
		memset(&all, 0, sizeof(all));
		if (mi_sys_RingPool_Create(sys, id, 0, name, conf, &c->ring) ||
		    mi_sys_RingPool_GetRingPoolTotalSpace(c->ring, &all)) {
			if (c->ring)
				mi_sys_RingPool_Destroy(sys, id, c->ring);
			kfree(c);
			return E_FAILED;
		}
		c->ring_pa = all.pa;
		c->ring_va = all.va;
		c->ring_len = all.len;
	}
	mutex_lock(&lock);
	r = MHAL_JPD_CreateInstance(hdev, &c->inst);
	/* the largest picture decoded at its own size: larger ones come out halved, quartered or in eighths */
	if (!r)
		r = MHAL_JPD_SetParam(c->inst, P_MAX_PROGRESSIVE, max) || MHAL_JPD_SetParam(c->inst, P_MAX, max);
	if (r) {
		if (c->inst)
			MHAL_JPD_DestroyInstance(c->inst);
		mutex_unlock(&lock);
		if (c->ring)
			mi_sys_RingPool_Destroy(sys, id, c->ring);
		kfree(c);
		return E_FAILED;
	}
	rate_init(&c->in);
	rate_init(&c->out);
	chns[id] = c;
	mutex_unlock(&lock);
	return 0;
}

static int chn_destroy(struct chn *c)
{
	void *ring = c->ring;
	u32 id = c->id;

	if (c->started)
		return E_NOT_STOPPED;
	mutex_lock(&lock);
	MHAL_JPD_DestroyInstance(c->inst);
	chn_free(c);
	mutex_unlock(&lock);
	if (ring)
		mi_sys_RingPool_Destroy(sys, id, ring);
	return 0;
}

static int chn_start(struct chn *c)
{
	if (c->started)
		return 0;
	if (sys) {
		mi_sys_EnableOutputPort(sys, c->id, 0, 0);
		mi_sys_EnableChannel(sys, c->id);
	}
	mutex_lock(&lock);
	c->started = true;
	mutex_unlock(&lock);
	return 0;
}

/* the channel takes no new picture; a ring decode in flight has a second to end, else the channel stays started */
static int chn_stop(struct chn *c)
{
	int i;

	if (!c->started)
		return E_NOT_STARTED;
	if (sys) {
		mi_sys_DisableChannel(sys, c->id);
		mi_sys_DisableOutputPort(sys, c->id, 0, 0);
	}
	for (i = 0; i < 100; i++) {
		mutex_lock(&lock);
		if (!c->tasks) {
			c->started = false;
			mutex_unlock(&lock);
			return 0;
		}
		mutex_unlock(&lock);
		msleep(10);
	}
	return E_NOT_STARTED;
}

static int chn_reset(struct chn *c)
{
	struct rec r;

	if (c->started)
		return E_SUPPORT;
	mutex_lock(&lock);
	while (c->ring && !mi_sys_RingPool_GetHeadRecordTimeout(c->ring, c->id, &r, 1, 0))
		mi_sys_RingPool_ReleaseHeadRecord(c->ring, c->id, 0);
	mutex_unlock(&lock);
	return 0;
}

static int chn_attr(struct chn *c, u32 *o)
{
	mutex_lock(&lock);
	o[0] = c->attr.ring;
	o[1] = c->pic_w;
	o[2] = c->pic_h;
	o[3] = 0;		/* YUYV */
	o[4] = c->buf_w;
	o[5] = c->buf_h;
	mutex_unlock(&lock);
	return 0;
}

static int chn_status(struct chn *c, u32 *o)
{
	u8 info[0xbc];
	u32 n = 0;
	int r;

	memset(info, 0, sizeof(info));
	mutex_lock(&lock);
	o[0] = c->left;
	r = c->ring ? mi_sys_Ringpool_GetRecordTotalNum(c->ring, c->id, 0, &n) : 0;
	o[1] = c->ring ? n : c->left != 0;
	mutex_unlock(&lock);
	if (!r)
		r = mi_sys_GetChnBufInfo(sys, c->id, 0, info);
	mutex_lock(&lock);
	o[2] = *(u16 *)(info + 0xac);	/* frames queued at the output port */
	o[3] = c->in.count;
	o[4] = c->out.count;
	o[5] = c->started;
	mutex_unlock(&lock);
	return r ? E_FAILED : 0;
}

/* under `api`, let go while the ring has no room (wait_getting) */
static int get_stream(struct chn *c, u32 len, struct u_stream *s, s32 ms)
{
	struct rec tail;
	int r;

	if (!c->started)
		return E_NOT_STARTED;
	if (!c->ring)
		return E_NOT_CONFIG;
	c->min_alloc = len;
	mi_sys_RingPool_SetRecordMinAllocSize(c->ring, len);
	memset(&tail, 0, sizeof(tail));
	set_bit(c->id, &getting);
	mutex_unlock(&api);
	r = mi_sys_RingPool_EnsureTailSpaceTimeout(c->ring, ms, &tail, NULL, 1);
	mutex_lock(&api);
	clear_bit(c->id, &getting);
	wake_up_all(&getting_q);
	mutex_lock(&lock);
	c->tail = tail;
	c->reserved = !r && tail.len >= len;
	c->granted = len;
	mutex_unlock(&lock);
	if (r)
		return E_BUF_FULL;
	if (tail.len < len) {
		if (!atomic_read(&working))
			mi_sys_NotifyWakeupISREvent(sys, 0);
		return E_BUF_FULL;
	}
	s->phy = tail.pa;
	s->len = len;
	return 0;
}

static int put_stream(struct chn *c, struct u_stream *s)
{
	u32 n = s->content ? s->content : s->len;

	if (!c->started)
		return E_NOT_STARTED;
	if (!c->ring)
		return E_NOT_CONFIG;
	mutex_lock(&lock);
	/* differs: the vendor's compares the address alone, so it commits more than was reserved, and the same space again */
	if (s->phy != c->tail.pa || !c->reserved || n > c->granted) {
		mutex_unlock(&lock);
		return E_PARAM;
	}
	c->reserved = false;
	c->tail.len = n;
	mi_sys_RingPool_AppendTailContentTailRecord(c->ring, c->id, 0, 1, &c->tail);
	c->sent_bytes += n;
	c->left += n;
	rate_step(&c->in);
	if (c->dump_in[0] && dump_add(c->dump_in, c->ring_va + (s->phy - c->ring_pa), s->len))
		c->dump_in[0] = 0;
	mutex_unlock(&lock);
	if (!atomic_read(&working))
		mi_sys_NotifyWakeupISREvent(sys, 0);
	return 0;
}

/* ---- the direct path (spec §1.6) ---- */

struct input {
	void *va;
	u64 pa;
	u32 len;
	u64 own;	/* a block of ours, when the caller named none */
};

static int input_put(struct input *in)
{
	if (in->va)
		mi_sys_UnVmap(in->va);
	return in->own && mi_sys_MMA_Free(in->own) ? E_FAILED : 0;
}

/* the caller's address `va` maps the block at MIU address `miu` itself, all `len` bytes, page for page */
static bool maps_block(u32 va, u64 miu, u32 len)
{
	struct mm_struct *mm = current->mm;
	u64 pfn0 = mi_sys_Miu2Cpu_BusAddr(miu) >> PAGE_SHIFT;
	unsigned long a, pfn, start = va & PAGE_MASK;
	struct vm_area_struct *vma;
	bool same;

	if (!mm || (va & ~PAGE_MASK) != (miu & ~PAGE_MASK) || len > U32_MAX - va)
		return false;
	mmap_read_lock(mm);
	for (a = start, same = true; same && a < va + len; a += PAGE_SIZE) {
		vma = find_vma(mm, a);
		same = vma && vma->vm_start <= a && !mc_user_pfn(vma, a, &pfn) && pfn == pfn0 + ((a - start) >> PAGE_SHIFT);
	}
	mmap_read_unlock(mm);
	return same;
}

/*
 * The input: the block the caller names, or one of ours. `copy`: copied from the caller's address onto it, always onto
 * one of ours; a decode takes a named block as it is (spec §1.6). Differs: when that address is the caller's own mapping
 * of the named block, the copy is skipped; mi_sys writes the caller's cached lines back in its place, so the parse reads
 * what the caller wrote, as after the vendor's copy.
 */
static int input_get(struct u_in *u, struct input *in, bool copy)
{
	memset(in, 0, sizeof(*in));
	in->len = u->len;
	in->pa = u->phy;
	if (!in->pa) {
		if (mi_sys_MMA_Alloc("mma_heap_name0", "jpd-direct", u->len, &in->own))
			return E_FAILED;
		in->pa = in->own;
	}
	in->va = mi_sys_Vmap(in->pa, u->len, 0);
	if (!in->va) {
		input_put(in);
		return E_FAILED;
	}
	if (u->phy && !copy)
		return 0;
	if (u->phy && maps_block(u->va, u->phy, u->len))
		mi_sys_VFlushInvCache((void *)(uintptr_t)u->va, u->len);
	else if (copy_from_user(in->va, (void __user *)(uintptr_t)u->va, u->len))
		pr_debug("microcam_jpd: input not all copied\n");
	return 0;
}

/* the engine taken for a direct call, waiting in slices while it works */
static void engine_wait(void)
{
	while (!engine_take())
		wait_event_timeout(engine_q, !atomic_read(&working), DIRECT_WAIT);
}

static int query(struct chn *c, struct u_in *u, struct u_info *info)
{
	struct input in;
	u32 wh, sof = 0;
	int r;

	if (!c->started)
		return E_NOT_STARTED;
	if (!u->va || !u->len)
		return E_PARAM;
	engine_wait();
	r = input_get(u, &in, true);
	if (!r) {
		mutex_lock(&lock);
		r = parse(c, in.va, in.pa, in.len, &wh);
		/* differs: a header the engine gave up late in its parse; the vendor's answers 0 with a size of 0 x 0 */
		if (!r && (!(wh & 0xffff) || !(wh >> 16)))
			r = E_SUPPORT;
		if (!r) {
			info->buf_w = wh & 0xffff;
			info->buf_h = wh >> 16;
			r = MHAL_JPD_GetParam(c->inst, G_PICTURE, &sof);
			if (!r) {
				info->w = sof & 0xffff;
				info->h = sof >> 16;
			}
		}
		mutex_unlock(&lock);
		if (input_put(&in))
			r = E_FAILED;
	}
	atomic_dec(&working);
	return r;
}

static int decode(struct chn *c, struct u_in *u, struct u_out *o)
{
	struct jpd_frame f;
	struct input in;
	void *out = NULL;
	u32 wh, sof = 0, size = o->h * o->stride[0], n, kind = K_FRAME;
	int r, st;

	if (!c->started)
		return E_NOT_STARTED;
	if (!u->va || !u->len || !o->phy[0])
		return E_PARAM;
	engine_wait();
	c->t_poll = now_ms();
	r = input_get(u, &in, false);
	if (r)
		goto end;
	mutex_lock(&lock);
	r = parse(c, in.va, in.pa, in.len, &wh);
	/* differs: a header the engine gave up late in its parse; the vendor's goes on with a size of 0 x 0 */
	if (!r && (!(wh & 0xffff) || !(wh >> 16)))
		r = E_SUPPORT;
	if (!r) {
		c->buf_w = wh & 0xffff;
		c->buf_h = wh >> 16;
		/* differs: an output smaller than the picture is refused, nothing decoded; the vendor's answers 0 */
		if (size < c->buf_w * c->buf_h * 2) {
			mutex_unlock(&lock);
			r = E_PARAM;
			goto input;
		}
	}
	if (!r)
		r = MHAL_JPD_GetParam(c->inst, G_PICTURE, &sof);
	/* differs: a frame into the caller's buffer, also when a REALTIME ring decode left the instance on IMI / EMI */
	if (!r)
		r = MHAL_JPD_SetParam(c->inst, P_KIND, &kind);
	if (!r) {
		c->pic_w = sof & 0xffff;
		c->pic_h = sof >> 16;
	}
	mutex_unlock(&lock);
	if (r)
		goto input;
	out = mi_sys_Vmap(o->phy[0], size, 0);
	if (!out) {
		r = E_FAILED;
		goto input;
	}
	memset(&f, 0, sizeof(f));
	n = window(in.pa, in.len);
	f.in = (struct jpd_in){ .va = in.va, .phy = in.pa, .size = n, .va2 = in.va + n, .phy2 = in.pa + n };
	f.va[0] = out;
	f.phy[0] = o->phy[0];
	f.size = size;
	mutex_lock(&lock);
	c->t_start = now_ms();
	engine_for(c->id, false);
	MHAL_JPD_StartDecodeOneFrame(c->inst, &f);
	c->sent_bytes += in.len;
	c->left += in.len;
	rate_step(&c->in);
	c->in_direct++;
	c->enqueued++;
	mutex_unlock(&lock);
	wait_event_timeout(engine_q, atomic_read(&status[c->id]) != S_DECODING, DIRECT_WAIT);
	st = atomic_read(&status[c->id]);
	mutex_lock(&lock);
	c->t_check = now_ms();
	c->left -= in.len;
	if (st == S_DONE) {
		c->t_dequeue = now_ms();
		decode_ended(c);
		rate_step(&c->out);
		c->out_direct++;
		c->frames++;
	} else {
		/* differs: the vendor's left the engine running */
		MHAL_JPD_ResetDev(hdev, 0);
		c->out_dropped++;
		r = E_FAILED;
	}
	mutex_unlock(&lock);
	mi_sys_UnVmap(out);
input:
	if (input_put(&in) && !r)
		r = E_FAILED;
end:
	engine_give();
	if (sys)
		mi_sys_NotifyWakeupISREvent(sys, 0);
	return r;
}

/* ---- the device file: the MI ioctl wrapper (mi-user-abi.md §3.1) ---- */

struct wrap {
	u32 len, pad;
	u64 ptr;
};

static int dispatch(unsigned int nr, u32 *k)
{
	struct chn *c;
	struct rec all;
	u32 id;

	if (nr == 0xe) {
		/* the handle GetRingPoolHandle gave: the ring pool itself. Differs: one no channel has is refused; the
		 * vendor's passes it to mi_sys, whose check of the pool stops the kernel */
		for (id = 0; id < CHNS; id++)
			if (chns[id] && chns[id]->ring && (uintptr_t)chns[id]->ring == k[0])
				break;
		if (id == CHNS)
			return E_PARAM;
		memset(&all, 0, sizeof(all));
		id = mi_sys_RingPool_GetRingPoolTotalSpace(chns[id]->ring, &all);
		*(u64 *)(k + 2) = all.pa;
		k[4] = all.len;
		return id;
	}
	if (k[0] != 0)
		return E_DEVID;
	if (nr <= 1)
		wait_getting(-1);
	if (nr == 0)
		return dev_init();
	if (nr == 1)
		return dev_deinit();
	id = k[1];
	if (id >= CHNS)
		return E_CHNID;
	wait_getting(id);
	if (nr == 2)
		return chn_create(id, (struct u_attr *)(k + 2));
	c = chns[id];
	if (!c)
		return E_UNEXIST;
	switch (nr) {
	case 3: return chn_destroy(c);
	case 4: return chn_attr(c, k + 2);
	case 5: return chn_start(c);
	case 6: return chn_stop(c);
	case 7: return chn_status(c, k + 2);
	case 8: return chn_reset(c);
	case 9: return get_stream(c, k[2], (struct u_stream *)(k + 4), (s32)k[14]);
	case 0xa: return put_stream(c, (struct u_stream *)(k + 2));
	case 0xb: return 0;
	case 0xc: return query(c, (struct u_in *)(k + 2), (struct u_info *)(k + 8));
	case 0xd: return decode(c, (struct u_in *)(k + 2), (struct u_out *)(k + 8));
	case 0xf:
		if (!c->started)
			return E_NOT_STARTED;
		k[2] = (u32)(uintptr_t)c->ring;
		return 0;
	}
	return -EIO;
}

/* the largest payload: DirectBufDecode's */
#define PAYLOAD_MAX	0x48

static long jpd_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	unsigned int nr = _IOC_NR(cmd);
	struct wrap w;
	u32 *k;
	long ret;

	if (_IOC_TYPE(cmd) != 'i' || nr > 0xf)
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

/* any close takes the device down, whoever else still has it open */
static int jpd_release(struct inode *i, struct file *f)
{
	mutex_lock(&api);
	wait_getting(-1);
	if (inited)
		dev_deinit();
	mutex_unlock(&api);
	return 0;
}

static const struct file_operations jpd_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = jpd_ioctl,
	.release = jpd_release,
};

static struct miscdevice jpd_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "mi_jpd",
	.fops = &jpd_fops,
	.mode = 0660,
};

static int __init microcam_jpd_init(void)
{
	int r;

	BUILD_BUG_ON(sizeof(struct jpd_in) != 0x28 || sizeof(struct jpd_frame) != 0x80);
	BUILD_BUG_ON(offsetof(struct jpd_frame, size) != 0x74 || offsetof(struct jpd_frame, phy) != 0x40);
	BUILD_BUG_ON(sizeof(struct pass) != 0x98 || offsetof(struct pass, out_poll) != 0x2c ||
		     offsetof(struct pass, released) != 0x68 || offsetof(struct pass, tasks) != 0x8c);
	BUILD_BUG_ON(sizeof(struct dev_info) != 0x298 || offsetof(struct dev_info, sram) != 0x2c);
	BUILD_BUG_ON(sizeof(struct rec) != 0x50 || offsetof(struct rec, pa) != 0x20 || offsetof(struct rec, len) != 0x2c);
	BUILD_BUG_ON(sizeof(struct u_stream) != 0x28 || offsetof(struct u_stream, content) != 0x24);
	BUILD_BUG_ON(sizeof(struct u_in) != 0x18 || sizeof(struct u_out) != 0x28);
	/* mi_sys puts the device's file in it */
	dir = proc_mkdir("mi_modules/mi_jpd", NULL);
	if (!dir)
		return -ENOENT;
	r = misc_register(&jpd_dev);
	if (r) {
		proc_remove(dir);
		return r;
	}
	return 0;
}

static void __exit microcam_jpd_exit(void)
{
	misc_deregister(&jpd_dev);
	mutex_lock(&api);
	if (inited)
		dev_deinit();
	else if (sys)
		mi_sys_UnRegisterDev(sys);
	mutex_unlock(&api);
	proc_remove(dir);
}

module_init(microcam_jpd_init);
module_exit(microcam_jpd_exit);
MODULE_LICENSE("Dual MIT/GPL");
MODULE_DESCRIPTION("microcam: JPEG decoder (NJPD) driver in place of mi_jpd");
