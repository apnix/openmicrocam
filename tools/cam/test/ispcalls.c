/* The ISP's interface, one call a line: each /dev/mi_isp ioctl with good and wrong arguments — the reads and the
 * refusals on microcamd's own channel 0, channels of its own set up and taken down beside it (never started with a
 * frame), the zoom table on one of them, and the IQ API data on channel 0: every Get id the kernel takes, read twice
 * (an answer that changes between the two reads is printed as «live»), a few Sets of what was read, the IQ data
 * buffer — for ispcompare.py, which runs it on the stock mi_isp.ko and on microcam_isp.ko and compares the lines.
 * On both modules also: a frame-end callback registered from the kernel (ispfaults.ko in /tmp), the command protectport
 * on port 1 of microcamd's channel for half a second of frames, and the frames a channel with IQ version data and one
 * after it drop.
 * With OURS=1 it also makes the cases of ours alone, where the stock module would leak a channel or overrun its
 * buffer: a started and a bound channel destroyed, IQ data longer than its buffer, and the frames each channel drops
 * (through ispfaults.ko).
 * Prints «<call>: rc=<code> <what came back>»; addresses are left out, an IQ answer is printed as a CRC.
 * Its exit closes /dev/mi_isp, which leaves microcamd's device as it was (the module counts its openers).
 * usage: [OURS=1] ispcalls */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include "mi.h"

#define CHN	0	/* microcamd's */
#define MINE	5	/* ours */
#define MINE2	6
#define NV12	0xb
#define PROC	"/proc/mi_modules/mi_isp/mi_isp0"

static int fd, ours;

/* the MI ioctl: the payload behind {len, pad, ptr} (mi-user-abi.md §3.1); the result code, or -1 */
static int call(int nr, void *p, unsigned len, int rw)
{
    struct { unsigned len, pad; unsigned long long ptr; } w = { len, 0, (unsigned)(unsigned long)p };
    int r = ioctl(fd, ((rw ? 3u : 1u) << 30) | (len << 16) | ('i' << 8) | nr, &w);
    return r == -1 ? -1 : r;
}

static void line(const char *what, int rc, const char *more)
{
    printf("%s: rc=%08x%s%s\n", what, rc, *more ? " " : "", more);
    fflush(stdout);
}

/* a call with `n` payload words, `show` words of the answer printed when it succeeded; `rw` for the ioctls that
 * answer in the payload, 2 for the answer printed on a refusal too */
static int words(const char *what, int nr, const unsigned *in, int n, int show, int rw)
{
    unsigned p[32] = { 0 };
    char s[300] = "", *e = s;
    int r, i;

    memcpy(p, in, n * 4);
    r = call(nr, p, n * 4, rw);
    for (i = n - show; (!r || rw == 2) && i < n && e < s + sizeof s - 12; i++)
        e += sprintf(e, "%s%x", e == s ? "" : " ", p[i]);
    line(what, r, s);
    return r;
}

static unsigned crc32(const unsigned char *p, unsigned n)
{
    unsigned c = ~0u;

    while (n--) {
        c ^= *p++;
        for (int k = 0; k < 8; k++)
            c = c & 1 ? (c >> 1) ^ 0xedb88320 : c >> 1;
    }
    return ~c;
}

/* an IQ API call: the 0x18-byte header and the data's user address (spec §5.2) */
static int iq(int set, unsigned chn, unsigned id, void *data, unsigned len)
{
    unsigned p[7] = { 0x18, len, id, chn, 0, 0, (unsigned)(unsigned long)data };
    return call(set ? 0x10 : 0x11, p, sizeof p, 0);
}

/* the Get ids the kernel takes and their sizes (isp-3-iq-api.md §2); 0x2e14 (it switches the ISP's output picture on)
 * and 0x2e18 (a sensor register over I2C) are left out */
static const struct { unsigned id, len; } gets[] = {
    { 0x1001, 12 }, { 0x1002, 4 }, { 0x1003, 4 }, { 0x1004, 4 }, { 0x1005, 76 }, { 0x1006, 76 }, { 0x1007, 76 },
    { 0x1008, 26120 }, { 0x1009, 17416 }, { 0x100a, 416 }, { 0x100b, 28 }, { 0x100c, 488 }, { 0x100d, 144 },
    { 0x100e, 2116 }, { 0x100f, 588 }, { 0x1010, 588 }, { 0x1011, 280 }, { 0x1012, 4904 }, { 0x1013, 348 },
    { 0x1014, 144 }, { 0x1015, 144 }, { 0x1016, 1640 }, { 0x1017, 756 }, { 0x1018, 4940 }, { 0x1019, 756 },
    { 0x101b, 400 }, { 0x101c, 416 }, { 0x101d, 28 }, { 0x101e, 960 }, { 0x101f, 12 }, { 0x1021, 592 },
    { 0x1022, 4 }, { 0x1023, 1536 }, { 0x1024, 8 }, { 0x1027, 24 }, { 0x1028, 8336 }, { 0x1029, 148 },
    { 0x102a, 148 }, { 0x102b, 1164 }, { 0x102c, 26 }, { 0x102d, 2492 }, { 0x102e, 776 }, { 0x102f, 32 },
    { 0x1030, 28 }, { 0x1031, 1572 }, { 0x1032, 36 }, { 0x1033, 26192 }, { 0x1034, 1548 }, { 0x1035, 3900 },
    { 0x1036, 1028 }, { 0x1037, 416 }, { 0x1038, 264 }, { 0x1039, 1 }, { 0x103c, 152 },
    { 0x1401, 520 }, { 0x1402, 572 }, { 0x1403, 8 }, { 0x1404, 4 }, { 0x1405, 16 }, { 0x1406, 4 }, { 0x1407, 132 },
    { 0x1408, 40 }, { 0x1409, 32 }, { 0x140a, 260 }, { 0x140b, 260 }, { 0x140c, 4 }, { 0x140d, 3076 },
    { 0x140e, 4 }, { 0x140f, 296 }, { 0x1410, 8 }, { 0x1411, 132 }, { 0x1412, 16 }, { 0x1413, 16 }, { 0x1414, 12 },
    { 0x1415, 8 }, { 0x1416, 660 }, { 0x1417, 14 }, { 0x1418, 12 }, { 0x1419, 12 },
    { 0x1801, 24 }, { 0x1802, 1464 }, { 0x1803, 52 }, { 0x1804, 44 }, { 0x1806, 4 }, { 0x1807, 12 },
    { 0x1808, 12 }, { 0x1809, 12 },
    { 0x1c01, 8 }, { 0x1c02, 128 }, { 0x1c03, 84 }, { 0x1c04, 52 }, { 0x1c05, 3 }, { 0x1c06, 4 }, { 0x1c07, 12 },
    { 0x1c08, 28 }, { 0x1c09, 40 }, { 0x1c29, 16 }, { 0x1c2a, 8 }, { 0x1c2b, 272 }, { 0x1c2c, 8 }, { 0x1c2d, 24 },
    { 0x1c2e, 8 }, { 0x1c2f, 6 }, { 0x1c30, 8 },
    { 0x2802, 4 }, { 0x2803, 8 }, { 0x2c03, 84 }, { 0x2c04, 23044 }, { 0x2c05, 34560 }, { 0x2c06, 80 },
    { 0x2e01, 46088 }, { 0x2e02, 256 }, { 0x2e03, 256 }, { 0x2e04, 108 }, { 0x2e05, 65 }, { 0x2e07, 34568 },
    { 0x2e09, 41 }, { 0x2e0b, 4 }, { 0x2e0c, 12 }, { 0x2e0d, 7168 }, { 0x2e0e, 20 }, { 0x2e0f, 140 },
    { 0x2e10, 52 }, { 0x2e11, 8 }, { 0x2e12, 10 }, { 0x2e13, 16 }, { 0x2e15, 4 }, { 0x2e17, 24 },
    { 0x2e19, 34568 }, { 0x2e1a, 8 }, { 0x2e1e, 512 }, { 0x2e20, 16 }, { 0x2e22, 8 }, { 0x2e23, 8 },
    { 0x2e24, 3 }, { 0x2e25, 4 }, { 0x2e26, 12 }, { 0x2e27, 28 }, { 0x2e28, 40 },
    { 0x3000, 4 }, { 0x3001, 4 }, { 0x3002, 100 }, { 0x3003, 4 },
};

static unsigned char a[0xb800], b[0xb800];

static void iq_get(unsigned id, unsigned len)
{
    char what[40], s[100];
    int r1, r2;

    sprintf(what, "IQ get %04x", id);
    memset(a, 0, len);
    memset(b, 0, len);
    r1 = iq(0, CHN, id, a, len);
    usleep(60000);      /* more than a frame: statistics and the exposure of the moment change between the reads */
    r2 = iq(0, CHN, id, b, len);
    if (r1 != r2)
        sprintf(s, "then %08x", r2);
    else if (!r1 && id == 0x2e05)   /* the exposure the 3A runs now: shutter, sensor gain, ISP gain, luma */
        sprintf(s, "scene shutter %u gain %u/%u luma %u", *(unsigned *)(a + 0x18), *(unsigned *)(a + 0x1c),
                *(unsigned *)(a + 0x20), *(unsigned *)(a + 0x30));
    else if (!r1 && id == 0x2e09)   /* the white-balance gains the 3A runs now */
        sprintf(s, "scene gains %u %u %u", *(unsigned *)(a + 0xc), *(unsigned *)(a + 0x10), *(unsigned *)(a + 0x14));
    else if (memcmp(a, b, len))
        strcpy(s, "live");
    else
        sprintf(s, "crc %08x", crc32(a, len));
    line(what, r1, s);
}

/* a Set of what a Get read, then the Get again: the same bytes */
static void iq_same(unsigned id, unsigned len)
{
    char what[40], s[40];
    int r;

    sprintf(what, "IQ set %04x as read", id);
    memset(a, 0, len);
    iq(0, CHN, id, a, len);
    r = iq(1, CHN, id, a, len);
    memset(b, 0, len);
    iq(0, CHN, id, b, len);
    sprintf(s, "%s", memcmp(a, b, len) ? "changed" : "same");
    line(what, r, s);
}

/* a line of text from a command or a file, without its newline */
static void first_line(const char *cmd, char *s, int n)
{
    FILE *p = popen(cmd, "r");

    *s = 0;
    if (p && fgets(s, n, p))
        s[strcspn(s, "\n")] = 0;
    if (p)
        pclose(p);
}

/* ispfaults.ko loaded with `arg`: its result, then unloaded */
static void faults(const char *what, const char *arg)
{
    char c[160], s[170];
    int r;

    snprintf(c, sizeof c, "insmod /tmp/ispfaults.ko %s", arg);
    r = system(c);
    first_line("cat /sys/module/ispfaults/parameters/result", s, sizeof s);
    (void)!system("rmmod ispfaults");
    line(what, r, s);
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

static void command(const char *what, const char *cmd)
{
    int f = open(PROC, O_WRONLY), r = f < 0 ? -1 : write(f, cmd, strlen(cmd));
    char s[32];

    snprintf(s, sizeof s, "wrote %d", r);
    line(what, 0, s);
    if (f >= 0)
        close(f);
}

/* port 1's frames for `ms`, each given back at once; the addresses of the buffers they came in, `n` at most */
static int port1_frames(unsigned ms, unsigned long long *pa, int n)
{
    MI_SYS_ChnPort_t cp = { E_MI_MODULE_ID_ISP, 0, CHN, 1 };
    MI_SYS_BufInfo_t b;
    MI_SYS_BUF_HANDLE hd;
    int got = 0, k, i;

    for (i = 0; i < (int)ms / 5; i++) {
        memset(&b, 0, sizeof b);
        if (MI_SYS_ChnOutputPortGetBufPa(&cp, &b, &hd)) {
            usleep(5000);
            continue;
        }
        for (k = 0; k < got && pa[k] != b.stFrameData.phyAddr[0]; k++)
            ;
        if (k == got && got < n)
            pa[got++] = b.stFrameData.phyAddr[0];
        MI_SYS_ChnOutputPortPutBufPa(hd);
    }
    return got;
}

/* the windows mi_sys was asked for since the kernel log had `from` of its lines: how many, and how many of them start
 * at one of the buffers in `pa` (both the CPU's bus addresses) */
static int windows(int from, const unsigned long long *pa, int n, int *at)
{
    FILE *p = popen("dmesg", "r");
    char l[300], *m;
    unsigned long long start;
    int i = 0, k;

    *at = 0;
    while (p && fgets(l, sizeof l, p)) {
        if (!(m = strstr(l, "miu_number:0,start:0x")) || i++ < from)
            continue;
        start = strtoull(m + 21, 0, 16);
        for (k = 0; k < n && start != pa[k]; k++)
            ;
        *at += k < n;
    }
    if (p)
        pclose(p);
    return i - from;
}

/* protectport on port 1 of microcamd's channel for half a second of frames: the windows each frame asks mi_sys for and
 * where, and none once it is off */
static void protect_case(void)
{
    MI_SYS_ChnPort_t cp = { E_MI_MODULE_ID_ISP, 0, CHN, 1 };
    unsigned long long pa[16];
    char s[160];
    int n, from, asked, at, errs;

    words("protect SetOutputPortParam 0 port 1", 0xa, (unsigned[]){ 0, CHN, 1, 0, 640 | 360 << 16, NV12 }, 6, 0, 0);
    words("protect EnableOutputPort 0 port 1", 0xc, (unsigned[]){ 0, CHN, 1 }, 3, 0, 0);
    line("protect SetChnOutputPortDepth", MI_SYS_SetChnOutputPortDepth(0, &cp, 1, 3), "");
    n = port1_frames(300, pa, 16);
    line("protect port 1 frames", 0, n ? "frames" : "no frame");
    from = logged("miu_number:0,start:0x");
    errs = logged("isp: chn 0 port 1 window");
    command("protectport on", "protectport 0 1 0x23 1");
    n += port1_frames(500, pa + n, 16 - n);
    command("protectport off", "protectport 0 1 0x23 0");
    n += port1_frames(200, pa + n, 16 - n);
    asked = windows(from, pa, n, &at);
    snprintf(s, sizeof s, "windows %s, %s at port 1's buffers; the MIU driver refused %d", asked ? "asked" : "none",
             asked && at == asked ? "all" : "not all", logged("isp: chn 0 port 1 window") - errs);
    line("protect on", 0, s);
    from = logged("miu_number:0,start:0x");
    port1_frames(300, pa, 0);
    snprintf(s, sizeof s, "windows %d", windows(from, pa, 0, &at));
    line("protect off", 0, s);
    line("protect SetChnOutputPortDepth 0", MI_SYS_SetChnOutputPortDepth(0, &cp, 0, 3), "");
    words("protect DisableOutputPort 0 port 1", 0xd, (unsigned[]){ 0, CHN, 1 }, 3, 0, 0);
}

/* a channel with IQ version data, then one without: the parameter after, and on ours the frames each drops before its
 * first output */
static void drop_case(void)
{
    const char *param = access("/sys/module/microcam_isp", F_OK) ? "/sys/module/mi_isp/parameters/g_u32DefaultDropNum"
                                                                  : "/sys/module/microcam_isp/parameters/g_u32DefaultDropNum";
    unsigned attr[22] = { 0, MINE, 1 << 4, 1, 4, 0x01020304 };
    char c[160], was[20], s[20];

    snprintf(c, sizeof c, "cat %s", param);
    first_line(c, was, sizeof was);
    snprintf(c, sizeof c, "echo 7 > %s", param);
    line("drop parameter set 7", system(c), "");
    words("drop CreateChannel with IQ version", 2, attr, 22, 0, 0);
    attr[1] = MINE2;
    attr[2] = 1 << 5;
    attr[3] = attr[4] = attr[5] = 0;
    words("drop CreateChannel without", 2, attr, 22, 0, 0);
    snprintf(c, sizeof c, "cat %s", param);
    first_line(c, s, sizeof s);
    line("drop parameter after", 0, s);
    if (ours)
        faults("ours drop frames before the first output", "skips=5,6");
    words("drop DestroyChannel with IQ version", 3, (unsigned[]){ 0, MINE }, 2, 0, 0);
    words("drop DestroyChannel without", 3, (unsigned[]){ 0, MINE2 }, 2, 0, 0);
    snprintf(c, sizeof c, "echo %s > %s", was, param);
    line("drop parameter back", system(c), "");
}

/* the channels the device counts, from its view */
static void chns(const char *what)
{
    char s[120];
    unsigned d, n;

    first_line("timeout -t 8 cat " PROC " | grep -A1 CreChnNum | tail -1", s, sizeof s);
    snprintf(s, sizeof s, "%u", sscanf(s, "%u %u", &d, &n) == 2 ? n : 999);
    line(what, 0, s);
}

/* a call on /dev/mi_scl, whose channel is the bound consumer */
static int scl(int nr, unsigned *p, unsigned n)
{
    int f = open("/dev/mi_scl", O_RDWR), r;
    struct { unsigned len, pad; unsigned long long ptr; } w = { n * 4, 0, (unsigned)(unsigned long)p };

    if (f < 0)
        return -1;
    r = ioctl(f, (3u << 30) | (n * 4 << 16) | ('i' << 8) | nr, &w);
    close(f);
    return r;
}

#define SCL_DEV	1	/* microcamd's frame-mode scaler device */
#define SCL_CHN	9	/* ours on it */

/* a started channel and a bound one destroyed: refused, kept as it is, and destroyed once stopped and unbound; the
 * device's count back as before */
static void busy_case(void)
{
    MI_SYS_ChnPort_t src = { E_MI_MODULE_ID_ISP, 0, MINE, 1 }, dst = { E_MI_MODULE_ID_SCL, SCL_DEV, SCL_CHN, 0 };
    unsigned attr[22] = { 0, MINE, 1 << 4 };

    chns("ours busy channels before");
    words("ours busy CreateChannel", 2, attr, 22, 0, 0);
    line("ours busy consumer's CreateDevice", scl(0, (unsigned[]){ SCL_DEV, 8 }, 2), "");
    line("ours busy CreateChannel consumer", scl(2, (unsigned[]){ SCL_DEV, SCL_CHN, 0 }, 3), "");
    words("ours busy SetChnParam mirror", 6, (unsigned[]){ 0, MINE, 0, 0, 1, 0 }, 6, 0, 0);
    words("ours busy StartChannel", 8, (unsigned[]){ 0, MINE }, 2, 0, 0);
    words("ours busy DestroyChannel started", 3, (unsigned[]){ 0, MINE }, 2, 0, 0);
    words("ours busy GetChnParam started", 7, (unsigned[]){ 0, MINE, 9, 9, 9, 9 }, 6, 4, 1);
    words("ours busy StopChannel", 9, (unsigned[]){ 0, MINE }, 2, 0, 0);
    line("ours busy bind port 1", MI_SYS_BindChnPort2(0, &src, &dst, 30, 30, E_MI_SYS_BIND_TYPE_FRAME_BASE, 0), "");
    words("ours busy DestroyChannel bound", 3, (unsigned[]){ 0, MINE }, 2, 0, 0);
    words("ours busy GetChnParam bound", 7, (unsigned[]){ 0, MINE, 9, 9, 9, 9 }, 6, 4, 1);
    line("ours busy unbind port 1", MI_SYS_UnBindChnPort(0, &src, &dst), "");
    words("ours busy DestroyChannel", 3, (unsigned[]){ 0, MINE }, 2, 0, 0);
    line("ours busy DestroyChannel consumer", scl(3, (unsigned[]){ SCL_DEV, SCL_CHN }, 2), "");
    chns("ours busy channels after");
}

/* IQ data longer than the buffer it goes through: refused before a byte is copied, the next IQ call as before */
static void long_iq_case(void)
{
    static unsigned char big[0x14100];
    unsigned p[2] = { 4096, 0 }, uva;

    line("ours IQ get longer than the bounce buffer", iq(0, CHN, 0x1005, big, 0x14001), "");
    line("ours IQ set longer than the bounce buffer", iq(1, CHN, 0x1005, big, 0x14001), "");
    line("ours Alloc_IQDataBuf", call(0xe, p, 8, 1), "");
    uva = p[1];
    if (uva) {
        line("ours IQ get longer than the data buffer", iq(0, CHN, 0x1005, (void *)uva, 4097), "");
        line("ours IQ set longer than the data buffer", iq(1, CHN, 0x1005, (void *)uva, 4097), "");
        words("ours Free_IQDataBuf", 0xf, (unsigned[]){ uva, 0 }, 2, 0, 0);
    }
    line("ours IQ get after", iq(0, CHN, 0x1005, a, 76), "");
}

int main(void)
{
    unsigned attr[22] = { 0 }, zoom[3][3], uva;
    unsigned short *z;
    int i, r;

    ours = getenv("OURS") && atoi(getenv("OURS"));
    MI_SYS_Init(0);
    fd = open("/dev/mi_isp", O_RDWR);
    if (fd < 0) {
        perror("/dev/mi_isp");
        return 1;
    }

    /* the device: microcamd's is there */
    words("CreateDevice dev 1", 0, (unsigned[]){ 1, 1 }, 2, 0, 0);
    words("CreateDevice dev 0 again", 0, (unsigned[]){ 0, 1 }, 2, 0, 0);
    words("DestroyDevice dev 1", 1, (unsigned[]){ 1 }, 1, 0, 0);
    words("DestroyDevice with channels", 1, (unsigned[]){ 0 }, 1, 0, 0);

    /* microcamd's channel: the reads, and the refusals that change nothing */
    words("GetChnParam 0", 7, (unsigned[]){ 0, CHN, 0, 0, 0, 0 }, 6, 4, 1);
    words("GetInputPortCrop 0", 5, (unsigned[]){ 0, CHN, 0, 0 }, 4, 2, 1);
    for (i = 0; i < 4; i++) {
        char w[40];
        sprintf(w, "GetOutputPortParam 0 port %d", i);
        words(w, 0xb, (unsigned[]){ 0, CHN, i, 0, 0, 0 }, 6, 3, 1);
    }
    words("GetChnParam dev 1", 7, (unsigned[]){ 1, CHN, 0, 0, 0, 0 }, 6, 4, 1);
    words("GetChnParam chn 32", 7, (unsigned[]){ 0, 32, 0, 0, 0, 0 }, 6, 4, 1);
    words("GetChnParam absent", 7, (unsigned[]){ 0, 9, 0x11, 0x22, 0x33, 0x44 }, 6, 4, 2);
    words("GetInputPortCrop absent", 5, (unsigned[]){ 0, 9, 0x10001, 0x20002 }, 4, 2, 2);
    words("SetChnParam started", 6, (unsigned[]){ 0, CHN, 0, 0, 0, 0 }, 6, 0, 0);
    words("SetChnParam nr3d 8", 6, (unsigned[]){ 0, CHN, 0, 8, 0, 0 }, 6, 0, 0);
    words("SetChnParam mirror 2", 6, (unsigned[]){ 0, CHN, 0, 1, 2, 0 }, 6, 0, 0);
    words("SetChnParam flip 2", 6, (unsigned[]){ 0, CHN, 0, 1, 0x200, 0 }, 6, 0, 0);
    words("SetChnParam rot 4", 6, (unsigned[]){ 0, CHN, 0, 1, 0, 4 }, 6, 0, 0);
    words("SetChnParam hdr 5", 6, (unsigned[]){ 0, CHN, 5, 1, 0, 0 }, 6, 0, 0);
    words("SetChnParam rot without 3DNR", 6, (unsigned[]){ 0, CHN, 0, 0, 0, 1 }, 6, 0, 0);
    words("SetChnParam flip without 3DNR", 6, (unsigned[]){ 0, CHN, 0, 0, 0x100, 0 }, 6, 0, 0);
    words("SetChnParam absent", 6, (unsigned[]){ 0, 9, 0, 0, 0, 0 }, 6, 0, 0);
    words("StartChannel 0 again", 8, (unsigned[]){ 0, CHN }, 2, 0, 0);
    words("StartChannel absent", 8, (unsigned[]){ 0, 9 }, 2, 0, 0);
    words("StopChannel absent", 9, (unsigned[]){ 0, 9 }, 2, 0, 0);
    words("SetOutputPortParam port 3", 0xa, (unsigned[]){ 0, CHN, 3, 0, 0, 0 }, 6, 0, 0);
    words("EnableOutputPort port 3", 0xc, (unsigned[]){ 0, CHN, 3 }, 3, 0, 0);
    words("EnableOutputPort 0 again", 0xc, (unsigned[]){ 0, CHN, 0 }, 3, 0, 0);
    words("DisableOutputPort port 3", 0xd, (unsigned[]){ 0, CHN, 3 }, 3, 0, 0);
    words("DisableOutputPort absent", 0xd, (unsigned[]){ 0, 9, 0 }, 3, 0, 0);
    words("SkipFrame 0 none", 0x14, (unsigned[]){ 0, CHN, 0 }, 3, 0, 0);
    words("SkipFrame dev 1", 0x14, (unsigned[]){ 1, CHN, 0 }, 3, 0, 0);
    words("SkipFrame absent", 0x14, (unsigned[]){ 0, 9, 3 }, 3, 0, 0);
    words("DestroyChannel dev 1", 3, (unsigned[]){ 1, CHN }, 2, 0, 0);
    words("DestroyChannel absent", 3, (unsigned[]){ 0, 9 }, 2, 0, 0);
    words("DestroyChannel chn 32", 3, (unsigned[]){ 0, 32 }, 2, 0, 0);

    /* a channel of ours: created, set, read back, its ports, and taken down; never started with a frame */
    attr[0] = 0;
    attr[1] = MINE;
    attr[2] = 1 << 4;
    words("CreateChannel chn 32", 2, (unsigned[]){ 0, 32 }, 2, 0, 0);
    attr[1] = MINE;
    words("CreateChannel mine", 2, attr, 22, 0, 0);
    words("CreateChannel mine again", 2, attr, 22, 0, 0);
    words("GetChnParam mine", 7, (unsigned[]){ 0, MINE, 9, 9, 9, 9 }, 6, 4, 1);
    words("SetChnParam mine 3DNR 2 mirror", 6, (unsigned[]){ 0, MINE, 0, 2, 1, 0 }, 6, 0, 0);
    words("SetChnParam mine rot 1", 6, (unsigned[]){ 0, MINE, 0, 1, 0, 1 }, 6, 0, 0);
    words("SetChnParam mine flip hdr 4", 6, (unsigned[]){ 0, MINE, 4, 7, 0x100, 3 }, 6, 0, 0);
    words("GetChnParam mine set", 7, (unsigned[]){ 0, MINE, 0, 0, 0, 0 }, 6, 4, 1);
    words("SetChnParam mine plain", 6, (unsigned[]){ 0, MINE, 0, 0, 0, 0 }, 6, 0, 0);
    words("SetInputPortCrop mine no size", 4, (unsigned[]){ 0, MINE, 0x00030005, 0x00000020 }, 4, 0, 0);
    words("GetInputPortCrop mine", 5, (unsigned[]){ 0, MINE, 0, 0 }, 4, 2, 1);
    words("SetInputPortCrop mine", 4, (unsigned[]){ 0, MINE, 0x00030005, 0x00110021 }, 4, 0, 0);
    words("GetInputPortCrop mine set", 5, (unsigned[]){ 0, MINE, 0, 0 }, 4, 2, 1);
    for (i = 0; i < 3; i++) {
        char w[60];
        sprintf(w, "SetOutputPortParam mine port %d odd", i);
        words(w, 0xa, (unsigned[]){ 0, MINE, i, 0x00030001, 0x00330065, 0xb }, 6, 0, 0);
        sprintf(w, "GetOutputPortParam mine port %d", i);
        words(w, 0xb, (unsigned[]){ 0, MINE, i, 0, 0, 0 }, 6, 3, 1);
        sprintf(w, "SetOutputPortParam mine port %d format 5", i);
        words(w, 0xa, (unsigned[]){ 0, MINE, i, 0, 0x00100010, 5 }, 6, 0, 0);
        sprintf(w, "GetOutputPortParam mine port %d again", i);
        words(w, 0xb, (unsigned[]){ 0, MINE, i, 0, 0, 0 }, 6, 3, 1);
    }
    words("EnableOutputPort mine port 2 alone", 0xc, (unsigned[]){ 0, MINE, 2 }, 3, 0, 0);
    words("EnableOutputPort mine port 1", 0xc, (unsigned[]){ 0, MINE, 1 }, 3, 0, 0);
    words("EnableOutputPort mine port 2", 0xc, (unsigned[]){ 0, MINE, 2 }, 3, 0, 0);
    words("EnableOutputPort mine port 2 again", 0xc, (unsigned[]){ 0, MINE, 2 }, 3, 0, 0);
    words("StartChannel mine", 8, (unsigned[]){ 0, MINE }, 2, 0, 0);
    words("SetChnParam mine started", 6, (unsigned[]){ 0, MINE, 0, 1, 0, 0 }, 6, 0, 0);
    words("StopChannel mine", 9, (unsigned[]){ 0, MINE }, 2, 0, 0);
    words("StopChannel mine again", 9, (unsigned[]){ 0, MINE }, 2, 0, 0);
    words("DisableOutputPort mine port 2", 0xd, (unsigned[]){ 0, MINE, 2 }, 3, 0, 0);
    words("DisableOutputPort mine port 1", 0xd, (unsigned[]){ 0, MINE, 1 }, 3, 0, 0);
    words("DisableOutputPort mine port 1 again", 0xd, (unsigned[]){ 0, MINE, 1 }, 3, 0, 0);
    words("SkipFrame mine", 0x14, (unsigned[]){ 0, MINE, 4 }, 3, 0, 0);

    /* the zoom table on our channel */
    z = (unsigned short *)zoom;
    for (i = 0; i < 3; i++) {
        z[i * 5 + 0] = 16 * i;
        z[i * 5 + 1] = 8 * i;
        z[i * 5 + 2] = 640 - 32 * i;
        z[i * 5 + 3] = 360 - 16 * i;
        z[i * 5 + 4] = 0;
    }
    words("LoadPortZoomTable no table", 0x15, (unsigned[]){ 0, MINE, 3, 0 }, 4, 0, 0);
    words("LoadPortZoomTable absent", 0x15, (unsigned[]){ 0, 9, 3, (unsigned)(unsigned long)zoom }, 4, 0, 0);
    words("LoadPortZoomTable mine", 0x15, (unsigned[]){ 0, MINE, 3, (unsigned)(unsigned long)zoom }, 4, 0, 0);
    words("StopPortZoom mine idle", 0x17, (unsigned[]){ 0, MINE }, 2, 0, 0);
    words("StartPortZoom mine outside", 0x16, (unsigned[]){ 0, MINE, 0, 3, 0 }, 5, 0, 0);
    words("StartPortZoom mine", 0x16, (unsigned[]){ 0, MINE, 2, 0, 7 }, 5, 0, 0);
    words("GetPortCurZoomAttr mine", 0x18, (unsigned[]){ 0, MINE, 9, 9, 9 }, 5, 3, 1);
    words("StartPortZoom mine running", 0x16, (unsigned[]){ 0, MINE, 0, 1, 0 }, 5, 0, 0);
    words("LoadPortZoomTable mine running", 0x15, (unsigned[]){ 0, MINE, 3, (unsigned)(unsigned long)zoom }, 4, 0, 0);
    words("StopPortZoom mine", 0x17, (unsigned[]){ 0, MINE }, 2, 0, 0);
    words("StopPortZoom mine stopped", 0x17, (unsigned[]){ 0, MINE }, 2, 0, 0);
    words("LoadPortZoomTable mine stopped", 0x15, (unsigned[]){ 0, MINE, 2, (unsigned)(unsigned long)zoom }, 4, 0, 0);
    words("GetPortCurZoomAttr mine after", 0x18, (unsigned[]){ 0, MINE, 9, 9, 9 }, 5, 3, 1);

    /* the in-kernel callbacks: only the refusals (a registered function from here would run in the interrupt) */
    words("CallBackTask_Register mode 1", 0x12, (unsigned[]){ 0, 0, 1, 0, 0, 0, 0, 0 }, 8, 0, 0);
    words("CallBackTask_Register irq 2", 0x12, (unsigned[]){ 0, 0, 0, 2, 0, 0, 0, 0 }, 8, 0, 0);
    words("CallBackTask_Register dev 1", 0x12, (unsigned[]){ 1, 0, 0, 0, 0, 0, 0, 0 }, 8, 0, 0);
    words("CallBackTask_Unregister none", 0x13, (unsigned[]){ 0, 0, 0, 1, 0x1234, 0, 0, 0 }, 8, 0, 0);
    words("CallBackTask_Unregister irq 2", 0x13, (unsigned[]){ 0, 0, 0, 2, 0, 0, 0, 0 }, 8, 0, 0);
    faults("kernel callback", "event=1");

    /* two instances, the second one a channel that exists */
    attr[1] = MINE2;
    attr[2] = 1;
    words("CreateChannel second", 2, attr, 22, 0, 0);
    attr[1] = MINE;
    attr[2] = 3;
    words("DestroyChannel mine", 3, (unsigned[]){ 0, MINE }, 2, 0, 0);
    words("CreateChannel two over second", 2, attr, 22, 0, 0);
    words("GetChnParam two over second", 7, (unsigned[]){ 0, MINE, 9, 9, 9, 9 }, 6, 4, 1);
    words("DestroyChannel second", 3, (unsigned[]){ 0, MINE2 }, 2, 0, 0);
    words("CreateChannel two", 2, attr, 22, 0, 0);
    words("GetChnParam two", 7, (unsigned[]){ 0, MINE, 9, 9, 9, 9 }, 6, 4, 1);
    words("DestroyChannel two", 3, (unsigned[]){ 0, MINE }, 2, 0, 0);
    words("DestroyChannel two again", 3, (unsigned[]){ 0, MINE }, 2, 0, 0);

    protect_case();
    drop_case();
    if (ours) {
        busy_case();
        long_iq_case();
    }

    /* the IQ API data on microcamd's channel */
    for (i = 0; i < (int)(sizeof gets / sizeof *gets); i++)
        iq_get(gets[i].id, gets[i].len);
    iq_same(0x1005, 76);
    iq_same(0x100a, 416);
    iq_same(0x1012, 4904);
    line("IQ get chn 32", iq(0, 32, 0x1005, a, 76), "");
    line("IQ set chn 32", iq(1, 32, 0x1005, a, 76), "");
    line("IQ get unknown id", iq(0, CHN, 0x1fff, a, 16), "");
    line("IQ get short", iq(0, CHN, 0x1005, a, 8), "");
    {
        unsigned p[2] = { 4096, 0 };
        r = call(0xe, p, 8, 1);
        uva = p[1];
        line("Alloc_IQDataBuf", r, uva ? "mapped" : "none");
        if (!r && uva) {
            memset((void *)uva, 0, 76);
            r = iq(0, CHN, 0x1005, (void *)uva, 76);
            iq(0, CHN, 0x1005, a, 76);
            line("IQ get into the data buffer", r, memcmp((void *)uva, a, 76) ? "differs" : "same as copied");
            r = iq(1, CHN, 0x1005, (void *)uva, 76);
            line("IQ set from the data buffer", r, "");
            words("Free_IQDataBuf", 0xf, (unsigned[]){ uva, 0 }, 2, 0, 0);
        }
        words("Free_IQDataBuf unknown", 0xf, (unsigned[]){ 0x1000, 0 }, 2, 0, 0);
    }
    close(fd);
    return 0;
}
