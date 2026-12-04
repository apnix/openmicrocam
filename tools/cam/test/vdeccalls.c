/* The H.264 / H.265 decoder's interface, one call a line: each /dev/mi_vdec ioctl with good and wrong arguments, the
 * pictures it decodes from three streams — read from output port 0 (and 1) through mi_sys's user depth, as size, crop,
 * PTS and a hash of the visible pixels — at full size, scaled, cropped, tiled, in mhal-buffer mode, across a sequence
 * change and a broken stream, with pause, refresh, step, flush and reset, and the device file's commands and read view —
 * for vdeccompare.py, which runs it on the stock mi_vdec.ko and on microcam_vdec.ko and compares the lines. Prints
 * «<call>: rc=<code> <what came back>»; addresses and times are left out, they differ by nature.
 * Its exit closes /dev/mi_vdec, which takes the device down and with it the Wave5 core the H.26x encoder shares: reboot
 * after.
 * Calls marked UNSAFE break the stock module (FlushChn with a picture left in the port's queue never returns): with
 * STOCK=1 in the environment they are not made, their line says «skipped».
 * usage: [STOCK=1] vdeccalls <a.h264: 320x240, IDR every 6> <b.h264: 640x360> <c.h265: 320x240>   (Annex B, an AUD before each picture) */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include "mi.h"

#define DEV "/dev/mi_vdec"
#define PROC "/proc/mi_modules/mi_vdec/mi_vdec0"
#define MOD_VDEC 8

static int fd, stock;

#define UNSAFE(what) (stock ? (line(what, 0, "skipped"), 0) : 1)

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

struct attr { unsigned codec, ring, prio, w, h, mode, dpb, refs; unsigned char policy, thr, own, rsv; };

static struct attr std_attr(unsigned codec)
{
    struct attr a = { codec, 0x100000, 0, 1920, 1080, 1, 0, 2, 0, 0, 0, 0 };
    return a;
}

static int create(unsigned c, struct attr a) { unsigned p[10] = { c }; memcpy(p + 1, &a, sizeof a); return call(2, p, 0x28); }
static int one(int nr, unsigned c) { return call(nr, &c, 4); }

static void attr_line(const char *what, unsigned c)
{
    unsigned p[10] = { c };
    char s[160];
    int r = call(4, p, 0x28);
    unsigned char *b = (unsigned char *)(p + 9);
    snprintf(s, sizeof s, "codec=%u ring=%u prio=%u pic=%ux%u mode=%u dpb=%u refs=%u policy=%u thr=%u own=%u", p[1], p[2],
             p[3], p[4], p[5], p[6], p[7], p[8], b[0], b[1], b[2]);
    line(what, r, r ? "" : s);
}

static void stat_line(const char *what, unsigned c)
{
    unsigned p[9] = { c };
    char s[160];
    int r = call(7, p, 0x24);
    snprintf(s, sizeof s, "codec=%u left=%u records=%u queued=%u received=%u decoded=%u started=%u err=%u", p[1], p[2],
             p[3], p[4], p[5], p[6], p[7] & 0xff, p[8]);
    line(what, r, r ? "" : s);
}

/* an Annex B stream in memory, cut into pictures at each access unit delimiter */
struct stream { unsigned char *data; unsigned len; unsigned at[64], n; };

static int load(const char *path, int hevc, struct stream *s)
{
    FILE *f = fopen(path, "rb");
    unsigned i;
    if (!f) return -1;
    fseek(f, 0, SEEK_END); s->len = ftell(f); fseek(f, 0, SEEK_SET);
    s->data = malloc(s->len);
    if (fread(s->data, 1, s->len, f) != s->len) return -1;
    fclose(f);
    s->n = 0;
    for (i = 0; i + 4 < s->len && s->n < 63; i++)
        if (!s->data[i] && !s->data[i + 1] && !s->data[i + 2] && s->data[i + 3] == 1 &&
            (hevc ? (s->data[i + 4] >> 1) == 35 : (s->data[i + 4] & 0x1f) == 9))
            s->at[s->n++] = i;
    s->at[s->n] = s->len;
    return s->n ? 0 : -1;
}

/* picture `i` of `s` into channel `c`, its PTS 1000 + i */
static int send_pic(unsigned c, struct stream *s, unsigned i, int ms)
{
    unsigned p[10] = { c, 0, (unsigned)(unsigned long)(s->data + s->at[i]), s->at[i + 1] - s->at[i], 1000 + i, 0, 0x101,
                       0, (unsigned)ms, 0 };
    return call(0xc, p, 0x28);
}

static unsigned hash(const unsigned char *p, unsigned n, unsigned h)
{
    while (n--) h = (h ^ *p++) * 16777619u;
    return h;
}

/* one picture from port `port` of channel `c` within `ms`: its size, crop, PTS and a hash of its visible pixels; PTS 1
 * stands for the time mi_sys stamped on a picture no stream record started */
static int picture(const char *what, unsigned c, unsigned port, int ms)
{
    MI_SYS_ChnPort_t at = { MOD_VDEC, 0, c, port };
    MI_SYS_BufInfo_t info;
    MI_SYS_BUF_HANDLE h;
    unsigned char *b = (unsigned char *)&info, *y;
    unsigned short *crop;
    char s[200];
    int r = -1, t;

    for (t = 0; t < ms / 5 && r; t++) {
        memset(&info, 0, sizeof info);
        r = MI_SYS_ChnOutputPortGetBufPa(&at, &info, &h);
        if (r) usleep(5000);
    }
    if (r) {
        line(what, r, "none");
        return r;
    }
    if (*(unsigned *)(b + 0x10) == 2) {
        /* mhal-buffer mode: the 0x50-byte meta record, without its addresses */
        unsigned long long pa = *(unsigned long long *)(b + 0x28), base = pa & ~0xfffULL;
        unsigned char *page;
        unsigned *m;
        /* cached, as the module writes it: the same lines, written back or not; from the page's start */
        if (!MI_SYS_Mmap(base, 0x2000, (void **)&page, 1)) {
            m = (unsigned *)(page + (pa - base));
            unsigned short *u = (unsigned short *)m;
            snprintf(s, sizeof s, "meta tile=%u fmt=%u stride=%u/%u size=%u/%u disp=%ux%u idx=%d gen=%d crop=%u,%u,%u,%u pts=%llu",
                     m[0], m[1], m[10], m[11], m[12], m[13], u[0x1c], u[0x1d], (int)m[0xf], (int)m[0x10], u[0x22],
                     u[0x23], u[0x24], u[0x25], info.u64Pts < 1000000 ? info.u64Pts : 1);
            MI_SYS_Munmap(page, 0x2000);
        } else {
            snprintf(s, sizeof s, "meta unmapped");
        }
    } else {
        MI_SYS_FrameData_t *f = &info.stFrameData;
        unsigned hy = 2166136261u, i, w, ht, x0, y0, tiled = *(unsigned *)(b + 0x20);
        crop = (unsigned short *)(b + 0x7c);
        x0 = crop[0]; y0 = crop[1]; w = crop[2]; ht = crop[3];
        if (!MI_SYS_Mmap(f->phyAddr[0], f->u32BufSize, (void **)&y, 0)) {
            if (*(unsigned *)(b + 0xc) & 0x10000000) {
                /* acknowledged tiles: 128 x 64 tiles (mi_jpd-mi_vdec.md §2.17), the visible pixels in row order */
                unsigned st = f->u32Stride[0], cy = st * ((f->u16Height + 63) & ~63u), xx, yy;
                unsigned char px;
                for (yy = 0; yy < ht + ht / 2; yy++)
                    for (xx = 0; xx < w; xx++) {
                        unsigned r = yy < ht ? y0 + yy : y0 / 2 + yy - ht, x = x0 + xx;
                        unsigned off = (x & ~0x7fu) * 64 + (r >> 6) * st * 64 + ((r & 0x3e) >> 1) * 256 +
                                       ((x & 0x70) >> 4) * 32 + (r & 1) * 16 + (x & 0xf);
                        px = yy < ht ? y[off] : y[cy + off];
                        hy = hash(&px, 1, hy);
                    }
            } else if (tiled || w > f->u32Stride[0] || x0 + w > f->u32Stride[0] || y0 + ht > f->u16Height)
                hy = hash(y, f->u32BufSize, hy);
            else {
                unsigned char *uv = y + (f->phyAddr[1] - f->phyAddr[0]);
                for (i = 0; i < ht; i++) hy = hash(y + (y0 + i) * f->u32Stride[0] + x0, w, hy);
                for (i = 0; i < ht / 2; i++) hy = hash(uv + (y0 / 2 + i) * f->u32Stride[1] + x0, w, hy);
            }
            MI_SYS_Munmap(y, f->u32BufSize);
        }
        snprintf(s, sizeof s, "%ux%u stride=%u size=%u tile=%u side=%08x crop=%u,%u,%u,%u pts=%llu hash=%08x", f->u16Width,
                 f->u16Height, f->u32Stride[0], f->u32BufSize, tiled, *(unsigned *)(b + 0xc), x0, y0, w, ht,
                 info.u64Pts < 1000000 ? info.u64Pts : 1, hy);
    }
    line(what, 0, s);
    MI_SYS_ChnOutputPortPutBufPa(h);
    return 0;
}

/* `len` bytes of `data` into channel `c` as one record within `ms` */
static int send_bytes(unsigned c, const void *data, unsigned len, int ms)
{
    unsigned p[10] = { c, 0, (unsigned)(unsigned long)data, len, 0, 0, 0x101, 0, (unsigned)ms, 0 };
    return call(0xc, p, 0x28);
}

/* a SendStream on channel `c`'s full ring waits its 1 s in a child; meanwhile a call on channel `other`, then one on
 * `c`: whether each ended at once or only with the wait */
static void wait_beside(unsigned c, unsigned other, const void *data, unsigned len)
{
    int pp[2], st, r1, r2;
    long long t0 = now_ms(), e1, e2, waited = -1, d[2] = { -2, -1 };
    unsigned a1[10] = { other }, a2[10] = { c };
    char s[64];
    pid_t pid;
    if (pipe(pp) || (pid = fork()) < 0) { line("SendStream that waits", -2, "no child"); return; }
    if (!pid) {
        long long e[2];
        e[0] = send_bytes(c, data, len, 1000);
        e[1] = now_ms() - t0;
        if (write(pp[1], e, sizeof e) != sizeof e) _exit(1);
        _exit(0);
    }
    usleep(200000);
    r1 = call(4, a1, 0x28);
    e1 = now_ms() - t0;
    r2 = call(4, a2, 0x28);
    e2 = now_ms() - t0;
    waitpid(pid, &st, 0);
    if (read(pp[0], d, sizeof d) == sizeof d) waited = d[1];
    close(pp[0]);
    close(pp[1]);
    snprintf(s, sizeof s, "waited=%s", waited >= 900 && waited < 1600 ? "its 1 s" : "not 1 s");
    line("SendStream that waits", (int)d[0], s);
    line("GetChnAttr other channel during it", r1, e1 < 700 ? "at once" : "after it");
    line("GetChnAttr same channel during it", r2, e2 < 700 ? "at once" : "after it");
}

static void depth(unsigned c, unsigned port, unsigned user)
{
    MI_SYS_ChnPort_t at = { MOD_VDEC, 0, c, port };
    MI_SYS_SetChnOutputPortDepth(0, &at, user, user + 3);
}

/* pictures `from`..`to` of `s` into `c`, each read back from port 0 before the next is sent */
static void play(const char *tag, unsigned c, struct stream *s, unsigned from, unsigned to)
{
    char what[64];
    unsigned i;
    for (i = from; i < to && i < s->n; i++) {
        snprintf(what, sizeof what, "%s send %u", tag, i);
        line(what, send_pic(c, s, i, 100), "");
        snprintf(what, sizeof what, "%s picture %u", tag, i);
        picture(what, c, 0, 1500);
    }
}

/* the device file's read view: our tables, from the first, numbers as they are */
static void view(const char *tag)
{
    char l[400], what[64], *run;
    int on = 0, n = 0, cut = -1;
    FILE *f = fopen(PROC, "r");
    if (!f) return;
    while (fgets(l, sizeof l, f)) {
        l[strcspn(l, "\n")] = 0;
        if (strstr(l, "Private Vdec")) on = 1;
        if (!on || !*l || strstr(l, "-----") || strstr(l, "=====")) continue;
        /* Run counts the checks a picture waited through: a time, not a result */
        if ((run = strstr(l, "Run")) && run[3] == ' ')
            cut = run - l;
        else if (cut >= 0 && (int)strlen(l) >= cut + 3)
            memset(l + cut - 8, '-', 11), cut = -1;
        snprintf(what, sizeof what, "view %s %d", tag, ++n);
        line(what, 0, l);
    }
    fclose(f);
}

static void command(const char *cmd)
{
    FILE *f = fopen(PROC, "w");
    if (!f) return;
    fprintf(f, "%s\n", cmd);
    fclose(f);
}

int main(int argc, char **argv)
{
    struct stream a, b, h5;
    struct attr t;
    unsigned p[8];
    unsigned short *u;
    char s[96];
    int i;

    if (argc < 4 || load(argv[1], 0, &a) || load(argv[2], 0, &b) || load(argv[3], 1, &h5)) {
        fprintf(stderr, "usage: vdeccalls <a.h264> <b.h264> <c.h265>\n");
        return 2;
    }
    stock = getenv("STOCK") && atoi(getenv("STOCK"));
    MI_SYS_Init(0);
    fd = open(DEV, O_RDONLY);
    line("open read-only", fd < 0 ? -1 : 0, "");
    if (fd >= 0) close(fd);
    fd = open(DEV, O_RDWR);
    if (fd < 0) { perror(DEV); return 1; }

    /* the device */
    p[0] = 0;
    line("GetOutputPortLayoutMode before InitDev", call(0x17, p, 4), "");
    line("DeInitDev before InitDev", call(1, p, 2), "");
    line("InitDev", call(0, p, 4), "");
    line("InitDev again", call(0, p, 4), "");
    p[0] = 3;
    line("SetOutputPortLayoutMode 3", call(0x16, p, 4), "");
    p[0] = 0;
    line("GetOutputPortLayoutMode", call(0x17, p, 4), "");
    snprintf(s, sizeof s, "mode=%u", p[0]);
    line("GetOutputPortLayoutMode value", 0, s);

    /* CreateChn's checks */
    t = std_attr(2); line("CreateChn codec 2", create(0, t), "");
    t = std_attr(0); t.w = 174; line("CreateChn width 174", create(0, t), "");
    t = std_attr(0); t.w = 4098; line("CreateChn width 4098", create(0, t), "");
    t = std_attr(0); t.h = 127; line("CreateChn height 127", create(0, t), "");
    t = std_attr(0); t.w = 321; line("CreateChn width odd", create(0, t), "");
    t = std_attr(0); t.dpb = 3; line("CreateChn dpb 3", create(0, t), "");
    t = std_attr(0); t.dpb = 0; t.refs = 0; line("CreateChn dpb 0 refs 0", create(0, t), "");
    t = std_attr(0); t.dpb = 0; t.refs = 17; line("CreateChn dpb 0 refs 17", create(0, t), "");
    t = std_attr(0); t.policy = 1; t.thr = 101; line("CreateChn threshold 101", create(0, t), "");
    t = std_attr(0); line("CreateChn chn 32", create(32, t), "");
    t = std_attr(0); t.ring = 0x1000; line("CreateChn small ring", create(1, t), "");
    attr_line("GetChnAttr small ring", 1);
    line("DestroyChn small ring", one(3, 1), "");
    t = std_attr(0); line("CreateChn", create(0, t), "");
    line("CreateChn again", create(0, t), "");
    attr_line("GetChnAttr", 0);
    attr_line("GetChnAttr chn 5", 5);
    attr_line("GetChnAttr chn 40", 40);
    stat_line("GetChnStat created", 0);

    /* per-channel settings */
    p[0] = 0; p[1] = 7 | 7u << 16; line("SetOutputPortAttr 7x7", call(0x14, p, 8), "");
    p[0] = 0; p[1] = 4098 | 240u << 16; line("SetOutputPortAttr 4098 wide", call(0x14, p, 8), "");
    p[0] = 0; p[1] = 161 | 120u << 16; line("SetOutputPortAttr odd", call(0x14, p, 8), "");
    p[0] = 5; p[1] = 160 | 120u << 16; line("SetOutputPortAttr chn 5", call(0x14, p, 8), "");
    p[0] = 0; p[1] = 0; line("GetOutputPortAttr unset", call(0x15, p, 8), ""); snprintf(s, sizeof s, "%ux%u", p[1] & 0xffff, p[1] >> 16); line("GetOutputPortAttr unset value", 0, s);
    memset(p, 0, sizeof p); p[0] = 0; u = (unsigned short *)(p + 1); u[0] = 1; u[1] = 8; u[2] = 0; u[3] = 64; u[4] = 64;
    line("SetDestCrop x 8", call(0x18, p, 0x10), "");
    u[1] = 0; u[2] = 1; line("SetDestCrop y 1", call(0x18, p, 0x10), "");
    u[2] = 0; u[3] = 4112; line("SetDestCrop w 4112", call(0x18, p, 0x10), "");
    u[3] = 64; u[4] = 1; line("SetDestCrop h 1", call(0x18, p, 0x10), "");
    u[0] = 0; u[1] = 3; u[4] = 1; line("SetDestCrop off with odd values", call(0x18, p, 0x10), "");
    memset(p, 0, sizeof p); line("GetDestCrop", call(0x19, p, 0x10), "");
    u = (unsigned short *)(p + 1); snprintf(s, sizeof s, "on=%u %u,%u,%u,%u", u[0] & 0xff, u[1], u[2], u[3], u[4]); line("GetDestCrop value", 0, s);
    memset(p, 0, sizeof p); line("SetDestCrop off", call(0x18, p, 0x10), "");
    p[0] = 0; p[1] = 2; line("SetDisplayMode 2", call(0x12, p, 8), "");
    p[1] = 1; line("SetDisplayMode 1", call(0x12, p, 8), "");
    p[1] = 0; line("GetDisplayMode", call(0x13, p, 8), ""); snprintf(s, sizeof s, "mode=%u", p[1]); line("GetDisplayMode value", 0, s);
    p[1] = 0; line("SetDisplayMode 0", call(0x12, p, 8), "");
    memset(p, 0, sizeof p); line("SetChnParam", call(0xa, p, 0x10), "");
    line("GetChnParam", call(0xb, p, 0x10), "");
    {
        static unsigned ud[0x80c / 4];
        ud[0] = 0;
        line("GetUserData", call(0x11, ud, 0x80c), "");
    }
    p[0] = 0; p[1] = 0x1e01; line("SetChnErrHandlePolicy 30", call(0x1a, p, 8), "");
    attr_line("GetChnAttr after policy", 0);
    p[0] = 0; p[1] = 0xc801; line("SetChnErrHandlePolicy 200", call(0x1a, p, 8), "");
    attr_line("GetChnAttr after policy 200", 0);
    p[0] = 0; p[1] = 0; line("SetChnErrHandlePolicy off", call(0x1a, p, 8), "");

    /* before the start */
    line("SendStream not started", send_pic(0, &a, 0, 10), "");
    line("PauseChn not started", one(0xd, 0), "");
    line("RefreshChn not started", one(0xe, 0), "");
    line("ResumeChn not started", one(0xf, 0), "");
    line("StepChn not started", one(0x10, 0), "");
    line("FlushChn not started", one(8, 0), "");
    line("ResetChn not started", one(9, 0), "");
    line("StopChn not started", one(6, 0), "");
    line("StartChn chn 5", one(5, 5), "");

    /* a stream at full size */
    depth(0, 0, 2);
    line("StartChn", one(5, 0), "");
    line("StartChn again", one(5, 0), "");
    stat_line("GetChnStat started", 0);
    p[0] = 1; line("SetOutputPortLayoutMode while started", call(0x16, p, 4), "");
    line("DestroyChn started", one(3, 0), "");
    line("RefreshChn not paused", one(0xe, 0), "");
    line("RefreshChn not paused empty", one(0xe, 0), "");
    play("full", 0, &a, 0, 7);
    stat_line("GetChnStat after 7", 0);
    view("full");

    /* pause, refresh, step, resume */
    line("PauseChn", one(0xd, 0), "");
    line("SendStream paused", send_pic(0, &a, 7, 100), "");
    picture("picture paused", 0, 0, 200);
    line("RefreshChn", one(0xe, 0), "");
    picture("picture refreshed", 0, 0, 600);
    line("RefreshChn again", one(0xe, 0), "");
    picture("picture refreshed again", 0, 0, 600);
    line("StepChn", one(0x10, 0), "");
    picture("picture stepped", 0, 0, 600);
    stat_line("GetChnStat paused", 0);
    line("ResumeChn", one(0xf, 0), "");
    picture("picture resumed", 0, 0, 600);
    line("ResumeChn again", one(0xf, 0), "");
    play("resumed", 0, &a, 8, 10);

    /* scaled, cropped, both, on the channel started again: after the step it decodes no more on either module */
    line("StopChn before scaling", one(6, 0), "");
    line("StartChn for scaling", one(5, 0), "");
    p[0] = 0; p[1] = 160 | 120u << 16; line("SetOutputPortAttr 160x120", call(0x14, p, 8), "");
    p[1] = 0; line("GetOutputPortAttr", call(0x15, p, 8), ""); snprintf(s, sizeof s, "%ux%u", p[1] & 0xffff, p[1] >> 16); line("GetOutputPortAttr value", 0, s);
    play("scaled", 0, &a, 4, 7);
    p[1] = 32 | 24u << 16; line("SetOutputPortAttr 32x24", call(0x14, p, 8), "");
    play("scaled below 1/8", 0, &a, 7, 9);
    p[1] = 640 | 480u << 16; line("SetOutputPortAttr 640x480", call(0x14, p, 8), "");
    play("scaled up", 0, &a, 9, 11);
    memset(p, 0, sizeof p); u = (unsigned short *)(p + 1); u[0] = 1; u[1] = 32; u[2] = 16; u[3] = 160; u[4] = 120;
    line("SetDestCrop 32,16,160,120", call(0x18, p, 0x10), "");
    play("cropped scaled up", 0, &a, 0, 2);
    p[0] = 0; p[1] = 80 | 60u << 16; line("SetOutputPortAttr 80x60", call(0x14, p, 8), "");
    play("cropped scaled", 0, &a, 2, 4);
    memset(p, 0, sizeof p); u = (unsigned short *)(p + 1); u[0] = 1; u[1] = 256; u[2] = 0; u[3] = 128; u[4] = 64;
    line("SetDestCrop outside", call(0x18, p, 0x10), "");
    play("crop outside", 0, &a, 4, 6);
    memset(p, 0, sizeof p); line("SetDestCrop off again", call(0x18, p, 0x10), "");
    p[0] = 0; p[1] = 320 | 240u << 16; line("SetOutputPortAttr 320x240", call(0x14, p, 8), "");

    /* a sequence change, then a broken stream */
    play("before change", 0, &a, 6, 7);
    play("changed", 0, &b, 0, 4);
    {
        struct stream bad = a;
        static unsigned char junk[4096];
        unsigned k;
        for (k = 0; k < sizeof junk; k++) junk[k] = (unsigned char)(k * 131 + 7);
        memcpy(junk, a.data + a.at[1], 40 < a.at[2] - a.at[1] ? 40 : a.at[2] - a.at[1]);
        bad.data = junk; bad.at[0] = 0; bad.at[1] = sizeof junk; bad.n = 1;
        play("broken", 0, &bad, 0, 1);
    }
    play("after broken", 0, &b, 4, 6);
    stat_line("GetChnStat after change", 0);
    view("change");

    /* the end marker's PTS, the dump commands */
    {
        unsigned q[10] = { 0, 0, (unsigned)(unsigned long)(a.data + a.at[0]), a.at[1] - a.at[0], 0xfffffffe, 0xffffffff, 0x101, 0, 100, 0 };
        line("SendStream end-marker PTS", call(0xc, q, 0x28), "");
        picture("picture end-marker", 0, 0, 300);
    }
    command("dropoutbuf on");
    play("dropoutbuf", 0, &a, 1, 2);
    command("dropoutbuf off");
    if (system("rm -rf /tmp/vdecdump; mkdir -p /tmp/vdecdump")) {}
    command("dumpbs 0 /tmp/vdecdump");
    command("dumpfb 0 /tmp/vdecdump 2 1 0");
    play("dumped", 0, &a, 2, 4);
    command("dumpbs 0 off");
    command("dumpbsb 0 /tmp/vdecdump");
    if (system("cd /tmp/vdecdump && for f in *; do case $f in *buf*) h=;; *) h=$(md5sum < $f | cut -c1-8);; esac; echo \"dump file $f: rc=00000000 $(wc -c < $f) $h\"; done")) {}
    fflush(stdout);

    line("StopChn", one(6, 0), "");
    line("StopChn again", one(6, 0), "");
    stat_line("GetChnStat stopped", 0);
    line("SendStream stopped", send_pic(0, &a, 0, 10), "");

    /* tiled layout for every channel */
    p[0] = 2; line("SetOutputPortLayoutMode 2", call(0x16, p, 4), "");
    line("StartChn tiled", one(5, 0), "");
    play("tiled", 0, &a, 0, 3);
    view("tiled");
    line("StopChn tiled", one(6, 0), "");
    p[0] = 1; line("SetOutputPortLayoutMode 1", call(0x16, p, 4), "");
    line("StartChn linear", one(5, 0), "");
    play("linear", 0, &a, 0, 2);
    line("StopChn linear", one(6, 0), "");
    p[0] = 0; line("SetOutputPortLayoutMode 0", call(0x16, p, 4), "");
    line("DestroyChn", one(3, 0), "");
    line("DestroyChn again", one(3, 0), "");

    /* H.265 */
    t = std_attr(1); line("CreateChn h265", create(2, t), "");
    depth(2, 0, 2);
    line("StartChn h265", one(5, 2), "");
    play("h265", 2, &h5, 0, 5);
    stat_line("GetChnStat h265", 2);
    line("StopChn h265", one(6, 2), "");
    line("DestroyChn h265", one(3, 2), "");

    /* port 1 through SCL device 3 */
    t = std_attr(0); line("CreateChn ports", create(3, t), "");
    depth(3, 0, 2);
    depth(3, 1, 2);
    p[0] = 3; p[1] = 160 | 120u << 16; line("SetOutputPortAttr ports", call(0x14, p, 8), "");
    line("StartChn ports", one(5, 3), "");
    for (i = 0; i < 3; i++) {
        char w[48];
        snprintf(w, sizeof w, "ports send %d", i); line(w, send_pic(3, &a, i, 100), "");
        snprintf(w, sizeof w, "ports picture %d port 1", i); picture(w, 3, 1, 600);
        snprintf(w, sizeof w, "ports picture %d port 0", i); picture(w, 3, 0, 600);
    }
    line("StopChn ports", one(6, 3), "");
    line("DestroyChn ports", one(3, 3), "");

    /* mhal-buffer mode */
    t = std_attr(0); t.own = 1; line("CreateChn own buffers", create(4, t), "");
    depth(4, 0, 2);
    line("StartChn own buffers", one(5, 4), "");
    play("own buffers", 4, &a, 0, 6);
    stat_line("GetChnStat own buffers", 4);
    view("own");
    line("StopChn own buffers", one(6, 4), "");
    line("DestroyChn own buffers", one(3, 4), "");

    /* below 1/8 of the picture with no crop set: raised to the unset crop's 0 x 0, no picture; the picture's 1/8
     * (40 x 30) would give none either, the VPU refuses it in this mode */
    t = std_attr(0); t.own = 1; line("CreateChn own buffers scaled", create(7, t), "");
    depth(7, 0, 2);
    p[0] = 7; p[1] = 32 | 24u << 16; line("SetOutputPortAttr own buffers 32x24", call(0x14, p, 8), "");
    line("StartChn own buffers scaled", one(5, 7), "");
    play("own buffers below 1/8", 7, &a, 0, 3);
    line("StopChn own buffers scaled", one(6, 7), "");
    line("DestroyChn own buffers scaled", one(3, 7), "");

    /* a SendStream waiting for ring space on a paused channel holds every call on the stock module; on ours the other
     * channels' calls go on. Each record a picture padded with zeros: a paused channel keeps it */
    {
        static unsigned char junk[0xc000];
        int k;
        memcpy(junk, a.data + a.at[0], a.at[1] - a.at[0]);
        t = std_attr(0); t.ring = 0x20000; line("CreateChn full ring", create(5, t), "");
        t = std_attr(0); line("CreateChn beside", create(6, t), "");
        line("StartChn full ring", one(5, 5), "");
        line("PauseChn full ring", one(0xd, 5), "");
        for (k = 0; k < 8 && !send_bytes(5, junk, sizeof junk, 100); k++)
            ;
        snprintf(s, sizeof s, "records=%d", k);
        line("SendStream until full", 0, s);
        stat_line("GetChnStat full ring", 5);
        wait_beside(5, 6, junk, sizeof junk);
        line("StopChn full ring", one(6, 5), "");
        line("DestroyChn full ring", one(3, 5), "");
        line("DestroyChn beside", one(3, 6), "");
    }

    /* flush and reset on a channel of their own, last: the stock module's FlushChn hung once (2026-11-21) */
    t = std_attr(0); line("CreateChn flush", create(0, t), "");
    depth(0, 0, 2);
    line("StartChn flush", one(5, 0), "");
    play("before flush", 0, &a, 0, 2);
    line("SendStream before flush", send_pic(0, &a, 2, 100), "");
    picture("picture before flush", 0, 0, 1500);   /* one left in the port's queue keeps FlushChn waiting for good */
    line("FlushChn", one(8, 0), "");
    stat_line("GetChnStat flushed", 0);
    picture("picture after flush", 0, 0, 200);
    play("after flush", 0, &a, 0, 2);
    line("ResetChn", one(9, 0), "");
    stat_line("GetChnStat reset", 0);
    play("after reset", 0, &a, 2, 4);
    /* a picture left in the port's queue: the stock module's FlushChn waits for it for good, ours gives up after 20 s
     * with the picture kept and answers BUSY */
    line("SendStream picture left", send_pic(0, &a, 0, 100), "");
    usleep(300000);
    if (UNSAFE("FlushChn picture left")) {
        long long t0 = now_ms();
        int r = one(8, 0);
        line("FlushChn picture left", r, now_ms() - t0 >= 19000 ? "after its 20 s" : "sooner");
    }
    picture("picture left", 0, 0, 1500);
    if (UNSAFE("FlushChn picture taken")) line("FlushChn picture taken", one(8, 0), "");

    line("StopChn flush", one(6, 0), "");
    line("DestroyChn flush", one(3, 0), "");

    p[0] = 0;
    line("DeInitDev", call(1, p, 2), "");
    line("DeInitDev again", call(1, p, 2), "");
    close(fd);
    return 0;
}
