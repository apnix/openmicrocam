/* The video encoder's interface, one call a line: each /dev/mi_venc ioctl with good and wrong arguments on a JPEG, an
 * H.264 and an H.265 channel of their own (devices 8 and 0, channels 9 and 5, beside microcamd's 0..2), and the frames
 * they encode from pictures handed in through mi_sys — read from the channel's ring as libmi_venc reads it, as sizes,
 * flags, reference types and a CRC of the bytes — for venccompare.py, which runs it on the stock mi_venc.ko and on
 * microcam_venc.ko and compares the lines; then codec resets forced on an H.264 channel, and a channel encoding after
 * them. Prints «<call>: rc=<code> <what came back>»; addresses and times are left out.
 * Its exit closes /dev/mi_venc, which takes every encoder channel down, microcamd's too (it builds them again).
 * Every input buffer taken is put back, also on SIGTERM / SIGINT: a process killed holding one oopses the stock kernel.
 * Calls marked UNSAFE break the stock module (InitDev with a device id past 9 writes past its device records, a call
 * without its payload reads address 0, a freed ring's handle stops the kernel in mi_sys, a poll fd outlives its object,
 * a start after a refused ring start runs the encoder on freed memory):
 * with STOCK=1 in the environment they are not made, their line says «skipped».
 * usage: [STOCK=1] venccalls */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include "mi.h"

#define W 640
#define H 480

static int fd, stock;
static unsigned last[64];	/* the last call's payload as it came back */
static MI_SYS_BUF_HANDLE held = -1;
static MI_SYS_BufInfo_t held_info;

static void on_signal(int s)
{
    if (held != -1)
        MI_SYS_ChnInputPortPutBufPa(held, &held_info, 1);
    _exit(1);
}

static long long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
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

/* the call `nr` with no argument at all, as an ioctl of a `len`-byte payload */
static int bare(int nr, unsigned len)
{
    return ioctl(fd, (3u << 30) | (len << 16) | ('i' << 8) | nr, 0);
}

/* an UNSAFE call's line on the stock module: 1 when it is not to be made */
static int skipped(const char *what)
{
    if (stock)
        line(what, 0, "skipped");
    return stock;
}

/* a call on (dev, chn) with `n` payload words, its answer words printed when it succeeded */
static int words(const char *what, int nr, unsigned dev, unsigned chn, const unsigned *in, int n, int show)
{
    unsigned p[64] = { dev, chn };
    char s[400] = "", *e = s;
    int r, i;

    if (in)
        memcpy(p + 2, in, n * 4);
    r = call(nr, p, 8 + n * 4);
    memcpy(last, p, sizeof last);
    for (i = 0; !r && i < show && e < s + sizeof s - 12; i++)
        e += sprintf(e, "%s%x", i ? " " : "", p[2 + i]);
    line(what, r, s);
    return r;
}

static unsigned crc32(const unsigned char *p, unsigned n, unsigned c)
{
    int k;

    c = ~c;
    while (n--) {
        c ^= *p++;
        for (k = 0; k < 8; k++)
            c = c >> 1 ^ (0xedb88320 & -(c & 1));
    }
    return ~c;
}

/* MI_VENC_ChnAttr_t as words */
static void jpeg_attr(unsigned *a, unsigned w, unsigned h, unsigned buf)
{
    memset(a, 0, 19 * 4);
    a[0] = 4, a[1] = w, a[2] = h, a[3] = buf, a[4] = 1, a[5] = w, a[6] = h;
    a[10] = 7, a[11] = 30, a[12] = 1, a[13] = 80;
}

static void h26x_attr(unsigned *a, unsigned codec, unsigned w, unsigned h)
{
    memset(a, 0, 19 * 4);
    a[0] = codec, a[1] = w, a[2] = h, a[4] = codec == 2, a[5] = 1, a[6] = w, a[7] = h;
    a[10] = codec == 2 ? 1 : 8, a[11] = 30, a[13] = 30, a[14] = 1, a[15] = 2000000;
}

static int create(const char *what, unsigned dev, unsigned chn, unsigned *a)
{
    return words(what, 2, dev, chn, a, 19, 0);
}

/* one NV12 picture into the channel's input port: a gradient moved by `k` */
static int feed(const char *what, unsigned dev, unsigned chn, int k)
{
    MI_SYS_ChnPort_t port = { E_MI_MODULE_ID_VENC, dev, chn, 0 };
    MI_SYS_BufConf_t conf;
    MI_SYS_BUF_HANDLE h;
    void *va = 0;
    int r, x, y;

    memset(&conf, 0, sizeof conf);
    conf.eBufType = E_MI_SYS_BUFDATA_FRAME;
    conf.stFrameCfg.u16Width = W;
    conf.stFrameCfg.u16Height = H;
    conf.stFrameCfg.eFormat = E_MI_SYS_PIXEL_FRAME_YUV_SEMIPLANAR_420;
    memset(&held_info, 0, sizeof held_info);
    r = MI_SYS_ChnInputPortGetBufPa(&port, &conf, &held_info, &h, 1000);
    if (r) {
        line(what, r, "no input buffer");
        return r;
    }
    held = h;
    {
        MI_SYS_FrameData_t *f = &held_info.stFrameData;
        unsigned size = f->u32BufSize, st = f->u32Stride[0];

        if (!MI_SYS_Mmap(f->phyAddr[0], size, &va, 0)) {
            unsigned char *py = va, *pc = py + (f->phyAddr[1] - f->phyAddr[0]);

            for (y = 0; y < H; y++)
                for (x = 0; x < W; x++)
                    py[y * st + x] = (x + y + 7 * k) & 0xff;
            for (y = 0; y < H / 2; y++)
                for (x = 0; x < W; x++)
                    pc[y * st + x] = x & 1 ? 128 + (y & 31) : 128 - (x & 63);
            MI_SYS_FlushInvCache(va, size);
            MI_SYS_Munmap(va, size);
        }
    }
    held_info.u64Pts = 1000 + k;
    r = MI_SYS_ChnInputPortPutBufPa(h, &held_info, 0);
    held = -1;
    line(what, r, "");
    return r;
}

/* the next encoded frame, read from the ring as libmi_venc reads it */
static void read_frame(const char *what, unsigned dev, unsigned chn)
{
    unsigned q[12], hp[3] = { dev, chn, 0 }, info[6] = { 0 }, packs = 0, bytes = 0, crc = 0, flags = 0, last = 0;
    unsigned long long pa;
    long long end = now_ms() + 3000;
    unsigned char *va = 0;
    char s[200];
    int r, i;

    do {
        memset(q, 0, sizeof q);
        q[0] = dev, q[1] = chn;
        r = call(8, q, 0x30);
        if (r || q[6])
            break;
        usleep(5000);
    } while (now_ms() < end);
    if (r || !q[6]) {
        line(what, r, "no frame");
        return;
    }
    r = call(0x42, hp, 12);
    if (r) {
        line(what, r, "no ring");
        return;
    }
    info[0] = hp[2];
    r = call(0x43, info, 0x18);
    pa = info[2] | (unsigned long long)info[3] << 32;
    if (r || MI_SYS_Mmap(pa, info[4], (void **)&va, 1)) {
        line(what, r, "ring not mapped");
        return;
    }
    for (i = 0; i < 64; i++) {
        unsigned rec[20] = { hp[2] }, rel[3] = { hp[2], dev, chn };
        unsigned long long rpa;

        rec[0xd] = 100, rec[0xe] = dev, rec[0xf] = chn;
        r = call(0x45, rec, 0x50);
        if (r)
            break;
        rpa = rec[10] | (unsigned long long)rec[11] << 32;
        MI_SYS_FlushInvCache(va + (rpa - pa), rec[0xc]);
        crc = crc32(va + (rpa - pa), rec[0xc], crc);
        bytes += rec[0xc];
        flags = rec[2];
        last = rec[0x10] & 0xff;
        packs++;
        if (!i) {
            unsigned g[21] = { dev, chn };
            g[20] = 40;
            snprintf(s, sizeof s, "%s GetStream", what);
            line(s, call(0xb, g, 0x54), "");
        }
        call(0x48, rel, 12);
        if (flags & 1)
            break;
    }
    snprintf(s, sizeof s, "packs=%u bytes=%u end=%u codec=%u ref=%u qp=%u crc=%08x", packs, bytes, flags & 1,
             flags >> 1 & 7, flags >> 4 & 7, last, crc);
    line(what, r, s);
    MI_SYS_Munmap(va, info[4]);
    {
        unsigned g[20] = { dev, chn };
        char t[200];

        snprintf(t, sizeof t, "%s ReleaseStream", what);
        line(t, call(0xc, g, 0x50), "");
    }
}

static void query(const char *what, unsigned dev, unsigned chn)
{
    /* the stat's frames, bytes and packs; its rates are measured and left out */
    unsigned q[12] = { dev, chn };
    char s[120];
    int r = call(8, q, 0x30);

    snprintf(s, sizeof s, "left_pics=%u frames=%u packs=%u", q[2], q[4], q[6]);
    line(what, r, r ? "" : s);
}

/* the calls every channel takes; `codec` 2 H.264, 3 H.265, 4 JPEG */
static void params(const char *tag, unsigned dev, unsigned chn, unsigned codec)
{
    static const struct { const char *name; int set, get, n; } p[] = {
        { "H264SliceSplit", 0x1a, 0x1b, 2 }, { "H264InterPred", 0x1c, 0x1d, 4 }, { "H264IntraPred", 0x1e, 0x1f, 4 },
        { "H264Trans", 0x20, 0x21, 3 }, { "H264Entropy", 0x22, 0x23, 2 }, { "H264Dblk", 0x24, 0x25, 3 },
        { "H264Vui", 0x26, 0x27, 7 }, { "H265SliceSplit", 0x28, 0x29, 2 }, { "H265InterPred", 0x2a, 0x2b, 8 },
        { "H265IntraPred", 0x2c, 0x2d, 4 }, { "H265Trans", 0x2e, 0x2f, 3 }, { "H265Dblk", 0x30, 0x31, 3 },
        { "H265Vui", 0x32, 0x33, 7 }, { "RcParam", 0x36, 0x37, 14 }, { "RefParam", 0x38, 0x39, 3 },
        { "FrameLost", 0x3c, 0x3d, 4 }, { "SuperFrame", 0x3e, 0x3f, 4 }, { "RcPriority", 0x40, 0x41, 1 },
        { "IntraRefresh", 0x51, 0x52, 3 }, { "Crop", 0x3b, 0x3a, 5 },
    };
    char what[96];
    unsigned in[16];
    int i;

    for (i = 0; i < (int)(sizeof p / sizeof *p); i++) {
        snprintf(what, sizeof what, "%s Get%s", tag, p[i].name);
        if (words(what, p[i].get, dev, chn, NULL, p[i].n, p[i].n))
            continue;
        /* what was read, sent back: a Set that fails at the next frame would stop the channel's frames */
        memcpy(in, last + 2, p[i].n * 4);
        snprintf(what, sizeof what, "%s Set%s as read", tag, p[i].name);
        words(what, p[i].set, dev, chn, in, p[i].n, 0);
    }
    /* values of the callers' kind */
    snprintf(what, sizeof what, "%s SetH264SliceSplit 1 15", tag);
    words(what, 0x1a, dev, chn, (unsigned[]){ 1, 15 }, 2, 0);
    snprintf(what, sizeof what, "%s GetH264SliceSplit after", tag);
    words(what, 0x1b, dev, chn, NULL, 2, 2);
    snprintf(what, sizeof what, "%s SetH265SliceSplit 1 15", tag);
    words(what, 0x28, dev, chn, (unsigned[]){ 1, 15 }, 2, 0);
    snprintf(what, sizeof what, "%s SetH264Trans offset 13", tag);
    words(what, 0x20, dev, chn, (unsigned[]){ 0, 0, 13 }, 3, 0);
    snprintf(what, sizeof what, "%s SetH264Dblk 1 2 3", tag);
    words(what, 0x24, dev, chn, (unsigned[]){ 1, 2, 3 }, 3, 0);
    snprintf(what, sizeof what, "%s GetH264Dblk after", tag);
    words(what, 0x25, dev, chn, NULL, 3, 3);
    snprintf(what, sizeof what, "%s SetRcPriority 3", tag);
    words(what, 0x40, dev, chn, (unsigned[]){ 3 }, 1, 0);
    snprintf(what, sizeof what, "%s SetRcPriority 2", tag);
    words(what, 0x40, dev, chn, (unsigned[]){ 2 }, 1, 0);
    snprintf(what, sizeof what, "%s GetRcPriority after", tag);
    words(what, 0x41, dev, chn, NULL, 1, 1);
    snprintf(what, sizeof what, "%s SetSuperFrame mode 3", tag);
    words(what, 0x3e, dev, chn, (unsigned[]){ 3, 1, 1, 1 }, 4, 0);
    snprintf(what, sizeof what, "%s SetSuperFrame re-encode", tag);
    words(what, 0x3e, dev, chn, (unsigned[]){ 2, 2000000, 1000000, 0 }, 4, 0);
    snprintf(what, sizeof what, "%s GetSuperFrame after", tag);
    words(what, 0x3f, dev, chn, NULL, 4, 4);
    snprintf(what, sizeof what, "%s SetSuperFrame off", tag);
    words(what, 0x3e, dev, chn, (unsigned[]){ 0, 0, 0, 0 }, 4, 0);
    snprintf(what, sizeof what, "%s SetFrameLost pskip", tag);
    words(what, 0x3c, dev, chn, (unsigned[]){ 1, 1000000, 1, 3 }, 4, 0);
    snprintf(what, sizeof what, "%s SetFrameLost normal", tag);
    words(what, 0x3c, dev, chn, (unsigned[]){ 1, 1000000, 0, 3 }, 4, 0);
    snprintf(what, sizeof what, "%s GetFrameLost after", tag);
    words(what, 0x3d, dev, chn, NULL, 4, 4);
    snprintf(what, sizeof what, "%s SetFrameLost off", tag);
    words(what, 0x3c, dev, chn, (unsigned[]){ 0, 0, 0, 0 }, 4, 0);
    snprintf(what, sizeof what, "%s SetRefParam", tag);
    words(what, 0x38, dev, chn, (unsigned[]){ 1, 0, 0 }, 3, 0);
    snprintf(what, sizeof what, "%s GetRefParam after", tag);
    words(what, 0x39, dev, chn, NULL, 3, 3);
    snprintf(what, sizeof what, "%s SetCrop misaligned", tag);
    words(what, 0x3b, dev, chn, (unsigned[]){ 1, 3, 0, 64, 64 }, 5, 0);
    snprintf(what, sizeof what, "%s SetCrop off", tag);
    words(what, 0x3b, dev, chn, (unsigned[]){ 0, 0, 0, 0, 0 }, 5, 0);
    snprintf(what, sizeof what, "%s SetRoiCfg 16", tag);
    words(what, 0x16, dev, chn, (unsigned[]){ 16, 1, 0, 0, 0, 64, 64 }, 7, 0);
    snprintf(what, sizeof what, "%s SetRoiCfg out of picture", tag);
    words(what, 0x16, dev, chn, (unsigned[]){ 0, 1, -4, 0, 0, W + 16, 64 }, 7, 0);
    snprintf(what, sizeof what, "%s SetRoiCfg abs qp", tag);
    words(what, 0x16, dev, chn, (unsigned[]){ 0, 0x101, 30, 0, 0, 64, 64 }, 7, 0);
    snprintf(what, sizeof what, "%s SetRoiCfg qp 40", tag);
    words(what, 0x16, dev, chn, (unsigned[]){ 0, 1, 40, 0, 0, 64, 64 }, 7, 0);
    snprintf(what, sizeof what, "%s SetRoiCfg aligned", tag);
    words(what, 0x16, dev, chn, (unsigned[]){ 0, 1, -4, 0, 0, 64, 64 }, 7, 0);
    snprintf(what, sizeof what, "%s SetRoiCfg none aligned", tag);
    words(what, 0x16, dev, chn, (unsigned[]){ 0, 1, -4, 1, 1, 63, 63 }, 7, 0);
    snprintf(what, sizeof what, "%s SetRoiCfg one aligned", tag);
    words(what, 0x16, dev, chn, (unsigned[]){ 0, 1, -4, 0, 1, 63, 63 }, 7, 0);
    snprintf(what, sizeof what, "%s SetRoiCfg off one aligned", tag);
    words(what, 0x16, dev, chn, (unsigned[]){ 0, 0, -4, 0, 1, 63, 63 }, 7, 0);
    snprintf(what, sizeof what, "%s GetRoiCfg 0", tag);
    words(what, 0x17, dev, chn, (unsigned[8]){ 0 }, 8, 8);
    snprintf(what, sizeof what, "%s GetRoiBgFrameRate", tag);
    words(what, 0x19, dev, chn, NULL, 2, 2);
    snprintf(what, sizeof what, "%s SetRoiBgFrameRate unstarted", tag);
    words(what, 0x18, dev, chn, (unsigned[]){ 30, 15 }, 2, 0);
    snprintf(what, sizeof what, "%s SetMaxStreamCnt 4", tag);
    words(what, 0xe, dev, chn, (unsigned[]){ 4 }, 1, 0);
    snprintf(what, sizeof what, "%s GetMaxStreamCnt", tag);
    words(what, 0xf, dev, chn, NULL, 1, 1);
    snprintf(what, sizeof what, "%s EnableIdr", tag);
    words(what, 0x11, dev, chn, (unsigned[]){ 1 }, 1, 0);
    snprintf(what, sizeof what, "%s SetH264IdrPicId", tag);
    words(what, 0x12, dev, chn, (unsigned[]){ 0, 0 }, 2, 0);
    snprintf(what, sizeof what, "%s GetH264IdrPicId", tag);
    words(what, 0x13, dev, chn, NULL, 2, 0);
    snprintf(what, sizeof what, "%s RequestIdr unstarted", tag);
    words(what, 0x10, dev, chn, (unsigned[]){ 0 }, 1, 0);
    snprintf(what, sizeof what, "%s SetInputSourceConfig 4", tag);
    words(what, 0x49, dev, chn, (unsigned[]){ 4 }, 1, 0);
    snprintf(what, sizeof what, "%s SetInputSourceConfig ring", tag);
    words(what, 0x49, dev, chn, (unsigned[]){ 1 }, 1, 0);
    snprintf(what, sizeof what, "%s SetInputSourceConfig frame", tag);
    words(what, 0x49, dev, chn, (unsigned[]){ 0 }, 1, 0);
    snprintf(what, sizeof what, "%s GetLastHistoStaticInfo", tag);
    words(what, 0x4e, dev, chn, NULL, 12, 12);
    snprintf(what, sizeof what, "%s SetAdvCustRcAttr", tag);
    words(what, 0x4d, dev, chn, (unsigned[]){ 0 }, 1, 0);
    snprintf(what, sizeof what, "%s SetSmartDetInfo", tag);
    words(what, 0x50, dev, chn, (unsigned[10]){ 0 }, 10, 0);
    {
        unsigned char data[8] = "microcam";
        unsigned u[2] = { (unsigned)(unsigned long)data, 8 };

        snprintf(what, sizeof what, "%s InsertUserData", tag);
        words(what, 0xd, dev, chn, u, 2, 0);
        u[1] = 0x401;
        snprintf(what, sizeof what, "%s InsertUserData too long", tag);
        words(what, 0xd, dev, chn, u, 2, 0);
    }
    snprintf(what, sizeof what, "%s GetJpegParam", tag);
    words(what, 0x35, dev, chn, NULL, 0x22, 1);
    snprintf(what, sizeof what, "%s GetChnAttr", tag);
    words(what, 0xa, dev, chn, NULL, 19, 19);
    snprintf(what, sizeof what, "%s Query unstarted", tag);
    query(what, dev, chn);
    snprintf(what, sizeof what, "%s GetRingPoolHandle unstarted", tag);
    words(what, 0x42, dev, chn, NULL, 1, 0);
    snprintf(what, sizeof what, "%s ReleaseStream unheld", tag);
    words(what, 0xc, dev, chn, NULL, 18, 0);
}

/* GetPollData twice; on ours two poll fds bound to the id, the first released through mi_sys (UNSAFE on the stock
 * module: its one reference goes with the first fd and the second points at a freed object) */
static int poll_fd = -1;

static void get_poll(const char *tag, unsigned dev, unsigned chn)
{
    unsigned p1[3] = { dev, chn, 0 }, p2[3] = { dev, chn, 0 };
    char what[96];
    int r1 = call(0x14, p1, 12), r2 = call(0x14, p2, 12), first;

    snprintf(what, sizeof what, "%s GetPollData", tag);
    line(what, r1, p1[2] ? "id" : "zero");
    snprintf(what, sizeof what, "%s GetPollData again", tag);
    line(what, r2, !p2[2] ? "zero" : p2[2] == p1[2] ? "same id" : "other id");
    snprintf(what, sizeof what, "%s poll fd after another's release", tag);
    if (skipped(what) || r1 || r2 || p2[2] != p1[2])
        return;
    first = open("/dev/mi_poll", O_RDWR);
    poll_fd = open("/dev/mi_poll", O_RDWR);
    if (first < 0 || poll_fd < 0 || ioctl(first, 0, p1[2]) < 0 || ioctl(poll_fd, 0, p2[2]) < 0) {
        line(what, -1, "no poll fd");
        poll_fd = -1;
        return;
    }
    MI_SYS_CloseFd(first);
}

/* the poll fd left by get_poll, once a frame went in: readable when the frame is encoded */
static void poll_frame(const char *tag)
{
    struct pollfd q = { poll_fd, POLLIN };
    char what[96];
    int n;

    if (poll_fd < 0)
        return;
    n = poll(&q, 1, 2000);
    snprintf(what, sizeof what, "%s poll fd after another's release", tag);
    line(what, n < 0 ? -1 : 0, n == 1 && (q.revents & POLLIN) ? "readable" : "not readable");
    MI_SYS_CloseFd(poll_fd);
    poll_fd = -1;
}

/* a GetHeadRecord waits its 1 s on the channel's empty ring in a child; meanwhile a call on another channel, then one on
 * this channel: whether each ended at once or only with the wait */
static void wait_beside(const char *tag, unsigned dev, unsigned chn, unsigned ring)
{
    int pp[2], st, r1, r2;
    long long t0 = now_ms(), e1, e2, waited = -1, d[2] = { -2, -1 };
    unsigned a1[21] = { 8, 9 }, q[12] = { dev, chn };
    char what[96], s[64];
    pid_t pid;

    snprintf(what, sizeof what, "%s GetHeadRecord that waits", tag);
    if (pipe(pp) || (pid = fork()) < 0) {
        line(what, -2, "no child");
        return;
    }
    if (!pid) {
        unsigned rec[20] = { ring };
        int r;

        rec[0xd] = 1000, rec[0xe] = dev, rec[0xf] = chn;
        r = call(0x45, rec, 0x50);
        d[0] = r, d[1] = now_ms() - t0;
        _exit(write(pp[1], d, sizeof d) != sizeof d);
    }
    usleep(200000);
    r1 = call(0xa, a1, 0x54);
    e1 = now_ms() - t0;
    r2 = call(8, q, 0x30);
    e2 = now_ms() - t0;
    waitpid(pid, &st, 0);
    if (read(pp[0], d, sizeof d) == sizeof d)
        waited = d[1];
    close(pp[0]);
    close(pp[1]);
    snprintf(s, sizeof s, "waited=%s", waited >= 900 && waited < 1600 ? "its 1 s" : "not 1 s");
    line(what, (int)d[0], s);
    snprintf(what, sizeof what, "%s GetChnAttr other channel during it", tag);
    line(what, r1, e1 < 700 ? "at once" : "after it");
    snprintf(what, sizeof what, "%s Query same channel during it", tag);
    line(what, r2, e2 < 700 ? "at once" : "after it");
}

static void stop(const char *what, unsigned dev, unsigned chn)
{
    int r, n = 0;

    while ((r = words("", 7, dev, chn, NULL, 0, 0)) == (int)0xa0022012 && n++ < 100)
        usleep(10000);
    line(what, r, "");
}

/* `codec` 2 adds the poll fds, the wait on the ring and the freed ring's handle; 3 a region of interest refused while
 * the channel runs, and its start after it */
static void encode(const char *tag, unsigned dev, unsigned chn, int frames, unsigned codec)
{
    unsigned ring = 0;
    char what[96];
    int k;

    snprintf(what, sizeof what, "%s StartRecvPic", tag);
    words(what, 5, dev, chn, NULL, 0, 0);
    snprintf(what, sizeof what, "%s StartRecvPic again", tag);
    words(what, 6, dev, chn, (unsigned[]){ 0 }, 1, 0);
    snprintf(what, sizeof what, "%s SetInputSourceConfig started", tag);
    words(what, 0x49, dev, chn, (unsigned[]){ 0 }, 1, 0);
    snprintf(what, sizeof what, "%s GetRingPoolHandle", tag);
    {
        unsigned p[3] = { dev, chn };
        int r = call(0x42, p, 12);
        line(what, r, r ? "" : p[2] ? "handle" : "zero");
        ring = r ? 0 : p[2];
    }
    if (codec == 2)
        get_poll(tag, dev, chn);
    for (k = 0; k < frames; k++) {
        snprintf(what, sizeof what, "%s frame %d in", tag, k);
        if (feed(what, dev, chn, k))
            break;
        if (!k)
            poll_frame(tag);
        snprintf(what, sizeof what, "%s frame %d", tag, k);
        read_frame(what, dev, chn);
        if (k == 1 && dev == 0) {
            snprintf(what, sizeof what, "%s RequestIdr", tag);
            words(what, 0x10, dev, chn, (unsigned[]){ 0 }, 1, 0);
        }
    }
    snprintf(what, sizeof what, "%s Query", tag);
    query(what, dev, chn);
    snprintf(what, sizeof what, "%s ReleaseStream unheld", tag);
    words(what, 0xc, dev, chn, NULL, 18, 0);
    if (codec == 2 && ring)
        wait_beside(tag, dev, chn, ring);
    if (codec == 3) {
        snprintf(what, sizeof what, "%s SetRoiCfg one aligned started", tag);
        words(what, 0x16, dev, chn, (unsigned[]){ 0, 1, -4, 0, 1, 63, 63 }, 7, 0);
        snprintf(what, sizeof what, "%s StopRecvPic before a new start", tag);
        stop(what, dev, chn);
        snprintf(what, sizeof what, "%s StartRecvPic after the refused region", tag);
        words(what, 5, dev, chn, NULL, 0, 0);
    }
    snprintf(what, sizeof what, "%s StopRecvPic", tag);
    stop(what, dev, chn);
    snprintf(what, sizeof what, "%s DestroyChn", tag);
    words(what, 3, dev, chn, NULL, 0, 0);
    snprintf(what, sizeof what, "%s DestroyChn again", tag);
    words(what, 3, dev, chn, NULL, 0, 0);
    if (codec == 2 && ring) {
        unsigned info[6] = { ring }, rec[20] = { ring }, rel[3] = { ring, dev, chn };

        rec[0xe] = dev, rec[0xf] = chn;
        snprintf(what, sizeof what, "%s RingPool_GetRingPoolInfo freed ring", tag);
        if (!skipped(what))
            line(what, call(0x43, info, 0x18), "");
        snprintf(what, sizeof what, "%s RingPool_GetHeadRecord freed ring", tag);
        if (!skipped(what))
            line(what, call(0x45, rec, 0x50), "");
        snprintf(what, sizeof what, "%s RingPool_ReleaseHeadRecord freed ring", tag);
        if (!skipped(what))
            line(what, call(0x48, rel, 12), "");
    }
}

/* a channel bound from SCL in a ring as tall as its picture (one ring a picture), its input-source mode then changed so
 * that the ring no longer fits or none is set: its start, and its start once the mode is right again. Channel 9: a device takes one channel on a ring, and only a started channel's stop gives the ring
 * back, so channel 9's ring set in `params` holds it. SCL port 2 is not running: the bind is all the start looks at. On
 * the stock module a refused first start frees the channel's memory and leaves it marked set up, so the start after it
 * is UNSAFE. */
static void ring_start(void)
{
    MI_SYS_ChnPort_t scl = { E_MI_MODULE_ID_SCL, 0, 0, 2 }, in = { E_MI_MODULE_ID_VENC, 0, 9, 0 };
    unsigned a[19];
    int r;

    h26x_attr(a, 2, W, H);
    create("H264 ring CreateChn", 0, 9, a);
    words("H264 ring SetInputSourceConfig ring", 0x49, 0, 9, (unsigned[]){ 1 }, 1, 0);
    r = MI_SYS_BindChnPort2(0, &scl, &in, 30, 30, E_MI_SYS_BIND_TYPE_HW_RING, H);
    line("H264 ring bind from SCL", r, "");
    if (!r) {
        words("H264 ring SetInputSourceConfig half ring", 0x49, 0, 9, (unsigned[]){ 2 }, 1, 0);
        words("H264 ring StartRecvPic ring not fitting", 5, 0, 9, NULL, 0, 0);
        words("H264 ring SetInputSourceConfig frame", 0x49, 0, 9, (unsigned[]){ 0 }, 1, 0);
        words("H264 ring StartRecvPic no input mode", 5, 0, 9, NULL, 0, 0);
        words("H264 ring SetInputSourceConfig 3", 0x49, 0, 9, (unsigned[]){ 3 }, 1, 0);
        if (!skipped("H264 ring StartRecvPic mode 3"))
            words("H264 ring StartRecvPic mode 3", 5, 0, 9, NULL, 0, 0);
        words("H264 ring SetInputSourceConfig ring again", 0x49, 0, 9, (unsigned[]){ 1 }, 1, 0);
        if (!skipped("H264 ring StartRecvPic mode right")) {
            words("H264 ring StartRecvPic mode right", 5, 0, 9, NULL, 0, 0);
            words("H264 ring StopRecvPic", 7, 0, 9, NULL, 0, 0);
        }
        line("H264 ring unbind", MI_SYS_UnBindChnPort(0, &scl, &in), "");
    }
    words("H264 ring DestroyChn", 3, 0, 9, NULL, 0, 0);
}

/* a line to the device's proc file; 0, or the errno */
static int proc_cmd(const char *cmd)
{
    FILE *f = fopen("/proc/mi_modules/mi_venc/mi_venc0", "w");
    int r;

    if (!f)
        return errno;
    r = fputs(cmd, f) < 0 ? errno : 0;
    if (fclose(f) && !r)
        r = errno;
    return r;
}

/* codec resets (mi_venc.md §10): the proc's force_reset takes each frame of an H.264 channel as hung, so the codec is
 * reset under it. Which of those frames come out depends on when the check sees them, so they are not read; a channel
 * made after the resets encodes, read in full */
static void resets(void)
{
    unsigned a[19];
    char what[64];
    int k;

    h26x_attr(a, 2, W, H);
    create("H264 reset CreateChn", 0, 5, a);
    words("H264 reset StartRecvPic", 5, 0, 5, NULL, 0, 0);
    line("H264 reset force_reset on", proc_cmd("force_reset 5 1 1"), "");
    for (k = 0; k < 4; k++) {
        snprintf(what, sizeof what, "H264 reset frame %d in", k);
        feed(what, 0, 5, k);
        usleep(300000);
    }
    line("H264 reset force_reset off", proc_cmd("force_reset 5 0"), "");
    stop("H264 reset StopRecvPic", 0, 5);
    words("H264 reset DestroyChn", 3, 0, 5, NULL, 0, 0);
    create("H264 after reset CreateChn", 0, 5, a);
    words("H264 after reset StartRecvPic", 5, 0, 5, NULL, 0, 0);
    for (k = 0; k < 2; k++) {
        snprintf(what, sizeof what, "H264 after reset frame %d in", k);
        if (feed(what, 0, 5, k))
            break;
        snprintf(what, sizeof what, "H264 after reset frame %d", k);
        read_frame(what, 0, 5);
    }
    stop("H264 after reset StopRecvPic", 0, 5);
    words("H264 after reset DestroyChn", 3, 0, 5, NULL, 0, 0);
}

int main(int argc, char **argv)
{
    unsigned a[19];

    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGHUP, on_signal);
    MI_SYS_Init(0);
    fd = open("/dev/mi_venc", O_RDWR);
    if (fd < 0) {
        perror("/dev/mi_venc");
        return 1;
    }
    /* the device */
    stock = getenv("STOCK") && atoi(getenv("STOCK"));
    if (!skipped("InitDev dev 10"))
        line("InitDev dev 10", call(0x53, (unsigned[]){ 10, 1920, 1080 }, 12), "");
    line("InitDev dev 1", call(0x53, (unsigned[]){ 1, 1920, 1080 }, 12), "");
    line("DeInitDev dev 3", call(0x54, (unsigned[]){ 3 }, 4), "");
    line("SetModParam", call(0, (unsigned[]){ 0, 0, 0 }, 12), "");
    line("GetModParam", call(1, (unsigned[]){ 0, 0, 0 }, 12), "");
    line("RingPool_GetFreeSpace", call(0x44, (unsigned[]){ 0, 0, 0 }, 12), "");
    line("RingPool_AppendTailRecord", call(0x46, (unsigned[]){ 0, 0, 0 }, 12), "");
    /* without the payload */
    line("SetModParam no payload", bare(0, 12), "");
    line("GetModParam no payload", bare(1, 12), "");
    line("RingPool_GetFreeSpace no payload", bare(0x44, 12), "");
    line("RingPool_AppendTailRecord no payload", bare(0x46, 12), "");
    line("RingPool_UnFinishTailRecord no payload", bare(0x47, 12), "");
    if (!skipped("CreateChn no payload"))
        line("CreateChn no payload", bare(2, 0x54), "");
    /* creation's checks, on channel 9, destroyed after each that made one */
    jpeg_attr(a, W, H, 0);
    a[0] = 1;
    create("CreateChn type 1", 8, 9, a);
    jpeg_attr(a, W, H, 0);
    create("CreateChn dev 10", 10, 9, a);
    create("CreateChn chn 33", 8, 33, a);
    a[10] = 1;
    create("CreateChn JPEG with H264CBR", 8, 9, a);
    jpeg_attr(a, 100, H, 0);
    create("CreateChn width 100", 8, 9, a);
    jpeg_attr(a, W, H, 0);
    a[2] = 400;
    if (!create("CreateChn max height below", 8, 9, a))
        words("DestroyChn max height below", 3, 8, 9, NULL, 0, 0);
    h26x_attr(a, 2, 600, H);
    if (!create("CreateChn H264 width 600", 0, 9, a))
        words("DestroyChn H264 width 600", 3, 0, 9, NULL, 0, 0);
    words("Query not created", 8, 8, 9, NULL, 10, 0);
    words("StartRecvPic not created", 5, 8, 9, NULL, 0, 0);
    words("GetChnAttr chn 33", 0xa, 8, 33, NULL, 19, 0);
    words("GetChnAttr dev 10", 0xa, 10, 9, NULL, 19, 0);
    /* every parameter call on a channel 9 of each codec, the channel destroyed after */
    jpeg_attr(a, W, H, 0);
    create("JPEG CreateChn", 8, 9, a);
    create("JPEG CreateChn again", 8, 9, a);
    words("JPEG GetChnAttr", 0xa, 8, 9, NULL, 19, 19);
    jpeg_attr(a, W, H, 0x10000);
    words("JPEG SetChnAttr ring size", 9, 8, 9, a, 19, 0);
    jpeg_attr(a, W, H - 32, 0);
    words("JPEG SetChnAttr height", 9, 8, 9, a, 19, 0);
    jpeg_attr(a, W, H, 0);
    a[13] = 60;
    words("JPEG SetChnAttr quality", 9, 8, 9, a, 19, 0);
    words("JPEG GetChnAttr after", 0xa, 8, 9, NULL, 19, 19);
    params("JPEG", 8, 9, 4);
    words("JPEG DestroyChn", 3, 8, 9, NULL, 0, 0);
    h26x_attr(a, 2, W, H);
    create("H264 CreateChn", 0, 9, a);
    params("H264", 0, 9, 2);
    /* a size change drops the regions of interest; the dropped entry still answers the index asked */
    words("H264 SetRoiCfg 3", 0x16, 0, 9, (unsigned[]){ 3, 1, -4, 0, 0, 64, 64 }, 7, 0);
    h26x_attr(a, 2, W, H);
    a[7] = H - 32;
    words("H264 SetChnAttr picture height", 9, 0, 9, a, 19, 0);
    words("H264 GetRoiCfg 3 after the drop", 0x17, 0, 9, (unsigned[8]){ 3 }, 8, 8);
    words("H264 SetJpegParam", 0x34, 0, 9, (unsigned[0x22]){ 80 }, 0x22, 0);
    words("H264 DestroyChn", 3, 0, 9, NULL, 0, 0);
    h26x_attr(a, 3, W, H);
    create("H265 CreateChn", 0, 9, a);
    params("H265", 0, 9, 3);
    words("H265 DestroyChn", 3, 0, 9, NULL, 0, 0);
    /* encoding, on channel 5 with the settings the vendor's application makes */
    jpeg_attr(a, W, H, 0);
    create("JPEG enc CreateChn", 8, 5, a);
    {
        unsigned j[0x22] = { 80 };
        int i;

        for (i = 0; i < 128; i++)
            ((unsigned char *)(j + 1))[i] = 1 + i % 50;
        words("JPEG enc SetJpegParam", 0x34, 8, 5, j, 0x22, 0);
    }
    words("JPEG enc SetMaxStreamCnt", 0xe, 8, 5, (unsigned[]){ 3 }, 1, 0);
    encode("JPEG enc", 8, 5, 3, 4);
    h26x_attr(a, 2, W, H);
    create("H264 enc CreateChn", 0, 5, a);
    words("H264 enc SetH264SliceSplit", 0x1a, 0, 5, (unsigned[]){ 1, 15 }, 2, 0);
    words("H264 enc SetMaxStreamCnt", 0xe, 0, 5, (unsigned[]){ 3 }, 1, 0);
    encode("H264 enc", 0, 5, 4, 2);
    h26x_attr(a, 3, W, H);
    create("H265 enc CreateChn", 0, 5, a);
    words("H265 enc SetH265SliceSplit", 0x28, 0, 5, (unsigned[]){ 1, 15 }, 2, 0);
    encode("H265 enc", 0, 5, 3, 3);
    ring_start();
    resets();
    close(fd);
    MI_SYS_Exit(0);
    return 0;
}
