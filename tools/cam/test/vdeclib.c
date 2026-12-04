/* libmi_vdec, the vendor's against ours: the frame-start finder on hand-made buffers; every function with good and
 * wrong arguments; a frame-mode channel (7) given the whole stream at once and a stream-mode channel (8) given it in
 * pieces that do not follow its frames, where the library cuts the frames itself — in one process, compared call by call
 * by libpair.h, with the bytes of each frame the kernel is handed. The device is made once, before both runs: a second
 * InitDev in one boot has hung the camera. DestroyDev, and FlushChn, which on the stock module can wait
 * for good, are answered without the kernel (libpair.h FAKE). With no other user of /dev/mi_vdec, this process's exit
 * takes the device down, and the Wave5 core with it: the camera wants a reboot after (edgelibcompare.py does it).
 * The decided differences (the user, 2026-11-22) are run on a channel of their own (10) with the kernel answered by
 * libpair.h (FAKE), so that the frames of made-up streams reach no decoder: a refusal answered, a retry that does not
 * send twice, a picture of several slices as one frame, the end of stream on the last frame, a channel made again with
 * another codec. What the vendor's library cannot do (it stops the caller for good when the staging buffer is full,
 * and ends the process on a NULL pointer) is run on ours alone and printed «decided <call>: ok» or «WRONG».
 * usage: vdeclib <the vendor's libmi_vdec.so> <ours> <an H.264 Annex-B stream, up to 1 MiB> */
#include <fcntl.h>
#include "libpair.h"

struct chn_attr { uint32_t codec, es_size, priority, width, height, video_mode, dpb_mode, ref_frames, extra; };
struct stream { uint8_t *data; uint32_t len; uint64_t pts; uint8_t end_of_frame, end_of_stream; uint8_t pad[6]; };
struct user_data { uint8_t *data; uint32_t len; uint8_t valid; };
struct crop { uint8_t enable; uint8_t pad; uint16_t x, y, width, height; };

int MI_VDEC_CreateDev(unsigned dev, uint32_t *p);
int MI_VDEC_DestroyDev(unsigned dev);
int MI_VDEC_CreateChn(unsigned dev, unsigned chn, struct chn_attr *a);
int MI_VDEC_DestroyChn(unsigned dev, unsigned chn);
int MI_VDEC_GetChnAttr(unsigned dev, unsigned chn, struct chn_attr *a);
int MI_VDEC_StartChn(unsigned dev, unsigned chn);
int MI_VDEC_StopChn(unsigned dev, unsigned chn);
int MI_VDEC_GetChnStat(unsigned dev, unsigned chn, uint32_t out[8]);
int MI_VDEC_FlushChn(unsigned dev, unsigned chn);
int MI_VDEC_ResetChn(unsigned dev, unsigned chn);
int MI_VDEC_SetChnParam(unsigned dev, unsigned chn, uint32_t p[3]);
int MI_VDEC_GetChnParam(unsigned dev, unsigned chn, uint32_t p[3]);
int MI_VDEC_SendStream(unsigned dev, unsigned chn, struct stream *s, int32_t ms);
int MI_VDEC_PauseChn(unsigned dev, unsigned chn);
int MI_VDEC_RefreshChn(unsigned dev, unsigned chn);
int MI_VDEC_ResumeChn(unsigned dev, unsigned chn);
int MI_VDEC_StepChn(unsigned dev, unsigned chn);
int MI_VDEC_GetUserData(unsigned dev, unsigned chn, struct user_data *u, uint32_t ms);
int MI_VDEC_ReleaseUserData(unsigned dev, unsigned chn, struct user_data *u);
int MI_VDEC_SetDisplayMode(unsigned dev, unsigned chn, uint32_t mode);
int MI_VDEC_GetDisplayMode(unsigned dev, unsigned chn, uint32_t *mode);
int MI_VDEC_SetOutputPortAttr(unsigned dev, unsigned chn, uint16_t wh[2]);
int MI_VDEC_GetOutputPortAttr(unsigned dev, unsigned chn, uint16_t wh[2]);
int MI_VDEC_SetOutputPortAttrEx(unsigned dev, unsigned chn, void *p);
int MI_VDEC_GetOutputPortAttrEx(unsigned dev, unsigned chn, void *p);
int MI_VDEC_SetOutputPortLayoutMode(unsigned dev, uint32_t mode);
int MI_VDEC_GetOutputPortLayoutMode(unsigned dev, uint32_t *mode);
int MI_VDEC_SetDestCrop(unsigned dev, unsigned chn, struct crop *c);
int MI_VDEC_GetDestCrop(unsigned dev, unsigned chn, struct crop *c);
int MI_VDEC_SetDestCropEx(unsigned dev, unsigned chn, void *p);
int MI_VDEC_GetDestCropEx(unsigned dev, unsigned chn, void *p);
int MI_VDEC_SetChnErrHandlePolicy(unsigned dev, unsigned chn, uint8_t p[2]);
int get_next_frame_start_position(const uint8_t *buf, uint32_t len, int codec, uint8_t *on_start);

static uint8_t es[1 << 20];
static uint32_t es_len;

/* The frame handed to the kernel: its bytes, read where the payload points (ours and the vendor's hold them in
 * buffers of their own). */
static uint32_t frame_bytes(unsigned long cmd, const void *payload)
{
    if (_IOC_NR(cmd) != 0xc || _IOC_SIZE(cmd) != 0x28)
        return 0;
    const struct stream *s = (const struct stream *)((const uint8_t *)payload + 8);
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; s->data && i < s->len; i++)
        h = (h ^ s->data[i]) * 16777619u;
    return h ^ s->len;
}

/* the frame-start finder on hand-made buffers */
static void finder(void)
{
    static const struct { const char *name; int codec; uint32_t len; uint8_t b[24]; } cases[] = {
        { "find h264 sps after slice", 0, 16, { 0, 0, 0, 1, 0x41, 9, 9, 0, 0, 0, 1, 0x67, 1, 2, 3, 4 } },
        { "find h264 idr", 0, 16, { 0, 0, 0, 1, 0x67, 9, 9, 0, 0, 0, 1, 0x65, 1, 2, 3, 4 } },
        { "find h264 sei skipped", 0, 22, { 0, 0, 0, 1, 0x67, 9, 0, 0, 0, 1, 0x06, 9, 9, 0, 0, 0, 1, 0x41, 1, 2, 3, 4 } },
        { "find h264 aud", 0, 16, { 0, 0, 0, 1, 0x41, 9, 9, 0, 0, 0, 1, 0x09, 1, 2, 3, 4 } },
        { "find h264 type 2 skipped", 0, 16, { 0, 0, 0, 1, 0x41, 9, 9, 0, 0, 0, 1, 0x22, 1, 2, 3, 4 } },
        { "find h264 3-byte code", 0, 16, { 0, 0, 0, 1, 0x41, 9, 9, 9, 0, 0, 1, 0x65, 1, 2, 3, 4 } },
        { "find h264 not on start", 0, 16, { 9, 0, 0, 0, 1, 0x41, 9, 0, 0, 0, 1, 0x41, 1, 2, 3, 4 } },
        { "find h264 code at len-6", 0, 13, { 0, 0, 0, 1, 0x41, 9, 9, 0, 0, 0, 1, 0x41, 1 } },
        { "find h264 code at len-5", 0, 12, { 0, 0, 0, 1, 0x41, 9, 9, 0, 0, 0, 1, 0x41 } },
        { "find h264 len 4", 0, 4, { 0, 0, 0, 1 } },
        { "find h264 len 0", 0, 0, { 0, 0, 0, 1 } },
        { "find h265 trail_r", 1, 16, { 0, 0, 0, 1, 0x40, 1, 9, 0, 0, 0, 1, 0x02, 1, 2, 3, 4 } },
        { "find h265 idr_w_radl", 1, 16, { 0, 0, 0, 1, 0x02, 1, 9, 0, 0, 0, 1, 0x26, 1, 2, 3, 4 } },
        { "find h265 vps", 1, 16, { 0, 0, 0, 1, 0x02, 1, 9, 0, 0, 0, 1, 0x40, 1, 2, 3, 4 } },
        { "find h265 aud", 1, 16, { 0, 0, 0, 1, 0x02, 1, 9, 0, 0, 0, 1, 0x46, 1, 2, 3, 4 } },
        { "find h265 cra skipped", 1, 16, { 0, 0, 0, 1, 0x02, 1, 9, 0, 0, 0, 1, 0x2a, 1, 2, 3, 4 } },
        { "find h265 idr_n_lp skipped", 1, 16, { 0, 0, 0, 1, 0x02, 1, 9, 0, 0, 0, 1, 0x28, 1, 2, 3, 4 } },
        { "find h265 trail_n skipped", 1, 16, { 0, 0, 0, 1, 0x02, 1, 9, 0, 0, 0, 1, 0x00, 1, 2, 3, 4 } },
        { "find jpeg", 2, 12, { 0xff, 0xd8, 9, 9, 9, 0xff, 0xd8, 9, 9, 9, 9, 9 } },
        { "find jpeg at len-4", 2, 9, { 0xff, 0xd8, 9, 9, 9, 0xff, 0xd8, 9, 9 } },
        { "find jpeg at len-3", 2, 8, { 0xff, 0xd8, 9, 9, 9, 0xff, 0xd8, 9 } },
        { "find jpeg not on start", 2, 12, { 0xff, 0xd9, 9, 9, 9, 0xff, 0xd8, 9, 9, 9, 9, 9 } },
        { "find codec 3", 3, 16, { 0, 0, 0, 1, 0x41, 9, 9, 0, 0, 0, 1, 0x41, 1, 2, 3, 4 } },
        { "find h264 first slice", 0, 16, { 0, 0, 0, 1, 0x67, 9, 9, 0, 0, 0, 1, 0x41, 0x88, 2, 3, 4 } },
        { "find h264 second slice", 0, 16, { 0, 0, 0, 1, 0x41, 0x88, 9, 0, 0, 0, 1, 0x41, 0x44, 2, 3, 4 } },
        { "find h264 second slice then sps", 0, 22, { 0, 0, 0, 1, 0x41, 0x88, 9, 0, 0, 0, 1, 0x41, 0x44, 2, 0, 0, 0, 1, 0x67, 3, 4, 5 } },
        { "find h265 cra first slice", 1, 16, { 0, 0, 0, 1, 0x02, 1, 0x80, 0, 0, 0, 1, 0x2a, 1, 0x80, 3, 4 } },
        { "find h265 trail_n second slice", 1, 16, { 0, 0, 0, 1, 0x02, 1, 0x80, 0, 0, 0, 1, 0x02, 1, 0x00, 3, 4 } },
        { "find h265 trail_r second slice", 1, 16, { 0, 0, 0, 1, 0x02, 1, 0x80, 0, 0, 0, 1, 0x02, 1, 0x00, 3, 4 } },
    };
    static uint8_t on_start;
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        on_start = 0x55;
        DO(cases[i].name, L(get_next_frame_start_position)(cases[i].b, cases[i].len, cases[i].codec, &on_start),
           &on_start, 1);
    }
}

/* ---- the decided differences ---- */

#define SC 0, 0, 0, 1
/* An H.264 stream: SPS, PPS, a two-slice IDR picture, a two-slice P picture, then the first slice of a third (the tail). */
static const uint8_t h264_slices[] = {
    SC, 0x67, 1, 2, 3, SC, 0x68, 4, 5, SC, 0x65, 0x88, 1, 1, 1, SC, 0x65, 0x42, 2, 2, 2,
    SC, 0x41, 0x9a, 3, 3, 3, SC, 0x41, 0x44, 4, 4, SC, 0x41, 0x9a, 5, 5, 5,
};
/* An H.265 stream: VPS, SPS, PPS, a CRA picture, a TRAIL_N picture of two slices, an IDR_N_LP, then a TRAIL_R (the tail). */
static const uint8_t h265_slices[] = {
    SC, 0x40, 1, 1, 9, SC, 0x42, 1, 2, 2, SC, 0x44, 1, 3, SC, 0x2a, 1, 0x80, 5, 5, SC, 0x00, 1, 0x80, 6, 6,
    SC, 0x00, 1, 0x00, 7, 7, SC, 0x28, 1, 0x80, 8, 8, SC, 0x02, 1, 0x80, 9, 9,
};
/* An H.264 stream of pictures of one slice: SPS, PPS, an IDR, two P pictures, then a third (the tail). */
static const uint8_t h264_single[] = {
    SC, 0x67, 1, 2, 3, SC, 0x68, 4, 5, SC, 0x65, 0x88, 1, 1, 1, SC, 0x41, 0x9a, 3, 3, 3, SC, 0x41, 0x9a, 4, 4,
    SC, 0x41, 0x9a, 5, 5, 5,
};
static uint8_t big[700 * 1024];

/* a channel of the library's alone: made, started, the kernel answered by libpair.h */
static void stream_channel(const char *name, unsigned codec)
{
    static struct chn_attr a = { 0, 1 << 20, 0, 320, 240, 0, 1, 1, 0 };
    static char names[2][12][64];       /* a name must stay while the runs are compared: one set for each run */
    static int n[2];
    int k = pair_run_no;

    a.codec = codec;
    FAKE(0);
    snprintf(names[k][n[k] % 12], sizeof names[0][0], "%s CreateChn", name);
    DO(names[k][n[k] % 12], L(MI_VDEC_CreateChn)(0, 10, &a), NULL, 0);
    n[k]++;
    FAKE(0);
    snprintf(names[k][n[k] % 12], sizeof names[0][0], "%s StartChn", name);
    DO(names[k][n[k] % 12], L(MI_VDEC_StartChn)(0, 10), NULL, 0);
    n[k]++;
}

static void drop_channel(const char *name)
{
    static char names[2][12][64];
    static int n[2];
    int k = pair_run_no;

    FAKE(0);
    snprintf(names[k][n[k] % 12], sizeof names[0][0], "%s DestroyChn", name);
    DO(names[k][n[k] % 12], L(MI_VDEC_DestroyChn)(0, 10), NULL, 0);
    n[k]++;
}

/* A call of ours alone, the kernel answered `rc`; what it answers is returned and nothing is recorded. */
static int ours_call_begin(int rc)
{
    pair_npending = 0;
    pair_recording = 1;
    if (rc >= 0)
        FAKE(rc);
    return 0;
}
static void ours_call_end(void) { pair_recording = pair_faking = 0; }

/* the channel of ours alone, made and unmade with the kernel answered 0 */
static void ours_channel(int make)
{
    static struct chn_attr a = { 0, 1 << 20, 0, 320, 240, 0, 1, 1, 0 };

    ours_call_begin(0);
    if (make) {
        L(MI_VDEC_CreateChn)(0, 10, &a);
        L(MI_VDEC_StartChn)(0, 10);
    } else
        L(MI_VDEC_DestroyChn)(0, 10);
    ours_call_end();
}

static void decided(void)
{
    static struct stream s;
    static uint8_t junk_nal[] = { SC, 0x41, 0x9a };

    /* 4: a picture of several slices is one frame (H.264), and the slice types the vendor's skips start frames (H.265) */
    stream_channel("slices h264", 0);
    s = (struct stream){ (uint8_t *)h264_slices, sizeof h264_slices, 7000, 1, 0 };
    FAKE(0);
    DO("SendStream h264 pictures of two slices", L(MI_VDEC_SendStream)(0, 10, &s, 20), NULL, 0);
    VARY("io* in 8-c");
    drop_channel("slices h264");
    stream_channel("slices h265", 1);
    s = (struct stream){ (uint8_t *)h265_slices, sizeof h265_slices, 7100, 1, 0 };
    FAKE(0);
    DO("SendStream h265 pictures of several kinds", L(MI_VDEC_SendStream)(0, 10, &s, 20), NULL, 0);
    VARY("io* in 8-c");
    drop_channel("slices h265");

    /* 5: the end of stream goes on the last frame only, and only when the caller's piece has it */
    stream_channel("eos", 0);
    s = (struct stream){ (uint8_t *)h264_single, sizeof h264_single, 7200, 1, 0 };
    FAKE(0);
    DO("SendStream without end of stream", L(MI_VDEC_SendStream)(0, 10, &s, 20), NULL, 0);
    VARY("io* in 8-c");
    s.end_of_stream = 1;
    s.pts = 7201;
    FAKE(0);
    DO("SendStream with end of stream", L(MI_VDEC_SendStream)(0, 10, &s, 20), NULL, 0);
    VARY("io* in 8-c");
    drop_channel("eos");

    /* 2: a frame the kernel refuses is answered, and the same piece sent again does not send the frames before it
     * twice: the first frame goes (the kernel takes it), the second is refused, the retry goes on from the second */
    stream_channel("refusal", 0);
    s = (struct stream){ (uint8_t *)h264_single, sizeof h264_single, 7300, 1, 0 };
    FAKE(0xA008200F);
    DO("SendStream kernel refuses", L(MI_VDEC_SendStream)(0, 10, &s, 20), NULL, 0);
    VARY("io* in 8-c");
    FAKE(0);
    DO("SendStream the same piece again", L(MI_VDEC_SendStream)(0, 10, &s, 20), NULL, 0);
    VARY("io* in 8-c");
    drop_channel("refusal");

    /* 6: a channel made again takes the codec it is made with: H.264, then H.265 */
    stream_channel("codec h264", 0);
    drop_channel("codec h264");
    stream_channel("codec h265", 1);
    s = (struct stream){ (uint8_t *)h265_slices, sizeof h265_slices, 7400, 1, 0 };
    FAKE(0);
    DO("SendStream h265 on the channel made again", L(MI_VDEC_SendStream)(0, 10, &s, 20), NULL, 0);
    VARY("io* in 8-c");
    drop_channel("codec h265");

    /* What the vendor's library cannot be run on: ours alone. */
    if (pair_run_no != 1)
        return;
    {
        static const char *const null_names[] = {
            "CreateDev", "CreateChn", "GetChnAttr", "GetChnStat", "SetChnParam", "GetChnParam", "GetUserData",
            "GetDisplayMode", "SetOutputPortAttr", "GetOutputPortAttr", "GetOutputPortLayoutMode", "SetDestCrop",
            "GetDestCrop", "SetChnErrHandlePolicy",
        };
        int rc[14], i = 0;

        ours_call_begin(0);
        rc[i++] = L(MI_VDEC_CreateDev)(0, NULL);
        rc[i++] = L(MI_VDEC_CreateChn)(0, 10, NULL);
        rc[i++] = L(MI_VDEC_GetChnAttr)(0, 7, NULL);
        rc[i++] = L(MI_VDEC_GetChnStat)(0, 7, NULL);
        rc[i++] = L(MI_VDEC_SetChnParam)(0, 7, NULL);
        rc[i++] = L(MI_VDEC_GetChnParam)(0, 7, NULL);
        rc[i++] = L(MI_VDEC_GetUserData)(0, 7, NULL, 0);
        rc[i++] = L(MI_VDEC_GetDisplayMode)(0, 7, NULL);
        rc[i++] = L(MI_VDEC_SetOutputPortAttr)(0, 7, NULL);
        rc[i++] = L(MI_VDEC_GetOutputPortAttr)(0, 7, NULL);
        rc[i++] = L(MI_VDEC_GetOutputPortLayoutMode)(0, NULL);
        rc[i++] = L(MI_VDEC_SetDestCrop)(0, 7, NULL);
        rc[i++] = L(MI_VDEC_GetDestCrop)(0, 7, NULL);
        rc[i++] = L(MI_VDEC_SetChnErrHandlePolicy)(0, 7, NULL);
        ours_call_end();
        for (i = 0; i < 14; i++)
            printf("decided NULL %s: %s\n", null_names[i], (unsigned)rc[i] == 0xA0082006u ? "ok" : "WRONG");
    }

    /* 1: a stage that holds no frame start in all it can hold is answered BUF_FULL (the vendor's stops the caller for
     * good), whatever the caller sends next; and what the call took is not sent twice */
    ours_channel(1);
    ours_call_begin(0);
    memset(big, 0x55, sizeof big);
    memcpy(big, junk_nal, sizeof junk_nal);
    s = (struct stream){ big, sizeof big, 7500, 1, 0 };
    int full = L(MI_VDEC_SendStream)(0, 10, &s, 20);
    int again = L(MI_VDEC_SendStream)(0, 10, &s, 20);
    ours_call_end();
    printf("decided SendStream a piece with no frame start past the stage: %s\n",
           (unsigned)full == 0xA008200Fu && (unsigned)again == 0xA008200Fu ? "ok" : "WRONG");
    ours_channel(0);

    /* 3: a piece longer than the room the stage has left is taken as far as it fits and the rest goes through the
     * stage after the frames in it are sent (the vendor's reads past the buffer) */
    ours_channel(1);
    ours_call_begin(0);
    memset(big, 0x55, sizeof big);
    memcpy(big, junk_nal, sizeof junk_nal);                     /* a frame start, then 300000 bytes with no start */
    s = (struct stream){ big, 300000, 7600, 1, 0 };
    int held = L(MI_VDEC_SendStream)(0, 10, &s, 20);
    memcpy(big + 400000, junk_nal, sizeof junk_nal);            /* the frame ends at the start inside the next piece */
    memcpy(big + 600000, junk_nal, sizeof junk_nal);
    s = (struct stream){ big + 300000, 400000, 7601, 1, 0 };
    int long_piece = L(MI_VDEC_SendStream)(0, 10, &s, 20);
    ours_call_end();
    printf("decided SendStream a piece longer than the stage's room: %s\n", held == 0 && long_piece == 0 ? "ok" : "WRONG");
    ours_channel(0);
}

static void scenario(void)
{
    static uint32_t init, words[9], mode;
    static struct chn_attr frame_attr = { 0, 1 << 20, 0, 320, 240, 1, 1, 1, 0 }, stream_attr, got;
    static struct stream s;
    static struct user_data ud;
    static struct crop crop = { 1, 0, 16, 2, 64, 32 }, crop_got;
    static uint16_t wh[2] = { 320, 240 }, wh_got[2];
    static uint8_t policy[2] = { 1, 50 };

    pair_extra = frame_bytes;
    finder();

    DO("CreateDev", L(MI_VDEC_CreateDev)(0, &init), NULL, 0);
    DO("CreateDev again", L(MI_VDEC_CreateDev)(0, &init), NULL, 0);
    DO("CreateChn frame", L(MI_VDEC_CreateChn)(0, 7, &frame_attr), NULL, 0);
    DO("CreateChn frame again", L(MI_VDEC_CreateChn)(0, 7, &frame_attr), NULL, 0);
    stream_attr = frame_attr, stream_attr.video_mode = 0;
    DO("CreateChn stream", L(MI_VDEC_CreateChn)(0, 8, &stream_attr), NULL, 0);
    DO("CreateChn chn 40", L(MI_VDEC_CreateChn)(0, 40, &frame_attr), NULL, 0);
    stream_attr.codec = 5;
    DO("CreateChn codec 5", L(MI_VDEC_CreateChn)(0, 9, &stream_attr), NULL, 0);
    stream_attr.codec = 0;
    memset(&got, 0, sizeof got);
    DO("GetChnAttr", L(MI_VDEC_GetChnAttr)(0, 7, &got), &got, sizeof got);
    DO("GetChnAttr chn 9", L(MI_VDEC_GetChnAttr)(0, 9, &got), NULL, 0);
    s = (struct stream){ es, es_len, 1000, 1, 0 };
    DO("SendStream not started", L(MI_VDEC_SendStream)(0, 7, &s, 20), NULL, 0);
    DO("StartChn", L(MI_VDEC_StartChn)(0, 7), NULL, 0);
    DO("StartChn again", L(MI_VDEC_StartChn)(0, 7), NULL, 0);
    DO("StartChn stream", L(MI_VDEC_StartChn)(0, 8), NULL, 0);
    DO("SetOutputPortAttr", L(MI_VDEC_SetOutputPortAttr)(0, 7, wh), NULL, 0);
    memset(wh_got, 0, sizeof wh_got);
    DO("GetOutputPortAttr", L(MI_VDEC_GetOutputPortAttr)(0, 7, wh_got), wh_got, sizeof wh_got);
    DO("SetOutputPortAttrEx", L(MI_VDEC_SetOutputPortAttrEx)(0, 7, wh), NULL, 0);
    DO("GetOutputPortAttrEx", L(MI_VDEC_GetOutputPortAttrEx)(0, 7, wh), NULL, 0);

    /* frame mode: the stream in one call */
    DO("SendStream NULL", L(MI_VDEC_SendStream)(0, 7, NULL, 20), NULL, 0);
    s.len = 0;
    DO("SendStream len 0", L(MI_VDEC_SendStream)(0, 7, &s, 20), NULL, 0);
    s = (struct stream){ NULL, es_len, 1000, 1, 0 };
    DO("SendStream data NULL", L(MI_VDEC_SendStream)(0, 7, &s, 20), NULL, 0);
    s = (struct stream){ es, es_len, 1000, 1, 0 };
    DO("SendStream frame", L(MI_VDEC_SendStream)(0, 7, &s, 20), NULL, 0);

    /* stream mode: pieces of 700 bytes, then the rest; the library cuts the frames */
    char name[64];
    static char names[64][40];
    unsigned piece = 0;
    for (uint32_t at = 0; at < es_len && piece < 64; at += 700, piece++) {
        s = (struct stream){ es + at, es_len - at < 700 ? es_len - at : 700, 2000 + piece, 1, 0 };
        snprintf(name, sizeof name, "SendStream piece %u", piece);
        strcpy(names[piece], name);
        DO(names[piece], L(MI_VDEC_SendStream)(0, 8, &s, 20), NULL, 0);
        VARY("io* in 8-c");
        VARY("io* in 19-1a");           /* the end of stream: decided, tried on cases of its own below */
    }
    usleep(300 * 1000);
    memset(words, 0, sizeof words);
    DO("GetChnStat frame", L(MI_VDEC_GetChnStat)(0, 7, words), words, 32);
    memset(words, 0, sizeof words);
    DO("GetChnStat stream", L(MI_VDEC_GetChnStat)(0, 8, words), words, 32);

    DO("PauseChn", L(MI_VDEC_PauseChn)(0, 7), NULL, 0);
    DO("RefreshChn", L(MI_VDEC_RefreshChn)(0, 7), NULL, 0);
    DO("StepChn", L(MI_VDEC_StepChn)(0, 7), NULL, 0);
    DO("ResumeChn", L(MI_VDEC_ResumeChn)(0, 7), NULL, 0);
    DO("RefreshChn not paused", L(MI_VDEC_RefreshChn)(0, 7), NULL, 0);
    FAKE(0);
    DO("FlushChn", L(MI_VDEC_FlushChn)(0, 7), NULL, 0);
    DO("ResetChn", L(MI_VDEC_ResetChn)(0, 7), NULL, 0);
    DO("SetDisplayMode", L(MI_VDEC_SetDisplayMode)(0, 7, 1), NULL, 0);
    DO("SetDisplayMode 5", L(MI_VDEC_SetDisplayMode)(0, 7, 5), NULL, 0);
    mode = 9;
    DO("GetDisplayMode", L(MI_VDEC_GetDisplayMode)(0, 7, &mode), &mode, 4);
    mode = 9;
    DO("GetOutputPortLayoutMode", L(MI_VDEC_GetOutputPortLayoutMode)(0, &mode), &mode, 4);
    DO("SetOutputPortLayoutMode started", L(MI_VDEC_SetOutputPortLayoutMode)(0, mode), NULL, 0);
    DO("SetDestCrop", L(MI_VDEC_SetDestCrop)(0, 7, &crop), NULL, 0);
    memset(&crop_got, 0, sizeof crop_got);
    DO("GetDestCrop", L(MI_VDEC_GetDestCrop)(0, 7, &crop_got), &crop_got, sizeof crop_got);
    crop.x = 8;
    DO("SetDestCrop x 8", L(MI_VDEC_SetDestCrop)(0, 7, &crop), NULL, 0);
    crop.x = 16;
    DO("SetDestCropEx", L(MI_VDEC_SetDestCropEx)(0, 7, &crop), NULL, 0);
    DO("GetDestCropEx", L(MI_VDEC_GetDestCropEx)(0, 7, &crop), NULL, 0);
    DO("SetChnErrHandlePolicy", L(MI_VDEC_SetChnErrHandlePolicy)(0, 7, policy), NULL, 0);
    memset(words, 0, sizeof words);
    DO("SetChnParam", L(MI_VDEC_SetChnParam)(0, 7, words), NULL, 0);
    DO("GetChnParam", L(MI_VDEC_GetChnParam)(0, 7, words), words, 12);
    memset(&ud, 0x55, sizeof ud);
    DO("GetUserData", L(MI_VDEC_GetUserData)(0, 7, &ud, 10), &ud, 9);
    DO("ReleaseUserData", L(MI_VDEC_ReleaseUserData)(0, 7, &ud), NULL, 0);

    DO("StopChn stream", L(MI_VDEC_StopChn)(0, 8), NULL, 0);
    s = (struct stream){ es, 700, 3000, 1, 0 };
    DO("SendStream stream stopped", L(MI_VDEC_SendStream)(0, 8, &s, 20), NULL, 0);
    DO("StopChn", L(MI_VDEC_StopChn)(0, 7), NULL, 0);
    DO("StopChn again", L(MI_VDEC_StopChn)(0, 7), NULL, 0);
    FAKE(0xA008201A);
    DO("FlushChn stopped", L(MI_VDEC_FlushChn)(0, 7), NULL, 0);
    DO("DestroyChn", L(MI_VDEC_DestroyChn)(0, 7), NULL, 0);
    DO("DestroyChn stream", L(MI_VDEC_DestroyChn)(0, 8), NULL, 0);
    DO("DestroyChn again", L(MI_VDEC_DestroyChn)(0, 7), NULL, 0);
    decided();

    /* the library's count of made devices: the descriptor closes when DestroyDev brings it to 0 */
    FAKE(0);
    DO("CreateDev counted", L(MI_VDEC_CreateDev)(0, &init), NULL, 0);
    FAKE(0);
    DO("DestroyDev", L(MI_VDEC_DestroyDev)(0), NULL, 0);
    FAKE(0xA0082015);
    DO("DestroyDev not inited", L(MI_VDEC_DestroyDev)(0), NULL, 0);
    FAKE(0);
    DO("DestroyDev below 0", L(MI_VDEC_DestroyDev)(0), NULL, 0);
    FAKE(0);
    DO("DestroyDev from 0xffff", L(MI_VDEC_DestroyDev)(0), NULL, 0);
}

int main(int argc, char **argv)
{
    int fd = argc > 3 ? open(argv[3], O_RDONLY) : -1;
    es_len = fd < 0 ? 0 : read(fd, es, sizeof es);
    if (fd < 0 || es_len == 0 || es_len == sizeof es) {
        printf("usage: vdeclib <the vendor's libmi_vdec.so> <ours> <an H.264 Annex-B stream up to 1 MiB>\n");
        return 2;
    }
    /* The device, made here past both libraries (their counts of made devices start at 0), on a descriptor that stays
     * open until the process ends: the last close of /dev/mi_vdec takes the device down. */
    int dev = open("/dev/mi_vdec", O_RDWR);
    static uint32_t init;
    struct { uint32_t len, pad; uint64_t ptr; } w = { sizeof init, 0, (uintptr_t)&init };
    int made = dev < 0 ? -1 : ioctl(dev, _IOC(_IOC_WRITE, 'i', 0, sizeof init), &w);
    if (made != 0 && made != (int)0xA0082016) {
        printf("CreateDev: %08x\n", made);
        return 2;
    }
    return pair_main(argc, argv, scenario);
}
