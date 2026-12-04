/* libmi_vdec — the user library of the MI video decoder (/dev/mi_vdec), a drop-in for SigmaStar's libmi_vdec.so on
 * Mercury6: the same 33 functions, the same arguments, the same answers but where the user decided otherwise
 * (2026-11-22). Most calls are one ioctl of the MI wrapper (mi_dev.h); the kernel is never told the device id. Two
 * things live here and not in the kernel:
 *  - a channel made in stream mode takes the stream in pieces of any size: SendStream cuts it into pictures at the
 *    start codes and hands the kernel one picture at a time, keeping what follows the last start code for the next
 *    call. The kernel's refusal of a picture, and a picture that does not fit the staging buffer, are answered to the
 *    caller; a caller that sends the same piece again goes on where the call stopped;
 *  - user data come back in one buffer of this library's, valid until the next GetUserData. */
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include "mi_dev.h"

#define MI_IOW(nr, size)  _IOC(_IOC_WRITE, 'i', nr, size)
#define MI_IOWR(nr, size) _IOC(_IOC_READ | _IOC_WRITE, 'i', nr, size)

#define VDEC_ERR(n) ((int)(0xA0082000u | (n)))  /* module 0x08, level ERROR */
#define BAD_ARG     VDEC_ERR(0x03)
#define NULL_PTR    VDEC_ERR(0x06)
#define UNSUPPORTED VDEC_ERR(0x08)
#define BUF_FULL    VDEC_ERR(0x0f)
#define FAILED      VDEC_ERR(0x1f)

#define VDEC_CHANNELS 32
#define STAGE_SIZE (512 * 1024)

enum { CODEC_H264, CODEC_H265, CODEC_JPEG };

/* the caller's structs, as the API lays them out */
struct init_param { uint32_t word; };
struct chn_attr { uint32_t codec, es_size, priority, width, height, video_mode, word[3]; };
struct chn_stat { uint32_t word[8]; };
struct chn_param { uint32_t word[3]; };
struct stream { uint8_t *data; uint32_t len; uint64_t pts; uint8_t end_of_frame, end_of_stream; uint8_t pad[6]; };
struct user_data { uint8_t *data; uint32_t len; uint8_t valid; };
struct port_attr { uint16_t width, height; };
struct crop { uint8_t enable; uint8_t pad; uint16_t x, y, width, height; };
struct err_policy { uint8_t own, threshold; };

const char sstar_mi_so_version_string[] = "OpenMicroCam mi_vdec";

static struct mi_dev vdec = MI_DEV("vdec");
static uint16_t devices_made;           /* CreateDev less DestroyDev; the descriptor closes when it comes to 0 */

/* A channel's stream mode: the bytes kept from earlier SendStreams, waiting for the start code that ends their frame. */
static struct channel {
    uint8_t *stage;
    uint32_t held;
    uint32_t stage_size;
    uint8_t started;
    uint8_t codec;
    uint32_t video_mode;                /* 0 stream, 1 frame */
    /* The piece of a SendStream that was answered with an error, and how many of its first bytes the call took: the
     * same piece sent again goes on after them. */
    const uint8_t *again_data;
    uint32_t again_len, again_taken, again_sum;
} channels[VDEC_CHANNELS];

extern int _MI_PRINT_GetDebugLevel(const char *module);
static void complain(int level, const char *fn, const char *fmt, ...)
{
    if (_MI_PRINT_GetDebugLevel("vdec") < level)
        return;
    va_list ap;
    va_start(ap, fmt);
    printf("[%s] ", fn);
    vprintf(fmt, ap);
    putchar('\n');
    va_end(ap);
}

static struct channel *channel(unsigned chn) { return chn < VDEC_CHANNELS ? &channels[chn] : NULL; }

/* a NULL pointer argument */
static int null_ptr(const char *fn)
{
    complain(1, fn, "NULL argument");
    return NULL_PTR;
}

int MI_VDEC_CreateDev(unsigned dev, struct init_param *p)
{
    (void)dev;
    if (!p)
        return null_ptr(__func__);
    struct init_param a = *p;
    int rc = mi_dev_call(&vdec, __func__, MI_IOW(0, sizeof a), &a);
    if (rc == 0)
        devices_made++;
    return rc;
}

/* The answer is the kernel's; the descriptor closes when a positive count comes down to 0. */
int MI_VDEC_DestroyDev(unsigned dev)
{
    (void)dev;
    uint16_t a = 0;
    int rc = mi_dev_call(&vdec, __func__, MI_IOW(1, sizeof a), &a);
    if (rc == 0 && devices_made > 0 && --devices_made == 0)
        mi_dev_close(&vdec);
    return rc;
}

int MI_VDEC_CreateChn(unsigned dev, unsigned chn, struct chn_attr *attr)
{
    (void)dev;
    if (!attr)
        return null_ptr(__func__);
    struct { uint32_t chn; struct chn_attr attr; } a = { chn, *attr };
    int rc = mi_dev_call(&vdec, __func__, MI_IOW(2, sizeof a), &a);
    struct channel *c = channel(chn);
    if (!c)
        return rc;
    c->video_mode = attr->video_mode;
    if (rc == 0) {
        /* a channel made again starts its stream anew, whatever the channel of that number was before */
        c->held = 0;
        c->started = 0;
        c->again_data = NULL;
    }
    if (rc == 0 && c->video_mode == 0) {
        c->stage_size = STAGE_SIZE;
        if (!c->stage)
            c->stage = malloc(STAGE_SIZE);
        c->codec = attr->codec;
    }
    return rc;
}

/* the calls that carry only the channel */
static int chn_call(const char *fn, unsigned nr, unsigned chn)
{
    uint32_t a = chn;
    return mi_dev_call(&vdec, fn, MI_IOW(nr, sizeof a), &a);
}

int MI_VDEC_DestroyChn(unsigned dev, unsigned chn) { (void)dev; return chn_call(__func__, 3, chn); }
int MI_VDEC_FlushChn(unsigned dev, unsigned chn) { (void)dev; return chn_call(__func__, 8, chn); }
int MI_VDEC_ResetChn(unsigned dev, unsigned chn) { (void)dev; return chn_call(__func__, 9, chn); }
int MI_VDEC_PauseChn(unsigned dev, unsigned chn) { (void)dev; return chn_call(__func__, 0xd, chn); }
int MI_VDEC_RefreshChn(unsigned dev, unsigned chn) { (void)dev; return chn_call(__func__, 0xe, chn); }
int MI_VDEC_ResumeChn(unsigned dev, unsigned chn) { (void)dev; return chn_call(__func__, 0xf, chn); }
int MI_VDEC_StepChn(unsigned dev, unsigned chn) { (void)dev; return chn_call(__func__, 0x10, chn); }

int MI_VDEC_StartChn(unsigned dev, unsigned chn)
{
    (void)dev;
    int rc = chn_call(__func__, 5, chn);
    struct channel *c = channel(chn);
    if (rc == 0 && c)
        c->held = 0, c->started = 1, c->again_data = NULL;
    return rc;
}

int MI_VDEC_StopChn(unsigned dev, unsigned chn)
{
    (void)dev;
    int rc = chn_call(__func__, 6, chn);
    struct channel *c = channel(chn);
    if (rc == 0 && c)
        c->started = 0;
    return rc;
}

int MI_VDEC_GetChnAttr(unsigned dev, unsigned chn, struct chn_attr *out)
{
    (void)dev;
    if (!out)
        return null_ptr(__func__);
    struct { uint32_t chn; struct chn_attr attr; } a = { chn };
    int rc = mi_dev_call(&vdec, __func__, MI_IOWR(4, sizeof a), &a);
    if (rc == 0)
        *out = a.attr;
    return rc;
}

int MI_VDEC_GetChnStat(unsigned dev, unsigned chn, struct chn_stat *out)
{
    (void)dev;
    if (!out)
        return null_ptr(__func__);
    struct { uint32_t chn; struct chn_stat stat; } a = { chn };
    int rc = mi_dev_call(&vdec, __func__, MI_IOWR(7, sizeof a), &a);
    if (rc == 0)
        *out = a.stat;
    return rc;
}

int MI_VDEC_SetChnParam(unsigned dev, unsigned chn, struct chn_param *p)
{
    (void)dev;
    if (!p)
        return null_ptr(__func__);
    struct { uint32_t chn; struct chn_param p; } a = { chn, *p };
    return mi_dev_call(&vdec, __func__, MI_IOW(0xa, sizeof a), &a);
}

int MI_VDEC_GetChnParam(unsigned dev, unsigned chn, struct chn_param *out)
{
    (void)dev;
    if (!out)
        return null_ptr(__func__);
    struct { uint32_t chn; struct chn_param p; } a = { chn };
    int rc = mi_dev_call(&vdec, __func__, MI_IOWR(0xb, sizeof a), &a);
    if (rc == 0)
        *out = a.p;
    return rc;
}

/* Where the next frame starts after the first byte of buf, 0 when no start is found; *on_start tells whether buf itself
 * begins on a start code. A frame starts at a start code (00 00 00 01) whose NAL unit is the first slice of a picture
 * (the slice's first-slice mark: H.264 slice 1 or 5 with first_mb_in_slice 0; H.265 slice 0–9 or 16–21 with
 * first_slice_segment_in_pic_flag), or a parameter set or access unit delimiter (H.264: SPS, PPS, AUD; H.265: VPS,
 * SPS, PPS, AUD), or for JPEG at a start of image. The slices after the first of a picture belong to it. */
static int frame_start(const uint8_t *buf, uint32_t len, int codec, uint8_t *on_start)
{
    static const uint8_t nal_start[4] = { 0, 0, 0, 1 };

    if (codec == CODEC_JPEG) {
        *on_start = len >= 2 && buf[0] == 0xff && buf[1] == 0xd8;
        for (uint32_t i = 1; i + 3 < len; i++)
            if (buf[i] == 0xff && buf[i + 1] == 0xd8)
                return i;
        return 0;
    }
    if (codec != CODEC_H264 && codec != CODEC_H265)
        return 0;
    *on_start = len >= 4 && memcmp(buf, nal_start, 4) == 0;
    for (uint32_t i = 1; i + 6 < len; i++) {
        if (memcmp(buf + i, nal_start, 4) != 0)
            continue;
        if (codec == CODEC_H264) {
            unsigned type = buf[i + 4] & 0x1f;
            if (((type == 1 || type == 5) && (buf[i + 5] & 0x80)) || (type >= 7 && type <= 9))
                return i;
        } else {
            unsigned type = (buf[i + 4] >> 1) & 0x3f;
            if (((type <= 9 || (type >= 16 && type <= 21)) && (buf[i + 6] & 0x80)) || (type >= 32 && type <= 35))
                return i;
        }
    }
    return 0;
}

int get_next_frame_start_position(const uint8_t *buf, uint32_t len, int codec, uint8_t *on_start)
{
    return frame_start(buf, len, codec, on_start);
}

/* one whole frame to the kernel */
static int send_frame(const char *fn, unsigned chn, const struct stream *s, int32_t wait_ms)
{
    if (!s->data)
        return complain(1, fn, "channel %u: no stream data", chn), BAD_ARG;
    struct { uint32_t chn, pad; struct stream s; int32_t wait_ms, pad2; } a = { chn, 0, *s, wait_ms };
    return mi_dev_call(&vdec, fn, MI_IOWR(0xc, sizeof a), &a);
}

/* A sum of the piece's first and last bytes, to tell the same piece sent again from another one in the same buffer. */
static uint32_t piece_sum(const struct stream *s)
{
    uint32_t sum = 2166136261u;
    for (uint32_t i = 0; i < s->len; i++) {
        if (i == 32 && s->len > 64)
            i = s->len - 32;
        sum = (sum ^ s->data[i]) * 16777619u;
    }
    return sum ^ (uint32_t)s->pts;
}

/* The call stops here with `rc`: the stage keeps what is not sent yet, and the first `taken` bytes of the piece are
 * the call's. */
static int stop_call(struct channel *c, const struct stream *s, uint32_t taken, int rc)
{
    c->again_data = s->data;
    c->again_len = s->len;
    c->again_taken = taken;
    c->again_sum = piece_sum(s);
    return rc;
}

/* One frame cut from the stream: whole, so with its end of frame; the caller's end of stream goes on the last only. */
static int send_cut(const char *fn, unsigned chn, const struct stream *s, const uint8_t *at, uint32_t len, int last,
                    int32_t wait_ms)
{
    struct stream frame = { (uint8_t *)at, len, s->pts, 1, last ? s->end_of_stream : 0 };
    return send_frame(fn, chn, &frame, wait_ms);
}

/* What the stage holds, cut into the frames it holds whole and sent; what follows the last frame start goes to the
 * stage's front. 0, or the kernel's refusal of a frame (that one and the rest stay). `cut` is how many bytes the stage
 * gave up. */
static int drain_stage(const char *fn, unsigned chn, struct channel *c, const struct stream *s, int32_t wait_ms,
                       uint32_t *cut)
{
    uint32_t pos = 0;
    int rc = 0;

    while (pos < c->held) {
        uint8_t on_start = 0;
        uint32_t len = frame_start(c->stage + pos, c->held - pos, c->codec, &on_start);
        if (!len)
            break;
        if (on_start) {
            rc = send_cut(fn, chn, s, c->stage + pos, len, 0, wait_ms);
            if (rc)
                break;
        } else
            complain(1, fn, "channel %u: codec %u, the data do not begin on a frame start: dropped", chn, c->codec);
        pos += len;
    }
    if (pos) {
        memmove(c->stage, c->stage + pos, c->held - pos);
        c->held -= pos;
    }
    *cut = pos;
    return rc;
}

int MI_VDEC_SendStream(unsigned dev, unsigned chn, struct stream *s, int32_t wait_ms)
{
    (void)dev;
    if (!s || !s->len)
        return FAILED;
    struct channel *c = channel(chn);
    if (!c || !c->stage || c->video_mode != 0)
        return send_frame(__func__, chn, s, wait_ms);
    if (!s->data)
        return complain(1, __func__, "channel %u: no stream data", chn), FAILED;
    if (!c->started) {
        c->held = 0;
        c->again_data = NULL;
        return FAILED;
    }

    /* The stream is what the stage holds, then the piece from `off` on. A frame is cut from the piece itself while the
     * stage is empty; else the piece goes through the stage, as much as fits, and the frames are cut there. */
    uint32_t off = 0;
    if (c->again_data == s->data && c->again_len == s->len && c->again_sum == piece_sum(s))
        off = c->again_taken;
    c->again_data = NULL;

    for (;;) {
        int rc;
        uint32_t cut;

        if (c->held == 0 && off < s->len) {
            const uint8_t *at = s->data + off;
            uint32_t rest = s->len - off;
            uint8_t on_start = 0;
            uint32_t len = frame_start(at, rest, c->codec, &on_start);
            if (len) {
                if (on_start) {
                    rc = send_cut(__func__, chn, s, at, len, 0, wait_ms);
                    if (rc)
                        return stop_call(c, s, off, rc);
                } else
                    complain(1, __func__, "channel %u: codec %u, the data do not begin on a frame start: dropped",
                             chn, c->codec);
                off += len;
                continue;
            }
        }

        uint32_t room = c->stage_size - c->held, take = s->len - off < room ? s->len - off : room;
        memcpy(c->stage + c->held, s->data + off, take);
        c->held += take;
        off += take;
        rc = drain_stage(__func__, chn, c, s, wait_ms, &cut);
        if (rc)
            return stop_call(c, s, off, rc);
        if (off == s->len)
            break;
        if (!cut) {
            complain(1, __func__, "channel %u: no frame start within the stage", chn);
            return stop_call(c, s, off, BUF_FULL);
        }
    }

    /* The caller's end of stream ends the stream: what the stage holds is its last frame. */
    if (s->end_of_stream && c->held) {
        uint8_t on_start = 0;
        frame_start(c->stage, c->held, c->codec, &on_start);
        if (on_start) {
            int rc = send_cut(__func__, chn, s, c->stage, c->held, 1, wait_ms);
            if (rc)
                return stop_call(c, s, off, rc);
        }
        c->held = 0;
    }
    return 0;
}

/* The kernel's answer lands in one buffer of this library's, shared by every channel. */
static struct {
    uint32_t chn;
    uint8_t valid, pad;
    uint16_t len;
    uint32_t wait_ms;
    uint8_t data[0x800];
} user_data;

int MI_VDEC_GetUserData(unsigned dev, unsigned chn, struct user_data *out, uint32_t wait_ms)
{
    (void)dev;
    if (!out)
        return null_ptr(__func__);
    memset(&user_data, 0, sizeof user_data);
    user_data.chn = chn;
    user_data.len = sizeof user_data.data;
    user_data.wait_ms = wait_ms;
    int rc = mi_dev_call(&vdec, __func__, MI_IOWR(0x11, sizeof user_data), &user_data);
    if (rc == 0 && user_data.len)
        *out = (struct user_data){ user_data.data, user_data.len, user_data.valid };
    else
        *out = (struct user_data){ 0 };
    return rc;
}

int MI_VDEC_ReleaseUserData(unsigned dev, unsigned chn, struct user_data *u)
{
    (void)dev, (void)chn, (void)u;
    return 0;
}

/* a word set or read per channel */
static int set_word(const char *fn, unsigned nr, unsigned chn, uint32_t v)
{
    uint32_t a[2] = { chn, v };
    return mi_dev_call(&vdec, fn, MI_IOW(nr, sizeof a), a);
}

static int get_word(const char *fn, unsigned nr, unsigned chn, void *out)
{
    uint32_t a[2] = { chn, 0 };
    if (!out)
        return null_ptr(fn);
    int rc = mi_dev_call(&vdec, fn, MI_IOWR(nr, sizeof a), a);
    if (rc == 0)
        memcpy(out, &a[1], 4);
    return rc;
}

int MI_VDEC_SetDisplayMode(unsigned dev, unsigned chn, uint32_t mode) { (void)dev; return set_word(__func__, 0x12, chn, mode); }
int MI_VDEC_GetDisplayMode(unsigned dev, unsigned chn, uint32_t *mode) { (void)dev; return get_word(__func__, 0x13, chn, mode); }

int MI_VDEC_SetOutputPortAttr(unsigned dev, unsigned chn, struct port_attr *p)
{
    (void)dev;
    if (!p)
        return null_ptr(__func__);
    uint32_t v;
    memcpy(&v, p, 4);
    return set_word(__func__, 0x14, chn, v);
}

int MI_VDEC_GetOutputPortAttr(unsigned dev, unsigned chn, struct port_attr *p) { (void)dev; return get_word(__func__, 0x15, chn, p); }

int MI_VDEC_SetOutputPortLayoutMode(unsigned dev, uint32_t mode)
{
    (void)dev;
    return mi_dev_call(&vdec, __func__, MI_IOW(0x16, sizeof mode), &mode);
}

int MI_VDEC_GetOutputPortLayoutMode(unsigned dev, uint32_t *mode)
{
    (void)dev;
    if (!mode)
        return null_ptr(__func__);
    uint32_t a = 0;
    int rc = mi_dev_call(&vdec, __func__, MI_IOWR(0x17, sizeof a), &a);
    if (rc == 0)
        *mode = a;
    return rc;
}

int MI_VDEC_SetDestCrop(unsigned dev, unsigned chn, struct crop *c)
{
    (void)dev;
    if (!c)
        return null_ptr(__func__);
    struct { uint32_t chn; struct crop c; uint16_t pad; } a = { chn, *c };
    return mi_dev_call(&vdec, __func__, MI_IOW(0x18, sizeof a), &a);
}

int MI_VDEC_GetDestCrop(unsigned dev, unsigned chn, struct crop *out)
{
    (void)dev;
    if (!out)
        return null_ptr(__func__);
    struct { uint32_t chn; struct crop c; uint16_t pad; } a = { chn };
    int rc = mi_dev_call(&vdec, __func__, MI_IOWR(0x19, sizeof a), &a);
    if (rc == 0)
        *out = a.c;
    return rc;
}

int MI_VDEC_SetChnErrHandlePolicy(unsigned dev, unsigned chn, struct err_policy *p)
{
    (void)dev;
    if (!p)
        return null_ptr(__func__);
    struct { uint32_t chn; struct err_policy p; uint16_t pad; } a = { chn, *p };
    return mi_dev_call(&vdec, __func__, MI_IOW(0x1a, sizeof a), &a);
}

/* the "Ex" variants of the newer API: refused, as by the vendor's library */
static int not_here(const char *fn) { complain(1, fn, "not supported"); return UNSUPPORTED; }

int MI_VDEC_SetOutputPortAttrEx(unsigned dev, unsigned chn, void *p) { (void)dev, (void)chn, (void)p; return not_here(__func__); }
int MI_VDEC_GetOutputPortAttrEx(unsigned dev, unsigned chn, void *p) { (void)dev, (void)chn, (void)p; return not_here(__func__); }
int MI_VDEC_SetDestCropEx(unsigned dev, unsigned chn, void *p) { (void)dev, (void)chn, (void)p; return not_here(__func__); }
int MI_VDEC_GetDestCropEx(unsigned dev, unsigned chn, void *p) { (void)dev, (void)chn, (void)p; return not_here(__func__); }
