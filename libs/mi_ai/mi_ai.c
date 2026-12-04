/* SPDX-License-Identifier: MIT-0 */
/*
 * libmi_ai: the user-space MI audio input library over /dev/mi_ai for SigmaStar SSC8836 / Mercury6, in place of the
 * vendor's libmi_ai.so. Specification: docs/firmware/components/audio.md §2.1–§2.4, mi-user-abi.md §2–§4.
 *
 * Each call packs its arguments into the /dev/mi_ai payload of spec §2.3 and sends it through the MI wrapper
 * (mi_dev.h). The library keeps its own view of each device: the attribute it set, which devices and channels it
 * enabled, each channel's mi_sys output-port descriptor and the buffer it holds. MI_AI_GetFrame waits on that
 * descriptor, takes the channel's buffer from mi_sys and describes it as a data frame and an echo-reference frame;
 * muting is done here, by zeroing the data. The resampler, VQE, encoder and the AED / SSL / BF detectors are not in
 * this build, as not in the vendor's: those calls answer «not supported».
 *
 * The device records are made at the first call that needs them.
 */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/time.h>

#include "mi_dev.h"

#define PUB __attribute__((visibility("default")))

PUB __attribute__((weak)) const char sstar_mi_so_version_string[] = "OpenMicroCam libmi_ai";

/* libmi_sys's */
struct chn_port { uint32_t mod, dev, chn, port; };
struct buf_info {		/* MI_SYS_BufInfo_t holding raw data, 0x108 bytes */
	uint64_t pts;
	uint32_t rsv0[6];
	uint8_t *va;
	uint32_t rsv1;
	uint64_t pa;
	uint32_t size, content;
	uint8_t eof, rsv2[7];
	uint64_t seq;
	uint8_t rest[0xc0];
};
int MI_SYS_GetFd(struct chn_port *port, int32_t *fd);
int MI_SYS_CloseFd(int32_t fd);
int MI_SYS_ChnOutputPortGetBuf(struct chn_port *port, struct buf_info *b, int32_t *handle);
int MI_SYS_ChnOutputPortPutBuf(int32_t handle);

#define MOD_AI 4
#define CHNS 8
#define E(x) ((int)(0xA0042000u | (x)))
#define E_DEVID		E(0x01)
#define E_CHNID		E(0x02)
#define E_PARAM		E(0x03)
#define E_NULL		E(0x06)
#define E_SUPPORT	E(0x08)
#define E_NOMEM		E(0x0C)
#define E_EMPTY		E(0x0D)
#define E_NO_FD		E(0x10)
#define E_NOT_ENABLED	E(0x17)

#define W(nr, sz)  _IOC(_IOC_WRITE, 'i', (nr), (sz))
#define WR(nr, sz) _IOC(_IOC_READ | _IOC_WRITE, 'i', (nr), (sz))

struct ai_attr {		/* MI_AUDIO_Attr_t, 0x34 bytes */
	uint32_t rate, width, mode, sound, frm_num, pt_num, codec_chn, chn_cnt;
	uint32_t i2s_fmt, mclk;
	uint8_t sync, rsv[3];
	uint32_t tdm_slots, i2s_width;
};
struct ai_frame {		/* MI_AUDIO_Frame_t, 0x120 bytes */
	uint32_t width, sound;
	void *va[16];
	uint64_t pts;
	uint32_t seq;
	uint32_t len[16];
	uint32_t pool[2];
	void *src_va[16];
	uint32_t src_len[16];
};
struct ai_aec { struct ai_frame ref; uint8_t valid, rsv[3]; } __attribute__((packed, aligned(4)));

enum { MONO, STEREO, QUEUE };

struct lib_chn {
	uint8_t on;
	int32_t handle;		/* the buffer GetFrame holds */
	uint32_t seq;		/* the sequence number the next buffer should carry */
	int32_t fd;		/* the channel's mi_sys output-port descriptor, -1 while none */
	pthread_rwlock_t lock;
	FILE *data_dump, *echo_dump[2];
};

struct lib_dev {
	uint8_t on, attr_set;
	struct ai_attr attr;	/* as SetPubAttr set it, or DupChn read it */
	struct lib_chn c[CHNS];
	pthread_rwlock_t lock;
};

static struct mi_dev ai_dev = MI_DEV("ai");
static uint8_t dev_count;	/* asked of the kernel once */
static struct lib_dev *devs;
static pthread_mutex_t devs_made = PTHREAD_MUTEX_INITIALIZER;

static int count(void)
{
	uint8_t n = 0;

	if (dev_count)
		return dev_count;
	if (mi_dev_call(&ai_dev, __func__, WR(0x0e, 1), &n) == 0)
		dev_count = n;
	return dev_count;
}

static int records(void)
{
	int n, i, c;

	pthread_mutex_lock(&devs_made);
	if (!devs && (n = count()) > 0 && (devs = calloc(n, sizeof(*devs)))) {
		for (i = 0; i < n; i++) {
			pthread_rwlock_init(&devs[i].lock, NULL);
			for (c = 0; c < CHNS; c++) {
				pthread_rwlock_init(&devs[i].c[c].lock, NULL);
				devs[i].c[c].fd = -1;
			}
		}
	}
	pthread_mutex_unlock(&devs_made);
	return devs ? 0 : E_NOMEM;
}

/* the device id is known to the kernel and its record exists */
static int dev_ok(int dev)
{
	if (dev < 0 || dev >= count())
		return E_DEVID;
	return records() ? E_DEVID : 0;
}

/* … and the channel is one of the attribute's */
static int chn_ok(int dev, int chn)
{
	int r = dev_ok(dev);

	if (r)
		return r;
	return !devs[dev].attr.chn_cnt || chn < 0 || (uint32_t)chn >= devs[dev].attr.chn_cnt ? E_CHNID : 0;
}

/* ---- the dump files a channel opens at EnableChn (spec §2.4 «Dump to files») ---- */

static int env_on(const char *name)
{
	const char *v = getenv(name);

	return v && *v && strtol(v, NULL, 10) == 1;
}

static void dumps_open(int dev, int chn, int echo)
{
	struct lib_dev *d = &devs[dev];
	const char *dir, *mode;
	char path[0x200];
	int c, last, k;

	if (!env_on(echo ? "MI_AI_DUMP_ECHO_ENABLE" : "MI_AI_DUMP_PCM_ENABLE"))
		return;
	dir = getenv("MI_AI_DUMP_PATH");
	if (!dir || !*dir)
		return;
	if (d->attr.sound == QUEUE)
		c = 0, last = d->attr.chn_cnt;
	else if (d->attr.sound <= STEREO)
		c = chn, last = chn + 1;
	else
		return;
	mode = d->attr.sound == STEREO ? "Stereo" : "Mono";
	for (; c < last; c++) {
		if (!echo) {
			snprintf(path, sizeof(path), "%s/MI_AI_Dev%dChn%d_%dK_%s.pcm", dir, dev, c, d->attr.rate / 1000,
				 mode);
			d->c[c].data_dump = fopen(path, "w+");
		} else if (d->attr.sound <= STEREO || c == 0) {
			for (k = 0; k < 2; k++) {
				snprintf(path, sizeof(path), "%s/MI_AI_Dev%dChn%dSrc%d_%dK_Echo_%s.pcm", dir, dev, c, k,
					 d->attr.rate / 1000, mode);
				d->c[c].echo_dump[k] = fopen(path, "w+");
			}
		}
	}
}

static void dumps_close(int dev, int chn)
{
	struct lib_dev *d = &devs[dev];
	int c = d->attr.sound == QUEUE ? 0 : chn, last = d->attr.sound == QUEUE ? (int)d->attr.chn_cnt : chn + 1, k;

	if (d->attr.sound > QUEUE)
		return;
	for (; c < last; c++) {
		if (d->c[c].data_dump)
			fclose(d->c[c].data_dump);
		d->c[c].data_dump = NULL;
		for (k = 0; k < 2; k++) {
			if (d->c[c].echo_dump[k])
				fclose(d->c[c].echo_dump[k]);
			d->c[c].echo_dump[k] = NULL;
		}
	}
}

/* ---- the device ---- */

PUB int MI_AI_InitDev(void *unused)
{
	(void)unused;
	return mi_dev_fd(&ai_dev) < 0 ? 0x1f : 0;
}

PUB int MI_AI_DeInitDev(void)
{
	return mi_dev_close(&ai_dev);
}

PUB void _MI_AI_InitModule(void)
{
	records();
}

PUB int MI_AI_Init(void)
{
	records();
	return mi_dev_call(&ai_dev, __func__, _IO('i', 0x0b), NULL);
}

PUB int MI_AI_DeInit(void)
{
	return mi_dev_call(&ai_dev, __func__, _IO('i', 0x0c), NULL);
}

PUB int MI_AI_SetPubAttr(int dev, const struct ai_attr *attr)
{
	struct { int32_t dev; struct ai_attr a; } p;
	int r = dev_ok(dev);

	if (r)
		return r;
	if (!attr)
		return E_NULL;
	pthread_rwlock_wrlock(&devs[dev].lock);
	p.dev = dev;
	p.a = *attr;
	r = mi_dev_call(&ai_dev, __func__, W(0x00, sizeof(p)), &p);
	if (r == 0) {
		devs[dev].attr = *attr;
		devs[dev].attr_set = 1;
	}
	pthread_rwlock_unlock(&devs[dev].lock);
	return r;
}

PUB int MI_AI_GetPubAttr(int dev, struct ai_attr *attr)
{
	struct { int32_t dev; struct ai_attr a; } p;
	int r = dev_ok(dev);

	if (r)
		return r;
	if (!attr)
		return E_NULL;
	pthread_rwlock_rdlock(&devs[dev].lock);
	memset(&p, 0, sizeof(p));
	p.dev = dev;
	r = mi_dev_call(&ai_dev, __func__, WR(0x01, sizeof(p)), &p);
	if (r == 0)
		*attr = p.a;
	pthread_rwlock_unlock(&devs[dev].lock);
	return r;
}

PUB int MI_AI_ClrPubAttr(int dev)
{
	int32_t p = dev;

	return mi_dev_call(&ai_dev, __func__, W(0x08, 4), &p);
}

PUB int MI_AI_Enable(int dev)
{
	struct lib_dev *d;
	int32_t p = dev;
	uint32_t c;
	int r = dev_ok(dev);

	if (r)
		return r;
	d = &devs[dev];
	pthread_rwlock_wrlock(&d->lock);
	r = mi_dev_call(&ai_dev, __func__, W(0x02, 4), &p);
	if (r == 0) {
		d->on = 1;
		for (c = 0; c < d->attr.chn_cnt && c < CHNS; c++)
			d->c[c].seq = 0;
	}
	pthread_rwlock_unlock(&d->lock);
	return r;
}

PUB int MI_AI_Disable(int dev)
{
	struct lib_dev *d;
	int32_t p = dev;
	uint32_t c;
	int r = dev_ok(dev);

	if (r)
		return r;
	d = &devs[dev];
	pthread_rwlock_wrlock(&d->lock);
	r = mi_dev_call(&ai_dev, __func__, W(0x03, 4), &p);
	if (r == 0) {
		for (c = 0; c < CHNS; c++) {
			pthread_rwlock_wrlock(&d->c[c].lock);
			if (d->c[c].fd != -1)
				MI_SYS_CloseFd(d->c[c].fd);
			d->c[c].fd = -1;
			d->c[c].on = 0;
			d->c[c].seq = 0;
			d->c[c].handle = 0;
			pthread_rwlock_unlock(&d->c[c].lock);
		}
		d->on = 0;
	}
	pthread_rwlock_unlock(&d->lock);
	return r;
}

/* ---- the channels ---- */

PUB int MI_AI_EnableChn(int dev, int chn)
{
	struct { int32_t dev, chn; } p = { dev, chn };
	struct chn_port port = { MOD_AI, dev, chn, 0 };
	struct lib_chn *k;
	int r = chn_ok(dev, chn), got;

	if (r)
		return r;
	k = &devs[dev].c[chn];
	pthread_rwlock_rdlock(&devs[dev].lock);
	pthread_rwlock_wrlock(&k->lock);
	r = mi_dev_call(&ai_dev, __func__, W(0x04, sizeof(p)), &p);
	if (r == 0) {
		if (k->fd == -1) {
			got = MI_SYS_GetFd(&port, &k->fd);
			if (got) {
				k->fd = -1;
				r = got;
				goto out;
			}
		}
		dumps_open(dev, chn, 0);
		dumps_open(dev, chn, 1);
		k->on = 1;
		k->seq = 0;
		k->handle = 0;
	}
out:
	pthread_rwlock_unlock(&k->lock);
	pthread_rwlock_unlock(&devs[dev].lock);
	return r;
}

PUB int MI_AI_DisableChn(int dev, int chn)
{
	struct { int32_t dev, chn; } p = { dev, chn };
	struct lib_chn *k;
	int r = chn_ok(dev, chn);

	if (r)
		return r;
	k = &devs[dev].c[chn];
	pthread_rwlock_rdlock(&devs[dev].lock);
	pthread_rwlock_wrlock(&k->lock);
	r = mi_dev_call(&ai_dev, __func__, W(0x05, sizeof(p)), &p);
	if (r == 0) {
		if (k->fd != -1)
			MI_SYS_CloseFd(k->fd);
		k->fd = -1;
		dumps_close(dev, chn);
		k->on = 0;
		k->seq = 0;
		k->handle = 0;
	}
	pthread_rwlock_unlock(&k->lock);
	pthread_rwlock_unlock(&devs[dev].lock);
	return r;
}

/* a second process attaches to a device another one set up: the attribute read back, the device enabled if not yet */
PUB int MI_AI_DupChn(int dev, int chn)
{
	int r;

	records();
	if (!devs[dev].attr_set) {
		r = MI_AI_GetPubAttr(dev, &devs[dev].attr);
		if (r)
			return r;
		devs[dev].attr_set = 1;
	}
	if (!devs[dev].on && (r = MI_AI_Enable(dev)))
		return r;
	return MI_AI_EnableChn(dev, chn);
}

/* ---- the frames (spec §2.4 MI_AI_GetFrame) ---- */

/* the channel's buffer: `data` blocks of its own samples, then `ref` blocks of echo reference, `per` bytes each */
static void frame_describe(struct lib_dev *d, struct lib_chn *k, struct buf_info *b, uint32_t data, uint32_t ref,
			   int mute, struct ai_frame *f, struct ai_aec *aec)
{
	uint32_t per = b->size / (data + ref), i;
	uint8_t *va = b->va;

	f->width = d->attr.width;
	f->sound = d->attr.sound;
	f->pts = b->pts;
	f->seq = (uint32_t)b->seq;
	if (d->attr.sound <= STEREO) {
		f->va[0] = f->src_va[0] = va;
		f->len[0] = f->src_len[0] = per * data;
		if (mute)
			memset(va, 0, per * data);
		if (k->data_dump)
			fwrite(va, per * data, 1, k->data_dump);
		if (d->attr.sound == MONO) {
			for (i = 0; i < ref && i < 2; i++)
				if (k->echo_dump[i])
					fwrite(va + per * (data + i), per * data, 1, k->echo_dump[i]);
		} else if (k->echo_dump[0]) {
			fwrite(va + per * data, per * data, 1, k->echo_dump[0]);
		}
	} else if (d->attr.sound == QUEUE) {
		for (i = 0; i < data && i < 16; i++) {
			f->va[i] = f->src_va[i] = va + per * i;
			f->len[i] = f->src_len[i] = per;
			if (mute)
				memset(va + per * i, 0, per);
			if (i < CHNS && d->c[i].data_dump)
				fwrite(va + per * i, per, 1, d->c[i].data_dump);
		}
		for (i = 0; i < ref && i < 2 * CHNS; i++)
			if (d->c[i / 2].echo_dump[i % 2])
				fwrite(va + per * (data + i), per, 1, d->c[i / 2].echo_dump[i % 2]);
	}
	if (!aec)
		return;
	/* the header, the valid flag and the first eight blocks; the rest is the caller's */
	aec->ref.width = d->attr.width;
	aec->ref.sound = d->attr.sound;
	aec->ref.pts = b->pts;
	aec->ref.seq = (uint32_t)b->seq;
	memset(aec->ref.va, 0, 8 * sizeof(aec->ref.va[0]));
	memset(aec->ref.len, 0, 8 * sizeof(aec->ref.len[0]));
	aec->valid = ref != 0;
	if (!ref)
		return;
	if (d->attr.sound == MONO || d->attr.sound == QUEUE) {
		for (i = 0; i < ref && i < 16; i++) {
			aec->ref.va[i] = va + per * (data + i);
			aec->ref.len[i] = per;
		}
	} else if (d->attr.sound == STEREO) {
		for (i = 0; i < ref / 2 && i < 16; i++) {
			aec->ref.va[i] = va + per * data;
			aec->ref.len[i] = per * ref;
		}
	}
}

PUB int MI_AI_GetFrame(int dev, int chn, struct ai_frame *f, struct ai_aec *aec, int ms)
{
	struct chn_port port = { MOD_AI, dev, chn, 0 };
	struct { int32_t dev, chn; uint8_t mute, rsv[3]; } m = { dev, chn, 0, { 0 } };
	struct { int32_t dev, chn; uint32_t data, ref; } info = { dev, chn, 0, 0 };
	struct timeval tv, *wait = NULL;
	struct buf_info b;
	struct lib_dev *d;
	struct lib_chn *k;
	fd_set ready;
	int32_t h = 0;
	int r = chn_ok(dev, chn), mute;

	if (r)
		return r;
	if (!f)
		return E_NULL;
	if (ms < -1)
		return E_PARAM;
	d = &devs[dev];
	k = &d->c[chn];
	pthread_rwlock_rdlock(&d->lock);
	pthread_rwlock_rdlock(&k->lock);
	if (d->on != 1 || k->on != 1) {
		r = E_NOT_ENABLED;
		goto out;
	}
	if (k->fd == -1) {
		r = E_NO_FD;
		goto out;
	}
	memset(f, 0, sizeof(*f));
	memset(&b, 0, sizeof(b));
	FD_ZERO(&ready);
	FD_SET(k->fd, &ready);
	if (ms != -1) {
		tv.tv_sec = ms / 1000;
		tv.tv_usec = (ms % 1000) * 1000;
		wait = &tv;
	}
	if (select(k->fd + 1, &ready, NULL, NULL, wait) <= 0 || !FD_ISSET(k->fd, &ready)) {
		r = E_EMPTY;
		goto out;
	}
	r = MI_SYS_ChnOutputPortGetBuf(&port, &b, &h);
	if (r)
		goto out;
	mute = mi_dev_call(&ai_dev, __func__, WR(0x10, sizeof(m)), &m) == 0 && m.mute == 1;
	if (mi_dev_call(&ai_dev, __func__, WR(0x11, sizeof(info)), &info))
		info.data = info.ref = 0;
	k->handle = h;
	k->seq = (uint32_t)b.seq;
	frame_describe(d, k, &b, info.data, info.ref, mute, f, aec);
	k->seq = (uint32_t)b.seq + 1;
out:
	pthread_rwlock_unlock(&k->lock);
	pthread_rwlock_unlock(&d->lock);
	return r;
}

PUB int MI_AI_ReleaseFrame(int dev, int chn)
{
	struct lib_dev *d;
	int r = chn_ok(dev, chn);

	if (r)
		return r;
	d = &devs[dev];
	pthread_rwlock_rdlock(&d->lock);
	pthread_rwlock_rdlock(&d->c[chn].lock);
	if (d->on == 1 && d->c[chn].on == 1)
		MI_SYS_ChnOutputPortPutBuf(d->c[chn].handle);
	else
		r = E_NOT_ENABLED;
	pthread_rwlock_unlock(&d->c[chn].lock);
	pthread_rwlock_unlock(&d->lock);
	return r;
}

/* ---- gains, mute, echo reference: the payload of the table, no logic of their own ---- */

PUB int MI_AI_SetChnParam(int dev, int chn, const uint32_t *param)
{
	struct { int32_t dev, chn; uint32_t param[3]; } p = { dev, chn, { 0 } };

	if (!param)
		return E_NULL;
	memcpy(p.param, param, sizeof(p.param));
	return mi_dev_call(&ai_dev, __func__, W(0x06, sizeof(p)), &p);
}

PUB int MI_AI_GetChnParam(int dev, int chn, uint32_t *param)
{
	struct { int32_t dev, chn; uint32_t param[3]; } p = { dev, chn, { 0 } };
	int r;

	if (!param)
		return E_NULL;
	r = mi_dev_call(&ai_dev, __func__, WR(0x07, sizeof(p)), &p);
	if (r == 0)
		memcpy(param, p.param, sizeof(p.param));
	return r;
}

PUB int MI_AI_SetVqeVolume(int dev, int chn, int volume)
{
	struct { int32_t dev, chn, vol; } p = { dev, chn, volume };

	return mi_dev_call(&ai_dev, __func__, W(0x09, sizeof(p)), &p);
}

PUB int MI_AI_GetVqeVolume(int dev, int chn, int *volume)
{
	struct { int32_t dev, chn, vol; } p = { dev, chn, 0 };
	int r;

	if (!volume)
		return E_NULL;
	r = mi_dev_call(&ai_dev, __func__, WR(0x0a, sizeof(p)), &p);
	if (r == 0)
		*volume = p.vol;
	return r;
}

PUB int MI_AI_SetExtAecChn(int dev, int chn, int ref)
{
	struct { int32_t dev, chn, ref; } p = { dev, chn, ref };

	return mi_dev_call(&ai_dev, __func__, W(0x0d, sizeof(p)), &p);
}

PUB int MI_AI_SetMute(int dev, int chn, uint8_t mute)
{
	struct { int32_t dev, chn; uint8_t mute, rsv[3]; } p = { dev, chn, mute, { 0 } };

	return mi_dev_call(&ai_dev, __func__, W(0x0f, sizeof(p)), &p);
}

PUB int MI_AI_GetMute(int dev, int chn, uint8_t *mute)
{
	struct { int32_t dev, chn; uint8_t mute, rsv[3]; } p = { dev, chn, 0, { 0 } };
	int r;

	if (!mute)
		return E_NULL;
	r = mi_dev_call(&ai_dev, __func__, WR(0x10, sizeof(p)), &p);
	if (r == 0)
		*mute = p.mute;
	return r;
}

/* ---- the interfaces this build has none of (spec §2.4 «Stubs») ---- */
#define GONE(name) PUB int name(void) { return E_SUPPORT; }
GONE(MI_AI_EnableReSmp) GONE(MI_AI_DisableReSmp) GONE(MI_AI_SetVqeAttr) GONE(MI_AI_GetVqeAttr)
GONE(MI_AI_EnableVqe) GONE(MI_AI_DisableVqe) GONE(MI_AI_SetAencAttr) GONE(MI_AI_GetAencAttr)
GONE(MI_AI_EnableAenc) GONE(MI_AI_DisableAenc) GONE(MI_AI_SaveFile) GONE(MI_AI_SetAedAttr)
GONE(MI_AI_GetAedAttr) GONE(MI_AI_EnableAed) GONE(MI_AI_DisableAed) GONE(MI_AI_GetAedResult)
GONE(MI_AI_SetSslInitAttr) GONE(MI_AI_GetSslInitAttr) GONE(MI_AI_SetSslConfigAttr) GONE(MI_AI_GetSslConfigAttr)
GONE(MI_AI_EnableSsl) GONE(MI_AI_DisableSsl) GONE(MI_AI_GetSslDoa) GONE(MI_AI_SetBfInitAttr)
GONE(MI_AI_GetBfInitAttr) GONE(MI_AI_SetBfConfigAttr) GONE(MI_AI_GetBfConfigAttr) GONE(MI_AI_EnableBf)
GONE(MI_AI_DisableBf) GONE(MI_AI_SetBfAngle)
