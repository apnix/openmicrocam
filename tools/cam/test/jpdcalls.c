/* The JPEG decoder's interface, one call a line: each /dev/mi_jpd ioctl with good and wrong arguments, the ring path
 * through mi_sys's output port, a REALTIME bind into SCL, the device file's commands and its read view — for
 * jpdcompare.py, which runs it on the stock mi_jpd.ko and on microcam_jpd.ko and compares the lines. Prints «<call>: rc=<code> <what came back>»; addresses
 * and times are left out, they differ by nature.
 * Calls marked UNSAFE break the stock module (mi_jpd-mi_vdec.md §1.4, §1.6: no device-id check in InitDev; a query with
 * a zero address or length lowers the device's task count below 0, and its next ring poll stops the kernel; a ring pool
 * handle it does not know goes to mi_sys, whose check of the pool stops the kernel), or may break it (a direct decode of
 * a header its parser gave up starts the engine on the parser's freed state [I]): with STOCK=1 in the environment they
 * are not made, their line says «skipped».
 * usage: [STOCK=1] jpdcalls <a JPEG the engine finishes unpadded> <a JPEG it does not> */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include "mi.h"

#define DEV "/dev/mi_jpd"
#define PROC "/proc/mi_modules/mi_jpd/mi_jpd0"

static int fd, stock;

/* an UNSAFE call: made unless on the stock module */
#define UNSAFE(what) (stock ? (line(what, 0, "skipped"), 0) : 1)

/* the MI ioctl: the payload behind {len, pad, ptr} (mi-user-abi.md §3.1); the result code, or -errno */
static int call(int nr, void *p, unsigned len)
{
    struct { unsigned len, pad; unsigned long long ptr; } w = { len, 0, (unsigned)(unsigned long)p };
    int r = ioctl(fd, (3u << 30) | (len << 16) | ('i' << 8) | nr, &w);
    return r == -1 ? -1 : r;
}

struct chn { unsigned dev, chn; };
struct in { unsigned va, pad; unsigned long long phy; unsigned len, pad2; };
struct info { unsigned w, h, fmt, bw, bh; };
struct out { unsigned fmt, w, h, stride[2], pad; unsigned long long phy[2]; };
struct stream { unsigned va, pad; unsigned long long phy; unsigned len, va2; unsigned long long phy2; unsigned len2, content; };

static void line(const char *what, int rc, const char *more)
{
    printf("%s: rc=%08x%s%s\n", what, rc, *more ? " " : "", more);
}

static int init(unsigned dev) { unsigned p[2] = { dev, 0 }; return call(0, p, 8); }
static int deinit(unsigned dev) { return call(1, &dev, 4); }
static int create(unsigned dev, unsigned c, unsigned ring, unsigned max)
{
    unsigned p[6] = { dev, c, ring, 0, max, max };
    return call(2, p, 0x18);
}
static int simple(int nr, unsigned dev, unsigned c) { struct chn p = { dev, c }; return call(nr, &p, 8); }

static void attr(const char *what, unsigned c)
{
    unsigned p[8] = { 0, c };
    char s[128];
    int r = call(4, p, 0x20);
    snprintf(s, sizeof s, "ring=%u pic=%ux%u fmt=%u buf=%ux%u", p[2], p[3], p[4], p[5], p[6], p[7]);
    line(what, r, r ? "" : s);
}

static void status(const char *what, unsigned c)
{
    unsigned p[9] = { 0, c };
    char s[128];
    int r = call(7, p, 0x24);
    snprintf(s, sizeof s, "left=%u records=%u queued=%u sent=%u decoded=%u started=%u", p[2], p[3], p[4] & 0xffff,
             p[5], p[6], p[7] & 0xff);
    line(what, r, r ? "" : s);
}

/* a file into a media-heap block, `pad` zeros after it to a multiple of 16 */
struct blk { MI_PHY phy; void *va; unsigned len, size; };
static int load(const char *path, int pad, struct blk *b)
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END); b->len = ftell(f); fseek(f, 0, SEEK_SET);
    b->size = (b->len + 15) & ~15u;
    if (MI_SYS_MMA_Alloc(0, 0, b->size, &b->phy) || MI_SYS_Mmap(b->phy, b->size, &b->va, 1)) return -1;
    memset(b->va, 0, b->size);
    if (fread(b->va, 1, b->len, f) != b->len) return -1;
    fclose(f);
    if (pad) b->len = b->size;
    MI_SYS_FlushInvCache(b->va, b->size);
    return 0;
}

/* the JPEG in `b` up to the end of its SOF segment, zeros after: a header the engine gives up late in its parse (no SOS) */
static int sof_only(const struct blk *b, struct blk *o)
{
    const unsigned char *p = b->va;
    unsigned at = 2;
    while (at + 4 <= b->len && p[at] == 0xff) {
        unsigned m = p[at + 1];
        at += 2 + (p[at + 2] << 8 | p[at + 3]);
        if (m < 0xc0 || m > 0xc2) continue;
        o->len = at;
        o->size = b->size;
        if (MI_SYS_MMA_Alloc(0, 0, o->size, &o->phy) || MI_SYS_Mmap(o->phy, o->size, &o->va, 1)) return -1;
        memset(o->va, 0, o->size);
        memcpy(o->va, p, at);
        MI_SYS_FlushInvCache(o->va, o->size);
        return 0;
    }
    return -1;
}

static long long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

/* channel `c`'s ring filled with copies of `b`: nothing takes the channel's output, so they stay; 0 when it is full */
static int fill(unsigned c, struct blk *b, void *ring, unsigned long long ring_phy)
{
    for (int i = 0; i < 16; i++) {
        struct { struct chn at; unsigned len, pad; struct stream s; int ms, pad2; } g = { { 0, c }, b->len, 0, { 0 }, 0 };
        struct { struct chn at; struct stream s; } p = { { 0, c } };
        if (call(9, &g, 0x40)) return 0;
        memcpy((char *)ring + (g.s.phy - ring_phy), b->va, b->len);
        MI_SYS_FlushInvCache((char *)ring + (g.s.phy - ring_phy), b->len);
        p.s = g.s;
        p.s.content = b->len;
        if (call(0xa, &p, 0x30)) return -1;
    }
    return -1;
}

/* a GetStreamBuf of `len` bytes on channel `c`'s full ring waits its 1 s in a child; meanwhile a call on channel
 * `other`, then one on `c`: whether each ended at once or only with the wait */
static void wait_beside(unsigned c, unsigned other, unsigned len)
{
    int pp[2], st, r1, r2;
    long long t0 = now_ms(), e1, e2, waited = -1;
    unsigned a1[8] = { 0, other }, a2[8] = { 0, c };
    char s[64];
    pid_t pid;
    if (pipe(pp) || (pid = fork()) < 0) { line("GetStreamBuf that waits", -2, "no child"); return; }
    if (!pid) {
        struct { struct chn at; unsigned len, pad; struct stream s; int ms, pad2; } g = { { 0, c }, len, 0, { 0 }, 1000 };
        int r = call(9, &g, 0x40);
        long long d[2] = { r, now_ms() - t0 };
        if (write(pp[1], d, sizeof d) != sizeof d) _exit(1);
        _exit(0);
    }
    usleep(200000);
    r1 = call(4, a1, 0x20);
    e1 = now_ms() - t0;
    r2 = call(4, a2, 0x20);
    e2 = now_ms() - t0;
    waitpid(pid, &st, 0);
    long long d[2] = { -2, -1 };
    if (read(pp[0], d, sizeof d) == sizeof d) waited = d[1];
    close(pp[0]);
    close(pp[1]);
    snprintf(s, sizeof s, "waited=%s", waited >= 900 && waited < 1600 ? "its 1 s" : "not 1 s");
    line("GetStreamBuf that waits", (int)d[0], s);
    line("GetChnAttr other channel during it", r1, e1 < 700 ? "at once" : "after it");
    line("GetChnAttr same channel during it", r2, e2 < 700 ? "at once" : "after it");
}

static unsigned long long sum(const void *p, unsigned n)
{
    const unsigned char *b = p;
    unsigned long long s = 0;
    while (n--) s = s * 31 + *b++;
    return s;
}

static void query(const char *what, unsigned c, unsigned va, unsigned long long phy, unsigned len)
{
    struct { struct chn at; struct in i; struct info o; } p = { { 0, c }, { va, 0, phy, len }, { 0, 0, 0xdead, 0, 0 } };
    char s[96];
    int r = call(0xc, &p, sizeof p);
    snprintf(s, sizeof s, "pic=%ux%u fmt=%x buf=%ux%u", p.o.w, p.o.h, p.o.fmt, p.o.bw, p.o.bh);
    line(what, r, s);
}

/* a direct decode into a block of ours: `rows` rows of `stride` bytes; the frame's sum when it came back 0 (returned,
 * else 0) */
static unsigned long long decode(const char *what, unsigned c, struct blk *b, unsigned w, unsigned h, unsigned stride, int phy0)
{
    struct blk o = { 0 };
    unsigned size = h * stride;
    if (!size) size = 4096;
    char s[96] = "";
    unsigned long long fs = 0;
    if (MI_SYS_MMA_Alloc(0, 0, size, &o.phy) || MI_SYS_Mmap(o.phy, size, &o.va, 1)) { line(what, -2, "no memory"); return 0; }
    memset(o.va, 0, size);
    MI_SYS_FlushInvCache(o.va, size);
    struct { struct chn at; struct in i; struct out o; } p = {
        { 0, c }, { (unsigned)(unsigned long)b->va, 0, b->phy, b->len }, { 0, w, h, { stride, 0 }, 0, { phy0 ? o.phy : 0, 0 } } };
    int r = call(0xd, &p, sizeof p);
    if (!r) {
        MI_SYS_FlushInvCache(o.va, size);
        fs = sum(o.va, w * 2 * h);
        snprintf(s, sizeof s, "frame=%016llx", fs);
    }
    line(what, r, s);
    MI_SYS_Munmap(o.va, size);
    MI_SYS_MMA_Free(0, o.phy);
    return fs;
}

/* a command to the device file: what write() answered */
static void command(const char *what, const char *cmd)
{
    int f = open(PROC, O_WRONLY), r;
    char s[32];
    if (f < 0) { line(what, -1, "no file"); return; }
    r = write(f, cmd, strlen(cmd));
    close(f);
    snprintf(s, sizeof s, "wrote=%d", r);
    line(what, 0, s);
}

/* the device file's read view, the driver's own part: the device row, the channel rows, the input and output counts;
 * the times, intervals, rates and RewindCnt left out (they follow the timing) */
static void view(const char *what)
{
    FILE *f = fopen(PROC, "r");
    char l[512];
    int part = 0, n, v[10];
    if (!f) { line(what, -1, "no file"); return; }
    while (fgets(l, sizeof l, f)) {
        l[strcspn(l, "\n")] = 0;
        if (strstr(l, "Private Jpd")) part = 1;
        else if (strstr(l, "WorkingTaskCnt") && strstr(l, "DevId")) part = 2;
        else if (strstr(l, "DecState")) part = 3;
        else if (strstr(l, "Poll") || strstr(l, "P->E") || strstr(l, "MinIntvl")) part = 9;
        else if (strstr(l, "SendCnt")) part = 4;
        else if (strstr(l, "DecCnt")) part = 5;
        else if (!part || !*l || strstr(l, "---")) continue;
        else if (part == 2 || part == 3) printf("%s: %s\n", what, l);
        else if (part == 4 && (n = sscanf(l, "%d %d %d %u %d %d %d %d", v, v + 1, v + 2, (unsigned *)v + 3, v + 4, v + 5,
                                          v + 6, v + 7)) == 8)
            printf("%s: in chn %d sent %d left %d bytes %u left-bytes %d enqueued %d direct %d dropped %d\n", what, v[0],
                   v[1], v[2], (unsigned)v[3], v[4], v[5], v[6], v[7]);
        else if (part == 5 && sscanf(l, "%d %d %d %d", v, v + 1, v + 2, v + 3) == 4)
            printf("%s: out chn %d decoded %d direct %d dropped %d\n", what, v[0], v[1], v[2], v[3]);
    }
    fclose(f);
}

/* one picture through channel `c`'s ring: GetStreamBuf, the copy, PutStreamBuf, then mi_sys's output port */
static void ring_picture(const char *what, unsigned c, struct blk *b, void *ring, unsigned long long ring_phy)
{
    struct { struct chn at; unsigned len, pad; struct stream s; int ms, pad2; } g = { { 0, c }, b->len, 0, { 0 }, 1000 };
    char s[160];
    int r = call(9, &g, 0x40);
    snprintf(s, sizeof s, "len=%u", g.s.len);
    line("GetStreamBuf", r, s);
    if (r) return;
    memcpy((char *)ring + (g.s.phy - ring_phy), b->va, b->len);
    MI_SYS_FlushInvCache((char *)ring + (g.s.phy - ring_phy), b->len);
    struct { struct chn at; struct stream s; } p = { { 0, c }, g.s };
    p.s.content = b->len;
    line("PutStreamBuf", call(0xa, &p, 0x30), "");
    MI_SYS_ChnPort_t port = { 0x20, 0, c, 0 };
    MI_SYS_BufInfo_t info;
    MI_SYS_BUF_HANDLE h;
    int i;
    for (i = 0, r = -1; i < 150 && r; i++) {
        r = MI_SYS_ChnOutputPortGetBufPa(&port, &info, &h);
        if (r) usleep(10000);
    }
    if (r) { line(what, r, "no frame in 1.5 s"); return; }
    MI_SYS_FrameData_t *fr = &info.stFrameData;
    unsigned char *raw = (unsigned char *)&info;
    void *va;
    unsigned long long fs = 0;
    if (!MI_SYS_Mmap(fr->phyAddr[0], fr->u32BufSize, &va, 0)) {
        fs = sum(va, fr->u16Width * 2 * fr->u16Height);
        MI_SYS_Munmap(va, fr->u32BufSize);
    }
    snprintf(s, sizeof s, "frame %ux%u stride %u size %u shown %ux%u sum=%016llx", fr->u16Width, fr->u16Height,
             fr->u32Stride[0], fr->u32BufSize, *(unsigned short *)(raw + 0x80), *(unsigned short *)(raw + 0x82), fs);
    line(what, 0, s);
    MI_SYS_ChnOutputPortPutBufPa(h);
}

/* an SCL call straight on /dev/mi_scl: `n` payload words (mi-capture.md §6.3) */
static int scl(int nr, const unsigned *p, int n)
{
    static int sfd = -1;
    unsigned q[16];
    struct { unsigned len, pad; unsigned long long ptr; } w = { n * 4, 0, (unsigned)(unsigned long)q };
    if (sfd < 0)
        sfd = open("/dev/mi_scl", O_RDWR);
    memcpy(q, p, n * 4);
    int r = ioctl(sfd, (3u << 30) | ((n * 4) << 16) | ('i' << 8) | nr, &w);
    return r == -1 ? -1 : r;
}

/* channel 3 bound REALTIME into a channel of SCL dev 1 (the decode / offline-scale device, which takes JPD's rows;
 * microcamd creates it only for a zoom, and never uses its channel 8): one picture through the ring into SCL, then a
 * direct decode of the same picture on that channel — the frame it gives against `frame`, the one an unbound channel
 * gave */
static void realtime(struct blk *b, unsigned w, unsigned h, unsigned long long frame)
{
    MI_SYS_ChnPort_t jpd = { 0x20, 0, 3, 0 }, out = { E_MI_MODULE_ID_SCL, 1, 8, 0 };
    int ours = access("/proc/mi_modules/mi_scl/mi_scl1", F_OK);   /* dev 1 not there: ours to create and destroy */
    char s[128];
    line("CreateChn realtime", create(0, 3, 8 << 20, 8192), "");
    line("StartChn realtime", simple(5, 0, 3), "");
    unsigned hp[3] = { 0, 3, 0 };
    struct { unsigned handle, pad; unsigned long long phy; unsigned size, pad2; } ri = { 0 };
    void *ring = 0;
    call(0xf, hp, 12);
    ri.handle = hp[2];
    if (call(0xe, &ri, 0x18) || MI_SYS_Mmap(ri.phy, ri.size, &ring, 0)) { line("ring 3 mapping", -2, ""); return; }
    int r = scl(0, (unsigned[]){ 1, 8 }, 2);   /* HWSCL3: dev 0 has 0..2, dev 3 has 5 */
    if (!r) r = scl(2, (unsigned[]){ 1, 8, 0 }, 3);
    if (!r) r = scl(0xa, (unsigned[]){ 1, 8, 0, 0, 0, 1920 | 1080 << 16, 0, E_MI_SYS_PIXEL_FRAME_YUV422_YUYV, 0 }, 9);
    if (!r) r = scl(0xc, (unsigned[]){ 1, 8, 0 }, 3);
    if (!r) r = MI_SYS_SetChnOutputPortDepth(0, &out, 2, 3);
    if (!r) r = scl(8, (unsigned[]){ 1, 8 }, 2);
    line("SCL dev 1 channel", r, "");
    line("bind REALTIME into SCL", r ? -2 : MI_SYS_BindChnPort2(0, &jpd, &out, 30, 30, E_MI_SYS_BIND_TYPE_REALTIME, 0), "");

    /* the ring decode: rows through SRAM / a DRAM ring into SCL, its output on SCL's port */
    struct { struct chn at; unsigned len, pad; struct stream st; int ms, pad2; } g = { { 0, 3 }, b->len, 0, { 0 }, 1000 };
    r = call(9, &g, 0x40);
    if (!r) {
        memcpy((char *)ring + (g.st.phy - ri.phy), b->va, b->len);
        MI_SYS_FlushInvCache((char *)ring + (g.st.phy - ri.phy), b->len);
        struct { struct chn at; struct stream st; } p = { { 0, 3 }, g.st };
        p.st.content = b->len;
        r = call(0xa, &p, 0x30);
    }
    MI_SYS_BufInfo_t info;
    MI_SYS_BUF_HANDLE bh;
    int rr = r;
    for (int i = 0; !rr && i < 150 && (r = MI_SYS_ChnOutputPortGetBufPa(&out, &info, &bh)); i++)
        usleep(10000);
    s[0] = 0;
    if (!r) {
        MI_SYS_FrameData_t *fr = &info.stFrameData;
        void *va;
        unsigned long long fs = 0;
        if (!MI_SYS_Mmap(fr->phyAddr[0], fr->u32BufSize, &va, 0)) {
            fs = sum(va, fr->u16Width * 2 * fr->u16Height);
            MI_SYS_Munmap(va, fr->u32BufSize);
        }
        snprintf(s, sizeof s, "SCL frame %ux%u sum=%016llx", fr->u16Width, fr->u16Height, fs);
        MI_SYS_ChnOutputPortPutBufPa(bh);
    }
    line("ring decode realtime", r, s);

    /* the direct decode on the same channel: the caller's frame, or the ring decode's output kind */
    unsigned long long got = decode("DirectBufDecode realtime-bound", 3, b, w, h, w * 2, 1);
    line("DirectBufDecode realtime-bound frame", 0, got && got == frame ? "as on an unbound channel" : "not the picture");
    status("GetChnStatus realtime", 3);

    MI_SYS_UnBindChnPort(0, &jpd, &out);
    scl(9, (unsigned[]){ 1, 8 }, 2);
    scl(0xd, (unsigned[]){ 1, 8, 0 }, 3);
    scl(3, (unsigned[]){ 1, 8 }, 2);
    if (ours) scl(1, (unsigned[]){ 1 }, 1);
    MI_SYS_Munmap(ring, ri.size);
    line("StopChn realtime", simple(6, 0, 3), "");
    line("DestroyChn realtime", simple(3, 0, 3), "");
}

int main(int argc, char **argv)
{
    setvbuf(stdout, 0, _IONBF, 0);
    if (argc < 3) { fprintf(stderr, "usage: jpdcalls <JPEG it finishes> <JPEG it does not unpadded>\n"); return 2; }
    MI_SYS_Init(0);
    stock = getenv("STOCK") && atoi(getenv("STOCK"));
    struct blk good, goodpad, hang, hangpad, head, junk = { 0 };
    if (load(argv[1], 0, &good) || load(argv[1], 1, &goodpad) || load(argv[2], 0, &hang) || load(argv[2], 1, &hangpad) ||
        sof_only(&good, &head))
        { perror("load"); return 1; }
    junk.len = junk.size = 4096;
    if (MI_SYS_MMA_Alloc(0, 0, 4096, &junk.phy) || MI_SYS_Mmap(junk.phy, 4096, &junk.va, 1)) return 1;
    for (unsigned i = 0; i < 4096; i++) ((unsigned char *)junk.va)[i] = i * 7 + 3;
    MI_SYS_FlushInvCache(junk.va, 4096);
    fd = open(DEV, O_RDWR);
    if (fd < 0) { perror(DEV); return 1; }

    /* the device */
    if (UNSAFE("InitDev dev 1")) line("InitDev dev 1", init(1), "");
    line("InitDev", init(0), "");
    line("InitDev again", init(0), "");
    line("CreateChn dev 1", create(1, 0, 0x1000, 8192), "");
    line("CreateChn chn 16", create(0, 16, 0x1000, 8192), "");
    line("CreateChn", create(0, 0, 0x1000, 8192), "");
    line("CreateChn again", create(0, 0, 0x1000, 8192), "");
    attr("GetChnAttr", 0);
    attr("GetChnAttr chn 5", 5);
    status("GetChnStatus", 0);

    /* a stopped channel */
    { struct { struct chn at; unsigned len, pad; struct stream s; int ms, pad2; } g = { { 0, 0 }, 100, 0, { 0 }, 0 };
      line("GetStreamBuf stopped", call(9, &g, 0x40), ""); }
    { unsigned p[3] = { 0, 0, 0 }; line("GetRingPoolHandle stopped", call(0xf, p, 12), ""); }
    query("QueryStreamInfo stopped", 0, (unsigned)(unsigned long)good.va, good.phy, good.len);
    line("StopChn stopped", simple(6, 0, 0), "");
    line("ResetChn stopped", simple(8, 0, 0), "");
    line("StartChn", simple(5, 0, 0), "");
    line("StartChn again", simple(5, 0, 0), "");
    line("DestroyChn started", simple(3, 0, 0), "");
    line("ResetChn started", simple(8, 0, 0), "");
    line("StartChn chn 7", simple(5, 0, 7), "");

    /* the direct path */
    if (UNSAFE("QueryStreamInfo va 0")) query("QueryStreamInfo va 0", 0, 0, good.phy, good.len);
    if (UNSAFE("QueryStreamInfo len 0")) query("QueryStreamInfo len 0", 0, (unsigned)(unsigned long)good.va, good.phy, 0);
    query("QueryStreamInfo", 0, (unsigned)(unsigned long)good.va, good.phy, good.len);
    query("QueryStreamInfo phy 0", 0, (unsigned)(unsigned long)good.va, 0, good.len);
    query("QueryStreamInfo not a JPEG", 0, (unsigned)(unsigned long)junk.va, junk.phy, junk.len);
    attr("GetChnAttr after query", 0);
    struct { struct chn at; struct in i; struct info o; } q = { { 0, 0 }, { (unsigned)(unsigned long)good.va, 0, good.phy, good.len } };
    call(0xc, &q, sizeof q);
    unsigned w = q.o.bw, h = q.o.bh;
    decode("DirectBufDecode out phy 0", 0, &good, w, h, w * 2, 0);
    decode("DirectBufDecode out too small", 0, &good, w, h / 2, w * 2, 1);
    decode("DirectBufDecode", 0, &good, w, h, w * 2, 1);
    unsigned long long frame = decode("DirectBufDecode padded", 0, &goodpad, w, h, w * 2, 1);
    /* the input at an address that maps another block than the one named (a staging block, zeros): a query copies it
     * onto the block, a decode takes the block as it is (mi_jpd-mi_vdec.md §1.6); the input at no named block: copied
     * onto the module's own; and a block of the caller's written through its cached mapping and not flushed: the engine
     * reads what was written */
    { struct blk st = goodpad, mine = goodpad, none = goodpad;
      if (MI_SYS_MMA_Alloc(0, 0, goodpad.size, &st.phy)) line("DirectBufDecode from a staging block", -2, "no memory");
      else {
          decode("DirectBufDecode from a staging block", 0, &st, w, h, w * 2, 1);
          query("QueryStreamInfo from a staging block", 0, (unsigned)(unsigned long)st.va, st.phy, st.len);
          MI_SYS_MMA_Free(0, st.phy);
      }
      none.phy = 0;
      decode("DirectBufDecode input phy 0", 0, &none, w, h, w * 2, 1);
      if (MI_SYS_MMA_Alloc(0, 0, goodpad.size, &mine.phy) || MI_SYS_Mmap(mine.phy, mine.size, &mine.va, 1))
          line("DirectBufDecode unflushed", -2, "no memory");
      else {
          memset(mine.va, 0, mine.size);
          MI_SYS_FlushInvCache(mine.va, mine.size);
          memcpy(mine.va, goodpad.va, goodpad.size);
          decode("DirectBufDecode unflushed", 0, &mine, w, h, w * 2, 1);
          MI_SYS_Munmap(mine.va, mine.size);
          MI_SYS_MMA_Free(0, mine.phy);
      } }
    decode("DirectBufDecode not a JPEG", 0, &junk, w, h, w * 2, 1);
    query("QueryStreamInfo header cut", 0, (unsigned)(unsigned long)head.va, head.phy, head.len);
    if (UNSAFE("DirectBufDecode header cut")) decode("DirectBufDecode header cut", 0, &head, w, h, w * 2, 1);
    decode("DirectBufDecode other padded", 0, &hangpad, w, h, w * 2, 1);
    decode("DirectBufDecode other unpadded", 0, &hang, w, h, w * 2, 1);
    decode("DirectBufDecode after it", 0, &goodpad, w, h, w * 2, 1);
    struct blk cut = goodpad;
    cut.len = (good.len / 2) & ~15u;   /* the first half: the engine runs out of input */
    decode("DirectBufDecode cut short", 0, &cut, w, h, w * 2, 1);
    decode("DirectBufDecode after the cut one", 0, &goodpad, w, h, w * 2, 1);
    attr("GetChnAttr after decode", 0);
    status("GetChnStatus after decode", 0);
    { struct { struct chn at; struct stream s; } p = { { 0, 0 } }; line("DropStreamBuf no ring", call(0xb, &p, 0x30), ""); }

    /* the ring path, with the scale-down of a small maximum */
    line("CreateChn ring", create(0, 1, 8 << 20, 2048), "");
    line("StartChn ring", simple(5, 0, 1), "");
    MI_SYS_ChnPort_t port = { 0x20, 0, 1, 0 };
    line("SetChnOutputPortDepth", MI_SYS_SetChnOutputPortDepth(0, &port, 2, 3), "");
    unsigned hp[3] = { 0, 1, 0 };
    int r = call(0xf, hp, 12);
    line("GetRingPoolHandle", r, hp[2] ? "handle" : "no handle");
    struct { unsigned handle, pad; unsigned long long phy; unsigned size, pad2; } ri = { hp[2] };
    r = call(0xe, &ri, 0x18);
    char s[64];
    snprintf(s, sizeof s, "size=%u", ri.size);
    line("RingPool_GetRingPoolInfo", r, s);
    void *ring = 0;
    if (r || MI_SYS_Mmap(ri.phy, ri.size, &ring, 0)) { line("ring mapping", -2, ""); return 1; }
    ring_picture("ring decode", 1, &goodpad, ring, ri.phy);
    ring_picture("ring decode other padded", 1, &hangpad, ring, ri.phy);
    ring_picture("ring decode not a JPEG", 1, &junk, ring, ri.phy);
    ring_picture("ring decode other unpadded", 1, &hang, ring, ri.phy);
    ring_picture("ring decode after it", 1, &goodpad, ring, ri.phy);
    { struct { struct chn at; unsigned len, pad; struct stream s; int ms, pad2; } g = { { 0, 1 }, 4096, 0, { 0 }, 100 };
      struct { struct chn at; struct stream s; } p = { { 0, 1 } };
      line("GetStreamBuf to drop", call(9, &g, 0x40), "");
      p.s = g.s;
      line("DropStreamBuf it", call(0xb, &p, 0x30), "");
      g.s.phy = 0;
      line("GetStreamBuf after the drop", call(9, &g, 0x40), "");
      p.s = g.s;
      line("DropStreamBuf that", call(0xb, &p, 0x30), ""); }
    ring_picture("ring decode after the drops", 1, &goodpad, ring, ri.phy);
    { struct { struct chn at; struct stream s; } p = { { 0, 1 }, { 0, 0, 0x1234 } };
      line("PutStreamBuf wrong address", call(0xa, &p, 0x30), "");
      line("DropStreamBuf", call(0xb, &p, 0x30), ""); }
    { struct { struct chn at; unsigned len, pad; struct stream s; int ms, pad2; } g = { { 0, 1 }, 16 << 20, 0, { 0 }, 0 };
      line("GetStreamBuf larger than the ring", call(9, &g, 0x40), ""); }
    status("GetChnStatus ring", 1);
    attr("GetChnAttr ring", 1);

    /* the device file */
    command("dumpbs usage", "dumpbs");
    command("dumpbs chn 9", "dumpbs 9 1 /tmp");
    command("dumpbs off", "dumpbs 1 0 /tmp");
    command("dumpfb off", "dumpfb 1 0 /tmp");
    command("dumpsb usage", "dumpsb");
    view("view");

    /* a second ring channel: GetStreamBuf's wait beside other calls, a wrong ring pool handle, PutStreamBuf's checks */
    line("CreateChn chn 2", create(0, 2, 6 << 20, 2048), "");
    line("StartChn chn 2", simple(5, 0, 2), "");
    unsigned hp2[3] = { 0, 2, 0 };
    call(0xf, hp2, 12);
    if (UNSAFE("RingPool_GetRingPoolInfo wrong handle")) {
        struct { unsigned handle, pad; unsigned long long phy; unsigned size, pad2; } bad = { hp2[2] + 4 };
        r = call(0xe, &bad, 0x18);
        snprintf(s, sizeof s, "size=%u", bad.size);
        line("RingPool_GetRingPoolInfo wrong handle", r, s);
    }
    struct { unsigned handle, pad; unsigned long long phy; unsigned size, pad2; } ri2 = { hp2[2] };
    void *ring2 = 0;
    if (call(0xe, &ri2, 0x18) || MI_SYS_Mmap(ri2.phy, ri2.size, &ring2, 0)) { line("ring 2 mapping", -2, ""); return 1; }
    { struct { struct chn at; unsigned len, pad; struct stream s; int ms, pad2; } g = { { 0, 2 }, 4096, 0, { 0 }, 100 };
      struct { struct chn at; struct stream s; } p = { { 0, 2 } };
      line("GetStreamBuf chn 2", call(9, &g, 0x40), "");
      unsigned at = g.s.phy - ri2.phy;
      if (at + 8192 > ri2.size) { line("ring 2 room", -2, ""); return 1; }
      memcpy((char *)ring2 + at, junk.va, 4096);   /* not a picture: each commit leaves the ring at its poll */
      memcpy((char *)ring2 + at + 4096, junk.va, 4096);
      MI_SYS_FlushInvCache((char *)ring2 + at, 8192);
      p.s = g.s;
      p.s.content = 8192;
      line("PutStreamBuf beyond the reservation", call(0xa, &p, 0x30), "");
      p.s.content = 4096;
      line("PutStreamBuf in it", call(0xa, &p, 0x30), "");
      line("PutStreamBuf again", call(0xa, &p, 0x30), ""); }
    usleep(100000);
    status("GetChnStatus chn 2", 2);
    line("ring 2 full", fill(2, &goodpad, ring2, ri2.phy), "");
    wait_beside(2, 0, goodpad.len);
    MI_SYS_Munmap(ring2, ri2.size);
    line("StopChn chn 2", simple(6, 0, 2), "");
    line("DestroyChn chn 2", simple(3, 0, 2), "");

    realtime(&goodpad, w, h, frame);

    /* down again */
    line("StopChn ring", simple(6, 0, 1), "");
    line("ResetChn ring", simple(8, 0, 1), "");
    line("DestroyChn ring", simple(3, 0, 1), "");
    line("StopChn", simple(6, 0, 0), "");
    line("DestroyChn", simple(3, 0, 0), "");
    line("DestroyChn again", simple(3, 0, 0), "");
    line("DeInitDev", deinit(0), "");
    line("DeInitDev again", deinit(0), "");
    attr("GetChnAttr after DeInitDev", 0);
    line("CreateChn after DeInitDev", create(0, 2, 0, 8192), "");
    close(fd);
    fd = open(DEV, O_RDWR);
    attr("GetChnAttr after a close", 2);
    close(fd);
    return 0;
}
