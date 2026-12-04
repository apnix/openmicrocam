/* libmi_venc — the user library of the MI video encoder (/dev/mi_venc), a drop-in for SigmaStar's libmi_venc.so on
 * Mercury6: the same 77 functions, the same arguments, the same answers.
 *
 * Most calls are one ioctl of the MI wrapper (mi_dev.h) whose payload is the device, the channel and the caller's
 * struct; the rest of this file is what the library keeps for a channel in the process: the mapping of its bitstream
 * ring, from which GetStream reads the encoded frame record by record, the poll descriptor of GetFd, and the two
 * custom QP / mode maps. Interface: docs/firmware/components/mi_venc.md §13, mi-user-abi.md §2–§5. */
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include "mi_dev.h"

#define DEVICES   10
#define CHANNELS  33

#define VENC_ERR(n) ((int)(0xA0022000u | (n)))  /* module 2, level ERROR */
#define BAD_DEV     VENC_ERR(0x01)
#define BAD_CHN     VENC_ERR(0x02)
#define BAD_PARAM   VENC_ERR(0x03)
#define EXISTS      VENC_ERR(0x04)
#define NULL_ARG    VENC_ERR(0x06)
#define NOT_CONFIG  VENC_ERR(0x07)
#define MAPS_TAKEN  VENC_ERR(0x0f)
#define NOT_A_MAP   VENC_ERR(0x11)
#define BUSY        VENC_ERR(0x12)
#define FAILED      VENC_ERR(0x1f)
#define NO_DEVICE   0x1f                       /* CreateDev when /dev/mi_venc does not open: a bare number */

/* The MI wrapper's command: 'i', the call's number, the payload's length; W the kernel only reads it, WR it answers in it */
#define W(nr, len)  _IOC(_IOC_WRITE, 'i', (nr), (len))
#define WR(nr, len) _IOC(_IOC_READ | _IOC_WRITE, 'i', (nr), (len))

/* The values the vendor's GetStream / ReleaseStream leave in the caller's u32Seq on three of their failures; callers of
 * the vendor's library may have seen them, so they stay. */
#define SEQ_NO_PACKS   0x2f4
#define SEQ_NO_RING    0x308
#define SEQ_NOT_MAPPED 0x40d

typedef uint64_t phys_t;

/* ---- the caller's structs, as the API lays them out ---- */

struct nal_info {                       /* MI_VENC_PackInfo_t */
	uint32_t type, offset, length, slice;
};

struct pack {                           /* MI_VENC_Pack_t */
	phys_t phys;
	uint8_t *va;
	uint32_t len;
	uint64_t pts;
	uint8_t frame_end;              /* 1 the frame's last record; 2 / 3 an end-of-stream record (not / at a frame end) */
	uint32_t nal_type;
	uint32_t offset, nal_count;
	uint8_t qp;
	int32_t poc;
	uint32_t gradient;
	struct nal_info nal[8];
};

struct stream {                         /* MI_VENC_Stream_t */
	struct pack *packs;
	uint32_t pack_count;
	uint32_t seq;
	int32_t buf;                    /* hMiSys: the address of the last pack read */
	uint32_t info[14];              /* the codec's stream information */
};
#define H264_REF_TYPE 11                /* stH264Info.eRefType */
#define H265_REF_TYPE 9                 /* stH265Info.eRefType */

_Static_assert(sizeof(struct pack) == 0xb8, "MI_VENC_Pack_t");
_Static_assert(__builtin_offsetof(struct pack, qp) == 0x28, "MI_VENC_Pack_t.u8FrameQP");
_Static_assert(__builtin_offsetof(struct pack, nal) == 0x34, "MI_VENC_Pack_t.asackInfo");
_Static_assert(sizeof(struct stream) == 0x48, "MI_VENC_Stream_t");

/* the sizes of the structs the plain calls carry */
#define CHN_ATTR    0x4c
#define CHN_STAT    0x28
#define JPEG_PARAM  0x88
#define RC_PARAM    0x38
#define HISTO_INFO  0x30

/* ---- the kernel's records ---- */

/* one record of a channel's bitstream ring, as ioctl 0x45 gives it */
struct ring_record {
	uint32_t ring, pad0;
	uint64_t flags;                 /* bit 0 the frame's end, bits 1–3 the codec, bits 4–6 the reference type */
	uint64_t pts, seq, eos, phys;
	uint32_t len;
	int32_t wait_ms;                /* in: how long the kernel may wait for one */
	uint32_t dev, chn;              /* in */
	uint8_t qp, pad1[3];
	int32_t poc;
	uint32_t gradient, pad2;
};
_Static_assert(sizeof(struct ring_record) == 0x50, "the 0x45 payload");
_Static_assert(__builtin_offsetof(struct ring_record, wait_ms) == 0x34, "0x45 timeout");
_Static_assert(__builtin_offsetof(struct ring_record, qp) == 0x40, "0x45 QP");

enum { CODEC_H264 = 2, CODEC_H265 = 3 };

/* ---- what the library keeps for a channel ---- */

struct custom_map {
	phys_t phys;
	void *va;
	bool free;                      /* mapped and not the one the encoder uses */
};

static struct channel {
	pthread_mutex_t stream_lock;    /* the ring's mapping and the frame being read; RequestIdr waits on it too */
	pthread_mutex_t map_lock;       /* the custom maps */
	pthread_mutex_t histo_lock;     /* the histogram copy */
	uint32_t ring;                  /* the ring-pool handle the mapping is of */
	int poll_fd;                    /* GetFd's descriptor on /dev/mi_poll, 0 when none */
	phys_t ring_phys;
	uint8_t *ring_va;
	uint32_t ring_size;
	uint32_t packs_in_frame;        /* records read of the frame not yet ended */
	bool histo_on;                  /* SetAdvCustRcAttr turned the histogram on */
	uint32_t map_size;
	struct custom_map map[2];
	uint8_t histo[HISTO_INFO];      /* what GetLastHistoStaticInfo hands out */
} channels[DEVICES][CHANNELS];

static pthread_once_t channels_once = PTHREAD_ONCE_INIT;

static void channels_init(void)
{
	for (int d = 0; d < DEVICES; d++)
		for (int c = 0; c < CHANNELS; c++) {
			pthread_mutex_init(&channels[d][c].stream_lock, NULL);
			pthread_mutex_init(&channels[d][c].map_lock, NULL);
			pthread_mutex_init(&channels[d][c].histo_lock, NULL);
		}
}

static struct channel *channel(unsigned dev, unsigned chn)
{
	pthread_once(&channels_once, channels_init);
	return &channels[dev][chn];
}

static void forget_ring(struct channel *c)
{
	c->ring = 0;
	c->ring_phys = 0;
	c->ring_va = NULL;
	c->ring_size = 0;
}

/* ---- libmi_sys ---- */

extern int MI_SYS_Mmap(phys_t phys, uint32_t size, void **va, bool cached);
extern int MI_SYS_Munmap(void *va, uint32_t size);
extern int MI_SYS_FlushInvCache(void *va, uint32_t size);
extern int MI_SYS_CloseFd(int fd);
extern int _MI_PRINT_GetDebugLevel(const char *module);

static struct mi_dev venc = MI_DEV("venc");

/* weak, as the vendor's: every MI library carries one */
__attribute__((weak)) const char sstar_mi_so_version_string[] = "OpenMicroCam libmi_venc";
static uint16_t devices_made;           /* CreateDev's successes less DestroyDev's; the descriptor closes when it comes down to 0 */

/* an error line, when /proc/mi_modules/mi_venc/debug_level asks for them */
#define complain(fn, ...) do { \
	if (_MI_PRINT_GetDebugLevel("venc")) { printf("[%s] ", fn); printf(__VA_ARGS__); printf("\n"); } \
} while (0)

/* The checks every channel call makes first, in this order: the device, the channel, the pointer (pass `p` = ""
 * when the call takes none). */
static int bad_args(const char *fn, unsigned dev, unsigned chn, const void *p)
{
	if (dev >= DEVICES) {
		complain(fn, "device %u does not exist", dev);
		return BAD_DEV;
	}
	if (chn >= CHANNELS) {
		complain(fn, "channel %u does not exist", chn);
		return BAD_CHN;
	}
	if (!p) {
		complain(fn, "NULL argument");
		return NULL_ARG;
	}
	return 0;
}

/* a call whose payload is the device, the channel and `len` bytes of the caller's */
static int send(const char *fn, unsigned nr, unsigned dev, unsigned chn, const void *p, unsigned len)
{
	struct { uint32_t dev, chn; uint8_t body[JPEG_PARAM]; } m = { dev, chn };
	int rc = bad_args(fn, dev, chn, p);

	if (rc)
		return rc;
	memcpy(m.body, p, len);
	return mi_dev_call(&venc, fn, W(nr, 8 + len), &m);
}

/* a call that answers `len` bytes, copied to the caller only when it succeeded */
static int fetch(const char *fn, unsigned nr, unsigned dev, unsigned chn, void *p, unsigned len)
{
	struct { uint32_t dev, chn; uint8_t body[JPEG_PARAM]; } m = { dev, chn };
	int rc = bad_args(fn, dev, chn, p);

	if (rc)
		return rc;
	rc = mi_dev_call(&venc, fn, WR(nr, 8 + len), &m);
	if (rc == 0)
		memcpy(p, m.body, len);
	return rc;
}

/* a call of the device and the channel only, or with one word more */
static int poke(const char *fn, unsigned nr, unsigned dev, unsigned chn)
{
	uint32_t m[2] = { dev, chn };
	int rc = bad_args(fn, dev, chn, "");

	return rc ? rc : mi_dev_call(&venc, fn, W(nr, sizeof m), m);
}

static int poke_word(const char *fn, unsigned nr, unsigned dev, unsigned chn, uint32_t word)
{
	uint32_t m[3] = { dev, chn, word };
	int rc = bad_args(fn, dev, chn, "");

	return rc ? rc : mi_dev_call(&venc, fn, W(nr, sizeof m), m);
}

/* ---- devices ---- */

struct init_param { uint32_t max_width, max_height; };

int MI_VENC_CreateDev(unsigned dev, const struct init_param *p)
{
	if (dev >= DEVICES) {
		complain(__func__, "device %u does not exist", dev);
		return BAD_DEV;
	}
	if (!p) {
		complain(__func__, "NULL argument");
		return NULL_ARG;
	}
	if (mi_dev_fd(&venc) < 0)
		return NO_DEVICE;
	uint32_t m[3] = { dev, p->max_width, p->max_height };
	int rc = mi_dev_call(&venc, __func__, W(0x53, sizeof m), m);
	if (rc == 0)
		devices_made++;
	return rc;
}

/* The answer is the kernel's. The descriptor is closed when the library's count of devices comes down from a positive
 * number to 0; each poll descriptor of the device is closed. */
int MI_VENC_DestroyDev(unsigned dev)
{
	if (dev >= DEVICES) {
		complain(__func__, "device %u does not exist", dev);
		return BAD_DEV;
	}
	uint32_t m = dev;
	int rc = mi_dev_call(&venc, __func__, W(0x54, sizeof m), &m);

	if (rc == 0 && devices_made > 0 && --devices_made == 0)
		mi_dev_close(&venc);
	for (unsigned chn = 0; chn < CHANNELS; chn++) {
		struct channel *c = channel(dev, chn);

		if (c->poll_fd > 0)
			MI_SYS_CloseFd(c->poll_fd);
		c->poll_fd = 0;
		forget_ring(c);
	}
	return rc;
}

/* ---- channels ---- */

int MI_VENC_CreateChn(unsigned dev, unsigned chn, const void *attr)
{
	int rc = bad_args(__func__, dev, chn, attr);

	if (rc)
		return rc;
	rc = send(__func__, 0x02, dev, chn, attr, CHN_ATTR);
	struct channel *c = channel(dev, chn);
	if (rc == 0)
		forget_ring(c);
	else if (rc == EXISTS)
		rc = 0;
	c->packs_in_frame = 0;
	return rc;
}

int MI_VENC_FreeCustomMap(unsigned dev, unsigned chn);

int MI_VENC_DestroyChn(unsigned dev, unsigned chn)
{
	int rc = bad_args(__func__, dev, chn, "");

	if (rc)
		return rc;
	struct channel *c = channel(dev, chn);
	MI_VENC_FreeCustomMap(dev, chn);
	pthread_mutex_lock(&c->stream_lock);
	if (c->ring_va) {
		MI_SYS_FlushInvCache(c->ring_va, c->ring_size);
		if (MI_SYS_Munmap(c->ring_va, c->ring_size)) {
			pthread_mutex_unlock(&c->stream_lock);
			return -1;
		}
	}
	forget_ring(c);
	rc = poke(__func__, 0x03, dev, chn);
	pthread_mutex_unlock(&c->stream_lock);
	c->packs_in_frame = 0;
	return rc;
}

int MI_VENC_ResetChn(unsigned dev, unsigned chn)
{
	return poke(__func__, 0x04, dev, chn);
}

int MI_VENC_StartRecvPic(unsigned dev, unsigned chn)
{
	return poke(__func__, 0x05, dev, chn);
}

struct recv_pic_param { int32_t pictures; };

int MI_VENC_StartRecvPicEx(unsigned dev, unsigned chn, const struct recv_pic_param *p)
{
	int rc = bad_args(__func__, dev, chn, p);

	return rc ? rc : poke_word(__func__, 0x06, dev, chn, p->pictures);
}

/* A channel with frames still in the encoder answers BUSY: asked again every 10 ms, a hundred times at most. */
int MI_VENC_StopRecvPic(unsigned dev, unsigned chn)
{
	int rc = poke(__func__, 0x07, dev, chn);

	for (int tries = 0; rc == BUSY && tries < 100; tries++) {
		rc = poke(__func__, 0x07, dev, chn);
		usleep(10000);
	}
	return rc;
}

/* For a second process that reads a channel another one made: its own state of the channel, then the start. */
int MI_VENC_DupChn(unsigned dev, unsigned chn)
{
	if (dev >= DEVICES) {
		complain(__func__, "device %u does not exist", dev);
		return BAD_DEV;
	}
	if (chn >= CHANNELS) {
		complain(__func__, "channel %u does not exist", chn);
		return BAD_CHN;
	}
	forget_ring(channel(dev, chn));
	return MI_VENC_StartRecvPic(dev, chn);
}

int MI_VENC_Query(unsigned dev, unsigned chn, void *stat)
{
	return fetch(__func__, 0x08, dev, chn, stat, CHN_STAT);
}

int MI_VENC_SetChnAttr(unsigned dev, unsigned chn, const void *attr)
{
	return send(__func__, 0x09, dev, chn, attr, CHN_ATTR);
}

int MI_VENC_GetChnAttr(unsigned dev, unsigned chn, void *attr)
{
	return fetch(__func__, 0x0a, dev, chn, attr, CHN_ATTR);
}

/* ---- the stream ---- */

/* The NAL units at the head of a frame's first record: the start codes in its first 1800 bytes, each with its type,
 * where it starts and its length, eight at most; the scan ends at the first slice. The slice's type is the pack's type.
 * A unit of a type the codec does not name ends the scan too, with FAILED. */
#define NAL_SCAN  1800
#define H264_NONE 15                    /* E_MI_VENC_H264E_NALU_MAX */
#define H265_NONE 40                    /* E_MI_VENC_H265E_NALU_MAX */

/* the class of a NAL header byte: 1 a slice, 0 a parameter set or SEI, -1 unknown; `type` the API's type of it */
static int nal_class(int codec, uint8_t header, uint32_t *type)
{
	if (codec == CODEC_H264) {
		*type = header & 0x1f;
		switch (*type) {
		case 1: case 5:                 return 1;      /* P / I slice */
		case 6: case 7: case 8: case 14: return 0;     /* SEI, SPS, PPS, prefix */
		}
		return -1;
	}
	*type = (header & 0x7f) >> 1;
	switch (*type) {
	case 0: case 1: case 2:
		*type = 1;                                      /* the P slices, as one type */
		return 1;
	case 19:                                return 1;      /* IDR */
	case 32: case 33: case 34: case 39:     return 0;      /* VPS, SPS, PPS, SEI */
	}
	return -1;
}

static int find_nals(int codec, struct pack *p, const uint8_t *data)
{
	if (codec != CODEC_H264 && codec != CODEC_H265)
		return 0;
	if (p->len < 4) {
		p->nal_type = codec == CODEC_H264 ? H264_NONE : H265_NONE;
		return 0;
	}
	uint32_t end = (p->len < NAL_SCAN ? p->len : NAL_SCAN) - 4, n = 0;
	int rc = 0;

	for (uint32_t at = 0; at < end; at++) {
		uint32_t code = (uint32_t)data[at] << 24 | data[at + 1] << 16 | data[at + 2] << 8 | data[at + 3];
		uint8_t header;

		if (code == 1)
			header = data[at + 4];          /* 00 00 00 01, the header after it */
		else if ((code >> 8) == 1)
			header = data[at + 3];          /* 00 00 01 */
		else
			continue;
		uint32_t type;
		int class = nal_class(codec, header, &type);

		p->nal[n].type = type;
		p->nal[n].offset = at;
		if (class != 0) {
			p->nal_type = type;
			p->nal[n].length = p->len - at;
			if (class < 0)
				rc = FAILED;
		}
		if (n > 0)
			p->nal[n - 1].length = at - p->nal[n - 1].offset;
		if (++n == 8) {
			complain("MI_VENC_GetStream", "more than 8 NAL units in a frame's first record");
			break;
		}
		if (class != 0)
			break;
		at += 3;                        /* the next start code begins past this one's first four bytes */
	}
	p->nal_count = n;
	return rc;
}

/* the scan above, exported under the vendor's name: the stream's first pack, the bytes it starts at */
int _MI_VENC_ParseNalu(int codec, struct stream *s, const uint8_t *data)
{
	if (!s || !data)
		return NULL_ARG;
	return find_nals(codec, s->packs, data);
}

/* The channel's current ring mapped into this process: the old one unmapped when the kernel gave the channel a new
 * ring. 0, or the answer GetStream gives. */
static int map_ring(const char *fn, struct channel *c, struct stream *s, unsigned dev, unsigned chn)
{
	uint32_t h[3] = { dev, chn };

	if (mi_dev_call(&venc, fn, WR(0x42, sizeof h), h)) {
		s->seq = SEQ_NO_RING;
		return BAD_PARAM;
	}
	if (c->ring && c->ring != h[2]) {
		if (c->ring_va && MI_SYS_Munmap(c->ring_va, c->ring_size))
			return -1;
		c->ring_va = NULL;
		c->ring_size = 0;
	}
	c->ring = h[2];
	if (c->ring_va)
		return 0;
	struct { uint32_t ring, pad; phys_t phys; uint32_t size, pad2; } info = { c->ring };
	void *va;

	if (mi_dev_call(&venc, fn, WR(0x43, sizeof info), &info))
		return -1;
	c->ring_size = info.size;
	c->ring_phys = info.phys;
	if (MI_SYS_Mmap(info.phys, info.size, &va, true))
		return -1;
	c->ring_va = va;
	MI_SYS_FlushInvCache(va, info.size);
	return 0;
}

static void give_back_record(const char *fn, struct channel *c, unsigned dev, unsigned chn)
{
	uint32_t m[3] = { c->ring, dev, chn };

	mi_dev_call(&venc, fn, W(0x48, sizeof m), m);
}

/* the kernel's count of streams handed out: GetStream's and ReleaseStream's own calls, with an empty stream */
static int count_stream(const char *fn, unsigned nr, unsigned dev, unsigned chn)
{
	struct { uint32_t dev, chn; struct stream s; int32_t ms; } m = { dev, chn };

	return nr == 0x0b ? mi_dev_call(&venc, fn, WR(0x0b, sizeof m), &m)
			  : mi_dev_call(&venc, fn, W(0x0c, sizeof m - 4), &m);
}

/* One frame from the channel's ring: a record a pack, up to the frame's end or the caller's pack count. The kernel
 * waits up to `wait_ms` for each record (-1 without end). */
int MI_VENC_GetStream(unsigned dev, unsigned chn, struct stream *s, int wait_ms)
{
	int rc = bad_args(__func__, dev, chn, s);

	if (rc)
		return rc;
	if (wait_ms < -1)
		return BAD_PARAM;
	if (!s->packs || !s->pack_count) {
		s->seq = SEQ_NO_PACKS;
		return BAD_PARAM;
	}
	struct channel *c = channel(dev, chn);
	pthread_mutex_lock(&c->stream_lock);
	rc = map_ring(__func__, c, s, dev, chn);
	for (uint32_t i = 0; rc == 0 && i < s->pack_count; i++) {
		struct ring_record r = { .ring = c->ring, .wait_ms = wait_ms, .dev = dev, .chn = chn };
		struct pack *p = &s->packs[i];

		rc = mi_dev_call(&venc, __func__, WR(0x45, sizeof r), &r);
		if (rc) {
			if (i > 0) {
				/* the records this call took go back, and the stream with them */
				for (uint32_t k = 0; k < i; k++)
					give_back_record(__func__, c, dev, chn);
				s->buf = 0;
				count_stream(__func__, 0x0c, dev, chn);
			}
			break;
		}
		uint8_t *va = c->ring_va + (uint32_t)(r.phys - c->ring_phys);
		int codec = (r.flags >> 1) & 7, ended = r.flags & 1;

		MI_SYS_FlushInvCache(va, r.len);
		s->buf = (int32_t)(intptr_t)va;
		s->seq = r.seq;
		p->phys = r.phys;
		p->va = va;
		p->len = r.len;
		p->pts = r.pts;
		p->offset = 0;
		p->nal_count = 0;
		p->frame_end = ended;
		if (ended) {
			p->nal[0].slice = c->packs_in_frame + 1;
			c->packs_in_frame = 0;
			if (codec == CODEC_H264)
				s->info[H264_REF_TYPE] = (r.flags >> 4) & 7;
			else if (codec == CODEC_H265)
				s->info[H265_REF_TYPE] = (r.flags >> 4) & 7;
			p->qp = r.qp;
			p->poc = r.poc;
			p->gradient = r.gradient;
		} else {
			p->nal[0].slice = ++c->packs_in_frame;
		}
		if (r.eos)
			p->frame_end = ended ? 3 : 2;
		if (i == 0) {
			rc = count_stream(__func__, 0x0b, dev, chn);
			if (rc == 0 && find_nals(codec, p, va))
				rc = FAILED;
			if (rc) {
				/* the record goes back, and the stream with it */
				give_back_record(__func__, c, dev, chn);
				s->buf = 0;
				count_stream(__func__, 0x0c, dev, chn);
				break;
			}
		}
		if (p->frame_end)
			break;
	}
	pthread_mutex_unlock(&c->stream_lock);
	return rc;
}

int MI_VENC_ReleaseStream(unsigned dev, unsigned chn, struct stream *s)
{
	int rc = bad_args(__func__, dev, chn, s);

	if (rc)
		return rc;
	if (!s->buf)
		return NULL_ARG;
	struct channel *c = channel(dev, chn);
	pthread_mutex_lock(&c->stream_lock);
	if (!c->ring) {
		s->seq = SEQ_NOT_MAPPED;
		pthread_mutex_unlock(&c->stream_lock);
		return 0;
	}
	if (!s->packs) {
		complain(__func__, "channel %u: no packs", chn);
		pthread_mutex_unlock(&c->stream_lock);
		return NULL_ARG;
	}
	for (uint32_t i = 0; i < s->pack_count; i++) {
		struct pack *p = &s->packs[i];

		if (p->va)
			MI_SYS_FlushInvCache(p->va, p->len);
		uint32_t m[3] = { c->ring, dev, chn };
		rc = mi_dev_call(&venc, __func__, W(0x48, sizeof m), m);
		if (rc) {
			pthread_mutex_unlock(&c->stream_lock);
			return rc;
		}
	}
	s->buf = 0;
	pthread_mutex_unlock(&c->stream_lock);
	return count_stream(__func__, 0x0c, dev, chn);
}

/* ---- the channel's options ---- */

int MI_VENC_InsertUserData(unsigned dev, unsigned chn, const uint8_t *data, uint32_t len)
{
	int rc = bad_args(__func__, dev, chn, data);
	uint32_t m[4] = { dev, chn, (uint32_t)(uintptr_t)data, len };      /* the kernel reads the bytes at the address */

	return rc ? rc : mi_dev_call(&venc, __func__, W(0x0d, sizeof m), m);
}

int MI_VENC_SetMaxStreamCnt(unsigned dev, unsigned chn, uint32_t count)
{
	return poke_word(__func__, 0x0e, dev, chn, count);
}

int MI_VENC_GetMaxStreamCnt(unsigned dev, unsigned chn, uint32_t *count)
{
	return fetch(__func__, 0x0f, dev, chn, count, 4);
}

/* waits for a GetStream of the channel in progress, as the vendor's */
int MI_VENC_RequestIdr(unsigned dev, unsigned chn, uint8_t instant)
{
	int rc = bad_args(__func__, dev, chn, "");

	if (rc)
		return rc;
	struct channel *c = channel(dev, chn);
	pthread_mutex_lock(&c->stream_lock);
	rc = poke_word(__func__, 0x10, dev, chn, instant);
	pthread_mutex_unlock(&c->stream_lock);
	return rc;
}

int MI_VENC_EnableIdr(unsigned dev, unsigned chn, uint8_t enable)
{
	return poke_word(__func__, 0x11, dev, chn, enable);
}

/* The descriptor to poll() for the channel's encoded frames: one on /dev/mi_poll, tied to the channel's poll object;
 * kept and given again until DestroyDev. -1 when it cannot be made. */
int MI_VENC_GetFd(unsigned dev, unsigned chn)
{
	int rc = bad_args(__func__, dev, chn, "");

	if (rc)
		return rc;
	struct channel *c = channel(dev, chn);
	if (c->poll_fd > 0)
		return c->poll_fd;
	int fd = open("/dev/mi_poll", O_RDWR);
	if (fd < 0)
		return -1;
	uint32_t m[3] = { dev, chn };
	if (mi_dev_call(&venc, __func__, WR(0x14, sizeof m), m) == 0 && ioctl(fd, 0, m[2]) == 0) {
		c->poll_fd = fd;
		return fd;
	}
	close(fd);
	return -1;
}

/* the descriptor stays open: DestroyDev closes it, as the vendor's */
int MI_VENC_CloseFd(unsigned dev, unsigned chn)
{
	return bad_args(__func__, dev, chn, "");
}

#define SET_GET(name, set_nr, get_nr, len)                                                  \
	int MI_VENC_Set##name(unsigned dev, unsigned chn, const void *p)                     \
	{                                                                                   \
		return send(__func__, set_nr, dev, chn, p, len);                            \
	}                                                                                   \
	int MI_VENC_Get##name(unsigned dev, unsigned chn, void *p)                           \
	{                                                                                   \
		return fetch(__func__, get_nr, dev, chn, p, len);                           \
	}

SET_GET(H264IdrPicId,       0x12, 0x13, 0x08)
SET_GET(RoiBgFrameRate,     0x18, 0x19, 0x08)
SET_GET(H264SliceSplit,     0x1a, 0x1b, 0x08)
SET_GET(H264InterPred,      0x1c, 0x1d, 0x10)
SET_GET(H264IntraPred,      0x1e, 0x1f, 0x10)
SET_GET(H264Entropy,        0x22, 0x23, 0x08)
SET_GET(H264Dblk,           0x24, 0x25, 0x0c)
SET_GET(H264Vui,            0x26, 0x27, 0x1c)
SET_GET(H265SliceSplit,     0x28, 0x29, 0x08)
SET_GET(H265IntraPred,      0x2c, 0x2d, 0x10)
SET_GET(H265Dblk,           0x30, 0x31, 0x0c)
SET_GET(H265Vui,            0x32, 0x33, 0x1c)
SET_GET(JpegParam,          0x34, 0x35, JPEG_PARAM)
SET_GET(RcParam,            0x36, 0x37, RC_PARAM)
SET_GET(RefParam,           0x38, 0x39, 0x0c)
SET_GET(Crop,               0x3b, 0x3a, 0x14)
SET_GET(FrameLostStrategy,  0x3c, 0x3d, 0x10)
SET_GET(SuperFrameCfg,      0x3e, 0x3f, 0x10)
SET_GET(RcPriority,         0x40, 0x41, 0x04)
SET_GET(IntraRefresh,       0x51, 0x52, 0x0c)

int MI_VENC_SetRoiCfg(unsigned dev, unsigned chn, const void *roi)
{
	return send(__func__, 0x16, dev, chn, roi, 0x1c);
}

/* the region's index goes before it */
int MI_VENC_GetRoiCfg(unsigned dev, unsigned chn, uint32_t index, void *roi)
{
	struct { uint32_t dev, chn, index; uint8_t roi[0x1c]; } m = { dev, chn, index };
	int rc = bad_args(__func__, dev, chn, roi);

	if (rc)
		return rc;
	rc = mi_dev_call(&venc, __func__, WR(0x17, sizeof m), &m);
	if (rc == 0)
		memcpy(roi, m.roi, sizeof m.roi);
	return rc;
}

int MI_VENC_SetH265InterPred(unsigned dev, unsigned chn, const void *p)
{
	return send(__func__, 0x2a, dev, chn, p, 0x20);
}

int MI_VENC_GetH265InterPred(unsigned dev, unsigned chn, void *p)
{
	return fetch(__func__, 0x2b, dev, chn, p, 0x20);
}

/* Set{H264,H265}Trans take only the transform modes 0 (the rest is ILLEGAL_PARAM). */
struct trans { uint32_t intra_mode, inter_mode; int32_t chroma_qp_offset; };

static int set_trans(const char *fn, unsigned nr, unsigned dev, unsigned chn, const struct trans *t)
{
	int rc = bad_args(fn, dev, chn, t);

	if (rc)
		return rc;
	if (t->intra_mode || t->inter_mode)
		return BAD_PARAM;
	struct { uint32_t dev, chn; struct trans t; } m = { dev, chn, *t };
	return mi_dev_call(&venc, fn, W(nr, sizeof m), &m);
}

int MI_VENC_SetH264Trans(unsigned dev, unsigned chn, const struct trans *t)
{
	return set_trans(__func__, 0x20, dev, chn, t);
}

int MI_VENC_GetH264Trans(unsigned dev, unsigned chn, struct trans *t)
{
	return fetch(__func__, 0x21, dev, chn, t, sizeof *t);
}

int MI_VENC_SetH265Trans(unsigned dev, unsigned chn, const struct trans *t)
{
	return set_trans(__func__, 0x2e, dev, chn, t);
}

int MI_VENC_GetH265Trans(unsigned dev, unsigned chn, struct trans *t)
{
	return fetch(__func__, 0x2f, dev, chn, t, sizeof *t);
}

int MI_VENC_SetInputSourceConfig(unsigned dev, unsigned chn, const void *cfg)
{
	return send(__func__, 0x49, dev, chn, cfg, 4);
}

int MI_VENC_SetSmartDetInfo(unsigned dev, unsigned chn, const void *info)
{
	return send(__func__, 0x50, dev, chn, info, 0x28);
}

/* ---- custom QP / mode maps and the histogram ---- */

struct adv_cust_rc { uint8_t qp_map, abs_qp, mode_map, histo; };

int MI_VENC_SetAdvCustRcAttr(unsigned dev, unsigned chn, const struct adv_cust_rc *a)
{
	int rc = send(__func__, 0x4d, dev, chn, a, sizeof *a);

	if (rc == 0)
		channel(dev, chn)->histo_on = a->histo;
	return rc;
}

/* The channel's two maps, made and mapped (uncached) at the first call; the answer is the first one the encoder does
 * not hold, MAPS_TAKEN when it holds both. */
int MI_VENC_AllocCustomMap(unsigned dev, unsigned chn, phys_t *phys, void **va)
{
	int rc = bad_args(__func__, dev, chn, phys);

	if (rc || (rc = bad_args(__func__, dev, chn, va)))
		return rc;
	struct channel *c = channel(dev, chn);
	pthread_mutex_lock(&c->map_lock);
	if (!c->map[0].phys) {
		struct { uint32_t dev, chn, size, pad; phys_t phys[2]; } m = { dev, chn };

		rc = mi_dev_call(&venc, __func__, WR(0x4a, sizeof m), &m);
		if (rc == 0)
			c->map_size = m.size;
		for (int i = 0; rc == 0 && i < 2; i++) {
			void *v;

			rc = MI_SYS_Mmap(m.phys[i], m.size, &v, false);
			if (rc == 0)
				c->map[i] = (struct custom_map){ m.phys[i], v, true };
		}
		if (rc) {
			pthread_mutex_unlock(&c->map_lock);
			return rc;
		}
	}
	rc = MAPS_TAKEN;
	for (int i = 0; i < 2; i++)
		if (c->map[i].free) {
			*phys = c->map[i].phys;
			*va = c->map[i].va;
			rc = 0;
			break;
		}
	if (rc)
		complain(__func__, "both maps are with the encoder");
	pthread_mutex_unlock(&c->map_lock);
	return rc;
}

/* The map at `phys` to the encoder for the next frames; the other one is the caller's again. */
int MI_VENC_ApplyCustomMap(unsigned dev, unsigned chn, phys_t phys)
{
	int rc = bad_args(__func__, dev, chn, "");

	if (rc)
		return rc;
	struct { uint32_t dev, chn; phys_t phys; } m = { dev, chn, phys };
	if (mi_dev_call(&venc, __func__, W(0x4b, sizeof m), &m))
		return BUSY;
	rc = mi_dev_call(&venc, __func__, W(0x4c, sizeof m), &m);
	struct channel *c = channel(dev, chn);
	pthread_mutex_lock(&c->map_lock);
	if (rc == 0) {
		int used = c->map[0].phys == phys ? 0 : c->map[1].phys == phys ? 1 : -1;

		if (used < 0) {
			pthread_mutex_unlock(&c->map_lock);
			return NOT_A_MAP;
		}
		c->map[used].free = false;
		c->map[!used].free = true;
	}
	pthread_mutex_unlock(&c->map_lock);
	return rc;
}

/* Both maps unmapped; FAILED when there were none. The answer of a failed unmap stops it. */
int MI_VENC_FreeCustomMap(unsigned dev, unsigned chn)
{
	int rc = bad_args(__func__, dev, chn, "");

	if (rc)
		return rc;
	struct channel *c = channel(dev, chn);
	pthread_mutex_lock(&c->map_lock);
	rc = c->map[0].va ? 0 : FAILED;
	for (int i = 0; i < 2; i++) {
		if (c->map[i].va) {
			int un = MI_SYS_Munmap(c->map[i].va, c->map_size);

			if (un) {
				pthread_mutex_unlock(&c->map_lock);
				return un;
			}
		}
		c->map[i] = (struct custom_map){ 0 };
	}
	pthread_mutex_unlock(&c->map_lock);
	return rc;
}

/* `*info` is this library's copy for the channel, refreshed from the kernel at each call */
int MI_VENC_GetLastHistoStaticInfo(unsigned dev, unsigned chn, void **info)
{
	int rc = bad_args(__func__, dev, chn, info);

	if (rc)
		return rc;
	struct channel *c = channel(dev, chn);
	*info = c->histo;
	if (!c->histo_on) {
		complain(__func__, "the histogram is not turned on");
		return NOT_CONFIG;
	}
	struct { uint32_t dev, chn; uint8_t histo[HISTO_INFO]; } m = { dev, chn };
	rc = mi_dev_call(&venc, __func__, WR(0x4e, sizeof m), &m);
	if (rc == 0) {
		pthread_mutex_lock(&c->histo_lock);
		memcpy(c->histo, m.histo, sizeof c->histo);
		pthread_mutex_unlock(&c->histo_lock);
	}
	return rc;
}

int MI_VENC_ReleaseHistoStaticInfo(unsigned dev, unsigned chn)
{
	return bad_args(__func__, dev, chn, "");
}
