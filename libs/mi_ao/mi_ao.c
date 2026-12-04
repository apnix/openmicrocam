/* SPDX-License-Identifier: MIT-0 */
/*
 * libmi_ao: the user-space MI audio output library over /dev/mi_ao for SigmaStar SSC8836 / Mercury6, in place of the
 * vendor's libmi_ao.so. Specification: docs/firmware/components/audio.md §2.1, §2.2, §2.5, §2.6, mi-user-abi.md §2–§4.
 *
 * Each call packs its arguments into the /dev/mi_ao payload of spec §2.5 and sends it through the MI wrapper
 * (mi_dev.h). MI_AO_SendFrame has logic of its own: every frame arrives on channel 0 with each channel's samples in
 * its own block; they go into one software queue per channel (0xC800 bytes), and the queues are drained to the kernel
 * in chunks of at most 0x6400 bytes a channel, two mono channels interleaved into one stereo stream, once the kernel's
 * ring has room (asked every 20 ms). After each chunk the kernel is told how full each queue is. The resampler, VQE
 * and decoder are not in this build, as not in the vendor's: those calls answer «not supported».
 *
 * It answers as the vendor's library does, its faults included, but where noted «differs»: the device records are made
 * at the first call that needs them (the vendor's stops the process on a call made before Init, SetPubAttr,
 * GetPubAttr or DupChn).
 */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mi_dev.h"

#define PUB __attribute__((visibility("default")))

PUB __attribute__((weak)) const char sstar_mi_so_version_string[] = "OpenMicroCam libmi_ao";

/* libcam_os_wrapper's */
struct cam_time { uint32_t sec, nsec; };
void CamOsGetTimeOfDay(struct cam_time *t);
void CamOsUsSleep(uint32_t us);

#define CHNS		2
#define QUEUE_SIZE	0xc800
#define CHUNK		0x6400
#define HEADROOM	0x80	/* the room the kernel's ring keeps above a send */
#define POLL_MS		20

#define E(x) ((int)(0xA0052000u | (x)))
#define E_DEVID		E(0x01)
#define E_CHNID		E(0x02)
#define E_PARAM		E(0x03)
#define E_NULL		E(0x06)
#define E_NOT_CONFIG	E(0x07)
#define E_SUPPORT	E(0x08)
#define E_STATE		E(0x09)
#define E_NOMEM		E(0x0C)
#define E_FULL		E(0x0D)
#define E_SHORT		E(0x0E)
#define E_BUSY		E(0x12)
#define E_NOT_ENABLED	E(0x17)

#define W(nr, sz)  _IOC(_IOC_WRITE, 'i', (nr), (sz))
#define WR(nr, sz) _IOC(_IOC_READ | _IOC_WRITE, 'i', (nr), (sz))

struct ao_attr {		/* MI_AUDIO_Attr_t, 0x34 bytes */
	uint32_t rate, width, mode, sound, frm_num, pt_num, codec_chn, chn_cnt;
	uint32_t i2s_fmt, mclk;
	uint8_t sync, rsv[3];
	uint32_t tdm_slots, i2s_width;
};
struct ao_frame {		/* MI_AUDIO_Frame_t, 0x120 bytes */
	uint32_t width, sound;
	void *va[16];
	uint64_t pts;
	uint32_t seq;
	uint32_t len[16];
	uint32_t pool[2];
	void *src_va[16];
	uint32_t src_len[16];
};
struct ao_state { uint32_t total, free, busy; };	/* MI_AO_ChnState_t, bytes */

enum { MONO, STEREO, QUEUE };

struct queue { uint32_t wr, rd, size, used; uint8_t *buf; };

struct lib_chn {
	uint8_t on;
	uint8_t *scratch;	/* a channel's share of a chunk, before two are interleaved */
	struct queue q;
	pthread_rwlock_t lock;
	uint64_t sent;		/* bytes given to the kernel since Enable */
	FILE *dump;
};

struct lib_dev {
	uint8_t on, attr_set, paused;
	struct ao_attr attr;
	struct lib_chn c[CHNS];
	pthread_rwlock_t lock;
	uint64_t enabled_at;	/* seconds */
	uint8_t *chunk;		/* what one send gives the kernel */
};

static struct mi_dev ao_dev = MI_DEV("ao");
static uint8_t dev_count;
static struct lib_dev *devs;
static pthread_mutex_t devs_made = PTHREAD_MUTEX_INITIALIZER;

static int count(void)
{
	uint8_t n = 0;

	if (dev_count)
		return dev_count;
	if (mi_dev_call(&ao_dev, __func__, WR(0x1b, 1), &n) == 0)
		dev_count = n;
	return dev_count;
}

PUB int _MI_AO_InitGlobalData(void)
{
	int n, i, c;

	pthread_mutex_lock(&devs_made);
	if (!devs && (n = count()) > 0 && (devs = calloc(n, sizeof(*devs)))) {
		for (i = 0; i < n; i++) {
			pthread_rwlock_init(&devs[i].lock, NULL);
			for (c = 0; c < CHNS; c++)
				pthread_rwlock_init(&devs[i].c[c].lock, NULL);
		}
	}
	pthread_mutex_unlock(&devs_made);
	return devs ? 0 : E_NOMEM;
}

PUB void _MI_AO_InitModule(void)
{
	_MI_AO_InitGlobalData();
}

static int dev_ok(int dev)
{
	if (dev < 0 || dev >= count())
		return E_DEVID;
	return _MI_AO_InitGlobalData() ? E_DEVID : 0;
}

static int chn_ok(int dev, int chn)
{
	int r = dev_ok(dev);

	if (r)
		return r;
	return !devs[dev].attr.chn_cnt || chn < 0 || (uint32_t)chn >= devs[dev].attr.chn_cnt ? E_CHNID : 0;
}

static uint64_t now_sec(void)
{
	struct cam_time t;

	CamOsGetTimeOfDay(&t);
	return t.sec;
}

/* ---- the dump file a channel opens at EnableChn (spec §2.6 «Dump») ---- */

PUB int _MI_AO_OpenDumpFile(int dev, int chn, int unused)
{
	const char *v = getenv("MI_AO_DUMP_PCM_ENABLE"), *dir;
	char path[0x200];

	(void)unused;
	if (chn_ok(dev, chn) || !v || !*v || strtol(v, NULL, 10) != 1)
		return 0;
	dir = getenv("MI_AO_DUMP_PATH");
	if (!dir || !*dir) {
		printf("mi_ao: MI_AO_DUMP_PATH is not set\n");
		return 0;
	}
	snprintf(path, sizeof(path), "%s/MI_AO_Dev%dChn%d_%dK_%s.pcm", dir, dev, chn, devs[dev].attr.rate / 1000,
		 devs[dev].attr.sound == STEREO ? "Stereo" : "Mono");
	devs[dev].c[chn].dump = fopen(path, "w+");
	return 0;
}

PUB int _MI_AO_CloseDumpFile(int dev, int chn, int unused)
{
	(void)unused;
	if (chn_ok(dev, chn))
		return 0;
	if (devs[dev].c[chn].dump)
		fclose(devs[dev].c[chn].dump);
	devs[dev].c[chn].dump = NULL;
	return 0;
}

/* ---- the device ---- */

PUB int MI_AO_InitDev(void *unused)
{
	(void)unused;
	return mi_dev_fd(&ao_dev) < 0 ? 0x1f : 0;
}

PUB int MI_AO_DeInitDev(void)
{
	return mi_dev_close(&ao_dev);
}

PUB int MI_AO_Init(void)
{
	_MI_AO_InitGlobalData();
	return mi_dev_call(&ao_dev, __func__, _IO('i', 0x16), NULL);
}

PUB int MI_AO_DeInit(void)
{
	return mi_dev_call(&ao_dev, __func__, _IO('i', 0x17), NULL);
}

PUB int MI_AO_SetPubAttr(int dev, const struct ao_attr *attr)
{
	struct { int32_t dev; struct ao_attr a; } p;
	int r = dev_ok(dev);

	if (r)
		return r;
	if (!attr)
		return E_NULL;
	pthread_rwlock_wrlock(&devs[dev].lock);
	p.dev = dev;
	p.a = *attr;
	r = mi_dev_call(&ao_dev, __func__, W(0x00, sizeof(p)), &p);
	if (r == 0) {
		devs[dev].attr = *attr;
		devs[dev].attr_set = 1;
	}
	pthread_rwlock_unlock(&devs[dev].lock);
	return r;
}

PUB int MI_AO_GetPubAttr(int dev, struct ao_attr *attr)
{
	struct { int32_t dev; struct ao_attr a; } p;
	int r = dev_ok(dev);

	if (r)
		return r;
	pthread_rwlock_rdlock(&devs[dev].lock);
	memset(&p, 0, sizeof(p));
	p.dev = dev;
	r = mi_dev_call(&ao_dev, __func__, WR(0x01, sizeof(p)), &p);
	if (r == 0)
		*attr = p.a;
	pthread_rwlock_unlock(&devs[dev].lock);
	return r;
}

PUB int MI_AO_ClrPubAttr(int dev)
{
	int32_t p = dev;

	return mi_dev_call(&ao_dev, __func__, W(0x11, 4), &p);
}

PUB int MI_AO_Enable(int dev)
{
	struct lib_dev *d;
	int32_t p = dev;
	int r = dev_ok(dev), c;

	if (r)
		return r;
	d = &devs[dev];
	pthread_rwlock_wrlock(&d->lock);
	if (d->attr_set != 1) {
		r = E_NOT_CONFIG;
	} else if (d->on != 1) {
		d->chunk = malloc(QUEUE_SIZE);
		if (!d->chunk) {
			r = E_NOMEM;
		} else {
			r = mi_dev_call(&ao_dev, __func__, W(0x02, 4), &p);
			if (r == 0) {
				d->on = 1;
				for (c = 0; c < CHNS && (uint32_t)c < d->attr.chn_cnt; c++)
					d->c[c].sent = 0;
				d->enabled_at = now_sec();
			}
		}
	}
	pthread_rwlock_unlock(&d->lock);
	return r;
}

PUB int MI_AO_Disable(int dev)
{
	struct lib_dev *d;
	int32_t p = dev;
	int r = dev_ok(dev);

	if (r)
		return r;
	d = &devs[dev];
	pthread_rwlock_wrlock(&d->lock);
	if (d->on) {
		if (d->c[0].on == 1 || d->c[1].on == 1) {
			r = E_BUSY;
		} else {
			free(d->chunk);
			d->chunk = NULL;
			r = mi_dev_call(&ao_dev, __func__, W(0x03, 4), &p);
			if (r == 0)
				d->on = 0;
		}
	}
	pthread_rwlock_unlock(&d->lock);
	return r;
}

/* ---- the channels ---- */

static void chn_free(struct lib_chn *k)
{
	free(k->q.buf);
	free(k->scratch);
	memset(&k->q, 0, sizeof(k->q));
	k->scratch = NULL;
}

PUB int MI_AO_EnableChn(int dev, int chn)
{
	struct { int32_t dev, chn; } p = { dev, chn };
	struct lib_chn *k;
	int r = chn_ok(dev, chn);

	if (r)
		return r;
	k = &devs[dev].c[chn];
	pthread_rwlock_rdlock(&devs[dev].lock);
	pthread_rwlock_wrlock(&k->lock);
	if (devs[dev].on != 1) {
		r = E_NOT_ENABLED;
	} else if (k->on != 1) {
		r = mi_dev_call(&ao_dev, __func__, W(0x04, sizeof(p)), &p);
		if (r == 0) {
			k->q = (struct queue){ 0, 0, QUEUE_SIZE, 0, malloc(QUEUE_SIZE) };
			k->scratch = malloc(QUEUE_SIZE);
			if (!k->q.buf || !k->scratch) {
				chn_free(k);
				mi_dev_call(&ao_dev, __func__, W(0x05, sizeof(p)), &p);
				r = E_NOMEM;
			} else {
				_MI_AO_OpenDumpFile(dev, chn, 0);
				k->on = 1;
			}
		}
	}
	pthread_rwlock_unlock(&k->lock);
	pthread_rwlock_unlock(&devs[dev].lock);
	return r;
}

PUB int MI_AO_DisableChn(int dev, int chn)
{
	struct { int32_t dev, chn; } p = { dev, chn };
	struct lib_chn *k;
	int r = chn_ok(dev, chn);

	if (r)
		return r;
	k = &devs[dev].c[chn];
	pthread_rwlock_rdlock(&devs[dev].lock);
	pthread_rwlock_wrlock(&k->lock);
	if (devs[dev].on != 1) {
		r = E_NOT_ENABLED;
	} else if (k->on) {
		r = mi_dev_call(&ao_dev, __func__, W(0x05, sizeof(p)), &p);
		if (r == 0) {
			chn_free(k);
			_MI_AO_CloseDumpFile(dev, chn, 0);
			k->on = 0;
		}
	}
	pthread_rwlock_unlock(&k->lock);
	pthread_rwlock_unlock(&devs[dev].lock);
	return r;
}

PUB int MI_AO_DupChn(int dev, int chn)
{
	int r;

	_MI_AO_InitModule();
	if (!devs[dev].attr_set) {
		r = MI_AO_GetPubAttr(dev, &devs[dev].attr);
		if (r)
			return r;
		devs[dev].attr_set = 1;
	}
	if (!devs[dev].on && (r = MI_AO_Enable(dev)))
		return r;
	return MI_AO_EnableChn(dev, chn);
}

/* ---- playback state ---- */

PUB int MI_AO_QueryChnStat(int dev, int chn, struct ao_state *s)
{
	struct { int32_t dev, chn; struct ao_state s; } p = { dev, chn, { 0, 0, 0 } };
	int r = chn_ok(dev, chn);

	if (r)
		return r;
	if (!s)
		return E_NULL;
	if (devs[dev].on != 1 || devs[dev].c[chn].on != 1)
		return E_NOT_ENABLED;
	r = mi_dev_call(&ao_dev, __func__, WR(0x0a, sizeof(p)), &p);
	if (r == 0)
		*s = p.s;
	return r;
}

static int pause_set(int dev, uint8_t pause, unsigned nr, const char *fn)
{
	struct lib_dev *d;
	int32_t p = dev;
	int r = dev_ok(dev);

	if (r)
		return r;
	d = &devs[dev];
	pthread_rwlock_rdlock(&d->lock);
	if (d->on != 1)
		r = E_NOT_ENABLED;
	else if (d->paused == pause)
		r = E_STATE;
	else if ((r = mi_dev_call(&ao_dev, fn, W(nr, 4), &p)) == 0)
		d->paused = pause;
	pthread_rwlock_unlock(&d->lock);
	return r;
}

/* pause is the device's: the channel is not sent */
PUB int MI_AO_PauseChn(int dev, int chn)
{
	(void)chn;
	return pause_set(dev, 1, 0x07, __func__);
}

PUB int MI_AO_ResumeChn(int dev, int chn)
{
	(void)chn;
	return pause_set(dev, 0, 0x08, __func__);
}

PUB int MI_AO_ClearChnBuf(int dev, int chn)
{
	struct { int32_t dev, chn; } p = { dev, chn };
	struct lib_chn *k;
	int r = chn_ok(dev, chn);

	if (r)
		return r;
	k = &devs[dev].c[chn];
	pthread_rwlock_rdlock(&devs[dev].lock);
	pthread_rwlock_rdlock(&k->lock);
	if (devs[dev].on != 1 || k->on != 1) {
		r = E_NOT_ENABLED;
	} else if ((r = mi_dev_call(&ao_dev, __func__, W(0x09, sizeof(p)), &p)) == 0) {
		k->q.wr = k->q.rd = k->q.used = 0;
	}
	pthread_rwlock_unlock(&k->lock);
	pthread_rwlock_unlock(&devs[dev].lock);
	return r;
}

/* ---- SendFrame (spec §2.6) ---- */

static void queue_put(struct queue *q, const uint8_t *src, uint32_t n)
{
	uint32_t first = q->size - q->wr;

	if (n > first) {
		memcpy(q->buf + q->wr, src, first);
		memcpy(q->buf, src + first, n - first);
	} else {
		memcpy(q->buf + q->wr, src, n);
	}
	q->wr = (q->wr + n) % q->size;
	q->used += n;
}

static int queue_take(struct queue *q, uint8_t *dst, uint32_t n)
{
	uint32_t first = q->size - q->rd;

	if (!q || !dst)
		return E_NULL;
	if (q->used < n)
		return E_SHORT;
	if (n > first) {
		memcpy(dst, q->buf + q->rd, first);
		memcpy(dst + first, q->buf, n - first);
	} else {
		memcpy(dst, q->buf + q->rd, n);
	}
	q->rd = (q->rd + n) % q->size;
	q->used -= n;
	return 0;
}

/* Work in whole samples or stereo pairs, with the same chunk in the room check and the send. */
static uint32_t sendable(const struct lib_dev *d, uint32_t first, uint32_t second)
{
	uint32_t unit = d->attr.width == 1 ? 4 : 2;

	if (d->attr.chn_cnt == 2 && second < first)
		first = second;
	if (d->attr.sound == STEREO)
		unit *= 2;
	return first / unit * unit;
}

static uint32_t chunk_size(uint32_t left)
{
	return left < CHUNK ? left : CHUNK;
}

/* the queues to the kernel, chunk by chunk */
static int drain(int dev)
{
	struct lib_dev *d = &devs[dev];
	struct { int32_t dev, chn; struct ao_frame f; int32_t ms; } send;
	struct { int32_t dev, chn; uint32_t size, used; uint64_t run, sent; } status;
	struct ao_state st;
	uint32_t bps = d->attr.width == 1 ? 4 : 2, srcs = d->attr.chn_cnt;
	uint32_t left = sendable(d, d->c[0].q.used, d->c[1].q.used), chunk, i, n;
	uint16_t *out, *a, *b;
	int r;

	while (left) {
		chunk = chunk_size(left);
		r = MI_AO_QueryChnStat(dev, 0, &st);
		if (r)
			return r;
		if (st.free <= srcs * chunk + HEADROOM)
			return E_FULL;
		memset(d->chunk, 0, QUEUE_SIZE);
		if (srcs == 1) {
			r = queue_take(&d->c[0].q, d->chunk, chunk);
			if (r)
				return r;
			if (d->c[0].dump)
				fwrite(d->chunk, chunk, 1, d->c[0].dump);
		} else {
			for (i = 0; i < CHNS; i++) {
				memset(d->c[i].scratch, 0, QUEUE_SIZE);
				r = queue_take(&d->c[i].q, d->c[i].scratch, chunk);
				if (r)
					return r;
				if (d->c[i].dump)
					fwrite(d->c[i].scratch, chunk, 1, d->c[i].dump);
			}
			/* two mono streams, sample by sample into one stereo stream */
			out = (uint16_t *)d->chunk;
			a = (uint16_t *)d->c[0].scratch;
			b = (uint16_t *)d->c[1].scratch;
			for (i = 0, n = chunk / bps; i < n; i++) {
				out[2 * i] = a[i];
				out[2 * i + 1] = b[i];
			}
		}
		memset(&send, 0, sizeof(send));
		send.dev = dev;
		send.f.va[0] = d->chunk;
		send.f.len[0] = srcs * chunk;
		r = mi_dev_call(&ao_dev, __func__, W(0x06, sizeof(send)), &send);
		if (r)
			return r;
		left -= chunk;
		for (i = 0; i < srcs; i++) {
			d->c[i].sent += chunk;
			status = (typeof(status)){ dev, i, d->c[i].q.size, d->c[i].q.used, now_sec() - d->enabled_at,
						   d->c[i].sent };
			mi_dev_call(&ao_dev, __func__, W(0x12, sizeof(status)), &status);
		}
	}
	return 0;
}

/* the bytes one channel's queue would hold with this frame in it; the queue alone when the frame does not fit */
static uint32_t queued_with(struct lib_chn *k, const void *data, uint32_t len, int *dropped)
{
	if (len + k->q.used > k->q.size) {
		*dropped = 1;
		return k->q.used;
	}
	if (!k->q.buf || !data)
		return k->q.used;
	return len + k->q.used;
}

PUB int MI_AO_SendFrame(int dev, int chn, const struct ao_frame *f, int ms)
{
	struct lib_dev *d;
	struct ao_state st;
	uint32_t n, need, i, cnt, first, second = 0;
	int r = chn_ok(dev, chn), dropped = 0, tries, forever;

	if (r)
		return r;
	if (!f)
		return E_NULL;
	if (ms < -1 || chn != 0)
		return E_PARAM;
	d = &devs[dev];
	cnt = d->attr.chn_cnt;
	pthread_rwlock_rdlock(&d->lock);
	for (i = 0; i < cnt && i < CHNS; i++)
		pthread_rwlock_rdlock(&d->c[i].lock);
	if (d->on != 1 || d->c[0].on != 1) {
		r = E_NOT_ENABLED;
		goto out;
	}
	for (i = 0; i < cnt; i++)
		if (f->len[i] - 1 >= QUEUE_SIZE) {
			r = E_PARAM;
			goto out;
		}
	forever = ms == -1;
	tries = ms <= 0 ? 0 : ms < POLL_MS ? 1 : ms / POLL_MS;
	if (d->attr.sound > STEREO || cnt > CHNS) {
		r = E_PARAM;
		goto out;
	}
	first = queued_with(&d->c[0], f->va[0], f->len[0], &dropped);
	if (cnt == 2) {
		if (d->attr.sound != MONO) {
			r = E_PARAM;
			goto out;
		}
		second = queued_with(&d->c[1], f->va[1], f->len[1], &dropped);
	}
	need = cnt * chunk_size(sendable(d, first, second));
	/* wait for the kernel's ring to have room for it */
	for (;;) {
		r = MI_AO_QueryChnStat(dev, 0, &st);
		if (r == 0) {
			if (st.total <= need + HEADROOM) {
				r = E_FULL;
				goto out;
			}
			if (st.free > need + HEADROOM)
				break;
		}
		if (forever) {
			if (d->paused) {
				r = E_FULL;
				goto out;
			}
		} else if (tries-- <= 0) {
			r = E_FULL;
			goto out;
		}
		CamOsUsSleep(POLL_MS * 1000);
	}
	for (i = 0; i < cnt; i++) {
		struct lib_chn *k = &d->c[i];

		if (!k->q.buf || !f->va[i])
			continue;
		n = (int32_t)f->len[i] < 0 ? 0 : f->len[i];
		if (k->q.used + n > k->q.size)
			dropped = 1;
		else
			queue_put(&k->q, f->va[i], n);
	}
	r = drain(dev);
	if (dropped)
		r = E_FULL;
out:
	for (i = 0; i < cnt && i < CHNS; i++)
		pthread_rwlock_unlock(&d->c[i].lock);
	pthread_rwlock_unlock(&d->lock);
	return r;
}

/* ---- volume, mute, gains: the payload of the table, no logic of their own ---- */

PUB int MI_AO_SetVolume(int dev, int chn, int db, uint32_t fading)
{
	struct { int32_t dev, chn, db; uint32_t fading; } p = { dev, chn, db, fading };

	return mi_dev_call(&ao_dev, __func__, W(0x0b, sizeof(p)), &p);
}

PUB int MI_AO_GetVolume(int dev, int chn, int *db)
{
	struct { int32_t dev, chn, db; } p = { dev, chn, 0 };
	int r;

	if (!db)
		return E_NULL;
	r = mi_dev_call(&ao_dev, __func__, WR(0x0c, sizeof(p)), &p);
	if (r == 0)
		*db = p.db;
	return r;
}

PUB int MI_AO_SetLRVolume(int dev, int chn, int left, int right, uint32_t fading)
{
	struct { int32_t dev, chn, left, right; uint32_t fading; } p = { dev, chn, left, right, fading };

	return mi_dev_call(&ao_dev, __func__, W(0x0d, sizeof(p)), &p);
}

PUB int MI_AO_GetLRVolume(int dev, int chn, int *left, int *right)
{
	struct { int32_t dev, chn, left, right; } p = { dev, chn, 0, 0 };
	int r;

	if (!left || !right)
		return E_NULL;
	r = mi_dev_call(&ao_dev, __func__, WR(0x0e, sizeof(p)), &p);
	if (r == 0) {
		*left = p.left;
		*right = p.right;
	}
	return r;
}

PUB int MI_AO_SetMute(int dev, int chn, uint8_t mute)
{
	struct { int32_t dev, chn; uint8_t mute, rsv[3]; } p = { dev, chn, mute, { 0 } };

	return mi_dev_call(&ao_dev, __func__, W(0x0f, sizeof(p)), &p);
}

PUB int MI_AO_GetMute(int dev, int chn, uint8_t *mute)
{
	struct { int32_t dev, chn; uint8_t mute, rsv[3]; } p = { dev, chn, 0, { 0 } };
	int r;

	if (!mute)
		return E_NULL;
	r = mi_dev_call(&ao_dev, __func__, WR(0x10, sizeof(p)), &p);
	if (r == 0)
		*mute = p.mute;
	return r;
}

PUB int MI_AO_SetChnParam(int dev, int chn, const uint32_t *param)
{
	struct { int32_t dev, chn; uint32_t param[3]; } p = { dev, chn, { 0 } };

	if (!param)
		return E_NULL;
	memcpy(p.param, param, sizeof(p.param));
	return mi_dev_call(&ao_dev, __func__, W(0x18, sizeof(p)), &p);
}

PUB int MI_AO_GetChnParam(int dev, int chn, uint32_t *param)
{
	struct { int32_t dev, chn; uint32_t param[3]; } p = { dev, chn, { 0 } };
	int r;

	if (!param)
		return E_NULL;
	r = mi_dev_call(&ao_dev, __func__, WR(0x19, sizeof(p)), &p);
	if (r == 0)
		memcpy(param, p.param, sizeof(p.param));
	return r;
}

PUB int MI_AO_SetSrcGain(int dev, int db)
{
	struct { int32_t dev, db; } p = { dev, db };

	return mi_dev_call(&ao_dev, __func__, W(0x1a, sizeof(p)), &p);
}

/* ---- the interfaces this build has none of (spec §2.6 «Stubs») ---- */
#define GONE(name) PUB int name(void) { return E_SUPPORT; }
GONE(MI_AO_GetAoStartPts) GONE(MI_AO_ReadAoData) GONE(MI_AO_LseekAoData) GONE(MI_AO_EnableReSmp)
GONE(MI_AO_DisableReSmp) GONE(MI_AO_SetVqeAttr) GONE(MI_AO_GetVqeAttr) GONE(MI_AO_EnableVqe)
GONE(MI_AO_DisableVqe) GONE(MI_AO_SetAdecAttr) GONE(MI_AO_GetAdecAttr) GONE(MI_AO_EnableAdec)
GONE(MI_AO_DisableAdec)
