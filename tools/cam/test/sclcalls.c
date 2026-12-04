/* The scaler's interface, one call a line: each /dev/mi_scl ioctl with good and wrong arguments — the reads and the
 * refusals on microcamd's own channel (device 0, channel 0), a whole device on the free HW scaler 4 (device 2) set up
 * and taken down, frames handed into a channel of its own on the frame-mode device 1 (beside microcamd's channels 0..2)
 * through mi_sys and read back from its output port, and StretchBuf on device 3 — for sclcompare.py, which runs it on
 * the stock mi_scl.ko and on microcam_scl.ko and compares the lines. A frame read back is printed as its size, strides
 * and a CRC of its visible bytes. Prints «<call>: rc=<code> <what came back>»; addresses and times are left out.
 * With OURS=1 it also makes the cases of ours alone: two inside microcam_scl that no caller can bring about, through
 * sclfaults.ko in /tmp (a ResetDevPass, a frame mhal refuses), and clearbuf; on the stock module they print «skipped».
 * Its exit closes /dev/mi_scl, which leaves microcamd's devices as they were (the module counts its openers).
 * usage: [OURS=1] sclcalls */
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include "mi.h"

#define UP_DEV	1	/* microcamd's frame-mode device, HW scaler 3 */
#define UP_CHN	9	/* ours on it */
#define UP_CHN2	10	/* and a second one, for clearbuf */
#define FREE_DEV 2	/* HW scaler 4: no device of microcamd's */
#define NV12	E_MI_SYS_PIXEL_FRAME_YUV_SEMIPLANAR_420
#define YUYV	E_MI_SYS_PIXEL_FRAME_YUV422_YUYV
#define ARGB	E_MI_SYS_PIXEL_FRAME_ARGB8888

static int fd, ours;
static MI_SYS_BUF_HANDLE held = -1;
static MI_SYS_BufInfo_t held_info;

static void on_signal(int s)
{
    if (held != -1)
        MI_SYS_ChnInputPortPutBufPa(held, &held_info, 1);
    _exit(1);
}

/* the MI ioctl: the payload behind {len, pad, ptr} (mi-user-abi.md §3.1); the result code, or -1 */
static int call(int nr, void *p, unsigned len)
{
    struct { unsigned len, pad; unsigned long long ptr; } w = { len, 0, (unsigned)(unsigned long)p };
    int r = ioctl(fd, (3u << 30) | (len << 16) | ('i' << 8) | nr, &w);
    return r == -1 ? -1 : r;
}

static void line(const char *what, int rc, const char *more)
{
    printf("%s: rc=%08x%s%s\n", what, rc, *more ? " " : "", more);
    fflush(stdout);
}

/* a call with `n` payload words, `show` words of the answer printed when it succeeded */
static int words(const char *what, int nr, const unsigned *in, int n, int show)
{
    unsigned p[32] = { 0 };
    char s[300] = "", *e = s;
    int r, i;

    memcpy(p, in, n * 4);
    r = call(nr, p, n * 4);
    for (i = n - show; !r && i < n && e < s + sizeof s - 12; i++)
        e += sprintf(e, "%s%x", e == s ? "" : " ", p[i]);
    line(what, r, s);
    return r;
}

/* MI_SCL_OutPortParam_t as six words: crop x|y<<16, w|h<<16, size w|h<<16, mirror|flip<<8, format, compress */
static int port_param(const char *what, unsigned dev, unsigned chn, unsigned port, unsigned x, unsigned y, unsigned cw,
                      unsigned ch, unsigned w, unsigned h, unsigned mf, unsigned fmt)
{
    unsigned p[9] = { dev, chn, port, x | y << 16, cw | ch << 16, w | h << 16, mf, fmt, 0 };
    return words(what, 0xa, p, 9, 0);
}

static unsigned crc32(const unsigned char *p, unsigned n, unsigned c)
{
    c = ~c;
    while (n--) {
        c ^= *p++;
        for (int k = 0; k < 8; k++)
            c = c & 1 ? (c >> 1) ^ 0xedb88320 : c >> 1;
    }
    return ~c;
}

/* the visible bytes of a frame: rows of `bytes` bytes `stride` apart, Y then the 4:2:0 chroma of NV12 */
static unsigned frame_crc(unsigned char *va, unsigned fmt, unsigned w, unsigned h, unsigned stride, unsigned c_off)
{
    unsigned crc = 0, y, bytes = fmt == YUYV ? w * 2 : fmt == ARGB ? w * 4 : w;

    for (y = 0; y < h; y++)
        crc = crc32(va + y * stride, bytes, crc);
    if (fmt == NV12)
        for (y = 0; y < h / 2; y++)
            crc = crc32(va + c_off + y * stride, w, crc);
    return crc;
}

/* a test picture into a mapped frame: diagonal Y ramps and slow chroma waves, shifted by `k` */
static void paint(unsigned char *va, unsigned fmt, unsigned w, unsigned h, unsigned stride, unsigned c_off, int k)
{
    unsigned x, y;

    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) {
            unsigned char v = (x * 3 + y * 5 + 11 * k) & 0xff;
            if (fmt == NV12)
                va[y * stride + x] = v;
            else if (fmt == YUYV)
                va[y * stride + x * 2] = v, va[y * stride + x * 2 + 1] = x & 1 ? 100 + (y & 63) : 160 - (x & 63);
            else
                va[y * stride + x * 4] = v, va[y * stride + x * 4 + 1] = x, va[y * stride + x * 4 + 2] = y,
                va[y * stride + x * 4 + 3] = 0xff;
        }
    if (fmt == NV12)
        for (y = 0; y < h / 2; y++)
            for (x = 0; x < w; x++)
                va[c_off + y * stride + x] = x & 1 ? 128 + (y & 31) : 128 - (x & 63);
}

/* a picture handed into the channel's input port through mi_sys */
static int feed(const char *what, unsigned dev, unsigned chn, unsigned fmt, unsigned w, unsigned h, int k)
{
    MI_SYS_ChnPort_t port = { E_MI_MODULE_ID_SCL, dev, chn, 0 };
    MI_SYS_BufConf_t conf;
    MI_SYS_BUF_HANDLE hd;
    MI_SYS_FrameData_t *f = &held_info.stFrameData;
    void *va = 0;
    int r;

    memset(&conf, 0, sizeof conf);
    conf.eBufType = E_MI_SYS_BUFDATA_FRAME;
    conf.stFrameCfg.u16Width = w;
    conf.stFrameCfg.u16Height = h;
    conf.stFrameCfg.eFormat = fmt;
    memset(&held_info, 0, sizeof held_info);
    r = MI_SYS_ChnInputPortGetBufPa(&port, &conf, &held_info, &hd, 1000);
    if (r) {
        line(what, r, "no input buffer");
        return r;
    }
    held = hd;
    if (!MI_SYS_Mmap(f->phyAddr[0], f->u32BufSize, &va, 0)) {
        paint(va, fmt, w, h, f->u32Stride[0], (unsigned)(f->phyAddr[1] - f->phyAddr[0]), k);
        MI_SYS_FlushInvCache(va, f->u32BufSize);
        MI_SYS_Munmap(va, f->u32BufSize);
    }
    held_info.u64Pts = 1000 + k;
    r = MI_SYS_ChnInputPortPutBufPa(hd, &held_info, 0);
    held = -1;
    line(what, r, "");
    return r;
}

/* the next frame of an output port: its size, strides and the CRC of its visible bytes */
static void take(const char *what, unsigned dev, unsigned chn, unsigned port, unsigned fmt)
{
    MI_SYS_ChnPort_t cp = { E_MI_MODULE_ID_SCL, dev, chn, port };
    MI_SYS_BufInfo_t b;
    MI_SYS_BUF_HANDLE hd;
    MI_SYS_FrameData_t *f = &b.stFrameData;
    char s[160];
    void *va;
    int r = -1, i;

    for (i = 0; i < 100 && r; i++) {
        memset(&b, 0, sizeof b);
        r = MI_SYS_ChnOutputPortGetBufPa(&cp, &b, &hd);
        if (r)
            usleep(10000);
    }
    if (r) {
        line(what, r, "no frame");
        return;
    }
    snprintf(s, sizeof s, "%ux%u stride %u %u size %u", f->u16Width, f->u16Height, f->u32Stride[0], f->u32Stride[1],
             f->u32BufSize);
    if (!MI_SYS_Mmap(f->phyAddr[0], f->u32BufSize, &va, 0)) {
        MI_SYS_FlushInvCache(va, f->u32BufSize);
        sprintf(s + strlen(s), " crc %08x", frame_crc(va, fmt, f->u16Width, f->u16Height, f->u32Stride[0],
                                                     (unsigned)(f->phyAddr[1] - f->phyAddr[0])));
        MI_SYS_Munmap(va, f->u32BufSize);
    }
    MI_SYS_ChnOutputPortPutBufPa(hd);
    line(what, 0, s);
}

/* one frame through a channel's port 0: the settings, a picture in, the frame out */
static void through_chn(const char *what, unsigned chn, unsigned in_fmt, unsigned iw, unsigned ih, unsigned x,
                        unsigned y, unsigned cw, unsigned ch, unsigned w, unsigned h, unsigned mf, unsigned fmt, int k)
{
    char n[80];

    snprintf(n, sizeof n, "%s param", what);
    port_param(n, UP_DEV, chn, 0, x, y, cw, ch, w, h, mf, fmt);
    snprintf(n, sizeof n, "%s in", what);
    if (feed(n, UP_DEV, chn, in_fmt, iw, ih, k))
        return;
    snprintf(n, sizeof n, "%s out", what);
    take(n, UP_DEV, chn, 0, fmt);
}

static void through(const char *what, unsigned in_fmt, unsigned iw, unsigned ih, unsigned x, unsigned y, unsigned cw,
                    unsigned ch, unsigned w, unsigned h, unsigned mf, unsigned fmt, int k)
{
    through_chn(what, UP_CHN, in_fmt, iw, ih, x, y, cw, ch, w, h, mf, fmt, k);
}

/* a debug command of device 1 (mi-capture.md §6.11) */
static void command(const char *what, const char *cmd)
{
    int f = open("/proc/mi_modules/mi_scl/mi_scl1", O_WRONLY), r = f < 0 ? -1 : write(f, cmd, strlen(cmd));
    char s[32];

    snprintf(s, sizeof s, "wrote %d", r);
    line(what, 0, s);
    if (f >= 0)
        close(f);
}

/* the kernel log's lines holding `pat` */
static int logged(const char *pat)
{
    FILE *p = popen("dmesg", "r");
    char l[300];
    int n = 0;

    while (p && fgets(l, sizeof l, p))
        n += strstr(l, pat) != NULL;
    if (p)
        pclose(p);
    return n;
}

/* sclfaults.ko loaded with `arg` (and unloaded after when `out`) */
static int faults(const char *arg, int out)
{
    char c[120];

    snprintf(c, sizeof c, "insmod /tmp/sclfaults.ko %s%s", arg, out ? " && rmmod sclfaults" : "");
    return system(c);
}

/* ---- StretchBuf ---- */

struct mem { MI_PHY pa; void *va; unsigned size; };

static int mem_get(struct mem *m, unsigned size)
{
    m->size = size;
    if (MI_SYS_MMA_Alloc(0, (unsigned char *)"mma_heap_name0", size, &m->pa))
        return -1;
    if (MI_SYS_Mmap(m->pa, size, &m->va, 0)) {
        MI_SYS_MMA_Free(0, m->pa);
        return -1;
    }
    memset(m->va, 0x5a, size);
    MI_SYS_FlushInvCache(m->va, size);
    return 0;
}

static void mem_put(struct mem *m)
{
    MI_SYS_Munmap(m->va, m->size);
    MI_SYS_MMA_Free(0, m->pa);
}

/* MI_SCL_DirectBuf_t as twelve words */
static void direct(unsigned *d, unsigned fmt, unsigned w, unsigned h, struct mem *m, unsigned stride)
{
    unsigned long long c = m->pa + (unsigned long long)stride * h;

    memset(d, 0, 48);
    d[0] = fmt, d[1] = w, d[2] = h;
    d[4] = (unsigned)m->pa, d[5] = m->pa >> 32;
    d[6] = fmt == NV12 ? (unsigned)c : 0, d[7] = fmt == NV12 ? c >> 32 : 0;
    d[8] = stride, d[9] = fmt == NV12 ? stride : 0;
    d[10] = fmt == NV12 ? stride * h * 3 / 2 : stride * h;
}

static void stretch(const char *what, unsigned sfmt, unsigned sw, unsigned sh, unsigned sstride, unsigned x, unsigned y,
                    unsigned cw, unsigned ch, unsigned dfmt, unsigned dw, unsigned dh, unsigned dstride,
                    struct mem *src, struct mem *dst, int k)
{
    unsigned p[28];
    char s[80] = "";
    int r;

    paint(src->va, sfmt, sw, sh, sstride, sstride * sh, k);
    MI_SYS_FlushInvCache(src->va, src->size);
    memset(dst->va, 0x5a, dst->size);
    MI_SYS_FlushInvCache(dst->va, dst->size);
    direct(p, sfmt, sw, sh, src, sstride);
    p[12] = x | y << 16, p[13] = cw | ch << 16;
    direct(p + 14, dfmt, dw, dh, dst, dstride);
    p[26] = 0, p[27] = 0;
    r = call(0xe, p, 0x70);
    if (!r) {
        MI_SYS_FlushInvCache(dst->va, dst->size);
        sprintf(s, "crc %08x", frame_crc(dst->va, dfmt, dw, dh, dstride, dstride * dh));
    }
    line(what, r, s);
}

int main(void)
{
    unsigned a[16];
    struct mem src, dst;

    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    ours = getenv("OURS") && atoi(getenv("OURS"));
    MI_SYS_Init(0);
    fd = open("/dev/mi_scl", O_RDWR);
    if (fd < 0) {
        perror("/dev/mi_scl");
        return 1;
    }

    /* the device calls: wrong ones, and a second create of microcamd's device 0 undone */
    words("CreateDevice dev 4", 0, (unsigned[]){ 4, 7 }, 2, 0);
    words("CreateDevice mask 0", 0, (unsigned[]){ FREE_DEV, 0 }, 2, 0);
    words("CreateDevice mask 0x10000", 0, (unsigned[]){ FREE_DEV, 0x10000 }, 2, 0);
    words("CreateDevice dev 3 mask 0x10", 0, (unsigned[]){ 3, 0x10 }, 2, 0);
    words("CreateDevice dev 0 other mask", 0, (unsigned[]){ 0, 3 }, 2, 0);
    words("CreateDevice scaler of dev 0", 0, (unsigned[]){ FREE_DEV, 1 }, 2, 0);
    words("DestroyDevice not created", 1, (unsigned[]){ FREE_DEV }, 1, 0);
    words("DestroyDevice dev 4", 1, (unsigned[]){ 4 }, 1, 0);
    words("CreateDevice dev 0 again", 0, (unsigned[]){ 0, 7 }, 2, 0);
    words("DestroyDevice dev 0 again", 1, (unsigned[]){ 0 }, 1, 0);

    /* microcamd's channel: reads, and refusals that change nothing */
    words("CreateChannel existing", 2, (unsigned[]){ 0, 0, 0 }, 3, 0);
    words("CreateChannel chn 0x22", 2, (unsigned[]){ 0, 0x22, 0 }, 3, 0);
    words("CreateChannel dev not created", 2, (unsigned[]){ FREE_DEV, 0, 0 }, 3, 0);
    words("DestroyChannel absent", 3, (unsigned[]){ 0, 30 }, 2, 0);
    words("DestroyChannel chn 0x22", 3, (unsigned[]){ 0, 0x22 }, 2, 0);
    words("GetChnParam", 7, (unsigned[]){ 0, 0, 0 }, 3, 1);
    words("GetChnParam absent", 7, (unsigned[]){ 0, 30, 0 }, 3, 1);
    words("SetChnParam started", 6, (unsigned[]){ 0, 0, 1 }, 3, 0);
    words("GetInputPortCrop", 5, (unsigned[]){ 0, 0, 0, 0 }, 4, 2);
    {   /* the answer, and the rect the caller sent after it */
        unsigned p[4] = { 0, 30, 0x11112222, 0x33334444 };
        char s[40];
        int r = call(5, p, sizeof p);

        snprintf(s, sizeof s, "%x %x", p[2], p[3]);
        line("GetInputPortCrop absent", r, s);
    }
    words("GetInputPortCrop dev 4", 5, (unsigned[]){ 4, 0, 0, 0 }, 4, 2);
    words("SetInputPortCrop realtime", 4, (unsigned[]){ 0, 0, 0, 100 | 100 << 16 }, 4, 0);
    for (unsigned port = 0; port < 3; port++) {
        char n[40];
        snprintf(n, sizeof n, "GetOutputPortParam port %u", port);
        words(n, 0xb, (unsigned[]){ 0, 0, port, 0, 0, 0, 0, 0, 0 }, 9, 6);
    }
    words("GetOutputPortParam port 6", 0xb, (unsigned[]){ 0, 0, 6, 0, 0, 0, 0, 0, 0 }, 9, 6);
    port_param("SetOutputPortParam port 6", 0, 0, 6, 0, 0, 0, 0, 640, 480, 0, NV12);
    port_param("SetOutputPortParam format 4", 0, 0, 0, 0, 0, 0, 0, 640, 480, 0, 4);
    port_param("SetOutputPortParam format 0x13", 0, 0, 0, 0, 0, 0, 0, 640, 480, 0, 0x13);
    port_param("SetOutputPortParam mirror 2", 0, 0, 0, 0, 0, 0, 0, 640, 480, 2, NV12);
    port_param("SetOutputPortParam flip 2", 0, 0, 0, 0, 0, 0, 0, 640, 480, 2 << 8, NV12);
    port_param("SetOutputPortParam width 0", 0, 0, 0, 0, 0, 0, 0, 0, 480, 0, NV12);
    words("EnableOutputPort port 3", 0xc, (unsigned[]){ 0, 0, 3 }, 3, 0);
    words("EnableOutputPort port 6", 0xc, (unsigned[]){ 0, 0, 6 }, 3, 0);
    words("DisableOutputPort port 6", 0xd, (unsigned[]){ 0, 0, 6 }, 3, 0);
    words("StartChannel absent", 8, (unsigned[]){ 0, 30 }, 2, 0);
    words("StopChannel absent", 9, (unsigned[]){ 0, 30 }, 2, 0);

    /* a device of our own on HW scaler 4: set up, every call, taken down */
    words("free CreateDevice", 0, (unsigned[]){ FREE_DEV, 0x10 }, 2, 0);
    words("free CreateDevice again", 0, (unsigned[]){ FREE_DEV, 0x10 }, 2, 0);
    words("free DestroyDevice once", 1, (unsigned[]){ FREE_DEV }, 1, 0);
    words("free CreateChannel", 2, (unsigned[]){ FREE_DEV, 5, 7 }, 3, 0);
    words("free CreateChannel again", 2, (unsigned[]){ FREE_DEV, 5, 0 }, 3, 0);
    if (!ours) {
        line("ResetDevPass types 0 0 1", 0, "skipped");
    } else {   /* each reset of the device sclfaults makes, on this idle channel's instance */
        char s[60];
        int t0 = logged("scl: dev 9 reset, type 0"), t1 = logged("scl: dev 9 reset, type 1");
        int r = faults("reset=2,5", 1);

        snprintf(s, sizeof s, "type 0 x%d type 1 x%d", logged("scl: dev 9 reset, type 0") - t0,
                 logged("scl: dev 9 reset, type 1") - t1);
        line("ResetDevPass types 0 0 1", r, s);
    }
    words("free GetChnParam", 7, (unsigned[]){ FREE_DEV, 5, 0 }, 3, 1);
    words("free SetChnParam rot 1", 6, (unsigned[]){ FREE_DEV, 5, 1 }, 3, 0);
    words("free SetChnParam rot 7", 6, (unsigned[]){ FREE_DEV, 5, 7 }, 3, 0);
    words("free GetChnParam after rot 7", 7, (unsigned[]){ FREE_DEV, 5, 0 }, 3, 1);
    words("free SetChnParam rot 0", 6, (unsigned[]){ FREE_DEV, 5, 0 }, 3, 0);
    words("free SetInputPortCrop", 4, (unsigned[]){ FREE_DEV, 5, 0, 64 | 64 << 16 }, 4, 0);
    words("free GetInputPortCrop", 5, (unsigned[]){ FREE_DEV, 5, 0, 0 }, 4, 2);
    port_param("free SetOutputPortParam odd", FREE_DEV, 5, 0, 3, 5, 99, 77, 321, 241, 1 | 1 << 8, YUYV);
    words("free GetOutputPortParam", 0xb, (unsigned[]){ FREE_DEV, 5, 0, 0, 0, 0, 0, 0, 0 }, 9, 6);
    port_param("free SetOutputPortParam no crop", FREE_DEV, 5, 0, 8, 8, 0, 64, 640, 360, 0, NV12);
    words("free GetOutputPortParam no crop", 0xb, (unsigned[]){ FREE_DEV, 5, 0, 0, 0, 0, 0, 0, 0 }, 9, 6);
    port_param("free SetOutputPortParam port 1", FREE_DEV, 5, 1, 0, 0, 0, 0, 640, 360, 0, NV12);
    words("free EnableOutputPort port 1", 0xc, (unsigned[]){ FREE_DEV, 5, 1 }, 3, 0);
    words("free EnableOutputPort", 0xc, (unsigned[]){ FREE_DEV, 5, 0 }, 3, 0);
    words("free EnableOutputPort again", 0xc, (unsigned[]){ FREE_DEV, 5, 0 }, 3, 0);
    words("free StartChannel", 8, (unsigned[]){ FREE_DEV, 5 }, 2, 0);
    words("free StartChannel again", 8, (unsigned[]){ FREE_DEV, 5 }, 2, 0);
    words("free SetChnParam started", 6, (unsigned[]){ FREE_DEV, 5, 0 }, 3, 0);
    words("free StopChannel", 9, (unsigned[]){ FREE_DEV, 5 }, 2, 0);
    words("free StopChannel again", 9, (unsigned[]){ FREE_DEV, 5 }, 2, 0);
    words("free DisableOutputPort", 0xd, (unsigned[]){ FREE_DEV, 5, 0 }, 3, 0);
    words("free DisableOutputPort again", 0xd, (unsigned[]){ FREE_DEV, 5, 0 }, 3, 0);
    words("free DestroyChannel", 3, (unsigned[]){ FREE_DEV, 5 }, 2, 0);
    words("free DestroyChannel again", 3, (unsigned[]){ FREE_DEV, 5 }, 2, 0);
    words("free DestroyDevice", 1, (unsigned[]){ FREE_DEV }, 1, 0);
    words("free DestroyDevice again", 1, (unsigned[]){ FREE_DEV }, 1, 0);

    /* frames through a channel of our own on the frame-mode device */
    words("up CreateDevice", 0, (unsigned[]){ UP_DEV, 8 }, 2, 0);
    words("up CreateChannel", 2, (unsigned[]){ UP_DEV, UP_CHN, 0 }, 3, 0);
    words("up SetChnParam", 6, (unsigned[]){ UP_DEV, UP_CHN, 0 }, 3, 0);
    port_param("up SetOutputPortParam", UP_DEV, UP_CHN, 0, 0, 0, 0, 0, 640, 360, 0, NV12);
    words("up EnableOutputPort", 0xc, (unsigned[]){ UP_DEV, UP_CHN, 0 }, 3, 0);
    {
        MI_SYS_ChnPort_t cp = { E_MI_MODULE_ID_SCL, UP_DEV, UP_CHN, 0 };
        line("up SetChnOutputPortDepth", MI_SYS_SetChnOutputPortDepth(0, &cp, 1, 3), "");
    }
    words("up StartChannel", 8, (unsigned[]){ UP_DEV, UP_CHN }, 2, 0);
    through("down 1280x720 to 640x360", NV12, 1280, 720, 0, 0, 0, 0, 640, 360, 0, NV12, 1);
    through("down again", NV12, 1280, 720, 0, 0, 0, 0, 640, 360, 0, NV12, 2);
    if (!ours) {
        line("Process refused", 0, "skipped");
        line("Process refused out", 0, "skipped");
    } else {   /* mhal refuses the next frame's Process: no frame of it; the next one as «down» */
        char s[40];
        int n = logged("scl: dev 1 chn 9 frame not programmed");

        line("Process refused", faults("fail=1,9", 0), "");
        if (!feed("Process refused in", UP_DEV, UP_CHN, NV12, 1280, 720, 1)) {
            snprintf(s, sizeof s, "dropped at enqueue x%d", logged("scl: dev 1 chn 9 frame not programmed") - n);
            line("Process refused dropped", 0, s);
            take("Process refused out", UP_DEV, UP_CHN, 0, NV12);
        }
        line("Process refused given back", system("rmmod sclfaults"), "");
        through("after the refused", NV12, 1280, 720, 0, 0, 0, 0, 640, 360, 0, NV12, 1);
    }
    through("crop 320x180 to 640x360", NV12, 1280, 720, 100, 60, 320, 180, 640, 360, 0, NV12, 3);
    through("crop odd", NV12, 1280, 720, 101, 61, 333, 177, 640, 360, 0, NV12, 4);
    through("crop past the frame", NV12, 1280, 720, 1200, 700, 320, 180, 640, 360, 0, NV12, 5);
    through("mirror", NV12, 1280, 720, 0, 0, 0, 0, 640, 360, 1, NV12, 6);
    through("flip", NV12, 1280, 720, 0, 0, 0, 0, 640, 360, 1 << 8, NV12, 7);
    through("up 640x360 to 1920x1080", NV12, 640, 360, 0, 0, 0, 0, 1920, 1080, 0, NV12, 8);
    through("same size", NV12, 1280, 720, 0, 0, 0, 0, 1280, 720, 0, NV12, 9);
    through("to YUYV", NV12, 1280, 720, 0, 0, 0, 0, 640, 360, 0, YUYV, 10);
    through("from YUYV", YUYV, 1280, 720, 0, 0, 0, 0, 640, 360, 0, NV12, 11);
    through("odd size", NV12, 1280, 720, 0, 0, 0, 0, 333, 187, 0, NV12, 12);
    words("up SetInputPortCrop", 4, (unsigned[]){ UP_DEV, UP_CHN, 64 | 32 << 16, 640 | 360 << 16 }, 4, 0);
    words("up GetInputPortCrop", 5, (unsigned[]){ UP_DEV, UP_CHN, 0, 0 }, 4, 2);
    through("input crop", NV12, 1280, 720, 0, 0, 0, 0, 640, 360, 0, NV12, 13);
    words("up GetInputPortCrop after", 5, (unsigned[]){ UP_DEV, UP_CHN, 0, 0 }, 4, 2);
    through("input crop and port crop", NV12, 1280, 720, 10, 10, 200, 100, 400, 200, 0, NV12, 14);
    words("up SetInputPortCrop off", 4, (unsigned[]){ UP_DEV, UP_CHN, 0, 0 }, 4, 0);
    words("up GetInputPortCrop off", 5, (unsigned[]){ UP_DEV, UP_CHN, 0, 0 }, 4, 2);
    through("no input crop", NV12, 1280, 720, 0, 0, 0, 0, 640, 360, 0, NV12, 15);

    /* clearbuf naming the second channel: its input zeroed, the first channel's not (on ours alone: the stock module
     * sets the switch on device 1's channel 0, microcamd's) */
    if (!ours) {
        line("clearbuf", 0, "skipped");
    } else {
        words("up2 CreateChannel", 2, (unsigned[]){ UP_DEV, UP_CHN2, 0 }, 3, 0);
        port_param("up2 SetOutputPortParam", UP_DEV, UP_CHN2, 0, 0, 0, 0, 0, 640, 360, 0, NV12);
        words("up2 EnableOutputPort", 0xc, (unsigned[]){ UP_DEV, UP_CHN2, 0 }, 3, 0);
        {
            MI_SYS_ChnPort_t cp = { E_MI_MODULE_ID_SCL, UP_DEV, UP_CHN2, 0 };
            line("up2 SetChnOutputPortDepth", MI_SYS_SetChnOutputPortDepth(0, &cp, 1, 3), "");
        }
        words("up2 StartChannel", 8, (unsigned[]){ UP_DEV, UP_CHN2 }, 2, 0);
        /* a first frame: the channel learns its input is a frame */
        through_chn("clearbuf named channel before", UP_CHN2, NV12, 1280, 720, 0, 0, 0, 0, 640, 360, 0, NV12, 1);
        command("clearbuf on", "clearbuf 10 0 1 0");
        through_chn("clearbuf named channel", UP_CHN2, NV12, 1280, 720, 0, 0, 0, 0, 640, 360, 0, NV12, 1);
        through_chn("clearbuf other channel", UP_CHN, NV12, 1280, 720, 0, 0, 0, 0, 640, 360, 0, NV12, 1);
        command("clearbuf off", "clearbuf 10 0 0 0");
        through_chn("clearbuf named channel after", UP_CHN2, NV12, 1280, 720, 0, 0, 0, 0, 640, 360, 0, NV12, 1);
        words("up2 StopChannel", 9, (unsigned[]){ UP_DEV, UP_CHN2 }, 2, 0);
        words("up2 DisableOutputPort", 0xd, (unsigned[]){ UP_DEV, UP_CHN2, 0 }, 3, 0);
        words("up2 DestroyChannel", 3, (unsigned[]){ UP_DEV, UP_CHN2 }, 2, 0);
    }
    words("up StopChannel", 9, (unsigned[]){ UP_DEV, UP_CHN }, 2, 0);
    words("up DisableOutputPort", 0xd, (unsigned[]){ UP_DEV, UP_CHN, 0 }, 3, 0);
    words("up DestroyChannel", 3, (unsigned[]){ UP_DEV, UP_CHN }, 2, 0);
    words("up DestroyDevice", 1, (unsigned[]){ UP_DEV }, 1, 0);

    /* StretchBuf on device 3 (microcamd's) */
    if (mem_get(&src, 1920 * 1080 * 4) || mem_get(&dst, 1920 * 1080 * 4)) {
        line("StretchBuf memory", -1, "");
    } else {
        stretch("StretchBuf NV12 down", NV12, 1280, 720, 1280, 0, 0, 0, 0, NV12, 640, 360, 640, &src, &dst, 1);
        stretch("StretchBuf NV12 up", NV12, 640, 360, 640, 0, 0, 0, 0, NV12, 1920, 1080, 1920, &src, &dst, 2);
        stretch("StretchBuf NV12 crop", NV12, 1280, 720, 1280, 128, 64, 640, 360, NV12, 640, 360, 640, &src, &dst, 3);
        stretch("StretchBuf NV12 odd crop", NV12, 1280, 720, 1280, 131, 67, 333, 177, NV12, 640, 360, 640, &src, &dst, 4);
        stretch("StretchBuf NV12 to ARGB", NV12, 1280, 720, 1280, 0, 0, 0, 0, ARGB, 640, 360, 2560, &src, &dst, 5);
        stretch("StretchBuf ARGB to NV12", ARGB, 640, 360, 2560, 0, 0, 0, 0, NV12, 1280, 720, 1280, &src, &dst, 6);
        stretch("StretchBuf YUYV to NV12", YUYV, 1280, 720, 2560, 0, 0, 0, 0, NV12, 640, 360, 640, &src, &dst, 7);
        stretch("StretchBuf NV12 to YUYV", NV12, 1280, 720, 1280, 0, 0, 0, 0, YUYV, 640, 360, 1280, &src, &dst, 8);
        stretch("StretchBuf wide stride", NV12, 1280, 720, 1536, 0, 0, 0, 0, NV12, 640, 360, 768, &src, &dst, 9);
        stretch("StretchBuf odd width", NV12, 1280, 720, 1280, 0, 0, 0, 0, NV12, 641, 360, 656, &src, &dst, 10);
        stretch("StretchBuf odd height", NV12, 1280, 721, 1280, 0, 0, 0, 0, NV12, 640, 360, 640, &src, &dst, 11);
        stretch("StretchBuf stride 8", NV12, 1280, 720, 1288, 0, 0, 0, 0, NV12, 640, 360, 640, &src, &dst, 12);
        stretch("StretchBuf width 4", NV12, 1284, 720, 1296, 0, 0, 0, 0, NV12, 640, 360, 640, &src, &dst, 13);
        stretch("StretchBuf format 4", 4, 640, 360, 1280, 0, 0, 0, 0, NV12, 640, 360, 640, &src, &dst, 14);
        memset(a, 0, sizeof a);
        {
            unsigned p[28] = { 0 };
            line("StretchBuf nothing", call(0xe, p, 0x70), "");
        }
        mem_put(&src);
        mem_put(&dst);
    }
    close(fd);
    return 0;
}
