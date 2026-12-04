/* The display's interface, one call a line: each /dev/mi_disp ioctl with good and wrong arguments, frames fed into
 * input port 0 and the pace DISP takes them at, the device file's view and commands — for dispcompare.py, which runs it
 * on the stock mi_disp.ko and on microcam_disp.ko and compares the lines. Prints «<call>: rc=<code> <what came back>».
 * Device 0 is driven at HDMI 1080P60 with nothing on the HDMI port; microcamd does not use DISP without a monitor, and
 * the tester's close takes the module down as it found it. A META frame comes from the decoder: channel 0 in mhal-buffer
 * mode bound to input port 0, fed the stream named on the command line, for the dump of such a frame. Left out, as they drive hardware this board has not or
 * that microcamd's own pipeline shares: BT656 / BT1120 panels, VGA and CVBS outputs, 90° / 270° rotation (SRAM shared
 * with the scaler), the write-back DMA started.
 * Calls marked UNSAFE break the stock module (a call without its payload and call 0xc, which has no handler, read memory
 * that is not there, spec §4.7; SetVideoLayerAttr on a layer not bound stops the kernel in mhal; a dump directory past 52
 * characters is copied over the port's fields): with STOCK=1 in the environment they are not made, their line says
 * «skipped».
 * usage: [STOCK=1] dispcalls <meta.h264: 1920x1080, Y 50 in rows 0-511 and 200 below, U 90, V 170, an AUD before each picture> */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include "mi.h"

#define DEV "/dev/mi_disp"
#define PROC "/proc/mi_modules/mi_disp/mi_disp0"
#define T1080P60 16
#define HDMI 5
#define NV12 11

static int fd, stock;

#define UNSAFE(what) (stock ? (line(what, 0, "skipped"), 0) : 1)

struct win { unsigned short x, y, w, h; };
struct pub { unsigned dev, bg, intf, timing; unsigned short sync[20]; };
struct lattr { unsigned layer; struct win win; unsigned w, h, fmt; };
struct pattr { unsigned layer, port; struct win win; unsigned short sw, sh; };

/* the MI ioctl on `f`: the payload behind {len, pad, ptr} (mi-user-abi.md §3.1), no wrapper when `p` is 0; the result
 * code, or -errno */
static int ioc(int f, int nr, void *p, unsigned len)
{
    struct { unsigned len, pad; unsigned long long ptr; } w = { len, 0, (unsigned)(unsigned long)p };
    int r = ioctl(f, (3u << 30) | (len << 16) | ('i' << 8) | nr, p ? &w : 0);
    return r == -1 ? -errno : r;
}

static int call(int nr, void *p, unsigned len)
{
    return ioc(fd, nr, p, len);
}

static void line(const char *what, int rc, const char *more)
{
    printf("%s: rc=%08x%s%s\n", what, rc, *more ? " " : "", more);
}

static int ids(int nr, unsigned a, unsigned b, unsigned c, int n)
{
    unsigned p[3] = { a, b, c };
    return call(nr, p, 4 * n);
}

#define ONE(what, nr, a)        line(what, ids(nr, a, 0, 0, 1), "")
#define TWO(what, nr, a, b)     line(what, ids(nr, a, b, 0, 2), "")
#define THREE(what, nr, a, b, c) line(what, ids(nr, a, b, c, 3), "")

/* a Get: the words that came back, when the call answered 0 */
static void words(const char *what, int nr, unsigned *p, unsigned len, int from, int n)
{
    char s[256] = "";
    int rc = call(nr, p, len);
    for (int i = from; !rc && i < from + n; i++) { char e[16]; snprintf(e, sizeof e, "%u ", p[i]); strcat(s, e); }
    line(what, rc, s);
}

static long long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

/* frames of `fmt` fed into DISP device 0 channel 0 for `ms`: how many were taken; `pattern`: NV12 frames whose top
 * half is Y 50, bottom half Y 200, grey colour */
static int feed_frames(unsigned fmt, int ms, int wait, int pattern)
{
    MI_SYS_ChnPort_t port = { E_MI_MODULE_ID_DISP, 0, 0, 0 };
    MI_SYS_BufConf_t conf;
    MI_SYS_BufInfo_t info;
    MI_SYS_BUF_HANDLE h;
    long long end = now_ms() + ms;
    int n = 0;

    memset(&conf, 0, sizeof conf);
    conf.eBufType = E_MI_SYS_BUFDATA_FRAME;
    conf.stFrameCfg.u16Width = 1920;
    conf.stFrameCfg.u16Height = 1080;
    conf.stFrameCfg.eFormat = fmt;
    while (now_ms() < end) {
        memset(&info, 0, sizeof info);
        if (MI_SYS_ChnInputPortGetBufPa(&port, &conf, &info, &h, wait))
            continue;
        if (pattern) {
            MI_SYS_FrameData_t *f = &info.stFrameData;
            unsigned size = f->u32BufSize;
            void *va = 0;
            if (!MI_SYS_Mmap(f->phyAddr[0], size, &va, 0)) {
                unsigned char *y = va;
                unsigned st = f->u32Stride[0];
                memset(y, 50, st * 540);
                memset(y + st * 540, 200, st * 540);
                memset(y + (f->phyAddr[1] - f->phyAddr[0]), 128, st * 540);
                MI_SYS_FlushInvCache(va, size);
                MI_SYS_Munmap(va, size);
            }
        }
        MI_SYS_GetCurPts(0, &info.u64Pts);
        if (!MI_SYS_ChnInputPortPutBufPa(h, &info, 0))
            n++;
    }
    return n;
}

/* the kernel log's records from now on: /dev/kmsg read from its end */
static int klog_open(void)
{
    int f = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
    if (f >= 0)
        lseek(f, 0, SEEK_END);
    return f;
}

/* a vendor module's own error print, «<function>[<line>]: …»: its debug_level gates it, which ours does not carry */
static int vendor_print(const char *l)
{
    const char *b;
    while (*l == ' ')
        l++;
    if (strncmp(l, "MI_", 3) && strncmp(l, "_MI_", 4))
        return 0;
    return (b = strchr(l, '[')) && b[1] >= '0' && b[1] <= '9' && strstr(b, "]:");
}

/* the text logged since klog_open, one line each, empty ones left out, without the MI log's coloured lines and the vendor's own error prints */
static void klog_since(const char *what, int f)
{
    char rec[1024], out[1024] = "";
    ssize_t r;
    if (f < 0) { line(what, -1, "no /dev/kmsg"); return; }
    while ((r = read(f, rec, sizeof rec - 1)) != 0) {
        char *l, *e;
        if (r < 0) {
            if (errno == EPIPE)
                continue;	/* records overwritten before they were read */
            break;
        }
        rec[r] = 0;
        if (!(l = strchr(rec, ';')))
            continue;
        l++;
        if ((e = strchr(l, '\n')))
            *e = 0;
        if (strstr(l, "\\x1b") || vendor_print(l))
            continue;
        /* the text's lines, however the module split them into prints: a record's own line breaks come escaped */
        for (char *n; l; l = n) {
            if ((n = strstr(l, "\\x0a")))
                *n = 0, n += 4;
            if (*l && strlen(out) + strlen(l) + 3 < sizeof out) {
                strcat(out, l);
                strcat(out, " | ");
            }
        }
    }
    close(f);
    line(what, 0, out);
}

/* a command to the device file: what write() answered, and, when `log`, what it logged */
static void command(const char *what, const char *cmd, int log)
{
    int k = log ? klog_open() : -1, f = open(PROC, O_WRONLY), r;
    char s[32];
    if (f < 0) { line(what, -1, "no file"); return; }
    r = write(f, cmd, strlen(cmd));
    close(f);
    snprintf(s, sizeof s, "wrote=%d", r < 0 ? -errno : r);
    line(what, 0, s);
    if (log)
        klog_since(what, k);
}

/* the device file's read view from the module's own part on; the receive counts, the frames' pointers and the rates
 * left out (they follow the timing) */
static void view(const char *what)
{
    FILE *f = fopen(PROC, "r");
    char l[512], out[6144] = "";
    int on = 0, skip = 0;
    if (!f) { line(what, -1, "no file"); return; }
    while (fgets(l, sizeof l, f)) {
        l[strcspn(l, "\n")] = 0;
        if (strstr(l, "disp dev0 info")) on = 1;
        if (!on || !*l)
            continue;
        if (strstr(l, "PortId"))
            skip = strstr(l, "RecvBufCnt") || strstr(l, "OnScreenTask");
        else if (strstr(l, "IrqCnt") || strstr(l, "LayerId") || strstr(l, "Interface") || strstr(l, "===="))
            skip = 0;
        else if (skip)
            continue;
        if (strstr(l, "IrqCnt")) {	/* the device row: the vsync count left out */
            char d[16], q[16], c[16], b[16];
            strcat(out, l); strcat(out, " | ");
            if (fgets(l, sizeof l, f) && sscanf(l, "%15s %15s %15s %15s", d, q, c, b) == 4)
                snprintf(l, sizeof l, "%s %s %s", d, q, b);
        }
        if (strlen(out) + strlen(l) + 3 < sizeof out) { strcat(out, l); strcat(out, " | "); }
    }
    fclose(f);
    line(what, on ? 0 : -1, out);
}

static int feed(unsigned fmt, int ms, int wait)
{
    return feed_frames(fmt, ms, wait, 0);
}

/* what device 0 shows, read back through the write-back DMA: Y in the top and bottom half and UV in the middle of the
 * first frames it wrote */
static void read_back(const char *what)
{
    MI_SYS_ChnPort_t p = { 0x23, 0, 0, 0 };
    unsigned src[3] = { 0, 0, 0 }, attr[4] = { 0, 1920, 1080, NV12 };
    char s[96] = "no frame";
    int got = 0, rc;

    call(0x2f, src, 12);
    call(0x31, attr, 16);
    rc = ids(0x33, 0, 0, 0, 1);
    MI_SYS_SetChnOutputPortDepth(0, &p, 2, 4);
    for (int t = 0; !rc && t < 750 && got < 3; t++) {
        MI_SYS_BufInfo_t info;
        MI_SYS_BUF_HANDLE h;
        void *va = 0;
        if (MI_SYS_ChnOutputPortGetBufPa(&p, &info, &h)) { usleep(2000); continue; }
        if (++got == 3 && !MI_SYS_Mmap(info.stFrameData.phyAddr[0], info.stFrameData.u32BufSize, &va, 0)) {
            unsigned char *y = va;
            unsigned st = info.stFrameData.u32Stride[0];
            snprintf(s, sizeof s, "%ux%u Y top %u bottom %u UV %u,%u", info.stFrameData.u16Width,
                     info.stFrameData.u16Height, y[270 * st + 960], y[810 * st + 960],
                     y[(info.stFrameData.phyAddr[1] - info.stFrameData.phyAddr[0]) + 270 * st + 960],
                     y[(info.stFrameData.phyAddr[1] - info.stFrameData.phyAddr[0]) + 270 * st + 961]);
            MI_SYS_Munmap(va, info.stFrameData.u32BufSize);
        }
        MI_SYS_ChnOutputPortPutBufPa(h);
    }
    MI_SYS_SetChnOutputPortDepth(0, &p, 0, 4);
    line(what, rc, s);
    ONE("DisableWBC after the read-back", 0x34, 0);
}

static void file_size(const char *what, const char *path)
{
    /* fopen and ftell: the camera's glibc 2.30 has no stat symbol */
    FILE *f = fopen(path, "rb");
    long n = f && !fseek(f, 0, SEEK_END) ? ftell(f) : -1;
    char s[48];
    if (f)
        fclose(f);
    snprintf(s, sizeof s, "size=%ld", n);
    line(what, 0, s);
    unlink(path);
}

/* the dump of a META frame: decoder channel 0 in mhal-buffer mode (mi_jpd-mi_vdec.md §2) bound to input port 0 and
 * fed `path`, the dump armed between its pictures. The file's name and size, and the bytes that differ from the picture
 * in its visible part, read as NV12 at the stride the name gives, the UV plane from two thirds of the file on (half the
 * Y plane's size, as NV12's planes are): 0 and 0 when the file holds the frame's two planes */
#define METADIR "/tmp/dispmeta"
static void meta_dump(const char *path)
{
    MI_SYS_ChnPort_t vdec = { E_MI_MODULE_ID_VDEC, 0, 0, 0 }, port = { E_MI_MODULE_ID_DISP, 0, 0, 0 };
    /* channel 0: H.264, a 1 MiB ring, 1920x1080, frame mode, 2 references, the decoder's own (mhal) buffers */
    unsigned attr[10] = { 0, 0, 0x100000, 0, 1920, 1080, 1, 0, 2, 1 << 16 }, c = 0, at[9], n = 0, i;
    static unsigned char data[1 << 16];
    unsigned char *b = 0;
    char s[400] = "no file", name[300] = "";
    long len = 0, size = -1, bad[2] = { 0 };
    unsigned stride = 0, h = 0;
    FILE *f = fopen(path, "rb");
    struct dirent *e;
    DIR *dir;
    int v;

    if (f) {
        len = fread(data, 1, sizeof data, f);
        fclose(f);
    }
    for (i = 0; i + 4 < len && n < 8; i++)
        if (!data[i] && !data[i + 1] && !data[i + 2] && data[i + 3] == 1 && (data[i + 4] & 0x1f) == 9)
            at[n++] = i;
    at[n] = len;
    if (!n || (v = open("/dev/mi_vdec", O_RDWR)) < 0) {
        line("META frame", -1, "no stream or no decoder");
        return;
    }
    ioc(v, 0, &c, 4);
    line("VDEC CreateChn own buffers", ioc(v, 2, attr, 0x28), "");
    THREE("SetInputPortSyncMode FREE_RUN before META", 0x1f, 0, 0, 2);
    line("bind VDEC to DISP", MI_SYS_BindChnPort2(0, &vdec, &port, 30, 30, E_MI_SYS_BIND_TYPE_FRAME_BASE, 0), "");
    line("VDEC StartChn", ioc(v, 5, &c, 4), "");
    mkdir(METADIR, 0755);
    for (i = 0; i < n; i++) {
        unsigned p[10] = { c, 0, (unsigned)(unsigned long)(data + at[i]), at[i + 1] - at[i], 1000 + i, 0, 0x101, 0, 100, 0 };
        if (i == n / 2)
            command("dumpframe META", "dumpframe 0 0 " METADIR, 0);
        ioc(v, 0xc, p, 0x28);
        usleep(100000);
    }
    usleep(500000);
    if ((dir = opendir(METADIR))) {
        while ((e = readdir(dir)))
            if (e->d_name[0] != '.')
                snprintf(name, sizeof name, METADIR "/%s", e->d_name);
        closedir(dir);
    }
    if (*name && (f = fopen(name, "rb"))) {
        fseek(f, 0, SEEK_END);
        size = ftell(f);
        fseek(f, 0, SEEK_SET);
        sscanf(strrchr(name, '/') + 1, "dump_disp_layer0_inport0_size%u_%u", &stride, &h);
        if (stride >= 1920 && size >= stride * 1080L * 3 / 2 && (b = malloc(size)) && fread(b, 1, size, f) == (size_t)size) {
            unsigned char *uv = b + size / 3 * 2;
            for (unsigned r = 0; r < 1080; r++)
                for (unsigned x = 0; x < 1920; x++) {
                    bad[0] += b[r * stride + x] != (r < 512 ? 50 : 200);
                    if (r < 540)
                        bad[1] += uv[r * stride + x] != (x & 1 ? 170 : 90);
                }
            snprintf(s, sizeof s, "%s size=%ld differing Y %ld UV %ld", strrchr(name, '/') + 1, size, bad[0], bad[1]);
        } else {
            snprintf(s, sizeof s, "%s size=%ld", strrchr(name, '/') + 1, size);
        }
        fclose(f);
        free(b);
        unlink(name);
    }
    rmdir(METADIR);
    line("dumped META frame", 0, s);
    /* DISP's frames back to the decoder before it stops */
    line("unbind VDEC from DISP", MI_SYS_UnBindChnPort(0, &vdec, &port), "");
    THREE("ClearInputPortBuffer all after META", 0x2a, 0, 0, 1);
    line("VDEC StopChn", ioc(v, 6, &c, 4), "");
    line("VDEC DestroyChn", ioc(v, 3, &c, 4), "");
    close(v);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: [STOCK=1] dispcalls <meta.h264>\n");
        return 2;
    }
    stock = getenv("STOCK") && atoi(getenv("STOCK"));
    MI_SYS_Init(0);
    fd = open(DEV, O_RDWR);
    if (fd < 0) { perror(DEV); return 1; }

    /* the device */
    { struct pub p = { 0 }; line("GetPubAttr disabled", call(3, &p, sizeof p), ""); }
    ONE("Enable dev 2", 0, 2);
    ONE("Disable dev 5", 1, 5);
    { struct pub p = { 2, 0x800080, HDMI, T1080P60 }; line("SetPubAttr dev 2", call(2, &p, sizeof p), ""); }
    { struct pub p = { 0, 0, 3, 0 }; line("SetPubAttr BT656 PAL", call(2, &p, sizeof p), ""); }
    { struct pub p = { 0, 0, 4, 2 }; line("SetPubAttr BT1120 960H", call(2, &p, sizeof p), ""); }
    { struct pub p = { 0, 0, 3, 41 }; line("SetPubAttr BT656 past USER", call(2, &p, sizeof p), ""); }
    { struct pub p = { 0, 0x800080, HDMI, T1080P60 }; line("SetPubAttr HDMI 1080P60", call(2, &p, sizeof p), ""); }
    { struct pub p = { 0 }; line("GetPubAttr before Enable", call(3, &p, sizeof p), ""); }
    ONE("Enable", 0, 0);
    { unsigned p[14] = { 0 }; words("GetPubAttr intf 0", 3, p, 0x38, 1, 13); }
    { unsigned p[14] = { 0, 7, 20, 99 }; words("GetPubAttr intf 20", 3, p, 0x38, 1, 13); }
    { unsigned p[12] = { 0 }; words("GetOutputTiming layer 0", 0xf, p, 0x30, 1, 11); }
    { unsigned p[12] = { 4 }; words("GetOutputTiming layer 4", 0xf, p, 0x30, 1, 11); }
    { unsigned p[12] = { 1 }; words("GetScreenFrame", 0x10, p, 0x30, 1, 2); }
    { unsigned p[12] = { 1 }; words("ReleaseScreenFrame", 0x11, p, 0x30, 1, 2); }

    /* picture parameters */
    { unsigned p[8] = { 0 }; words("GetHdmiParam", 0x24, p, 0x20, 1, 7); }
    { unsigned p[8] = { 2 }; words("GetHdmiParam dev 2", 0x24, p, 0x20, 1, 7); }
    { unsigned p[8] = { 0, 3, 50, 101, 50, 50, 7, 9 }; line("SetHdmiParam contrast 101", call(0x25, p, 0x20), ""); }
    { unsigned p[8] = { 0, 3, 50, 60, 50, 50, 7, 300 }; line("SetHdmiParam", call(0x25, p, 0x20), ""); }
    { unsigned p[8] = { 0 }; words("GetHdmiParam after", 0x24, p, 0x20, 1, 7); }
    { unsigned p[8] = { 0, 3, 50, 50, 50, 50, 0, 0 }; line("SetHdmiParam back", call(0x25, p, 0x20), ""); }
    { unsigned p[8] = { 0 }; words("GetVgaParam", 0x22, p, 0x20, 1, 7); }
    { unsigned p[8] = { 0, 3, 50, 50, 50, 50, 0, 0 }; line("SetVgaParam", call(0x23, p, 0x20), ""); }
    { unsigned p[7] = { 0 }; words("GetLcdParam", 0x26, p, 0x1c, 1, 6); }
    { unsigned p[7] = { 0, 3, 50, 50, 50, 50, 0 }; line("SetLcdParam", call(0x27, p, 0x1c), ""); }
    { unsigned p[2] = { 0, 0x5a }; words("GetCvbsParam", 0x28, p, 8, 1, 1); }
    { unsigned p[2] = { 3 }; words("GetCvbsParam dev 3", 0x28, p, 8, 1, 1); }
    { unsigned p[4] = { 0 }; words("GetColorTempeture", 0x2d, p, 0x10, 1, 3); }
    { unsigned p[4] = { 2 }; line("SetColorTempeture dev 2", call(0x2c, p, 0x10), ""); }
    { unsigned p[4] = { 0, 0x00800080, 0x00800080, 0x00800080 }; line("SetColorTempeture", call(0x2c, p, 0x10), ""); }
    { unsigned p[4] = { 0 }; words("GetColorTempeture after", 0x2d, p, 0x10, 1, 3); }
    { unsigned p[5] = { 2 }; line("SetGammaParam dev 2", call(0x2e, p, 0x14), ""); }

    /* the video layer */
    { unsigned p[2] = { 0, 10 }; line("SetPlayToleration", call(0xd, p, 8), ""); }
    { unsigned p[2] = { 0 }; words("GetPlayToleration", 0xe, p, 8, 1, 1); }
    { unsigned p[2] = { 4, 10 }; line("SetPlayToleration layer 4", call(0xd, p, 8), ""); }
    { struct lattr a = { 4, { 0, 0, 1920, 1080 }, 1920, 1080, NV12 }; line("SetVideoLayerAttr layer 4", call(8, &a, sizeof a), ""); }
    ONE("EnableVideoLayer unbound", 6, 0);
    /* the stock module stops the kernel here (above); ours refuses it as EnableVideoLayer does */
    if (UNSAFE("SetVideoLayerAttr unbound")) {
        struct lattr a = { 0, { 0, 0, 1920, 1080 }, 1920, 1080, NV12 };
        line("SetVideoLayerAttr unbound", call(8, &a, sizeof a), "");
    }
    TWO("BindVideoLayer dev 2", 0xa, 0, 2);
    TWO("BindVideoLayer", 0xa, 0, 0);
    TWO("BindVideoLayer again", 0xa, 0, 0);
    /* the attributes only on a bound layer: on one not bound mhal reads its device's absent context, and the kernel
     * stopped on both modules (2026-11-22) */
    { struct lattr a = { 0, { 0, 0, 1920, 1080 }, 1920, 1080, 20 }; line("SetVideoLayerAttr format 20", call(8, &a, sizeof a), ""); }
    { unsigned p[6] = { 0 }; words("GetVideoLayerAttr", 9, p, 0x18, 1, 5); }
    { struct lattr a = { 0, { 0, 0, 1920, 1080 }, 1920, 1080, NV12 }; line("SetVideoLayerAttr", call(8, &a, sizeof a), ""); }
    ONE("EnableVideoLayer", 6, 0);
    ONE("EnableVideoLayer again", 6, 0);
    ONE("SetVideoLayerAttrBegin", 0x12, 0);
    ONE("SetVideoLayerAttrEnd", 0x13, 0);
    if (UNSAFE("call 0xc")) ONE("call 0xc", 0xc, 0);
    if (UNSAFE("Enable without payload")) line("Enable without payload", call(0, 0, 4), "");

    /* input port 0 */
    { struct pattr a = { 0, 16, { 0, 0, 1920, 1080 }, 1920, 1080 }; line("SetInputPortAttr port 16", call(0x14, &a, sizeof a), ""); }
    { struct pattr a = { 0, 0, { 0, 0, 1920, 1080 }, 1920, 1080 }; line("SetInputPortAttr", call(0x14, &a, sizeof a), ""); }
    { unsigned p[5] = { 0, 0 }; words("GetInputPortAttr", 0x15, p, 0x14, 2, 3); }
    { unsigned p[3] = { 0, 0, 0 }; line("SetInputPortDispPos at an edge", call(0x18, p, 12), ""); }
    { struct pattr a = { 0, 0, { 0, 0, 1280, 720 }, 1920, 1080 }; call(0x14, &a, sizeof a); }
    { unsigned p[3] = { 0, 0, 100 | 100 << 16 }; line("SetInputPortDispPos 100,100", call(0x18, p, 12), ""); }
    { unsigned p[3] = { 0, 0, 700 }; line("SetInputPortDispPos 700,0", call(0x18, p, 12), ""); }
    { unsigned p[3] = { 0, 0 }; words("GetInputPortDispPos", 0x19, p, 12, 2, 1); }
    { struct pattr a = { 0, 0, { 0, 0, 1920, 1080 }, 1920, 1080 }; call(0x14, &a, sizeof a); }
    TWO("PauseInputPort disabled", 0x1a, 0, 0);
    THREE("SetInputPortSyncMode disabled", 0x1f, 0, 0, 2);
    { unsigned p[4] = { 0, 0 }; words("QueryInputPortStat", 0x20, p, 0x10, 2, 2); }
    TWO("EnableInputPort port 16", 0x16, 0, 16);
    TWO("EnableInputPort", 0x16, 0, 0);
    TWO("EnableInputPort again", 0x16, 0, 0);
    THREE("SetInputPortSyncMode 3", 0x1f, 0, 0, 3);
    THREE("SetInputPortSyncMode FREE_RUN", 0x1f, 0, 0, 2);
    { unsigned p[4] = { 0, 0 }; words("QueryInputPortStat enabled", 0x20, p, 0x10, 2, 2); }
    TWO("PauseInputPort", 0x1a, 0, 0);
    TWO("ResumeInputPort", 0x1b, 0, 0);
    TWO("StepInputPort", 0x1c, 0, 0);
    TWO("ShowInputPort", 0x1d, 0, 0);
    TWO("HideInputPort", 0x1e, 0, 0);
    { unsigned p[4] = { 0, 0 }; words("QueryInputPortStat hidden", 0x20, p, 0x10, 2, 2); }
    TWO("ShowInputPort port 3", 0x1d, 0, 3);
    TWO("ResumeInputPort", 0x1b, 0, 0);
    { unsigned p[4] = { 4, 0, 0, 0 }; line("SetZoomInWindow layer 4", call(0x21, p, 0x10), ""); }
    { unsigned p[4] = { 0, 0, 0, 0 }; line("SetZoomInWindow empty", call(0x21, p, 0x10), ""); }
    { unsigned p[4] = { 0, 0, 1000, 540 << 16 | 960 }; line("SetZoomInWindow past the source", call(0x21, p, 0x10), ""); }
    { unsigned p[4] = { 0, 0, 0, 540 << 16 | 960 }; line("SetZoomInWindow", call(0x21, p, 0x10), ""); }
    { unsigned p[4] = { 0, 0, 0, 1200 << 16 | 4000 }; line("SetZoomInWindow cut to the source", call(0x21, p, 0x10), ""); }
    THREE("ClearInputPortBuffer", 0x2a, 0, 0, 0);
    THREE("ClearInputPortBuffer all", 0x2a, 0, 0, 1);
    THREE("ClearInputPortBuffer port 5", 0x2a, 0, 5, 1);
    TWO("SetVideoLayerRotateMode 180", 0x2b, 0, 2);
    { unsigned p[2] = { 0, 0 }; line("SetVideoLayerRotateMode none", call(0x2b, p, 8), ""); }
    TWO("SetVideoLayerRotateMode layer 4", 0x2b, 4, 1);

    /* frames: NV12 taken at the display's pace (one shown, one pending), another format dropped at once, none while
     * paused but what mi_sys queues */
    {
        char s[48];
        int n = feed(NV12, 2000, 100);
        snprintf(s, sizeof s, "about %d per s", (n / 2 + 5) / 10 * 10);
        line("NV12 frames taken", 0, s);
        n = feed(0, 500, 100);
        snprintf(s, sizeof s, "%s", n > 100 ? "not paced" : "paced");
        line("YUYV frames taken", 0, s);
        TWO("PauseInputPort", 0x1a, 0, 0);
        n = feed(NV12, 1000, 50);
        snprintf(s, sizeof s, "%d", n);
        line("NV12 frames taken while paused", 0, s);
        TWO("ResumeInputPort", 0x1b, 0, 0);
        feed(NV12, 300, 50);
        feed_frames(NV12, 300, 50, 1);
        read_back("what device 0 shows");
    }

    /* the device file */
    view("view");
    command("bgcolor", "bgcolor 0 8388736", 1);
    command("bgcolor dev 2", "bgcolor 2 0", 1);
    command("syncmode", "syncmode 0 0 0", 1);
    command("stopgetbuff OFF", "stopgetbuff 0 0 OFF", 1);
    command("checkframepts OFF", "checkframepts 0 0 OFF", 1);
    command("checkframepts port 3", "checkframepts 0 3 ON", 1);
    command("crop", "crop 0 0 0 0 960 540", 1);
    command("crop past the source", "crop 0 0 1000 0 960 540", 1);
    command("crop too few", "crop 0 0 1", 1);
    command("rotate", "rotate 0 0", 1);
    command("rotate layer 5", "rotate 5 1", 1);
    command("pause", "pause 0 0", 1);
    command("resume", "resume 0 0", 1);
    command("hide", "hide 0 0", 1);
    command("show", "show 0 0", 1);
    command("step", "step 0 0", 1);
    command("resume", "resume 0 0", 1);
    command("clear", "clear 0 0", 1);
    command("csc", "csc 0 3 50 50 50 50 0 0", 1);
    command("csc too few", "csc 0 3", 1);
    command("colortemp", "colortemp 0 128 128 128 128 128 128", 1);
    command("colortemp too few", "colortemp 0 1", 1);
    command("help", "help", 1);
    command("trace on", "trace", 0);
    command("trace off", "trace", 0);
    view("view after the commands");
    command("dumpframe", "dumpframe 0 0 /tmp", 1);
    feed(NV12, 300, 50);
    file_size("dumped frame", "/tmp/dump_disp_layer0_inport0_size1920_1080_frame.yuv");
    /* a directory past the vendor's 52 characters: ours keeps it whole, and refuses one whose file name would not fit
     * the name's 128 bytes; the stock module copies it over the port's own fields */
#define LONGDIR "/tmp/dispdump-a-directory-longer-than-the-vendors-fifty-two"
    if (UNSAFE("dumpframe long directory")) {
        mkdir(LONGDIR, 0755);
        command("dumpframe long directory", "dumpframe 0 0 " LONGDIR, 0);
        feed(NV12, 300, 50);
        file_size("dumped frame long directory", LONGDIR "/dump_disp_layer0_inport0_size1920_1080_frame.yuv");
        rmdir(LONGDIR);
    }
    if (UNSAFE("dumpframe too long")) {
        mkdir(LONGDIR "-and-then-some", 0755);
        command("dumpframe too long", "dumpframe 0 0 " LONGDIR "-and-then-some", 0);
        feed(NV12, 300, 50);
        file_size("dumped frame too long", LONGDIR "-and-then-some/dump_disp_layer0_inport0_size1920_1080_frame.yuv");
        rmdir(LONGDIR "-and-then-some");
    }
    command("getcapframe", "getcapframe 0 0 /tmp/dispcap.yuv", 0);
    file_size("captured layer", "/tmp/dispcap.yuv");
    meta_dump(argv[1]);

    /* the write-back DMA's settings; not started */
    { unsigned p[3] = { 0, 0, 0 }; line("SetWBCSource", call(0x2f, p, 12), ""); }
    { unsigned p[3] = { 0, 0, 2 }; line("SetWBCSource dev 2", call(0x2f, p, 12), ""); }
    { unsigned p[3] = { 0 }; words("GetWBCSource", 0x30, p, 12, 1, 2); }
    { unsigned p[4] = { 0, 4000, 100, NV12 }; line("SetWBCAttr scaling up", call(0x31, p, 16), ""); }
    { unsigned p[4] = { 0, 1280, 720, NV12 }; line("SetWBCAttr", call(0x31, p, 16), ""); }
    { unsigned p[4] = { 0 }; words("GetWBCAttr", 0x32, p, 16, 1, 3); }
    ONE("EnableWBC 1", 0x33, 1);
    ONE("DisableWBC 1", 0x34, 1);
    ONE("DisableWBC", 0x34, 0);
    THREE("DeviceAttach 0 to 1", 4, 0, 1, 0);
    THREE("DeviceAttach dev 2", 4, 2, 0, 0);
    TWO("DeviceDetach dev 2", 5, 0, 2);
    TWO("DeviceDetach", 5, 0, 1);

    /* down */
    TWO("DisableInputPort", 0x17, 0, 0);
    TWO("DisableInputPort again", 0x17, 0, 0);
    { unsigned p[4] = { 0, 0 }; words("QueryInputPortStat disabled", 0x20, p, 0x10, 2, 2); }
    ONE("DisableVideoLayer", 7, 0);
    TWO("UnBindVideoLayer", 0xb, 0, 0);
    TWO("UnBindVideoLayer again", 0xb, 0, 0);
    ONE("Disable", 1, 0);
    { struct pub p = { 0 }; line("GetPubAttr disabled again", call(3, &p, sizeof p), ""); }
    { int f = open(DEV, O_RDONLY); line("open read-only", f < 0 ? -errno : 0, ""); if (f >= 0) close(f); }
    close(fd);
    return 0;
}
