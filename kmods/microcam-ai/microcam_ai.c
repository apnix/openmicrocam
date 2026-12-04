// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_ai: our audio input driver in place of the vendor mi_ai.ko of the YIZHAN 4K camera (SigmaStar SSC8836 /
 * Mercury6). The vendor's module: docs/firmware/components/audio.md §2.3, §3 («spec»); the codec side in mhal: §5.
 *
 * Interface: the vendor one. `/dev/mi_ai` takes the same 18 ioctls in the same 16-byte wrapper with the same payloads,
 * checks and MI error codes (spec §2.3), so libmi_ai and any program written for it work unchanged; the 50 MI_AI_*
 * functions other kernel modules may call are exported as the vendor's are (spec §2.4, their kernel twins). Each of the
 * nine capture devices is an mi_sys device (module 4, 8 channels, one output port, spec §3.5) woken by an mi_sys timer at
 * half a frame time; each wake-up reads one period of interleaved DMA slots from mhal and gives every enabled channel its
 * share as one raw buffer (spec §3.6).
 *
 * It behaves as the vendor's module does, its faults included, and stands on the vendor's mhal and mi_sys alone.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/delay.h>
#include <linux/proc_fs.h>
#include <linux/string.h>
#include <linux/math64.h>
#include <linux/sched.h>
#include <microcam_linux.h>

MICROCAM_MEMZERO

/* ---- mhal AUDIO (mhal.ko; spec §5.3): 0 is success ---- */
struct pcm_cfg {		/* the capture or playback ring of one device */
	u32 rate, width;
	u16 channels;
	u8 interleaved, rsv0;
	void *va;
	u64 pa;
	u32 size, period, start, rsv1;
};
struct i2s_cfg { u32 mode, width, fmt, rate, mclk, four_wire, channels; };
int MHAL_AUDIO_Init(void *unused);
int MHAL_AUDIO_DeInit(void);
int MHAL_AUDIO_ConfigPcmIn(u16 dev, struct pcm_cfg *c);
int MHAL_AUDIO_ConfigI2sIn(u16 dev, struct i2s_cfg *c);
int MHAL_AUDIO_OpenPcmIn(u16 dev);
int MHAL_AUDIO_ClosePcmIn(u16 dev);
int MHAL_AUDIO_StartPcmIn(u16 dev);
int MHAL_AUDIO_StopPcmIn(u16 dev);
int MHAL_AUDIO_ReadDataIn(u16 dev, void *buf, u32 size, u8 block);
int MHAL_AUDIO_IsPcmInXrun(u16 dev);
int MHAL_AUDIO_GetPcmInCurrDataLen(u16 dev, u32 *len);
int MHAL_AUDIO_SetGainIn(u16 dev, s16 db, s8 ch);
int MHAL_AUDIO_SetAdcGain(u16 dev, s16 idx, s8 ch);
int MHAL_AUDIO_SetDmicGain(u16 dev, s16 gain, s8 ch);

/* ---- mi_sys (mi_sys-1-engine.md §2; mi_sys-2-interfaces.md §6, §7.5, §8) ---- */
struct dbg;
typedef int (*dbg_print)(struct dbg h, const char *fmt, ...);
struct dbg {			/* MI_SYS_DEBUG_HANDLE_t, passed by value */
	dbg_print print;
	void *file;
};
typedef int (*dump_fn)(struct dbg h, u32 dev, void *usr);
struct dumps { dump_fn dev, chn, in_port, out_port, help; };
typedef int (*cmd_fn)(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);

struct pass {			/* the pass callback table, 0x98 bytes (mi_sys-1-engine.md §2.3) */
	void *in_task[4];
	void *out_meta;
	int (*out_enqueue)(void *cmdq, u32 *task, void *usr);
	int (*out_barrier)(void *cmdq, u32 *task, void *usr);
	void *in_done[2];
	int (*out_check)(void *cmdq, u32 *task, u32 ms, void *usr);
	int (*out_dequeue)(void *cmdq, u32 *task, void *usr);
	int (*out_poll)(void *cmdq, u8 *conf, void *unused, void *usr);
	void *rest[23];
	u32 tasks;
	u16 rsv, timeout_ms;
	void *reset;
};
struct dev_info {		/* the registration record, 0x298 bytes (mi_sys-1-engine.md §2.2) */
	u32 mod, dev, in_ports, out_ports, chns, passes;
	u8 chn_heap, rsv0[3];
	u32 priority;
	u8 wake_per_chn, rsv1[3];
	void *inter_in, *inter_out, *sram, *sram_preempt, *sram_move;
	struct pass pass[4];
};
struct chnport { u32 mod, dev, chn, port; };
struct buf_info {		/* MI_SYS_BufInfo_t, 0x108 bytes, holding raw data */
	u64 pts;
	u32 side[2], kind;
	u8 eos, usr, rsv0[2];
	u32 seq;
	u8 drop, rsv1[3];
	u32 va, rsv2;
	u64 pa;
	u32 size, content;
	u8 eof, rsv3[7];
	u64 raw_seq;
	u8 rest[0xc0];
};
struct mmap_item { u8 gid, layer, miu, cma; u32 addr, size, align, type; };	/* config_tool.md §2.4 */

void *mi_sys_RegisterDev(struct dev_info *info, void *usr, struct dumps *dumps, struct proc_dir_entry *dir);
int mi_sys_UnRegisterDev(void *h);
int mi_sys_EnableChannel(void *h, u32 chn);
int mi_sys_DisableChannel(void *h, u32 chn);
int mi_sys_EnableOutputPort(void *h, u32 chn, u32 pass, u32 port);
int mi_sys_DisableOutputPort(void *h, u32 chn, u32 pass, u32 port);
int mi_sys_NotifyWakeupISREvent(void *h, u32 pass);
int mi_sys_RegisterHwTimer(void *h, void (*cb)(void *), void *arg, u32 period_ms, u32 *slot);
int mi_sys_UnRegisterHwTimer(void *h, u32 slot);
int mi_sys_EnableTimer(void *h, u32 slot);
int mi_sys_DisableTimer(void *h, u32 slot);
int mi_sys_PrivateDevChnHeapAlloc(void *h, u32 chn, const char *heap, const char *owner, u32 size, u64 *pa, u8 top);
int mi_sys_PrivateDevChnHeapFree(void *h, u32 chn, u64 pa);
void *mi_sys_Vmap(u64 pa, u32 size, u8 cached);
void mi_sys_UnVmap(void *va);
int MI_SYSCFG_GetMmapInfo(const char *name, struct mmap_item **out);
int mi_sys_GetCurPts(u64 *pts);
int mi_sys_RegistCommand(const char *cmd, u32 argc, cmd_fn fn, void *h);
int mi_sys_ChnOutputPortGetBufPa(struct chnport *cp, struct buf_info *b, s32 *h, u32 flags);
int mi_sys_ChnOutputPortPutBufPa(s32 h);
int mi_sys_ChnOutputPortPutBuf(s32 h);

/* ---- the user ABI (spec §2.1–§2.3) ---- */
#define E(x) ((int)(0xA0042000u | (x)))
#define E_DEVID		E(0x01)
#define E_CHNID		E(0x02)
#define E_PARAM		E(0x03)
#define E_NULL		E(0x06)
#define E_NOT_CONFIG	E(0x07)
#define E_SUPPORT	E(0x08)
#define E_NOMEM		E(0x0C)
#define E_EMPTY		E(0x0D)
#define E_NO_FD		E(0x10)
#define E_BUSY		E(0x12)
#define E_NOT_ENABLED	E(0x17)

#define MOD_AI		4
#define DEVS		9
#define CHNS		8
#define NOTHING		0x1c	/* the poll's «no task now» */
#define NOT_OPEN	0x13	/* the poll's «the device's ring is not set up» */

struct u_attr {			/* MI_AUDIO_Attr_t, 0x34 bytes */
	u32 rate, width, mode, sound, frm_num, pt_num, codec_chn, chn_cnt;
	u32 i2s_fmt, mclk;
	u8 sync, rsv[3];
	u32 tdm_slots, i2s_width;
};
struct u_param { u8 on, rsv; s16 front, rear; u16 rsv1; u32 rsv2; };	/* MI_AI_ChnParam_t, 12 bytes */
struct u_frame {		/* MI_AUDIO_Frame_t, 0x120 bytes */
	u32 width, sound;
	void *va[16];
	u64 pts;
	u32 seq;
	u32 len[16];
	u32 pool[2];
	void *src_va[16];
	u32 src_len[16];
};
struct u_aec { struct u_frame ref; u8 valid, rsv[3]; } __packed __aligned(4);				/* MI_AUDIO_AecFrame_t */

enum { MONO, STEREO, QUEUE };
enum { SLOT_DATA = 1, SLOT_ECHO = 2, SLOT_PAD = 3 };

/* ---- state ---- */
struct ai_chn {
	bool on;
	u32 id;
	struct u_param param;	/* as SetChnParam gave it; SetVqeVolume's volume is its front gain */
	bool has_ref;		/* SetExtAecChn: `ref`'s data follows this channel's */
	u32 ref;
	bool is_ref;		/* another channel's reference: no buffers of its own */
	u32 reads;		/* buffers filled since its enable */
	u64 seq;		/* buffers given out */
	u8 mute;		/* only kept: the library zeroes the data */
};

struct ai_dev {
	u32 id;
	bool on, attr_set;
	struct u_attr a;
	struct ai_chn c[CHNS];
	void *sys;		/* the mi_sys device, while enabled */
	u32 timer;
	u8 *tmp;		/* one period as mhal gives it, every DMA slot interleaved */
	u32 tmp_size;
	u64 dma_pa;
	void *dma_va;
	u32 dma_size;
	bool dma_mapped_region;	/* the ring came from the mmap table's E_MMAP_ID_AI */
	bool pcm_set, pcm_open, pcm_started;
	bool capturing;		/* the first period was asked for */
	u32 cursor;		/* the channel the next task is for */
	u64 period_pts;
	bool fresh;
	u32 out_size;		/* one channel's buffer for the period in `tmp` */
	struct mutex lock;	/* the device, for the ioctls and mi_sys's callbacks */
	/* the proc dumps (spec §3.8) */
	bool dumping;
	struct file *chn_file[CHNS];
	loff_t chn_pos[CHNS];
	bool slot_dumping;
	struct file *slot_file[CHNS];
	loff_t slot_pos[CHNS];
	u32 slot_periods, slot_bytes;
};

static int dma_size_param;
module_param_named(DmaBufferSize, dma_size_param, int, 0444);
static int thread_priority = 98;
module_param_named(ThreadPriority, thread_priority, int, 0444);

static DEFINE_MUTEX(api);	/* serialises the ioctls and the exported calls (the vendor's module mutex) */
static struct ai_dev devs[DEVS];
static int users;		/* first-user setup done while non-zero */
static struct proc_dir_entry *dir;
static u32 dump_serial;

static const char *const dev_names[DEVS] = {
	"ADC0/1", "Dmic", "I2sRx", "LineIn", "ADC2/3", "ADC0/1/2/3", "Dmic(DMA2)", "I2sRx(DMA2)", "Amic+Dmic",
};

static bool is_amic(u32 d) { return d == 0 || d == 3 || d == 4 || d == 5; }
static bool is_dmic(u32 d) { return d == 1 || d == 6; }
static bool is_i2s(u32 d) { return d == 2 || d == 7; }
static bool tdm(const struct u_attr *a) { return a->mode == 2 || a->mode == 3; }

/* the PCM channel count mhal sees: two per MI channel in stereo */
static u32 pcm_channels(const struct u_attr *a)
{
	if (a->sound == STEREO)
		return (a->chn_cnt & 0x7fff) * 2;
	return a->sound == MONO || a->sound == QUEUE ? (u16)a->chn_cnt : 0;
}

static u32 sample_bytes(const struct u_attr *a)
{
	return a->width == 0 ? 2 : a->width == 1 ? 4 : 0;
}

/* ---- the attribute rules (spec §3.2, §3.4) ---- */

static bool one_of(u32 n, const u8 *set, int k)
{
	while (k--)
		if (n == set[k])
			return true;
	return false;
}

/* the channel counts a device takes in a sound mode */
static bool chn_count_ok(u32 d, const struct u_attr *a)
{
	static const u8 one[] = { 1 }, two[] = { 2 }, four[] = { 4 }, eight[] = { 8 };
	static const u8 one_two[] = { 1, 2 }, to_four[] = { 1, 2, 4 }, tdm_set[] = { 2, 4, 8 };
	const u8 *set = NULL;
	int k = 0;
	bool stereo = a->sound == STEREO;

	if (!a->chn_cnt || (a->sound != MONO && a->sound != QUEUE && !stereo))
		return false;
	if (d == 0 || d == 3 || d == 4)
		set = stereo ? one : one_two, k = stereo ? 1 : 2;
	else if (is_dmic(d))
		set = stereo ? one_two : to_four, k = stereo ? 2 : 3;
	else if (is_i2s(d) && a->mode < 2)
		set = stereo ? one : two, k = 1;
	else if (is_i2s(d) && tdm(a))
		set = stereo ? to_four : tdm_set, k = 3;
	else if (d == 5)
		set = stereo ? two : four, k = 1;
	else if (d == 8)
		set = stereo ? four : eight, k = 1;
	return set && one_of(a->chn_cnt, set, k);
}

static bool i2s_attr_ok(const struct u_attr *a)
{
	if (a->mode >= 4)
		return false;
	if (a->rate != 8000 && a->rate != 16000 && a->rate != 32000 && a->rate != 48000)
		return false;
	if (tdm(a) && a->tdm_slots != 4 && a->tdm_slots != 8)
		return false;
	return a->i2s_width == 0 || a->i2s_width == 2;
}

/* ---- the DMA slot layout (spec §3.6) ---- */
struct slots { u32 total, data, echo, pad; u32 type[8]; };

static void slot_layout(const struct ai_dev *d, struct slots *s)
{
	static const u8 amic4[8] = { 1, 1, 1, 1, 2, 2, 3, 3 }, dmic4[8] = { 3, 3, 2, 2, 1, 1, 1, 1 };
	u32 n, i;

	memset(s, 0, sizeof(*s));
	if (d->a.sound == STEREO)
		n = d->a.chn_cnt * 2;
	else if (d->a.sound == MONO || d->a.sound == QUEUE)
		n = d->a.chn_cnt;
	else
		return;
	if ((is_amic(d->id) || is_dmic(d->id)) && n == 2) {
		*s = (struct slots){ 4, 2, 2, 0, { 1, 1, 2, 2 } };
	} else if ((is_amic(d->id) || is_dmic(d->id)) && n == 4) {
		*s = (struct slots){ 8, 4, 2, 2 };
		for (i = 0; i < 8; i++)
			s->type[i] = is_amic(d->id) ? amic4[i] : dmic4[i];
		if (is_dmic(d->id))
			s->pad = 2;
	} else if ((is_amic(d->id) || is_dmic(d->id)) && n == 1) {
		*s = (struct slots){ 2, 1, 1, 0, { 1, 2 } };
	} else if ((is_i2s(d->id) && (n == 2 || n == 4 || n == 8)) || (d->id == 8 && n == 8)) {
		s->total = s->data = n;
		for (i = 0; i < n; i++)
			s->type[i] = SLOT_DATA;
	}
}

/* the index of the k-th slot of a type in a sample frame; 0 when there is none */
static u32 slot_index(const struct slots *s, u32 type, u32 k)
{
	u32 i;

	for (i = 0; i < 8; i++)
		if (s->type[i] == type && !k--)
			return i;
	return 0;
}

/* a channel's buffer: `data` blocks of its own samples, then `ref` blocks of echo reference (spec §3.6) */
static void chn_split(const struct ai_dev *d, u32 c, u32 *data, u32 *ref)
{
	u32 n;

	*data = *ref = 0;
	switch (d->a.sound) {
	case MONO: *data = 1, n = d->a.chn_cnt; break;
	case STEREO: *data = 2, n = d->a.chn_cnt * 2; break;
	case QUEUE: *data = n = d->a.chn_cnt; break;
	default: n = 0;
	}
	if (d->a.sound == MONO && d->c[c].has_ref) {
		*ref = 1;
		return;
	}
	if (is_amic(d->id) || is_dmic(d->id))
		*ref = (n == 2 || n == 4) ? 2 : n == 1 ? 1 : 0;
}

/* ---- the capture ring (spec §3.5) ---- */

static void timer_fired(void *arg)
{
	struct ai_dev *d = arg;

	mi_sys_NotifyWakeupISREvent(d->sys, 0);
}

static int pcm_close(struct ai_dev *d, bool stop)
{
	int r;

	if (stop && d->pcm_started) {
		r = MHAL_AUDIO_StopPcmIn(d->id);
		if (r)
			return r;
	}
	if (stop)
		d->pcm_started = false;
	r = MHAL_AUDIO_ClosePcmIn(d->id);
	if (!r)
		d->pcm_open = false;
	return r;
}

static void ring_free(struct ai_dev *d)
{
	if (d->dma_va)
		mi_sys_UnVmap(d->dma_va);
	d->dma_va = NULL;
	if (!d->dma_mapped_region && d->dma_pa)
		mi_sys_PrivateDevChnHeapFree(d->sys, 0, d->dma_pa);
	d->dma_pa = 0;
	d->dma_mapped_region = false;
}

static int ring_alloc(struct ai_dev *d)
{
	struct mmap_item *region = NULL;
	u32 bps = d->a.width == 0 ? 2 : d->a.width == 1 ? 4 : 0, need;
	char owner[64];

	if (dma_size_param && !(dma_size_param & 0xfff)) {
		d->dma_size = dma_size_param;
	} else {
		need = (d->a.rate * bps + 1) * 8;
		d->dma_size = need >= 0x40000 ? 0x40000 : need >= 0x20000 ? 0x20000 : 0x10000;
	}
	MI_SYSCFG_GetMmapInfo("E_MMAP_ID_AI", &region);
	if (region && region->size >= d->dma_size) {
		d->dma_pa = region->addr;
		d->dma_mapped_region = true;
	} else {
		snprintf(owner, sizeof(owner), "ai-Dev%d-dma", d->id);
		if (mi_sys_PrivateDevChnHeapAlloc(d->sys, 0, NULL, owner, d->dma_size, &d->dma_pa, 0))
			return E_BUSY;
	}
	d->dma_va = mi_sys_Vmap(d->dma_pa, d->dma_size, 0);
	if (!d->dma_va) {
		ring_free(d);
		return E_BUSY;
	}
	memset(d->dma_va, 0, d->dma_size);
	return 0;
}

static int pcm_open(struct ai_dev *d)
{
	struct pcm_cfg pc;
	struct i2s_cfg ic;
	u32 ch = pcm_channels(&d->a);
	int r;

	if (d->a.rate != 8000 && d->a.rate != 16000 && d->a.rate != 32000 && d->a.rate != 48000)
		return -EINVAL;
	if (d->a.width != 0)
		return -EINVAL;
	d->pcm_set = true;
	pc = (struct pcm_cfg){
		.rate = d->a.rate, .width = d->a.width, .channels = ch, .interleaved = 1, .va = d->dma_va,
		.pa = d->dma_pa, .size = d->dma_size, .period = (u16)ch * sample_bytes(&d->a) * d->a.pt_num,
	};
	r = MHAL_AUDIO_ConfigPcmIn(d->id, &pc);
	if (r)
		return r;
	if (is_i2s(d->id)) {
		ic = (struct i2s_cfg){
			.mode = d->a.mode, .width = d->a.i2s_width == 2, .fmt = d->a.i2s_fmt, .rate = d->a.rate,
			.mclk = d->a.mclk, .four_wire = d->a.sync == 1,
			.channels = tdm(&d->a) ? (u16)d->a.tdm_slots : max_t(u16, ch, 2),
		};
		r = MHAL_AUDIO_ConfigI2sIn(d->id, &ic);
		if (r)
			return r;
	}
	r = MHAL_AUDIO_OpenPcmIn(d->id);
	if (!r)
		d->pcm_open = true;
	return r;
}

/* half a frame time in ms, at least 1: the timer that wakes the device's worker */
static u32 timer_period(const struct ai_dev *d)
{
	u64 ns = (u64)d->a.pt_num * 1000000000ull;
	u32 ms;

	if (d->a.sound == QUEUE)
		ns = div_u64(ns, d->a.rate);
	else if (d->a.sound == MONO || d->a.sound == STEREO)
		ns = div_u64(div_u64(ns, d->a.rate), d->a.chn_cnt);
	else
		return 1;
	ms = div_u64(ns, 2000000);
	return ms ? ms : 1;
}

static int cmd_volume(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);
static int cmd_dump(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);
static int cmd_dump_slots(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);
static int out_poll(void *cmdq, u8 *conf, void *unused, void *usr);
static int out_enqueue(void *cmdq, u32 *task, void *usr);
static int out_barrier(void *cmdq, u32 *task, void *usr) { return 0; }
static int out_check(void *cmdq, u32 *task, u32 ms, void *usr) { return 1; }
static int out_dequeue(void *cmdq, u32 *task, void *usr) { return 1; }
static struct dumps dumps;

static int sys_register(struct ai_dev *d)
{
	struct dev_info *info = kzalloc(sizeof(*info), GFP_KERNEL);

	if (!info)
		return E_BUSY;
	info->mod = MOD_AI;
	info->dev = d->id;
	info->out_ports = 1;
	info->chns = CHNS;
	info->passes = 1;
	info->priority = thread_priority;
	info->pass[0].out_enqueue = out_enqueue;
	info->pass[0].out_barrier = out_barrier;
	info->pass[0].out_check = out_check;
	info->pass[0].out_dequeue = out_dequeue;
	info->pass[0].out_poll = out_poll;
	d->sys = mi_sys_RegisterDev(info, d, &dumps, dir);
	kfree(info);
	if (!d->sys)
		return E_BUSY;
	mi_sys_RegistCommand("set_ai_volume", 3, cmd_volume, d->sys);
	mi_sys_RegistCommand("dump", 2, cmd_dump, d->sys);
	mi_sys_RegistCommand("dump_mhal_chn", 2, cmd_dump_slots, d->sys);
	return 0;
}

static void files_close(struct file **f, int n)
{
	while (n--) {
		if (f[n])
			filp_close(f[n], NULL);
		f[n] = NULL;
	}
}

/* ---- the device calls (spec §3.4, §3.5), under `api` ---- */

static int set_attr(u32 dev, struct u_attr *a)
{
	struct ai_dev *d;

	if (dev >= DEVS)
		return E_DEVID;
	if (!a)
		return E_NULL;
	d = &devs[dev];
	if (d->on)
		return E_SUPPORT;
	if (a->rate != 8000 && a->rate != 16000 && a->rate != 32000 && a->rate != 48000)
		return E_PARAM;
	if (a->width != 0 || !a->pt_num)
		return E_PARAM;
	if (is_i2s(dev) && !i2s_attr_ok(a))
		return E_PARAM;
	if (!chn_count_ok(dev, a))
		return E_PARAM;
	d->id = dev;
	d->a = *a;
	d->attr_set = true;
	return 0;
}

static int get_attr(u32 dev, struct u_attr *a)
{
	if (dev >= DEVS)
		return E_DEVID;
	if (!a)
		return E_NULL;
	*a = devs[dev].a;
	return 0;
}

static void counters_clear(struct ai_dev *d)
{
	u32 c;

	for (c = 0; c < d->a.chn_cnt && c < CHNS; c++)
		d->c[c].seq = 0;
}

static int dev_enable(u32 dev)
{
	struct ai_dev *d;
	u32 size;
	int r;

	if (dev >= DEVS)
		return E_DEVID;
	d = &devs[dev];
	if (!d->attr_set)
		return E_NOT_CONFIG;
	if (d->on)
		return 0;
	mutex_lock(&d->lock);
	size = d->a.pt_num * (d->a.width == 0 ? 16 : d->a.width == 1 ? 32 : 0);
	d->tmp = kzalloc(size, GFP_KERNEL);
	d->tmp_size = d->tmp ? size : 0;
	mutex_unlock(&d->lock);
	if (!d->tmp)
		return E_NOMEM;
	r = sys_register(d);
	if (r)
		goto no_sys;
	mutex_lock(&d->lock);
	r = ring_alloc(d);
	if (r) {
		mutex_unlock(&d->lock);
		goto no_ring;
	}
	r = pcm_open(d);
	mutex_unlock(&d->lock);
	if (r)
		goto no_pcm;
	r = mi_sys_RegisterHwTimer(d->sys, timer_fired, d, timer_period(d), &d->timer);
	if (!r)
		r = mi_sys_EnableTimer(d->sys, d->timer);
	if (r)
		goto no_timer;
	mutex_lock(&d->lock);
	d->cursor = 0;
	d->capturing = false;
	d->on = true;
	counters_clear(d);
	d->dumping = d->slot_dumping = false;
	mutex_unlock(&d->lock);
	return 0;
no_timer:
	pcm_close(d, false);
no_pcm:
	mutex_lock(&d->lock);
	ring_free(d);
	mutex_unlock(&d->lock);
no_ring:
	mi_sys_UnRegisterDev(d->sys);
	d->sys = NULL;
no_sys:
	mutex_lock(&d->lock);
	kfree(d->tmp);
	d->tmp = NULL;
	d->tmp_size = 0;
	mutex_unlock(&d->lock);
	return E_BUSY;
}

static int dev_disable(u32 dev)
{
	struct ai_dev *d;
	u32 c;
	int r;

	if (dev >= DEVS)
		return E_DEVID;
	d = &devs[dev];
	if (!d->on)
		return 0;
	for (c = 0; c < CHNS; c++)
		if (d->c[c].on)
			return E_BUSY;
	if (!mi_sys_DisableTimer(d->sys, d->timer))
		mi_sys_UnRegisterHwTimer(d->sys, d->timer);
	d->timer = 0;
	mutex_lock(&d->lock);
	if (!pcm_close(d, true))
		d->pcm_started = false;
	ring_free(d);
	kfree(d->tmp);
	d->tmp = NULL;
	d->tmp_size = 0;
	mutex_unlock(&d->lock);
	r = mi_sys_UnRegisterDev(d->sys);
	mutex_lock(&d->lock);
	d->sys = NULL;
	if (d->slot_dumping)
		files_close(d->slot_file, CHNS);
	d->slot_dumping = false;
	d->on = false;
	d->capturing = false;
	d->period_pts = 0;
	counters_clear(d);
	mutex_unlock(&d->lock);
	return r;
}

/* the checks every channel call starts with: the device, then the channel against the attribute's count */
static int chn_check(u32 dev, u32 c)
{
	if (dev >= DEVS)
		return E_DEVID;
	if (!devs[dev].a.chn_cnt || (s32)c < 0 || c >= devs[dev].a.chn_cnt)
		return E_CHNID;
	return 0;
}

static int chn_enable(u32 dev, u32 c)
{
	struct ai_dev *d = &devs[dev];
	int r = chn_check(dev, c);

	if (r)
		return r;
	if (c && d->a.sound == QUEUE)
		return E_PARAM;
	if (!d->on)
		return E_NOT_ENABLED;
	if (d->c[c].on)
		return 0;
	r = mi_sys_EnableChannel(d->sys, c);
	if (!r)
		r = mi_sys_EnableOutputPort(d->sys, c, 0, 0);
	if (r)
		return r;
	mutex_lock(&d->lock);
	d->c[c].on = true;
	d->c[c].id = c;
	d->c[c].reads = 0;
	d->c[c].seq = 0;
	mutex_unlock(&d->lock);
	return 0;
}

static int chn_disable(u32 dev, u32 c)
{
	struct ai_dev *d = &devs[dev];
	int r = chn_check(dev, c);

	if (r)
		return r;
	if (!d->on)
		return E_NOT_ENABLED;
	if (!d->c[c].on)
		return 0;
	r = mi_sys_DisableChannel(d->sys, c);
	if (!r)
		r = mi_sys_DisableOutputPort(d->sys, c, 0, 0);
	if (r)
		return r;
	mutex_lock(&d->lock);
	d->c[c].on = false;
	d->c[c].seq = 0;
	mutex_unlock(&d->lock);
	return 0;
}

static int clr_attr(u32 dev)
{
	if (dev >= DEVS)
		return E_DEVID;
	if (devs[dev].on)
		return E_BUSY;
	devs[dev].attr_set = false;
	memset(&devs[dev].a, 0, sizeof(devs[dev].a));
	return 0;
}

/* ---- gains (spec §3.7) ---- */

/* the mhal channels of an MI channel: one in mono and queue, two in stereo */
static void mhal_chns(const struct ai_dev *d, u32 c, u32 *from, u32 *to)
{
	if (d->a.sound == MONO || d->a.sound == QUEUE)
		*from = c, *to = c + 1;
	else if (d->a.sound == STEREO)
		*from = 2 * c, *to = 2 * c + 2;
	else
		*from = *to = 0;
}

static bool rear_ok(s16 db) { return (u16)(db + 60) <= 90; }

/* Apply the gain to every mhal channel and report any failure. */
static int gains_apply(struct ai_dev *d, u32 from, u32 to, s16 front, const s16 *rear)
{
	int bad = 0;
	u32 ch;

	for (ch = from; ch < to; ch++) {
		if (is_dmic(d->id) || (d->id == 8 && ch >= 4 && ch < 8)) {
			bad |= MHAL_AUDIO_SetDmicGain(d->id, front, d->id == 8 ? ch - 4 : ch);
		} else if (is_amic(d->id) || d->id == 8) {
			bad |= MHAL_AUDIO_SetAdcGain(d->id, front, ch);
			if (rear)
				bad |= MHAL_AUDIO_SetGainIn(d->id, *rear, ch);
		}
	}
	return bad ? E_BUSY : 0;
}

/* the front gain's range on mhal channel `ch`: Amic 0–21, LineIn 0–7, DMIC 0–4 */
static u16 front_max(u32 dev, u32 ch)
{
	if (dev == 3)
		return 7;
	if (is_dmic(dev) || (dev == 8 && ch >= 4))
		return 4;
	return 21;
}

static int set_param(u32 dev, u32 c, struct u_param *p)
{
	struct ai_dev *d = &devs[dev];
	u32 from, to, ch;
	int r = chn_check(dev, c);

	if (r)
		return r;
	if (!p)
		return E_NULL;
	if (!d->on)
		return E_NOT_ENABLED;
	if (p->on != 1)
		return 0;
	mhal_chns(d, c, &from, &to);
	if (!is_i2s(dev)) {
		for (ch = from; ch < to; ch++) {
			if ((u16)p->front > front_max(dev, ch))
				return E_PARAM;
			if (!is_dmic(dev) && !(dev == 8 && ch >= 4) && !rear_ok(p->rear))
				return E_PARAM;
		}
		r = gains_apply(d, from, to, p->front, &p->rear);
		if (r)
			return r;
	}
	d->c[c].param.on = p->on;
	d->c[c].param.front = p->front;
	d->c[c].param.rear = p->rear;
	return 0;
}

static int get_param(u32 dev, u32 c, struct u_param *p)
{
	struct ai_dev *d = &devs[dev];
	int r = chn_check(dev, c);

	if (r)
		return r;
	if (!p)
		return E_NULL;
	if (!d->on)
		return E_NOT_ENABLED;
	*p = d->c[c].param;
	return 0;
}

static int set_volume(u32 dev, u32 c, u32 vol)
{
	struct ai_dev *d = &devs[dev];
	u32 from, to, ch;
	int r = chn_check(dev, c);

	if (r)
		return r;
	if (!d->on)
		return E_NOT_ENABLED;
	mhal_chns(d, c, &from, &to);
	if (!is_i2s(dev)) {
		for (ch = from; ch < to; ch++)
			if (vol > front_max(dev, ch))
				return E_PARAM;
		r = gains_apply(d, from, to, (s16)vol, NULL);
		if (r)
			return r;
	}
	d->c[c].param.front = (s16)vol;
	return 0;
}

static int get_volume(u32 dev, u32 c, s32 *vol)
{
	int r = chn_check(dev, c);

	if (r)
		return r;
	if (!vol)
		return E_NULL;
	if (!devs[dev].on)
		return E_NOT_ENABLED;
	*vol = devs[dev].c[c].param.front;
	return 0;
}

static int set_ext_aec(u32 dev, u32 c, u32 ref)
{
	struct ai_dev *d;

	if (dev >= DEVS)
		return E_DEVID;
	d = &devs[dev];
	if (d->a.sound != MONO)
		return E_PARAM;
	if (!d->a.chn_cnt || c >= d->a.chn_cnt || ref >= d->a.chn_cnt)
		return E_CHNID;
	if (!d->on)
		return E_NOT_ENABLED;
	mutex_lock(&d->lock);
	d->c[c].has_ref = true;
	d->c[c].ref = ref;
	d->c[ref].is_ref = true;
	mutex_unlock(&d->lock);
	return 0;
}

static int set_mute(u32 dev, u32 c, u8 on)
{
	int r = chn_check(dev, c);

	if (!r)
		devs[dev].c[c].mute = on;
	return r;
}

static int get_mute(u32 dev, u32 c, u8 *on)
{
	int r = chn_check(dev, c);

	if (r)
		return r;
	if (!on)
		return E_NULL;
	*on = devs[dev].c[c].mute;
	return 0;
}

static int data_info(u32 dev, u32 c, u32 *data, u32 *ref)
{
	int r = chn_check(dev, c);

	if (r)
		return r;
	if (!data || !ref)
		return E_NULL;
	chn_split(&devs[dev], c, data, ref);
	return 0;
}

/* ---- the first user's setup and the last user's teardown (spec §3.1) ---- */

/*
 * 0 dB on every input: each analog pair (devices 0 and 4) gets its ADC stage on both inputs, then its digital stage,
 * then the four DMIC channels theirs. The stages are separate registers, so the order is ours. The first failure stops
 * the setup.
 */
static int gains_zero(void)
{
	static const u8 pairs[] = { 0, 4 };
	int r = 0;
	u32 p;
	s8 ch;

	for (p = 0; p < ARRAY_SIZE(pairs) && !r; p++) {
		for (ch = 0; ch < 2 && !r; ch++)
			r = MHAL_AUDIO_SetAdcGain(pairs[p], 2, ch);
		for (ch = 0; ch < 2 && !r; ch++)
			r = MHAL_AUDIO_SetGainIn(pairs[p], 0, ch);
	}
	for (ch = 0; ch < 4 && !r; ch++)
		r = MHAL_AUDIO_SetDmicGain(1, 0, ch);
	return r;
}

static int users_up(void)
{
	int r;
	s8 ch;
	u32 i;

	if (users == INT_MAX)
		return -EOVERFLOW;
	if (users++)
		return 0;
	for (i = 0; i < DEVS; i++) {
		struct ai_dev *d = &devs[i];

		memset(d, 0, sizeof(*d));
		d->id = i;
		mutex_init(&d->lock);
		for (ch = 0; ch < CHNS; ch++)
			d->c[ch].id = ch;
	}
	r = MHAL_AUDIO_Init(NULL);
	if (r) {
		users--;
		return r;
	}
	r = gains_zero();
	if (r) {
		MHAL_AUDIO_DeInit();
		users--;
	}
	return r;
}

static int users_down(void)
{
	int r = 0;
	u32 i, c;

	if (!users || --users)
		return 0;
	for (i = 0; i < DEVS; i++) {
		struct ai_dev *d = &devs[i];

		for (c = 0; c < CHNS; c++)
			if (d->c[c].on)
				r = chn_disable(i, c);
		if (d->on)
			r = dev_disable(i);
		if (d->dumping)
			files_close(d->chn_file, CHNS);
		memset(d, 0, sizeof(*d));
		d->id = i;
	}
	MHAL_AUDIO_DeInit();
	return r;
}

/* ---- the worker: one period from mhal, then one task a channel (spec §3.6) ---- */

static void slots_dump(struct ai_dev *d, const struct slots *s, u32 bytes)
{
	u32 i, k, frames = bytes / (2 * s->total);
	const s16 *in = (const s16 *)d->tmp;

	for (i = 0; i < frames; i++)
		for (k = 0; k < s->total && k < CHNS; k++)
			if (d->slot_file[k]) {
				kernel_write(d->slot_file[k], (const char *)&in[i * s->total + k], 2, &d->slot_pos[k]);
			}
	d->slot_bytes += bytes / s->total;
	if (++d->slot_periods % 100 == 0)
		pr_info("microcam_ai: dumped %d periods (%d bytes)\n", d->slot_periods, d->slot_bytes);
}

static void xrun_recover(struct ai_dev *d)
{
	if (MHAL_AUDIO_IsPcmInXrun(d->id))
		MHAL_AUDIO_StartPcmIn(d->id);
}

/* the next period into `tmp`; false when mhal has none ready */
static bool period_fetch(struct ai_dev *d, const struct slots *s)
{
	u32 frame = s->total * sample_bytes(&d->a), period = d->a.pt_num * frame, avail = 0, data, ref;
	u64 now;
	int n;

	if (!d->capturing) {
		if (!d->pcm_started) {
			if (MHAL_AUDIO_StartPcmIn(d->id))
				return false;
			d->pcm_started = true;
		}
		d->capturing = true;
	} else if (!d->pcm_started) {
		return false;
	}
	chn_split(d, 0, &data, &ref);
	xrun_recover(d);
	if (MHAL_AUDIO_GetPcmInCurrDataLen(d->id, &avail) || !avail || avail < period + 2 * frame) {
		d->out_size = 0;
		xrun_recover(d);
		return false;
	}
	mi_sys_GetCurPts(&now);
	d->period_pts = now - div_u64(div_u64(div_u64((u64)(avail - period) * 1000000, sample_bytes(&d->a)),
					      s->total), d->a.rate);
	n = MHAL_AUDIO_ReadDataIn(d->id, d->tmp, period, 1);
	if (n <= 0) {
		xrun_recover(d);
		d->fresh = false;
		return false;
	}
	d->fresh = true;
	if (d->slot_dumping)
		slots_dump(d, s, n);
	d->out_size = (n / s->total) * (data + ref);
	return true;
}

static int out_poll(void *cmdq, u8 *conf, void *unused, void *usr)
{
	struct ai_dev *d = usr;
	struct slots s;
	u32 c, n;
	int ret = NOTHING;

	mutex_lock(&d->lock);
	if (!d->pcm_open || !d->tmp || !d->dma_va) {
		ret = NOT_OPEN;
		goto out;
	}
	if (!d->attr_set || !d->on)
		goto out;
	for (c = 0; c < d->a.chn_cnt && c < CHNS && !d->c[c].on; c++)
		;
	if (c == d->a.chn_cnt || c == CHNS)
		goto out;
	slot_layout(d, &s);
	for (n = 0; n <= CHNS; n++) {
		c = d->cursor;
		if (c == 0 && !period_fetch(d, &s)) {
			d->cursor = 0;
			goto out;
		}
		if (c != 0 && !d->pcm_started)
			goto out;
		/* the next channel; back to 0 when every one was served, and in queue mode after the one */
		d->cursor = d->a.sound == QUEUE || c + 1 >= d->a.chn_cnt ? 0 : c + 1;
		if (d->c[c].on && !d->c[c].is_ref) {
			/* port 0 of channel c wants a raw buffer of out_size bytes at the period's time */
			*(u32 *)conf = c;
			conf[4] = 1;
			*(u32 *)(conf + 0x18) = 0;
			*(u32 *)(conf + 0x1c) = 0x80000000;
			*(u64 *)(conf + 0x20) = d->period_pts;
			*(u32 *)(conf + 0x30) = d->out_size;
			ret = 0;
			goto out;
		}
	}
out:
	mutex_unlock(&d->lock);
	return ret;
}

/* the channel's share of the period in `tmp`, laid out as chn_split names it */
static void share_copy(struct ai_dev *d, u32 c, s16 *out, u32 size)
{
	const s16 *in = (const s16 *)d->tmp;
	struct slots s;
	u32 data, ref, per, frames, i, k, t;
	bool echo = !is_i2s(d->id);

	slot_layout(d, &s);
	chn_split(d, c, &data, &ref);
	if (!(data + ref) || !s.total)
		return;
	per = size / (data + ref) / 2;		/* samples in one block */
	frames = size / sample_bytes(&d->a) / (data + ref);
	for (i = 0; i < frames; i++) {
		t = i * s.total;
		switch (d->a.sound) {
		case MONO:
			out[i] = in[t + slot_index(&s, SLOT_DATA, c)];
			if (d->c[c].has_ref)
				out[per + i] = in[t + slot_index(&s, SLOT_DATA, d->c[c].ref)];
			else if (echo)
				for (k = 0; k < s.echo; k++)
					out[per * (k + 1) + i] = in[t + slot_index(&s, SLOT_ECHO, k)];
			break;
		case STEREO:
			out[2 * i] = in[t + slot_index(&s, SLOT_DATA, 2 * c)];
			out[2 * i + 1] = in[t + slot_index(&s, SLOT_DATA, 2 * c + 1)];
			if (echo) {
				out[2 * per + 2 * i] = in[t + slot_index(&s, SLOT_ECHO, 0)];
				out[2 * per + 2 * i + 1] = in[t + slot_index(&s, SLOT_ECHO, 1)];
			}
			break;
		case QUEUE:
			for (k = 0; k < data; k++)
				out[per * k + i] = in[t + slot_index(&s, SLOT_DATA, k)];
			if (d->id != 2)
				for (k = 0; k < ref; k++)
					out[per * (data + k) + i] = in[t + slot_index(&s, SLOT_ECHO, k)];
			break;
		}
	}
}

static void chn_dump(struct ai_dev *d, u32 c, const u8 *va, u32 size)
{
	u32 data, ref, per, k;

	chn_split(d, c, &data, &ref);
	per = size / (data + ref);
	if (d->a.sound == QUEUE) {
		for (k = 0; k < data && k < CHNS; k++)
			if (d->chn_file[k]) {
				kernel_write(d->chn_file[k], va + per * k, per, &d->chn_pos[k]);
			}
	} else if (d->chn_file[c]) {
		kernel_write(d->chn_file[c], va, per * data, &d->chn_pos[c]);
	}
}

/* 1 the buffer is filled, 3 the task is dropped */
static int out_enqueue(void *cmdq, u32 *task, void *usr)
{
	struct ai_dev *d = usr;
	struct buf_info *b = task ? (struct buf_info *)task[0xd] : NULL;
	u32 c = task ? task[0] : 0;
	int ret = 3;

	mutex_lock(&d->lock);
	if (!d->pcm_open || !d->tmp || !d->dma_va || !task || !b || c >= CHNS || !d->c[c].on)
		goto out;
	if (d->out_size != b->size)
		goto out;
	if ((d->a.sound == MONO && d->c[c].is_ref) || (d->a.sound == QUEUE && c != 0) || d->a.sound > QUEUE)
		goto out;
	d->c[c].reads++;
	share_copy(d, c, (s16 *)(uintptr_t)b->va, b->size);
	b->content = b->size;
	b->pts = d->period_pts;
	b->raw_seq = d->c[c].seq++;
	if (d->dumping)
		chn_dump(d, c, (u8 *)(uintptr_t)b->va, b->size);
	ret = 1;
out:
	mutex_unlock(&d->lock);
	return ret;
}

/* ---- /proc/mi_modules/mi_ai/mi_ai<dev> (spec §3.8) ---- */

static const char *attr_word(u32 v, const char *const *w, u32 n)
{
	return v < n ? w[v] : "not-set";
}

static int dump_dev(struct dbg h, u32 dev, void *usr)
{
	static const char *const widths[] = { "16bit", "24bit", "32bit" }, *const sounds[] = { "mono", "stereo", "queue" };
	static const char *const modes[] = { "i2s-mas", "i2s-sla", "tdm-mas", "tdm-sla" };
	static const char *const fmts[] = { "I2S-MSB", "LEFT-MSB" };
	static const char *const mclks[] = { "disable", "12.228M", "16.384M", "18.432M", "24.576M", "24M", "48M" };
	struct ai_dev *d = usr;
	u32 total = 0, c;

	for (c = 0; c < d->a.chn_cnt && c < CHNS; c++)
		if (d->c[c].on)
			total += d->c[c].reads;
	h.print(h, "\n======================================Private AI%d Info ======================================\n\n",
		dev);
	h.print(h, "-----Start AI Dev%d Attr---------------------------------------------------------------\n\n", dev);
	h.print(h, "AiDev       SampR  BitWidth  SoundMod  PtNumPerFrm  TotalReadFrmCnt  ChnCnt\n");
	h.print(h, "%-10s  %-5d  %-8s  %-8s  %-11d  %-15d  %-6d\n\n", dev_names[d->id], d->a.rate,
		attr_word(d->a.width, widths, 3), attr_word(d->a.sound, sounds, 3), d->a.pt_num, total, d->a.chn_cnt);
	h.print(h, "I2sMode   I2sMclk   I2sFmt    bI2sSync   TdmSlots   I2sBitWidth\n");
	h.print(h, "%-8s  %-8s  %-8s  %-8d   %-8d   %-11s\n\n", attr_word(d->a.mode, modes, 4),
		attr_word(d->a.mclk, mclks, 7), attr_word(d->a.i2s_fmt, fmts, 2), d->a.sync, d->a.tdm_slots,
		d->a.i2s_width == 0 ? "16bit" : d->a.i2s_width == 2 ? "32bit" : "known");
	h.print(h, "-----End AI Dev%d Attr---------------------------------------------------------------\n\n", dev);
	return 0;
}

static int dump_chn(struct dbg h, u32 dev, void *usr)
{
	struct ai_dev *d = usr;
	u32 c;

	for (c = 0; c < d->a.chn_cnt && c < CHNS; c++) {
		struct ai_chn *k = &d->c[c];

		h.print(h, "-----Start AI CHN%d STATUS------------------------------------------------------------\n\n",
			k->id);
		h.print(h, "AiDev       AiChn  bChnEnable  Volume      ReadFrmCnt  bMute\n");
		h.print(h, "%-10s  %-5d  %-10d  (%-4d,%-4d)  %-10d  %5d\n\n", dev_names[d->id], k->id, k->on,
			k->param.front, k->param.rear, k->reads, k->mute);
		h.print(h, "-----End AI Chn%d STATUS-------------------------------------------------------------\n\n",
			k->id);
	}
	return 0;
}

static int dump_none(struct dbg h, u32 dev, void *usr)
{
	return 0;
}

static int dump_help(struct dbg h, u32 dev, void *usr)
{
	h.print(h, "dump [Path] [ON/on/1, OFF/off/0];\t\tdump pcm data\n");
	h.print(h, "dump_mhal_chn [Path] [ON/on/1, OFF/off/0];\t\tdump pcm data\n");
	h.print(h, "set_ai_volume [ChnID] [Front Gain] [Rear Gain];\t\tSet AI volume");
	return 0;
}

static struct dumps dumps = { dump_dev, dump_chn, dump_none, dump_none, dump_help };

static bool word_on(const char *w)
{
	return !strcmp(w, "ON") || !strcmp(w, "on") || !strcmp(w, "1");
}

static bool word_off(const char *w)
{
	return !strcmp(w, "OFF") || !strcmp(w, "off") || !strcmp(w, "0");
}

static int file_open(struct dbg h, struct file **f, const char *path)
{
	h.print(h, "File:%s\n", path);
	*f = filp_open(path, O_CREAT | O_TRUNC | O_RDWR, 0644);
	if (IS_ERR(*f)) {
		*f = NULL;
		h.print(h, "Open Failed:%s\n", path);
		return E_PARAM;
	}
	return 0;
}

static const char *joined(const char *dirpath)
{
	size_t n = strlen(dirpath);

	return n && dirpath[n - 1] == '/' ? "" : "/";
}

/* dump <path> <on|off>: each enabled channel's buffers into <path>/Dev<d>_Chn<c>_<Mono|Stereo>_<n>.pcm */
static int cmd_dump(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct ai_dev *d = &devs[dev];
	char path[256];
	u32 c, n;
	int r = 0;

	if (!d->on) {
		h.print(h, "MI_AI Dev%d is disable. \n", dev);
		return E_NOT_ENABLED;
	}
	if (argc != 3) {
		h.print(h, "Illegal command format.\n");
		h.print(h, "dump [Path] [ON/on/1, OFF/off/0].\n");
		return E_SUPPORT;
	}
	mutex_lock(&d->lock);
	if (word_on(argv[2])) {
		if (d->dumping) {
			h.print(h, "MI_AI Dev%d is dumping. \n", dev);
			goto out;
		}
		n = d->a.chn_cnt;
		for (c = 0; c < n && c < CHNS && !r; c++) {
			if (d->a.sound != QUEUE && !d->c[c].on)
				continue;
			snprintf(path, sizeof(path), "%s%sDev%d_Chn%d_%s_%d.pcm", argv[1], joined(argv[1]), dev, c,
				 d->a.sound == STEREO ? "Stereo" : "Mono", dump_serial);
			r = file_open(h, &d->chn_file[c], path);
			d->chn_pos[c] = 0;
		}
		dump_serial++;
		if (r)
			files_close(d->chn_file, CHNS);
		else
			d->dumping = true;
	} else if (word_off(argv[2])) {
		if (!d->dumping)
			h.print(h, "MI_AI Dev%d is not dumping. \n", dev);
		files_close(d->chn_file, CHNS);
		d->dumping = false;
	} else {
		h.print(h, "dump [Path] [ON/OFF] ; Dump pcm data .\n");
	}
out:
	mutex_unlock(&d->lock);
	return r;
}

/* dump_mhal_chn <path> <on|off>: each DMA slot of every period into <path>/Dev<d>_Chn<k>_<n>.pcm */
static int cmd_dump_slots(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct ai_dev *d = &devs[dev];
	struct slots s;
	char path[256];
	u32 k;
	int r = 0;

	if (!d->on) {
		h.print(h, "MI_AI Dev%d is disable. \n", dev);
		return E_NOT_ENABLED;
	}
	if (argc != 3) {
		h.print(h, "Illegal command format.\n");
		h.print(h, "dump_mhal_chn [Path] [ON/on/1, OFF/off/0].\n");
		return E_SUPPORT;
	}
	mutex_lock(&d->lock);
	if (word_on(argv[2])) {
		if (d->slot_dumping) {
			h.print(h, "MI_AI Dev%d is dumping. \n", dev);
			goto out;
		}
		slot_layout(d, &s);
		for (k = 0; k < s.total && !r; k++) {
			snprintf(path, sizeof(path), "%s%sDev%d_Chn%d_%d.pcm", argv[1], joined(argv[1]), dev, k,
				 dump_serial);
			r = file_open(h, &d->slot_file[k], path);
			d->slot_pos[k] = 0;
		}
		dump_serial++;
		d->slot_periods = d->slot_bytes = 0;
		if (r)
			files_close(d->slot_file, CHNS);
		else
			d->slot_dumping = true;
	} else if (word_off(argv[2])) {
		if (!d->slot_dumping)
			h.print(h, "MI_AI Dev%d is not dumping. \n", dev);
		files_close(d->slot_file, CHNS);
		d->slot_dumping = false;
	} else {
		h.print(h, "dump_mhal_chn [Path] [ON/OFF] ; Dump pcm data .\n");
	}
out:
	mutex_unlock(&d->lock);
	return r;
}

/* set_ai_volume <chn> <front> <rear>: as SetChnParam with the gains enabled */
static int cmd_volume(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct ai_dev *d = &devs[dev];
	struct u_param p = { .on = 1 };
	unsigned long c;
	long front, rear;
	u32 from, to, ch;
	int r;

	if (argc != 4) {
		h.print(h, "Illegal command format.\n");
		h.print(h, "set_ai_volume [ChnID] [Foint Gain] [Rear Gain].\n");
		return E_SUPPORT;
	}
	if (!d->on) {
		h.print(h, "MI_AI Dev%d is disable.\n", dev);
		return E_NOT_ENABLED;
	}
	if (is_i2s(dev)) {
		h.print(h, "I2S_Rx doesn't support setting volume.\n");
		return E_SUPPORT;
	}
	if (kstrtoul(argv[1], 10, &c) || kstrtol(argv[2], 10, &front) || kstrtol(argv[3], 10, &rear))
		return E_PARAM;
	if (c >= d->a.chn_cnt) {
		h.print(h, "Illegal Ai ChnID.Dev%d Only support[0,%d]\n", dev, d->a.chn_cnt ? d->a.chn_cnt - 1 : 0);
		h.print(h, "set_ai_volume [ChnID] [Front Gain] [Rear Gain].\n");
		return E_CHNID;
	}
	p.front = front;
	p.rear = rear;
	mhal_chns(d, c, &from, &to);
	for (ch = from; ch < to; ch++)
		if ((u16)p.front > front_max(dev, ch) ||
		    (!is_dmic(dev) && !(dev == 8 && ch >= 4) && !rear_ok(p.rear)))
			return E_PARAM;
	r = gains_apply(d, from, to, p.front, &p.rear);
	if (r) {
		h.print(h, "Dev%d Chn%d failed to set the gain.\n", dev, (u32)c);
		return r;
	}
	d->c[c].param.front = p.front;
	d->c[c].param.rear = p.rear;
	return 0;
}

/* ---- the ioctls (spec §2.3) ---- */

/* the largest payload: SetPubAttr's */
#define PAYLOAD_MAX	0x38

/* Each opener holds an implicit reference and owns its explicit Init calls. */
struct opener {
	pid_t tgid;
	int files;
	int inits;
};
static struct opener openers[64];

static int dispatch(unsigned int nr, u32 *k)
{
	switch (nr) {
	case 0x00: return set_attr(k[0], (struct u_attr *)(k + 1));
	case 0x01: return get_attr(k[0], (struct u_attr *)(k + 1));
	case 0x02: return dev_enable(k[0]);
	case 0x03: return dev_disable(k[0]);
	case 0x04: return chn_enable(k[0], k[1]);
	case 0x05: return chn_disable(k[0], k[1]);
	case 0x06: return set_param(k[0], k[1], (struct u_param *)(k + 2));
	case 0x07: return get_param(k[0], k[1], (struct u_param *)(k + 2));
	case 0x08: return clr_attr(k[0]);
	case 0x09: return set_volume(k[0], k[1], k[2]);
	case 0x0a: return get_volume(k[0], k[1], (s32 *)(k + 2));
	case 0x0d: return set_ext_aec(k[0], k[1], k[2]);
	case 0x0e: *(u8 *)k = DEVS; return 0;
	case 0x0f: return set_mute(k[0], k[1], (u8)k[2]);
	case 0x10: return get_mute(k[0], k[1], (u8 *)(k + 2));
	case 0x11: return data_info(k[0], k[1], k + 2, k + 3);
	}
	return -EIO;
}

struct wrap { u32 len, pad; u64 ptr; };

static long ai_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	unsigned int nr = _IOC_NR(cmd), dir = _IOC_DIR(cmd);
	struct wrap w;
	u32 *k;
	long ret;

	if (_IOC_TYPE(cmd) != 'i' || nr > 0x11)
		return -EIO;
	if (cmd == _IO('i', 0x0b) || cmd == _IO('i', 0x0c)) {
		struct opener *o = f->private_data;

		mutex_lock(&api);
		ret = 0;
		if (nr == 0x0b) {
			ret = users_up();
			if (!ret)
				o->inits++;
		} else if (o->inits) {
			o->inits--;
			ret = users_down();
		}
		mutex_unlock(&api);
		return ret;
	}
	if (!arg)
		return -EINVAL;
	if (copy_from_user(&w, (void __user *)arg, sizeof(w)))
		return -EFAULT;
	if (w.len > _IOC_SIZE(cmd) || !(dir & (_IOC_READ | _IOC_WRITE)) || ((dir & _IOC_WRITE) && !w.len))
		return -EINVAL;
	k = kzalloc(max_t(u32, ALIGN(w.len, 8), PAYLOAD_MAX), GFP_KERNEL);
	if (!k)
		return -ENOMEM;
	if ((dir & _IOC_WRITE) && copy_from_user(k, (void __user *)(uintptr_t)w.ptr, w.len)) {
		kfree(k);
		return -EFAULT;
	}
	mutex_lock(&api);
	ret = dispatch(nr, k);
	mutex_unlock(&api);
	if ((dir & _IOC_READ) && copy_to_user((void __user *)(uintptr_t)w.ptr, k, w.len))
		ret = -EFAULT;
	kfree(k);
	return ret;
}

static int ai_open(struct inode *i, struct file *f)
{
	struct opener *o = NULL;
	int k, r = 0;

	mutex_lock(&api);
	for (k = 0; k < ARRAY_SIZE(openers) && !o; k++)
		if (openers[k].files && openers[k].tgid == current->tgid)
			o = &openers[k];
	for (k = 0; k < ARRAY_SIZE(openers) && !o; k++)
		if (!openers[k].files) {
			r = users_up();
			if (!r)
				o = &openers[k], o->tgid = current->tgid;
			break;
		}
	if (o) {
		o->files++;
		f->private_data = o;
	}
	mutex_unlock(&api);
	return r ? -EIO : o ? 0 : -EMFILE;
}

static int ai_release(struct inode *i, struct file *f)
{
	struct opener *o = f->private_data;

	mutex_lock(&api);
	if (!--o->files) {
		users -= o->inits;
		o->inits = 0;
		users_down();
	}
	mutex_unlock(&api);
	return 0;
}

static const struct file_operations ai_fops = {
	.owner = THIS_MODULE,
	.open = ai_open,
	.unlocked_ioctl = ai_ioctl,
	.release = ai_release,
};

static struct miscdevice ai_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "mi_ai",
	.fops = &ai_fops,
	.mode = 0660,
};

/* ---- the functions for other kernel modules (spec §2.4): the library's calls, made in the kernel ---- */

struct k_chn { bool on; s32 handle; void *va; u32 seq; };
struct k_dev { bool on, attr_set; struct u_attr a; struct k_chn c[CHNS]; struct mutex lock; };
static struct k_dev kdevs[DEVS];

#define LOCKED(call) ({ int __r; mutex_lock(&api); __r = (call); mutex_unlock(&api); __r; })

static int k_dev_check(s32 dev)
{
	return dev < 0 || dev >= DEVS ? E_DEVID : 0;
}

static int k_chn_check(s32 dev, s32 c)
{
	if (k_dev_check(dev))
		return E_DEVID;
	return !kdevs[dev].a.chn_cnt || c < 0 || c >= kdevs[dev].a.chn_cnt ? E_CHNID : 0;
}

/* the exported interface, the vendor's */
int MI_AI_InitDev(void *unused);
int MI_AI_DeInitDev(void);
int MI_AI_Init(void);
int MI_AI_DeInit(void);
int MI_AI_SetPubAttr(s32 dev, struct u_attr *a);
int MI_AI_GetPubAttr(s32 dev, struct u_attr *a);
int MI_AI_ClrPubAttr(s32 dev);
int MI_AI_Enable(s32 dev);
int MI_AI_Disable(s32 dev);
int MI_AI_EnableChn(s32 dev, s32 c);
int MI_AI_DisableChn(s32 dev, s32 c);
int MI_AI_GetFrame(s32 dev, s32 c, struct u_frame *f, struct u_aec *aec, s32 ms);
int MI_AI_ReleaseFrame(s32 dev, s32 c);
int MI_AI_SetChnParam(s32 dev, s32 c, struct u_param *p);
int MI_AI_GetChnParam(s32 dev, s32 c, struct u_param *p);
int MI_AI_SetVqeVolume(s32 dev, s32 c, s32 vol);
int MI_AI_GetVqeVolume(s32 dev, s32 c, s32 *vol);
int MI_AI_SetExtAecChn(s32 dev, s32 c, s32 ref);
int MI_AI_SetMute(s32 dev, s32 c, u8 on);
int MI_AI_GetMute(s32 dev, s32 c, u8 *on);

int MI_AI_InitDev(void *unused) { return 0; }
EXPORT_SYMBOL(MI_AI_InitDev);
int MI_AI_DeInitDev(void) { return 0; }
EXPORT_SYMBOL(MI_AI_DeInitDev);
int MI_AI_Init(void) { return LOCKED(users_up()); }
EXPORT_SYMBOL(MI_AI_Init);
int MI_AI_DeInit(void) { return LOCKED(users_down()); }
EXPORT_SYMBOL(MI_AI_DeInit);

int MI_AI_SetPubAttr(s32 dev, struct u_attr *a)
{
	int r = k_dev_check(dev);

	if (r)
		return r;
	if (!a)
		return E_NULL;
	mutex_lock(&kdevs[dev].lock);
	r = LOCKED(set_attr(dev, a));
	if (!r) {
		kdevs[dev].a = *a;
		kdevs[dev].attr_set = true;
	}
	mutex_unlock(&kdevs[dev].lock);
	return r;
}
EXPORT_SYMBOL(MI_AI_SetPubAttr);

int MI_AI_GetPubAttr(s32 dev, struct u_attr *a)
{
	struct u_attr got;
	int r = k_dev_check(dev);

	if (r)
		return r;
	r = LOCKED(get_attr(dev, &got));
	if (!r)
		*a = got;
	return r;
}
EXPORT_SYMBOL(MI_AI_GetPubAttr);

int MI_AI_ClrPubAttr(s32 dev) { return LOCKED(clr_attr(dev)); }
EXPORT_SYMBOL(MI_AI_ClrPubAttr);

int MI_AI_Enable(s32 dev)
{
	struct k_dev *d;
	int r = k_dev_check(dev);

	if (r)
		return r;
	d = &kdevs[dev];
	mutex_lock(&d->lock);
	r = LOCKED(dev_enable(dev));
	if (!r) {
		u32 c;

		d->on = true;
		for (c = 0; c < d->a.chn_cnt && c < CHNS; c++)
			d->c[c].seq = 0;
	}
	mutex_unlock(&d->lock);
	return r;
}
EXPORT_SYMBOL(MI_AI_Enable);

int MI_AI_Disable(s32 dev)
{
	struct k_dev *d;
	int r = k_dev_check(dev);

	if (r)
		return r;
	d = &kdevs[dev];
	mutex_lock(&d->lock);
	r = LOCKED(dev_disable(dev));
	if (!r) {
		memset(d->c, 0, sizeof(d->c));
		d->on = false;
	}
	mutex_unlock(&d->lock);
	return r;
}
EXPORT_SYMBOL(MI_AI_Disable);

int MI_AI_EnableChn(s32 dev, s32 c)
{
	int r = k_chn_check(dev, c);

	if (r)
		return r;
	mutex_lock(&kdevs[dev].lock);
	r = LOCKED(chn_enable(dev, c));
	if (!r)
		kdevs[dev].c[c] = (struct k_chn){ .on = true };
	mutex_unlock(&kdevs[dev].lock);
	return r;
}
EXPORT_SYMBOL(MI_AI_EnableChn);

int MI_AI_DisableChn(s32 dev, s32 c)
{
	int r = k_chn_check(dev, c);

	if (r)
		return r;
	mutex_lock(&kdevs[dev].lock);
	r = LOCKED(chn_disable(dev, c));
	if (!r)
		kdevs[dev].c[c] = (struct k_chn){ 0 };
	mutex_unlock(&kdevs[dev].lock);
	return r;
}
EXPORT_SYMBOL(MI_AI_DisableChn);

/* the block layout of the buffer, as the library describes it (spec §2.4 step 5, 7) */
static void frames_fill(const struct k_dev *d, u8 *va, u32 size, u32 data, u32 ref, bool mute, struct u_frame *f,
			struct u_aec *aec, u32 seq, u64 pts)
{
	u32 per = data + ref ? size / (data + ref) : 0, i;

	f->width = d->a.width;
	f->sound = d->a.sound;
	f->pts = pts;
	f->seq = seq;
	if (d->a.sound == MONO || d->a.sound == STEREO) {
		f->va[0] = f->src_va[0] = va;
		f->len[0] = f->src_len[0] = per * data;
		if (mute)
			memset(va, 0, per * data);
	} else if (d->a.sound == QUEUE) {
		for (i = 0; i < data && i < 16; i++) {
			f->va[i] = f->src_va[i] = va + per * i;
			f->len[i] = f->src_len[i] = per;
			if (mute)
				memset(va + per * i, 0, per);
		}
	}
	if (!aec)
		return;
	/* the header, the valid flag and the first eight blocks; the rest is the caller's */
	memset(aec->ref.va, 0, 8 * sizeof(aec->ref.va[0]));
	memset(aec->ref.len, 0, 8 * sizeof(aec->ref.len[0]));
	aec->valid = 0;
	aec->ref.width = d->a.width;
	aec->ref.sound = d->a.sound;
	aec->ref.pts = pts;
	aec->ref.seq = seq;
	if (!ref)
		return;
	aec->valid = 1;
	if (d->a.sound == MONO || d->a.sound == QUEUE) {
		for (i = 0; i < ref && i < 16; i++) {
			aec->ref.va[i] = va + per * (data + i);
			aec->ref.len[i] = per;
		}
	} else if (d->a.sound == STEREO) {
		for (i = 0; i < ref / 2 && i < 16; i++) {
			aec->ref.va[i] = va + per * data;
			aec->ref.len[i] = per * ref;
		}
	}
}

int MI_AI_GetFrame(s32 dev, s32 c, struct u_frame *f, struct u_aec *aec, s32 ms)
{
	struct chnport cp = { MOD_AI, dev, c, 0 };
	struct buf_info b;
	struct k_dev *d;
	u32 data = 0, ref = 0;
	u8 mute = 0;
	s32 h = 0;
	int r = k_chn_check(dev, c);

	if (r)
		return r;
	if (!f)
		return E_NULL;
	if (ms < -1)
		return E_PARAM;
	d = &kdevs[dev];
	mutex_lock(&d->lock);
	if (!d->on || !d->c[c].on) {
		r = E_NOT_ENABLED;
		goto out;
	}
	memset(f, 0, sizeof(*f));
	memset(&b, 0, sizeof(b));
	r = mi_sys_ChnOutputPortGetBufPa(&cp, &b, &h, 0);
	if (ms == -1) {
		while (r) {
			msleep(5);
			r = mi_sys_ChnOutputPortGetBufPa(&cp, &b, &h, 0);
		}
	} else if (ms && r) {
		msleep(ms);
		r = mi_sys_ChnOutputPortGetBufPa(&cp, &b, &h, 0);
	}
	if (r) {
		r = E_EMPTY;
		goto out;
	}
	d->c[c].va = mi_sys_Vmap(b.pa, b.size, 0);
	if (!d->c[c].va) {
		mi_sys_ChnOutputPortPutBuf(h);
		r = E_EMPTY;
		goto out;
	}
	if (LOCKED(get_mute(dev, c, &mute)))
		mute = 0;
	if (LOCKED(data_info(dev, c, &data, &ref)))
		data = ref = 0;
	d->c[c].handle = h;
	d->c[c].seq = b.raw_seq;
	frames_fill(d, d->c[c].va, b.size, data, ref, mute == 1, f, aec, d->c[c].seq, b.pts);
	d->c[c].seq++;
	r = 0;
out:
	mutex_unlock(&d->lock);
	return r;
}
EXPORT_SYMBOL(MI_AI_GetFrame);

int MI_AI_ReleaseFrame(s32 dev, s32 c)
{
	struct k_dev *d;
	int r = k_chn_check(dev, c);

	if (r)
		return r;
	d = &kdevs[dev];
	mutex_lock(&d->lock);
	if (d->on && d->c[c].on) {
		mi_sys_UnVmap(d->c[c].va);
		mi_sys_ChnOutputPortPutBufPa(d->c[c].handle);
	} else {
		r = E_NOT_ENABLED;
	}
	mutex_unlock(&d->lock);
	return r;
}
EXPORT_SYMBOL(MI_AI_ReleaseFrame);

int MI_AI_SetChnParam(s32 dev, s32 c, struct u_param *p)
{
	struct u_param q;

	if (!p)
		return LOCKED(set_param(dev, c, NULL));
	q = *p;
	return LOCKED(set_param(dev, c, &q));
}
EXPORT_SYMBOL(MI_AI_SetChnParam);

int MI_AI_GetChnParam(s32 dev, s32 c, struct u_param *p)
{
	struct u_param q;
	int r;

	if (!p)
		return E_NULL;
	r = LOCKED(get_param(dev, c, &q));
	if (!r)
		*p = q;
	return r;
}
EXPORT_SYMBOL(MI_AI_GetChnParam);

int MI_AI_SetVqeVolume(s32 dev, s32 c, s32 vol) { return LOCKED(set_volume(dev, c, vol)); }
EXPORT_SYMBOL(MI_AI_SetVqeVolume);

int MI_AI_GetVqeVolume(s32 dev, s32 c, s32 *vol)
{
	s32 v;
	int r;

	if (!vol)
		return E_NULL;
	r = LOCKED(get_volume(dev, c, &v));
	if (!r)
		*vol = v;
	return r;
}
EXPORT_SYMBOL(MI_AI_GetVqeVolume);

int MI_AI_SetExtAecChn(s32 dev, s32 c, s32 ref) { return LOCKED(set_ext_aec(dev, c, ref)); }
EXPORT_SYMBOL(MI_AI_SetExtAecChn);
int MI_AI_SetMute(s32 dev, s32 c, u8 on) { return LOCKED(set_mute(dev, c, on)); }
EXPORT_SYMBOL(MI_AI_SetMute);

int MI_AI_GetMute(s32 dev, s32 c, u8 *on)
{
	u8 v;
	int r;

	if (!on)
		return E_NULL;
	r = LOCKED(get_mute(dev, c, &v));
	if (!r)
		*on = v;
	return r;
}
EXPORT_SYMBOL(MI_AI_GetMute);

/* the interfaces this build has none of (spec §2.4 «Stubs») */
#define GONE(name) int name(void); int name(void) { return E_SUPPORT; } EXPORT_SYMBOL(name)
GONE(MI_AI_EnableReSmp); GONE(MI_AI_DisableReSmp); GONE(MI_AI_SetVqeAttr); GONE(MI_AI_GetVqeAttr);
GONE(MI_AI_EnableVqe); GONE(MI_AI_DisableVqe); GONE(MI_AI_SetAencAttr); GONE(MI_AI_GetAencAttr);
GONE(MI_AI_EnableAenc); GONE(MI_AI_DisableAenc); GONE(MI_AI_SaveFile); GONE(MI_AI_SetAedAttr);
GONE(MI_AI_GetAedAttr); GONE(MI_AI_EnableAed); GONE(MI_AI_DisableAed); GONE(MI_AI_GetAedResult);
GONE(MI_AI_SetSslInitAttr); GONE(MI_AI_GetSslInitAttr); GONE(MI_AI_SetSslConfigAttr); GONE(MI_AI_GetSslConfigAttr);
GONE(MI_AI_EnableSsl); GONE(MI_AI_DisableSsl); GONE(MI_AI_GetSslDoa); GONE(MI_AI_SetBfInitAttr);
GONE(MI_AI_GetBfInitAttr); GONE(MI_AI_SetBfConfigAttr); GONE(MI_AI_GetBfConfigAttr); GONE(MI_AI_EnableBf);
GONE(MI_AI_DisableBf); GONE(MI_AI_SetBfAngle);

/* ---- the module ---- */

static int __init microcam_ai_init(void)
{
	int r, i;

	BUILD_BUG_ON(sizeof(struct u_attr) != 0x34 || sizeof(struct u_param) != 12);
	BUILD_BUG_ON(sizeof(struct u_frame) != 0x120 || sizeof(struct u_aec) != 0x124);
	BUILD_BUG_ON(sizeof(struct pcm_cfg) != 0x28 || offsetof(struct pcm_cfg, pa) != 0x10);
	BUILD_BUG_ON(sizeof(struct pass) != 0x98 || offsetof(struct pass, out_poll) != 0x2c ||
		     offsetof(struct pass, tasks) != 0x8c);
	BUILD_BUG_ON(sizeof(struct dev_info) != 0x298);
	BUILD_BUG_ON(sizeof(struct buf_info) != 0x108 || offsetof(struct buf_info, va) != 0x20 ||
		     offsetof(struct buf_info, size) != 0x30 || offsetof(struct buf_info, raw_seq) != 0x40);
	for (i = 0; i < DEVS; i++) {
		devs[i].id = i;
		mutex_init(&devs[i].lock);
		mutex_init(&kdevs[i].lock);
	}
	/* mi_sys puts the devices' files in it */
	dir = proc_mkdir("mi_modules/mi_ai", NULL);
	if (!dir)
		return -ENOENT;
	r = misc_register(&ai_misc);
	if (r)
		proc_remove(dir);
	return r;
}

static void __exit microcam_ai_exit(void)
{
	misc_deregister(&ai_misc);
	mutex_lock(&api);
	if (users) {
		users = 1;
		users_down();
	}
	mutex_unlock(&api);
	proc_remove(dir);
}

module_init(microcam_ai_init);
module_exit(microcam_ai_exit);
MODULE_LICENSE("Dual MIT/GPL");
MODULE_DESCRIPTION("microcam: audio input driver in place of mi_ai");
