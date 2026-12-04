// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_ao: our audio output driver in place of the vendor mi_ao.ko of the YIZHAN 4K camera (SigmaStar SSC8836 /
 * Mercury6). The vendor's module: docs/firmware/components/audio.md §2.5, §4 («spec»); the codec side in mhal: §5.
 *
 * Interface: the vendor one. `/dev/mi_ao` takes the same 29 ioctls in the same 16-byte wrapper with the same payloads,
 * checks and MI error codes (spec §2.5), so libmi_ao and any program written for it work unchanged; the 38 MI_AO_*
 * functions other kernel modules may call are exported as the vendor's are (spec §2.6, their kernel twins). There is no
 * mi_sys data path: a frame given to SendFrame, its channels already interleaved, is staged, muted in software and
 * written into the device's mhal playback ring, which starts once one frame is in (spec §4.4). The mi_sys device of an
 * enabled output device carries only its procfs file and commands.
 *
 * It behaves as the vendor's module does, its faults included, and stands on the vendor's mhal and mi_sys alone, but
 * where noted «differs»: a frame longer than the staging buffer is cut to it.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/delay.h>
#include <linux/ktime.h>
#include <linux/proc_fs.h>
#include <linux/string.h>
#include <linux/math64.h>
#include <linux/sched.h>
#include <microcam_linux.h>

MICROCAM_MEMZERO

/* ---- mhal AUDIO (mhal.ko; spec §5.3): 0 is success ---- */
struct pcm_cfg {		/* the playback ring of one device */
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
int MHAL_AUDIO_ConfigPcmOut(u16 dev, struct pcm_cfg *c);
int MHAL_AUDIO_ConfigI2sOut(u16 dev, struct i2s_cfg *c);
int MHAL_AUDIO_OpenPcmOut(u16 dev);
int MHAL_AUDIO_ClosePcmOut(u16 dev);
int MHAL_AUDIO_StartPcmOut(u16 dev);
int MHAL_AUDIO_StopPcmOut(u16 dev);
int MHAL_AUDIO_PausePcmOut(u16 dev);
int MHAL_AUDIO_ResumePcmOut(u16 dev);
int MHAL_AUDIO_PrepareToRestartPcmOut(u16 dev);
int MHAL_AUDIO_WriteDataOut(u16 dev, void *buf, u32 size, u8 block);
int MHAL_AUDIO_IsPcmOutXrun(u16 dev);
int MHAL_AUDIO_GetPcmOutCurrDataLen(u16 dev, u32 *len);
int MHAL_AUDIO_SetGainOut(u16 dev, s16 db, s8 ch, u32 fading);
int MHAL_AUDIO_SetSrcGain(u16 dev, s16 db, s8 ch);
int MHAL_AUDIO_AmpEnable(u8 on, s8 ch);

/* ---- mi_sys (mi_sys-1-engine.md §2; mi_sys-2-interfaces.md §6, §7.5) ---- */
struct dbg;
typedef int (*dbg_print)(struct dbg h, const char *fmt, ...);
struct dbg {			/* MI_SYS_DEBUG_HANDLE_t, passed by value */
	dbg_print print;
	void *file;
};
typedef int (*dump_fn)(struct dbg h, u32 dev, void *usr);
struct dumps { dump_fn dev, chn, in_port, out_port, help; };
typedef int (*cmd_fn)(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);
struct dev_info {		/* the registration record, 0x298 bytes (mi_sys-1-engine.md §2.2): no ports, no channels */
	u32 mod, dev, in_ports, out_ports, chns, passes;
	u8 rest[0x298 - 0x18];
};
struct mmap_item { u8 gid, layer, miu, cma; u32 addr, size, align, type; };	/* config_tool.md §2.4 */

void *mi_sys_RegisterDev(struct dev_info *info, void *usr, struct dumps *dumps, struct proc_dir_entry *dir);
int mi_sys_UnRegisterDev(void *h);
int mi_sys_RegistCommand(const char *cmd, u32 argc, cmd_fn fn, void *h);
int mi_sys_PrivateDevChnHeapAlloc(void *h, u32 chn, const char *heap, const char *owner, u32 size, u64 *pa, u8 top);
int mi_sys_PrivateDevChnHeapFree(void *h, u32 chn, u64 pa);
void *mi_sys_Vmap(u64 pa, u32 size, u8 cached);
void mi_sys_UnVmap(void *va);
int mi_sys_MMA_Free(u64 pa);
int MI_SYSCFG_GetMmapInfo(const char *name, struct mmap_item **out);

/* ---- the user ABI (spec §2.1, §2.2, §2.5) ---- */
#define E(x) ((int)(0xA0052000u | (x)))
#define E_DEVID		E(0x01)
#define E_CHNID		E(0x02)
#define E_PARAM		E(0x03)
#define E_NULL		E(0x06)
#define E_NOT_CONFIG	E(0x07)
#define E_STATE		E(0x09)
#define E_FULL		E(0x0D)
#define E_BUSY		E(0x12)
#define E_NOT_ENABLED	E(0x17)

#define MOD_AO		5
#define DEVS		6
#define CHNS		2

struct u_attr {			/* MI_AUDIO_Attr_t, 0x34 bytes */
	u32 rate, width, mode, sound, frm_num, pt_num, codec_chn, chn_cnt;
	u32 i2s_fmt, mclk;
	u8 sync, rsv[3];
	u32 tdm_slots, i2s_width;
};
struct u_param { u8 on, rsv; s16 gain; u32 fading, rsv1; };		/* MI_AO_ChnParam_t, 12 bytes */
struct u_frame {		/* MI_AUDIO_Frame_t, 0x120 bytes */
	u32 width, sound;
	u32 va[16];
	u64 pts;
	u32 seq;
	u32 len[16];
	u32 pool[2];
	u32 src_va[16];
	u32 src_len[16];
};
struct u_state { u32 total, free, busy; };					/* MI_AO_ChnState_t, bytes */
struct u_queue { u32 size, used; u64 run, sent; };				/* UpdateQueueStatus */

enum { MONO, STEREO, QUEUE };

/* ---- state ---- */
struct ao_buf { u64 pa; void *va; u32 size; bool region; };

struct ao_chn {
	bool on;
	u32 id;
	struct u_queue queue;	/* the library's queue, as it last told it */
	u8 mute;		/* applied to each frame here; the amplifier follows it */
	struct u_param param;
};

struct ao_dev {
	u32 id;
	bool on, attr_set;
	struct u_attr a;
	struct ao_chn c[CHNS];
	s32 vol[CHNS];		/* dB, as the volume calls set it */
	struct ao_buf dma;	/* mhal's playback ring */
	struct ao_buf tmp;	/* one frame staged */
	void *sys;
	u32 primed;		/* bytes written since the ring (re)started, toward the start threshold */
	u32 frames;
	u64 enabled_at;		/* ns */
	bool started, pcm_set, paused;
	u64 mma;		/* the buffer SetDevMmaBufAddr named, freed at the last user's teardown */
	u64 written;
	struct file *dump;
	loff_t dump_pos;
};

static int dma_size_param;
module_param_named(DmaBufferSize, dma_size_param, int, 0444);

static DEFINE_MUTEX(api);	/* serialises the ioctls and the exported calls (the vendor's module mutex) */
static struct ao_dev devs[DEVS];
static int users;
static struct proc_dir_entry *dir;

static const char *const dev_names[DEVS] = { "DAC0/1", "I2sTx", "DAC0", "DAC1", "HDMI", "HDMI + Lineout" };

static bool tdm(const struct u_attr *a) { return a->mode == 2 || a->mode == 3; }

static u32 pcm_channels(const struct u_attr *a)
{
	if (a->sound == STEREO)
		return a->chn_cnt * 2;
	return a->sound == MONO ? a->chn_cnt : 0;
}

/* the rate as mhal names it: the 11.025, 22.05 and 44.1 kHz families by their round thousands */
static u32 mhal_rate(u32 hz)
{
	switch (hz) {
	case 11025: return 11000;
	case 22050: return 22000;
	case 44100: return 44000;
	case 8000: case 12000: case 16000: case 24000: case 32000: case 48000: return hz;
	}
	return 0;
}

/* ---- the attribute rules (spec §4.2) ---- */

static bool chn_count_ok(u32 d, const struct u_attr *a)
{
	if (!a->chn_cnt)
		return false;
	if (a->sound == STEREO)
		return d != 2 && d != 3 && a->chn_cnt == 1;
	if (a->sound != MONO)
		return false;
	if (d == 2 || d == 3)
		return a->chn_cnt == 1;
	return a->chn_cnt == 1 || a->chn_cnt == 2;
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

static int set_attr(u32 dev, struct u_attr *a)
{
	struct ao_dev *d;

	if (dev >= DEVS)
		return E_DEVID;
	if (!a)
		return E_NULL;
	d = &devs[dev];
	if (d->on)
		return E_STATE;
	if (!a->pt_num || a->rate < a->pt_num || a->width != 0 || !mhal_rate(a->rate))
		return E_PARAM;
	if ((dev == 4 || dev == 5) && a->rate != 32000 && a->rate != 48000)
		return E_PARAM;
	if (dev == 1 && !i2s_attr_ok(a))
		return E_PARAM;
	if ((dev == 2 || dev == 3) && a->sound != MONO)
		return E_PARAM;
	if (!chn_count_ok(dev, a))
		return E_PARAM;
	d->a = *a;
	d->id = dev;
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

static int clr_attr(u32 dev)
{
	if (dev >= DEVS)
		return E_DEVID;
	if (devs[dev].on)
		return E_NOT_ENABLED;
	devs[dev].attr_set = false;
	memset(&devs[dev].a, 0, sizeof(devs[dev].a));
	return 0;
}

/* ---- the buffers and the playback ring (spec §4.4) ---- */

static u32 buf_size(const struct ao_dev *d)
{
	u32 bps = d->a.width == 0 ? 2 : d->a.width == 1 ? 4 : 0, need;

	if (dma_size_param && !(dma_size_param & 0x7ff))
		return dma_size_param;
	need = ((d->a.rate * bps / 2) & ~7u) + 8;
	return need >= 0x40000 ? 0x40000 : need >= 0x20000 ? 0x20000 : 0x10000;
}

static void buf_free(struct ao_dev *d, struct ao_buf *b)
{
	if (b->va)
		mi_sys_UnVmap(b->va);
	if (!b->region && b->pa)
		mi_sys_PrivateDevChnHeapFree(d->sys, 0, b->pa);
	memset(b, 0, sizeof(*b));
}

/* from the mmap table's region when it has one large enough, else from the device's private heap */
static int buf_alloc(struct ao_dev *d, struct ao_buf *b, const char *region, const char *what)
{
	struct mmap_item *item = NULL;
	char owner[64];

	b->size = buf_size(d);
	MI_SYSCFG_GetMmapInfo(region, &item);
	if (item && item->size >= b->size) {
		b->pa = item->addr;
		b->region = true;
	} else {
		snprintf(owner, sizeof(owner), "ao-Dev%d-%s", d->id, what);
		if (mi_sys_PrivateDevChnHeapAlloc(d->sys, 0, NULL, owner, b->size, &b->pa, 0))
			return E_BUSY;
	}
	b->va = mi_sys_Vmap(b->pa, b->size, 0);
	if (!b->va) {
		buf_free(d, b);
		return E_BUSY;
	}
	memset(b->va, 0, b->size);
	return 0;
}

static int cmd_mute(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);
static int cmd_volume(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);
static int cmd_src_volume(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);
static int cmd_dump(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);
static struct dumps dumps;

static int sys_register(struct ao_dev *d)
{
	struct dev_info *info = kzalloc(sizeof(*info), GFP_KERNEL);

	if (!info)
		return E_BUSY;
	info->mod = MOD_AO;
	info->dev = d->id;
	info->passes = 1;
	d->sys = mi_sys_RegisterDev(info, d, &dumps, dir);
	kfree(info);
	if (!d->sys)
		return E_BUSY;
	mi_sys_RegistCommand("set_ao_mute", 2, cmd_mute, d->sys);
	mi_sys_RegistCommand("set_ao_volume", 2, cmd_volume, d->sys);
	mi_sys_RegistCommand("set_ao_src_volume", 2, cmd_src_volume, d->sys);
	mi_sys_RegistCommand("dump", 2, cmd_dump, d->sys);
	return 0;
}

static int pcm_open(struct ao_dev *d)
{
	const struct u_attr *i2s = &devs[1].a;
	struct pcm_cfg pc;
	struct i2s_cfg ic;
	u32 rate = mhal_rate(d->a.rate), ch = pcm_channels(&d->a);
	int r;

	if (!rate)
		return -EINVAL;
	d->pcm_set = true;
	pc = (struct pcm_cfg){
		.rate = rate, .width = d->a.width, .channels = ch, .interleaved = 1, .va = d->dma.va, .pa = d->dma.pa,
		.size = d->dma.size, .period = d->a.pt_num * (u16)ch * 2, .start = d->a.pt_num * ch * 2,
	};
	r = MHAL_AUDIO_ConfigPcmOut(d->id, &pc);
	if (r)
		return r;
	if (d->id == 1) {
		/* the I2S interface of device 1, as its own attribute sets it */
		ic = (struct i2s_cfg){
			.mode = i2s->mode, .width = i2s->i2s_width == 2, .fmt = i2s->i2s_fmt, .rate = rate,
			.mclk = i2s->mclk, .four_wire = i2s->sync == 1,
			.channels = tdm(i2s) ? (u16)i2s->tdm_slots : max_t(u16, ch, 2),
		};
		r = MHAL_AUDIO_ConfigI2sOut(1, &ic);
		if (r)
			return r;
	}
	return MHAL_AUDIO_OpenPcmOut(d->id);
}

static int dev_enable(u32 dev)
{
	struct ao_dev *d;

	if (dev >= DEVS)
		return E_DEVID;
	d = &devs[dev];
	if (!d->attr_set)
		return E_NOT_CONFIG;
	if (d->on)
		return 0;
	if (sys_register(d))
		return E_BUSY;
	if (buf_alloc(d, &d->tmp, "E_MMAP_ID_AO_TMP", "tmp"))
		goto no_tmp;
	if (buf_alloc(d, &d->dma, "E_MMAP_ID_AO", "dma"))
		goto no_dma;
	if (pcm_open(d))
		goto no_pcm;
	d->enabled_at = ktime_get_ns();
	d->on = true;
	d->dump = NULL;
	return 0;
no_pcm:
	buf_free(d, &d->dma);
no_dma:
	buf_free(d, &d->tmp);
no_tmp:
	mi_sys_UnRegisterDev(d->sys);
	d->sys = NULL;
	return E_BUSY;
}

static int dev_disable(u32 dev)
{
	struct ao_dev *d;
	int r;

	if (dev >= DEVS)
		return E_DEVID;
	d = &devs[dev];
	if (!d->on)
		return 0;
	if (d->c[0].on || d->c[1].on)
		return E_BUSY;
	if (!MHAL_AUDIO_StopPcmOut(d->id))
		MHAL_AUDIO_ClosePcmOut(d->id);
	buf_free(d, &d->dma);
	buf_free(d, &d->tmp);
	r = mi_sys_UnRegisterDev(d->sys);
	d->sys = NULL;
	if (d->dump)
		filp_close(d->dump, NULL);
	d->dump = NULL;
	d->written = 0;
	d->primed = 0;
	d->started = false;
	d->on = false;
	return r;
}

static int chn_check(u32 dev, u32 c)
{
	if (dev >= DEVS)
		return E_DEVID;
	return c >= CHNS ? E_CHNID : 0;
}

static int chn_enable(u32 dev, u32 c)
{
	int r = chn_check(dev, c);

	if (r)
		return r;
	if (!devs[dev].on)
		return E_NOT_ENABLED;
	if (!devs[dev].c[c].on)
		devs[dev].c[c] = (struct ao_chn){ .on = true, .id = c, .mute = devs[dev].c[c].mute,
						  .param = devs[dev].c[c].param };
	return 0;
}

static int chn_disable(u32 dev, u32 c)
{
	int r = chn_check(dev, c);

	if (r)
		return r;
	if (!devs[dev].on)
		return E_NOT_ENABLED;
	if (devs[dev].c[c].on) {
		devs[dev].c[c].on = false;
		devs[dev].c[c].id = c;
		memset(&devs[dev].c[c].queue, 0, sizeof(devs[dev].c[c].queue));
	}
	return 0;
}

/* ---- playback (spec §4.4) ---- */

static void xrun_check(struct ao_dev *d)
{
	if (MHAL_AUDIO_IsPcmOutXrun(d->id) == 1) {
		d->primed = 0;
		d->started = false;
	}
}

/* the muted channel's samples zeroed: the whole frame for one channel, every other sample for two in mono */
static void mute_apply(struct ao_dev *d, s16 *s, u32 len)
{
	u32 i, n = len / 2;

	if (d->a.chn_cnt == 1) {
		if (d->a.sound <= STEREO && d->c[0].mute == 1)
			memset(s, 0, len);
		return;
	}
	if (d->a.chn_cnt != 2 || d->a.sound != MONO)
		return;
	for (i = 0; i + 1 < n + 1; i += 2) {
		if (d->c[0].mute == 1)
			s[i] = 0;
		if (i + 1 < n && d->c[1].mute == 1)
			s[i + 1] = 0;
	}
}

static int send_frame(u32 dev, u32 c, struct u_frame *f, bool from_user)
{
	struct ao_dev *d;
	u32 bps, threshold, busy = 0, len;
	int n;

	if (dev >= DEVS)
		return E_DEVID;
	if (c >= CHNS)
		return E_CHNID;
	if (!f)
		return E_NULL;
	d = &devs[dev];
	if (!d->on || !d->c[c].on)
		return E_NOT_ENABLED;
	if (!d->tmp.va)
		return E_NULL;
	/* differs: the vendor's copies the whole frame, overrunning its staging buffer when the frame is longer */
	len = f->len[0];
	if (len > d->tmp.size)
		len = d->tmp.size;
	bps = d->a.width == 0 ? 2 : d->a.width == 1 ? 4 : 0;
	threshold = bps * d->a.pt_num * d->a.chn_cnt * (d->a.sound == STEREO ? 2 : 1);
	if (from_user && f->va[0] < 0xc0000000u) {
		if (copy_from_user(d->tmp.va, (void __user *)(uintptr_t)f->va[0], len))
			return E_NULL;
	} else {
		memcpy(d->tmp.va, (void *)(uintptr_t)f->va[0], len);
	}
	mute_apply(d, d->tmp.va, len);
	xrun_check(d);
	if (MHAL_AUDIO_GetPcmOutCurrDataLen(d->id, &busy))
		return E_BUSY;
	if (d->dma.size - busy < len)
		return E_FULL;
	while ((n = MHAL_AUDIO_WriteDataOut(d->id, d->tmp.va, len, 1)) < 0) {
		if (n == -2)
			return E_FULL;
		xrun_check(d);
	}
	d->written += n;
	if (d->primed < threshold) {
		d->primed += n;
		if (d->primed >= threshold) {
			while (MHAL_AUDIO_StartPcmOut(d->id))
				d->started = false;
			d->started = true;
		}
	}
	d->frames++;
	if (d->dump) {
		kernel_write(d->dump, d->tmp.va, n, &d->dump_pos);
	}
	return 0;
}

static int pause_dev(u32 dev, bool pause)
{
	struct ao_dev *d;

	if (dev >= DEVS)
		return E_DEVID;
	d = &devs[dev];
	if (!d->on)
		return E_NOT_ENABLED;
	if (d->paused == pause)
		return E_STATE;
	if (pause ? MHAL_AUDIO_PausePcmOut(dev) : MHAL_AUDIO_ResumePcmOut(dev))
		return E_BUSY;
	d->paused = pause;
	return 0;
}

static int clear_buf(u32 dev, u32 c)
{
	int r = chn_check(dev, c);

	if (r)
		return r;
	if (!devs[dev].on || !devs[dev].c[c].on)
		return E_NOT_ENABLED;
	if (MHAL_AUDIO_PrepareToRestartPcmOut(dev))
		return E_BUSY;
	devs[dev].primed = 0;
	devs[dev].started = false;
	return 0;
}

static int query(u32 dev, u32 c, struct u_state *s)
{
	struct ao_dev *d;
	int r = chn_check(dev, c);

	if (r)
		return r;
	if (!s)
		return E_NULL;
	d = &devs[dev];
	if (!d->on || !d->c[c].on)
		return E_NOT_ENABLED;
	memset(s, 0, sizeof(*s));
	if (MHAL_AUDIO_GetPcmOutCurrDataLen(dev, &s->busy))
		return E_BUSY;
	s->total = d->dma.size;
	s->free = s->total - s->busy;
	return 0;
}

/* ---- volume and mute (spec §4.5) ---- */

static bool db_ok(s32 db) { return (u32)(db + 60) <= 90; }

static int set_volume(u32 dev, u32 c, s32 db, u32 fading)
{
	struct ao_dev *d;

	if (dev >= DEVS)
		return E_DEVID;
	if (c >= CHNS)
		return E_CHNID;
	if (!db_ok(db) || fading > 7)
		return E_PARAM;
	d = &devs[dev];
	if (!d->on)
		return E_NOT_ENABLED;
	if (d->a.chn_cnt == 1 && d->a.sound <= STEREO) {
		/* one channel: both mhal channels carry it */
		for (c = 0; c < CHNS; c++) {
			if (MHAL_AUDIO_SetGainOut(dev, db, c, fading))
				return E_BUSY;
			d->vol[c] = db;
		}
		return 0;
	}
	if (MHAL_AUDIO_SetGainOut(dev, db, c, fading))
		return E_BUSY;
	d->vol[c] = db;
	return 0;
}

static int get_volume(u32 dev, u32 c, s32 *db)
{
	int r = chn_check(dev, c);

	if (r)
		return r;
	if (!db)
		return E_NULL;
	if (!devs[dev].on)
		return E_NOT_ENABLED;
	*db = devs[dev].vol[c];
	return 0;
}

static int set_lr_volume(u32 dev, s32 left, s32 right, u32 fading)
{
	struct ao_dev *d;

	if (dev >= DEVS)
		return E_DEVID;
	if (!db_ok(left) || !db_ok(right) || fading > 7)
		return E_PARAM;
	d = &devs[dev];
	if (!d->on)
		return E_NOT_ENABLED;
	if (MHAL_AUDIO_SetGainOut(dev, left, 0, fading) || MHAL_AUDIO_SetGainOut(dev, right, 1, fading))
		return E_BUSY;
	d->vol[0] = left;
	d->vol[1] = right;
	return 0;
}

static int get_lr_volume(u32 dev, s32 *left, s32 *right)
{
	if (dev >= DEVS)
		return E_DEVID;
	if (!left || !right)
		return E_NULL;
	if (!devs[dev].on)
		return E_NOT_ENABLED;
	*left = devs[dev].vol[0];
	*right = devs[dev].vol[1];
	return 0;
}

static int set_mute(u32 dev, u32 c, u8 on)
{
	int r = chn_check(dev, c);

	if (r)
		return r;
	if (!devs[dev].on)
		return E_NOT_ENABLED;
	devs[dev].c[c].mute = on;
	return MHAL_AUDIO_AmpEnable(!on, c);
}

static int get_mute(u32 dev, u32 c, u8 *on)
{
	int r = chn_check(dev, c);

	if (r)
		return r;
	if (!on)
		return E_NULL;
	if (!devs[dev].on)
		return E_NOT_ENABLED;
	*on = devs[dev].c[c].mute;
	return 0;
}

static int set_param(u32 dev, u32 c, struct u_param *p)
{
	struct ao_dev *d;

	if (dev >= DEVS)
		return E_DEVID;
	if (c >= CHNS)
		return E_CHNID;
	if (!p)
		return E_NULL;
	d = &devs[dev];
	if (!d->on)
		return E_NOT_ENABLED;
	if (p->on != 1)
		return 0;
	if ((u16)(p->gain + 60) > 90 || p->fading > 7)
		return E_PARAM;
	if (MHAL_AUDIO_SetGainOut(dev, p->gain, c, p->fading))
		return E_BUSY;
	d->vol[c] = p->gain;
	d->c[c].param.on = p->on;
	d->c[c].param.gain = p->gain;
	return 0;
}

static int get_param(u32 dev, u32 c, struct u_param *p)
{
	int r = chn_check(dev, c);

	if (r)
		return r;
	if (!p)
		return E_NULL;
	if (!devs[dev].on)
		return E_NOT_ENABLED;
	*p = devs[dev].c[c].param;
	return 0;
}

static int set_src_gain(u32 dev, s32 db)
{
	if (dev >= DEVS)
		return E_DEVID;
	if (!db_ok(db))
		return E_PARAM;
	if (!devs[dev].on)
		return E_NOT_ENABLED;
	if (MHAL_AUDIO_SetSrcGain(dev, db, 0) || MHAL_AUDIO_SetSrcGain(dev, db, 1))
		return E_BUSY;
	return 0;
}

static int queue_status(u32 dev, u32 c, struct u_queue *q)
{
	int r = chn_check(dev, c);

	if (r)
		return r;
	if (!q)
		return E_NULL;
	devs[dev].c[c].queue = *q;
	return 0;
}

/* ---- the first user's setup and the last user's teardown (spec §4.1) ---- */

static int users_up(void)
{
	int r;
	u32 i;

	if (users == INT_MAX)
		return -EOVERFLOW;
	if (users++)
		return 0;
	for (i = 0; i < DEVS; i++) {
		memset(&devs[i], 0, sizeof(devs[i]));
		devs[i].id = i;
	}
	r = MHAL_AUDIO_Init(NULL);
	if (r) {
		users--;
		return r;
	}
	/* 0 dB on both line-out channels of device 0, fading at its slowest */
	r = MHAL_AUDIO_SetGainOut(0, 0, 0, 7) ?: MHAL_AUDIO_SetGainOut(0, 0, 1, 7);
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
		struct ao_dev *d = &devs[i];

		if (d->mma) {
			mi_sys_MMA_Free(d->mma);
			d->mma = 0;
		}
		for (c = 0; c < CHNS; c++)
			if (d->c[c].on)
				r = chn_disable(i, c);
		if (d->on)
			r = dev_disable(i);
	}
	MHAL_AUDIO_DeInit();
	return r;
}

/* ---- /proc/mi_modules/mi_ao/mi_ao<dev> (spec §4.5) ---- */

static const char *word(u32 v, const char *const *w, u32 n)
{
	return v < n ? w[v] : "not-set";
}

static int dump_dev(struct dbg h, u32 dev, void *usr)
{
	static const char *const widths[] = { "16bit", "24bit", "32bit" }, *const sounds[] = { "mono", "stereo" };
	static const char *const modes[] = { "i2s-mas", "i2s-sla", "tdm-mas", "tdm-sla" };
	static const char *const fmts[] = { "I2S-MSB", "LEFT-MSB" };
	static const char *const mclks[] = { "disable", "12.228M", "16.384M", "18.432M", "24.576M", "24M", "48M" };
	struct ao_dev *d = usr;

	h.print(h, "\n======================================Private AO%d Info ======================================\n",
		dev);
	h.print(h, "-----Start AO Dev%d Attr------------------------------------------------------------------------\n\n",
		dev);
	h.print(h, "AoDev         SampR  BitWidth  SondMod  PtNumPerFrm  VolumeDb\n");
	h.print(h, "%-12s  %-5d  %-8s  %-7s  %-11d  (%-4d,%-4d)\n\n", dev_names[d->id], d->a.rate,
		word(d->a.width, widths, 3), word(d->a.sound, sounds, 2), d->a.pt_num, d->vol[0], d->vol[1]);
	h.print(h, "bStartPcmOut  ChnCnt  TotalFrmCnt  TotalSize\n");
	h.print(h, "%-12d  %-6d  %-11d  %-9d\n\n", d->started, d->a.chn_cnt, d->frames, (u32)d->written);
	h.print(h, "I2sMode  I2sMclk    I2sFmt  bI2sSync   TdmSlots   I2sBitWidth\n");
	h.print(h, "%-7s  %-7s  %-8s  %-8d   %-8d   %-11s\n\n", word(d->a.mode, modes, 4), word(d->a.mclk, mclks, 7),
		word(d->a.i2s_fmt, fmts, 2), d->a.sync, d->a.tdm_slots,
		d->a.i2s_width == 0 ? "16bit" : d->a.i2s_width == 2 ? "32bit" : "known");
	h.print(h, "-----End AO Dev%d Attr--------------------------------------------------------------------------\n\n",
		dev);
	h.print(h, "\n\n");
	return 0;
}

static int dump_chn(struct dbg h, u32 dev, void *usr)
{
	struct ao_dev *d = usr;
	s64 run = d->on ? (s64)div_u64(ktime_get_ns() - d->enabled_at, NSEC_PER_SEC) : 0;	/* seconds */
	u32 c;

	for (c = 0; c < d->a.chn_cnt && c < CHNS; c++) {
		struct ao_chn *k = &d->c[c];

		h.print(h, "-----Start AO CHN%d STATUS----------------------------------------------------------------------\n\n",
			c);
		h.print(h, "AoDev         AoChn  bMuteEnable  RunTime\n");
		h.print(h, "%-12s  %-5d  %-10d  %-16lld\n\n", dev_names[d->id], c, k->mute, run);
		h.print(h, "-----Start AO CHN%d Usr Queue STATUS------------------------------------------------------------\n\n",
			c);
		h.print(h, "AoDev         AoChn  MaxSize           RemainSize        TotalSize         RunTime\n");
		h.print(h, "%-12s  %-5d  %-16u  %-16u  %-16llu  %-16llu\n\n", dev_names[d->id], c, k->queue.size,
			k->queue.used, k->queue.sent, k->queue.run);
		h.print(h, "-----End AO Chn%d STATUS------------------------------------------------------------------------\n\n",
			c);
		h.print(h, "\n\n");
	}
	return 0;
}

static int dump_none(struct dbg h, u32 dev, void *usr)
{
	return 0;
}

static int dump_help(struct dbg h, u32 dev, void *usr)
{
	h.print(h, "set_ao_mute [ON/on/1, OFF/off/0];        Enable/Disable AO mute.\n");
	h.print(h, "set_ao_volume [ChnID] [-60 ~ 30dB];      Set AO volume.\n");
	h.print(h, "set_ao_src_volume [ChnID] [-60 ~ 30dB];  Set AO Src volume.\n");
	h.print(h, "dump [Path] [ON/on/1, OFF/off/0];                Dump pcm data\n");
	return 0;
}

static struct dumps dumps = { dump_dev, dump_chn, dump_none, dump_none, dump_help };

static bool word_on(const char *w) { return !strcmp(w, "ON") || !strcmp(w, "on") || !strcmp(w, "1"); }
static bool word_off(const char *w) { return !strcmp(w, "OFF") || !strcmp(w, "off") || !strcmp(w, "0"); }

/* set_ao_mute <chn 0/1> <on|off> */
static int cmd_mute(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	unsigned long c;

	if (argc != 3 || kstrtoul(argv[1], 10, &c) || c >= CHNS || !(word_on(argv[2]) || word_off(argv[2]))) {
		h.print(h, "Illegal command format.\n");
		h.print(h, "set_ao_mute [Chn Index 0/1] [ON/on/1, OFF/off/0].\n");
		return E_PARAM;
	}
	mutex_lock(&api);
	devs[dev].c[c].mute = word_on(argv[2]);
	mutex_unlock(&api);
	return 0;
}

static int cmd_gain(struct dbg h, u32 dev, u32 argc, char **argv, bool src)
{
	const char *use = src ? "set_ao_src_volume [ChnID] [-60 ~ +30dB].\n" : "set_ao_volume [ChnID] [-60 ~ +30dB].\n";
	unsigned long c;
	long db;
	int r;

	if (argc != 3 || kstrtoul(argv[1], 10, &c) || kstrtol(argv[2], 10, &db)) {
		h.print(h, "Illegal command format.\n");
		h.print(h, use);
		return E_PARAM;
	}
	if (c >= CHNS || !db_ok(db)) {
		h.print(h, "Illegal parameter.\n");
		h.print(h, use);
		return E_PARAM;
	}
	mutex_lock(&api);
	r = src ? MHAL_AUDIO_SetSrcGain(dev, db, c) : MHAL_AUDIO_SetGainOut(dev, db, c, 0);
	if (!r && !src)
		devs[dev].vol[c] = db;
	mutex_unlock(&api);
	if (r)
		h.print(h, src ? "Dev%d Chn%d failed to MHAL_AUDIO_SetSrcGain.\n" :
			"Dev%d Chn%d failed to MHAL_AUDIO_SetGainOut.\n", dev, (u32)c);
	return r ? E_BUSY : 0;
}

static int cmd_volume(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	return cmd_gain(h, dev, argc, argv, false);
}

static int cmd_src_volume(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	return cmd_gain(h, dev, argc, argv, true);
}

/* dump <path> <on|off>: every frame written to mhal, into <path>/Dev<d>_<n>_<MONO|STEREO>.pcm */
static int cmd_dump(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	static u32 serial;
	struct ao_dev *d = &devs[dev];
	char path[256];
	size_t n;
	int r = 0;

	if (!d->on) {
		h.print(h, "MI_AO Dev%d is disable. \n", dev);
		return E_NOT_ENABLED;
	}
	if (argc != 3) {
		h.print(h, "Illegal command format.\n");
		h.print(h, "dump [Path] [ON/on/1, OFF/off/0].\n");
		return E_PARAM;
	}
	mutex_lock(&api);
	if (word_on(argv[2])) {
		if (d->dump) {
			h.print(h, "MI_AO Dev%d is dumping. \n", dev);
			goto out;
		}
		n = strlen(argv[1]);
		snprintf(path, sizeof(path), "%s%sDev%d_%d_%s.pcm", argv[1], n && argv[1][n - 1] == '/' ? "" : "/", dev,
			 serial++, d->a.sound == STEREO ? "STEREO" : "MONO");
		h.print(h, "Dump start !!!\n");
		h.print(h, "Path:%s\n", path);
		d->dump = filp_open(path, O_CREAT | O_TRUNC | O_RDWR, 0644);
		d->dump_pos = 0;
		if (IS_ERR(d->dump)) {
			d->dump = NULL;
			h.print(h, "Open Failed:%s\n", path);
			r = E_PARAM;
		}
	} else if (word_off(argv[2])) {
		if (!d->dump) {
			h.print(h, "MI_AO Dev%d is not dumping. \n", dev);
			goto out;
		}
		filp_close(d->dump, NULL);
		d->dump = NULL;
		h.print(h, "Dump end !!!\n");
	} else {
		h.print(h, "Illegal command format!\n");
		h.print(h, "dump [Path] [ON/on/1, OFF/off/0].\n");
	}
out:
	mutex_unlock(&api);
	return r;
}

/* ---- the ioctls (spec §2.5) ---- */

/* the largest payload: SendFrame's */
#define PAYLOAD_MAX	0x130

/* Each opener holds an implicit reference and owns its explicit Init calls. */
struct opener {
	pid_t tgid;
	int files;
	int inits;
};
static struct opener openers[64];

static int dispatch(unsigned int nr, u32 *k, bool user)
{
	switch (nr) {
	case 0x00: return set_attr(k[0], (struct u_attr *)(k + 1));
	case 0x01: return get_attr(k[0], (struct u_attr *)(k + 1));
	case 0x02: return dev_enable(k[0]);
	case 0x03: return dev_disable(k[0]);
	case 0x04: return chn_enable(k[0], k[1]);
	case 0x05: return chn_disable(k[0], k[1]);
	case 0x06: return send_frame(k[0], k[1], (struct u_frame *)(k + 2), user);
	case 0x07: return pause_dev(k[0], true);
	case 0x08: return pause_dev(k[0], false);
	case 0x09: return clear_buf(k[0], k[1]);
	case 0x0a: return query(k[0], k[1], (struct u_state *)(k + 2));
	case 0x0b: return set_volume(k[0], k[1], k[2], k[3]);
	case 0x0c: return get_volume(k[0], k[1], (s32 *)(k + 2));
	case 0x0d: return set_lr_volume(k[0], k[2], k[3], k[4]);
	case 0x0e: return get_lr_volume(k[0], (s32 *)(k + 2), (s32 *)(k + 3));
	case 0x0f: return set_mute(k[0], k[1], (u8)k[2]);
	case 0x10: return get_mute(k[0], k[1], (u8 *)(k + 2));
	case 0x11: return clr_attr(k[0]);
	case 0x12: return queue_status(k[0], k[1], (struct u_queue *)(k + 2));
	/* GetAoStartPts, ReadAoData, LseekAoData: empty in the vendor's build too */
	case 0x13: case 0x14: return k[0] >= DEVS ? E_DEVID : 0;
	case 0x15: return k[0] >= DEVS ? E_DEVID : 0;
	case 0x18: return set_param(k[0], k[1], (struct u_param *)(k + 2));
	case 0x19: return get_param(k[0], k[1], (struct u_param *)(k + 2));
	case 0x1a: return set_src_gain(k[0], k[1]);
	case 0x1b: *(u8 *)k = DEVS; return 0;
	case 0x1c:
		if (k[0] >= DEVS)
			return E_DEVID;
		if (k[1] & 0xff)
			devs[k[0]].mma = *(u64 *)(k + 2);
		return 0;
	}
	return -EIO;
}

struct wrap { u32 len, pad; u64 ptr; };

static long ao_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	unsigned int nr = _IOC_NR(cmd), dir = _IOC_DIR(cmd);
	struct wrap w;
	u32 *k;
	long ret;

	if (_IOC_TYPE(cmd) != 'i' || nr > 0x1c)
		return -EIO;
	if (cmd == _IO('i', 0x16) || cmd == _IO('i', 0x17)) {
		struct opener *o = f->private_data;

		mutex_lock(&api);
		ret = 0;
		if (nr == 0x16) {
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
	ret = dispatch(nr, k, true);
	mutex_unlock(&api);
	if ((dir & _IOC_READ) && copy_to_user((void __user *)(uintptr_t)w.ptr, k, w.len))
		ret = -EFAULT;
	kfree(k);
	return ret;
}

static int ao_open(struct inode *i, struct file *f)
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

static int ao_release(struct inode *i, struct file *f)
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

static const struct file_operations ao_fops = {
	.owner = THIS_MODULE,
	.open = ao_open,
	.unlocked_ioctl = ao_ioctl,
	.release = ao_release,
};

static struct miscdevice ao_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "mi_ao",
	.fops = &ao_fops,
	.mode = 0660,
};

/* ---- the functions for other kernel modules (spec §2.6): the calls of the ioctls, made in the kernel ---- */

#define LOCKED(call) ({ int __r; mutex_lock(&api); __r = (call); mutex_unlock(&api); __r; })

/* the exported interface, the vendor's */
int MI_AO_InitDev(void *unused);
int MI_AO_DeInitDev(void);
int MI_AO_Init(void);
int MI_AO_DeInit(void);
int MI_AO_SetPubAttr(s32 dev, struct u_attr *a);
int MI_AO_GetPubAttr(s32 dev, struct u_attr *a);
int MI_AO_ClrPubAttr(s32 dev);
int MI_AO_Enable(s32 dev);
int MI_AO_Disable(s32 dev);
int MI_AO_EnableChn(s32 dev, s32 c);
int MI_AO_DisableChn(s32 dev, s32 c);
int MI_AO_SendFrame(s32 dev, s32 c, struct u_frame *f, s32 ms);
int MI_AO_PauseChn(s32 dev, s32 c);
int MI_AO_ResumeChn(s32 dev, s32 c);
int MI_AO_ClearChnBuf(s32 dev, s32 c);
int MI_AO_QueryChnStat(s32 dev, s32 c, struct u_state *s);
int MI_AO_SetVolume(s32 dev, s32 c, s32 db, u32 fading);
int MI_AO_GetVolume(s32 dev, s32 c, s32 *db);
int MI_AO_SetLRVolume(s32 dev, s32 c, s32 l, s32 r, u32 fading);
int MI_AO_GetLRVolume(s32 dev, s32 c, s32 *l, s32 *r);
int MI_AO_SetMute(s32 dev, s32 c, u8 on);
int MI_AO_GetMute(s32 dev, s32 c, u8 *on);
int MI_AO_SetChnParam(s32 dev, s32 c, struct u_param *p);
int MI_AO_GetChnParam(s32 dev, s32 c, struct u_param *p);
int MI_AO_SetSrcGain(s32 dev, s32 db);

int MI_AO_InitDev(void *unused) { return 0; }
EXPORT_SYMBOL(MI_AO_InitDev);
int MI_AO_DeInitDev(void) { return 0; }
EXPORT_SYMBOL(MI_AO_DeInitDev);
int MI_AO_Init(void) { return LOCKED(users_up()); }
EXPORT_SYMBOL(MI_AO_Init);
int MI_AO_DeInit(void) { return LOCKED(users_down()); }
EXPORT_SYMBOL(MI_AO_DeInit);
int MI_AO_SetPubAttr(s32 dev, struct u_attr *a) { return LOCKED(set_attr(dev, a)); }
EXPORT_SYMBOL(MI_AO_SetPubAttr);
int MI_AO_GetPubAttr(s32 dev, struct u_attr *a) { return LOCKED(get_attr(dev, a)); }
EXPORT_SYMBOL(MI_AO_GetPubAttr);
int MI_AO_ClrPubAttr(s32 dev) { return LOCKED(clr_attr(dev)); }
EXPORT_SYMBOL(MI_AO_ClrPubAttr);
int MI_AO_Enable(s32 dev) { return LOCKED(dev_enable(dev)); }
EXPORT_SYMBOL(MI_AO_Enable);
int MI_AO_Disable(s32 dev) { return LOCKED(dev_disable(dev)); }
EXPORT_SYMBOL(MI_AO_Disable);
int MI_AO_EnableChn(s32 dev, s32 c) { return LOCKED(chn_enable(dev, c)); }
EXPORT_SYMBOL(MI_AO_EnableChn);
int MI_AO_DisableChn(s32 dev, s32 c) { return LOCKED(chn_disable(dev, c)); }
EXPORT_SYMBOL(MI_AO_DisableChn);
/* a kernel caller's frame: its samples are in the kernel, interleaved already */
int MI_AO_SendFrame(s32 dev, s32 c, struct u_frame *f, s32 ms) { return LOCKED(send_frame(dev, c, f, false)); }
EXPORT_SYMBOL(MI_AO_SendFrame);
int MI_AO_PauseChn(s32 dev, s32 c) { return LOCKED(pause_dev(dev, true)); }
EXPORT_SYMBOL(MI_AO_PauseChn);
int MI_AO_ResumeChn(s32 dev, s32 c) { return LOCKED(pause_dev(dev, false)); }
EXPORT_SYMBOL(MI_AO_ResumeChn);
int MI_AO_ClearChnBuf(s32 dev, s32 c) { return LOCKED(clear_buf(dev, c)); }
EXPORT_SYMBOL(MI_AO_ClearChnBuf);
int MI_AO_QueryChnStat(s32 dev, s32 c, struct u_state *s) { return LOCKED(query(dev, c, s)); }
EXPORT_SYMBOL(MI_AO_QueryChnStat);
int MI_AO_SetVolume(s32 dev, s32 c, s32 db, u32 fading) { return LOCKED(set_volume(dev, c, db, fading)); }
EXPORT_SYMBOL(MI_AO_SetVolume);
int MI_AO_GetVolume(s32 dev, s32 c, s32 *db) { return LOCKED(get_volume(dev, c, db)); }
EXPORT_SYMBOL(MI_AO_GetVolume);
int MI_AO_SetLRVolume(s32 dev, s32 c, s32 l, s32 r, u32 fading) { return LOCKED(set_lr_volume(dev, l, r, fading)); }
EXPORT_SYMBOL(MI_AO_SetLRVolume);
int MI_AO_GetLRVolume(s32 dev, s32 c, s32 *l, s32 *r) { return LOCKED(get_lr_volume(dev, l, r)); }
EXPORT_SYMBOL(MI_AO_GetLRVolume);
int MI_AO_SetMute(s32 dev, s32 c, u8 on) { return LOCKED(set_mute(dev, c, on)); }
EXPORT_SYMBOL(MI_AO_SetMute);
int MI_AO_GetMute(s32 dev, s32 c, u8 *on) { return LOCKED(get_mute(dev, c, on)); }
EXPORT_SYMBOL(MI_AO_GetMute);
int MI_AO_SetChnParam(s32 dev, s32 c, struct u_param *p) { return LOCKED(set_param(dev, c, p)); }
EXPORT_SYMBOL(MI_AO_SetChnParam);
int MI_AO_GetChnParam(s32 dev, s32 c, struct u_param *p) { return LOCKED(get_param(dev, c, p)); }
EXPORT_SYMBOL(MI_AO_GetChnParam);
int MI_AO_SetSrcGain(s32 dev, s32 db) { return LOCKED(set_src_gain(dev, db)); }
EXPORT_SYMBOL(MI_AO_SetSrcGain);

/* the interfaces this build has none of (spec §2.6 «Stubs») */
#define GONE(name) int name(void); int name(void) { return E(0x08); } EXPORT_SYMBOL(name)
GONE(MI_AO_GetAoStartPts); GONE(MI_AO_ReadAoData); GONE(MI_AO_LseekAoData); GONE(MI_AO_EnableReSmp);
GONE(MI_AO_DisableReSmp); GONE(MI_AO_SetVqeAttr); GONE(MI_AO_GetVqeAttr); GONE(MI_AO_EnableVqe);
GONE(MI_AO_DisableVqe); GONE(MI_AO_SetAdecAttr); GONE(MI_AO_GetAdecAttr); GONE(MI_AO_EnableAdec);
GONE(MI_AO_DisableAdec);

/* ---- the module ---- */

static int __init microcam_ao_init(void)
{
	int r, i;

	BUILD_BUG_ON(sizeof(struct u_attr) != 0x34 || sizeof(struct u_param) != 12);
	BUILD_BUG_ON(sizeof(struct u_frame) != 0x120 || offsetof(struct u_frame, len) != 0x54);
	BUILD_BUG_ON(sizeof(struct u_queue) != 0x18 || sizeof(struct pcm_cfg) != 0x28);
	BUILD_BUG_ON(sizeof(struct dev_info) != 0x298);
	for (i = 0; i < DEVS; i++)
		devs[i].id = i;
	/* mi_sys puts the devices' files in it */
	dir = proc_mkdir("mi_modules/mi_ao", NULL);
	if (!dir)
		return -ENOENT;
	r = misc_register(&ao_misc);
	if (r)
		proc_remove(dir);
	return r;
}

static void __exit microcam_ao_exit(void)
{
	misc_deregister(&ao_misc);
	mutex_lock(&api);
	if (users) {
		users = 1;
		users_down();
	}
	mutex_unlock(&api);
	proc_remove(dir);
}

module_init(microcam_ao_init);
module_exit(microcam_ao_exit);
MODULE_LICENSE("Dual MIT/GPL");
MODULE_DESCRIPTION("microcam: audio output driver in place of mi_ao");
