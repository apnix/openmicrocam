/* libmi_venc's 79 exports, one call a line, on the library named as the argument (the vendor's /config/lib/libmi_venc.so
 * or ours), for venclibcompare.py, which runs it on each and compares the lines: every function with a wrong device, a
 * wrong channel and a NULL pointer; every parameter call on a JPEG, an H.264 and an H.265 channel of their own (devices 8
 * and 0, channels 9 and 5, beside microcamd's 0..2), set and read back; frames encoded from pictures handed in through
 * mi_sys and read with GetStream as packs (sizes, flags, NAL units, QP, reference types, a CRC of the bytes); the stream,
 * poll, custom-map and histogram calls' own logic; device 1 made and destroyed last.
 * Prints «<call>: rc=<code> <what came back>»; addresses, descriptors and times are left out.
 * Its exit closes /dev/mi_venc, which takes every encoder channel down, microcamd's too (it builds them again). Every
 * input buffer taken is put back, also on SIGTERM / SIGINT: a process killed holding one oopses the stock kernel.
 * usage: venclibcalls <libmi_venc.so> */
#include <dlfcn.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "mi.h"

#define W 640
#define H 480

static void *lib;

/* Every ioctl of the process comes here: a GetStream's second record read (the module's ioctl 0x45) can be refused
 * without reaching the module, and the records the library gives back (0x48) are counted, to see what a GetStream
 * that fails after its first record does with the records it has taken. */
static int refuse_read_no, reads_seen, given_back;
int ioctl(int fd, unsigned long cmd, ...)
{
    va_list ap;
    va_start(ap, cmd);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    if (_IOC_TYPE(cmd) == 'i' && _IOC_NR(cmd) == 0x45 && refuse_read_no && ++reads_seen == refuse_read_no)
        return (int)0xA002201F;
    if (_IOC_TYPE(cmd) == 'i' && _IOC_NR(cmd) == 0x48)
        given_back++;
    return syscall(SYS_ioctl, fd, cmd, arg);
}
static MI_SYS_BUF_HANDLE held = -1;
static MI_SYS_BufInfo_t held_info;

static void on_signal(int s)
{
    if (held != -1)
        MI_SYS_ChnInputPortPutBufPa(held, &held_info, 1);
    _exit(1);
}

static void *fn(const char *name)
{
    void *f = dlsym(lib, name);

    if (!f) {
        printf("%s: missing\n", name);
        exit(1);
    }
    return f;
}

/* the function's call through the library under test */
#define CALL(type, name, ...) (((type)fn(name))(__VA_ARGS__))
typedef int (*f_dc)(int, int);
typedef int (*f_dcp)(int, int, void *);
typedef int (*f_dcw)(int, int, unsigned);
typedef int (*f_dcb)(int, int, unsigned char);

static void line(const char *what, int rc, const char *fmt, ...)
{
    char s[600] = "";
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(s, sizeof s, fmt, ap);
    va_end(ap);
    printf("%s: rc=%08x%s%s\n", what, rc, *s ? " " : "", s);
    fflush(stdout);
}

static char *hex(const void *p, int words)
{
    static char s[400];
    char *e = s;

    *s = 0;
    for (int i = 0; i < words && e < s + sizeof s - 12; i++)
        e += sprintf(e, "%s%x", i ? " " : "", ((const unsigned *)p)[i]);
    return s;
}

static unsigned crc32(const unsigned char *p, unsigned n, unsigned c)
{
    c = ~c;
    while (n--) {
        c ^= *p++;
        for (int k = 0; k < 8; k++)
            c = c >> 1 ^ (0xedb88320 & -(c & 1));
    }
    return ~c;
}

/* ---- every function's argument checks ---- */

/* the functions taking (dev, chn, pointer) */
static const char *with_pointer[] = {
    "CreateChn", "StartRecvPicEx", "Query", "SetChnAttr", "GetChnAttr", "GetMaxStreamCnt", "SetH264IdrPicId",
    "GetH264IdrPicId", "SetRoiCfg", "SetRoiBgFrameRate", "GetRoiBgFrameRate", "SetH264SliceSplit", "GetH264SliceSplit",
    "SetH264InterPred", "GetH264InterPred", "SetH264IntraPred", "GetH264IntraPred", "SetH264Trans", "GetH264Trans",
    "SetH264Entropy", "GetH264Entropy", "SetH264Dblk", "GetH264Dblk", "SetH264Vui", "GetH264Vui", "SetH265SliceSplit",
    "GetH265SliceSplit", "SetH265InterPred", "GetH265InterPred", "SetH265IntraPred", "GetH265IntraPred", "SetH265Trans",
    "GetH265Trans", "SetH265Dblk", "GetH265Dblk", "SetH265Vui", "GetH265Vui", "SetJpegParam", "GetJpegParam",
    "SetRcParam", "GetRcParam", "SetRefParam", "GetRefParam", "SetCrop", "GetCrop", "SetFrameLostStrategy",
    "GetFrameLostStrategy", "SetSuperFrameCfg", "GetSuperFrameCfg", "SetRcPriority", "GetRcPriority",
    "SetInputSourceConfig", "GetLastHistoStaticInfo", "SetAdvCustRcAttr", "SetSmartDetInfo", "SetIntraRefresh",
    "GetIntraRefresh", "ReleaseStream",
};
/* the functions taking (dev, chn) only; on channel 9 of device 8, not made, they reach the kernel */
static const char *without_pointer[] = {
    "DestroyChn", "ResetChn", "StartRecvPic", "StopRecvPic", "DupChn", "GetFd", "CloseFd", "FreeCustomMap",
    "ReleaseHistoStaticInfo",
};

static void checks(void)
{
    char name[64], what[96];
    unsigned buf[64] = { 0 };
    unsigned i;

    for (i = 0; i < sizeof with_pointer / sizeof *with_pointer; i++) {
        snprintf(name, sizeof name, "MI_VENC_%s", with_pointer[i]);
        snprintf(what, sizeof what, "%s dev 10", with_pointer[i]);
        line(what, CALL(f_dcp, name, 10, 0, buf), "");
        snprintf(what, sizeof what, "%s chn 33", with_pointer[i]);
        line(what, CALL(f_dcp, name, 8, 33, buf), "");
        snprintf(what, sizeof what, "%s dev -1", with_pointer[i]);
        line(what, CALL(f_dcp, name, -1, 0, buf), "");
        snprintf(what, sizeof what, "%s NULL", with_pointer[i]);
        line(what, CALL(f_dcp, name, 8, 9, NULL), "");
    }
    for (i = 0; i < sizeof without_pointer / sizeof *without_pointer; i++) {
        snprintf(name, sizeof name, "MI_VENC_%s", without_pointer[i]);
        snprintf(what, sizeof what, "%s dev 10", without_pointer[i]);
        line(what, CALL(f_dc, name, 10, 0), "");
        snprintf(what, sizeof what, "%s chn 33", without_pointer[i]);
        line(what, CALL(f_dc, name, 8, 33), "");
        snprintf(what, sizeof what, "%s not made", without_pointer[i]);
        line(what, CALL(f_dc, name, 8, 9), "");
    }
    line("SetMaxStreamCnt dev 10", CALL(f_dcw, "MI_VENC_SetMaxStreamCnt", 10, 0, 3), "");
    line("SetMaxStreamCnt chn 33", CALL(f_dcw, "MI_VENC_SetMaxStreamCnt", 8, 33, 3), "");
    line("SetMaxStreamCnt not made", CALL(f_dcw, "MI_VENC_SetMaxStreamCnt", 8, 9, 3), "");
    line("RequestIdr dev 10", CALL(f_dcb, "MI_VENC_RequestIdr", 10, 0, 1), "");
    line("RequestIdr chn 33", CALL(f_dcb, "MI_VENC_RequestIdr", 8, 33, 1), "");
    line("RequestIdr not made", CALL(f_dcb, "MI_VENC_RequestIdr", 8, 9, 1), "");
    line("EnableIdr dev 10", CALL(f_dcb, "MI_VENC_EnableIdr", 10, 0, 1), "");
    line("EnableIdr chn 33", CALL(f_dcb, "MI_VENC_EnableIdr", 8, 33, 1), "");
    line("EnableIdr not made", CALL(f_dcb, "MI_VENC_EnableIdr", 8, 9, 1), "");
    line("InsertUserData dev 10", CALL(int (*)(int, int, void *, unsigned), "MI_VENC_InsertUserData", 10, 0, buf, 4), "");
    line("InsertUserData chn 33", CALL(int (*)(int, int, void *, unsigned), "MI_VENC_InsertUserData", 8, 33, buf, 4), "");
    line("InsertUserData NULL", CALL(int (*)(int, int, void *, unsigned), "MI_VENC_InsertUserData", 8, 9, NULL, 4), "");
    line("GetRoiCfg dev 10", CALL(int (*)(int, int, unsigned, void *), "MI_VENC_GetRoiCfg", 10, 0, 0, buf), "");
    line("GetRoiCfg chn 33", CALL(int (*)(int, int, unsigned, void *), "MI_VENC_GetRoiCfg", 8, 33, 0, buf), "");
    line("GetRoiCfg NULL", CALL(int (*)(int, int, unsigned, void *), "MI_VENC_GetRoiCfg", 8, 9, 0, NULL), "");
    line("GetStream dev 10", CALL(int (*)(int, int, void *, int), "MI_VENC_GetStream", 10, 0, buf, 0), "");
    line("GetStream chn 33", CALL(int (*)(int, int, void *, int), "MI_VENC_GetStream", 8, 33, buf, 0), "");
    line("GetStream NULL", CALL(int (*)(int, int, void *, int), "MI_VENC_GetStream", 8, 9, NULL, 0), "");
    {
        typedef int (*f_alloc)(int, int, unsigned long long *, void **);
        unsigned long long pa;
        void *va;

        line("AllocCustomMap dev 10", CALL(f_alloc, "MI_VENC_AllocCustomMap", 10, 0, &pa, &va), "");
        line("AllocCustomMap chn 33", CALL(f_alloc, "MI_VENC_AllocCustomMap", 8, 33, &pa, &va), "");
        line("AllocCustomMap NULL phys", CALL(f_alloc, "MI_VENC_AllocCustomMap", 8, 9, NULL, &va), "");
        line("AllocCustomMap NULL va", CALL(f_alloc, "MI_VENC_AllocCustomMap", 8, 9, &pa, NULL), "");
    }
    line("ApplyCustomMap dev 10", CALL(int (*)(int, int, unsigned long long), "MI_VENC_ApplyCustomMap", 10, 0, 0), "");
    line("ApplyCustomMap chn 33", CALL(int (*)(int, int, unsigned long long), "MI_VENC_ApplyCustomMap", 8, 33, 0), "");
    line("CreateDev dev 10", CALL(int (*)(int, void *), "MI_VENC_CreateDev", 10, buf), "");
    line("CreateDev NULL", CALL(int (*)(int, void *), "MI_VENC_CreateDev", 1, NULL), "");
    line("DestroyDev dev 10", CALL(int (*)(int), "MI_VENC_DestroyDev", 10), "");
    line("_MI_VENC_ParseNalu NULL", CALL(int (*)(int, void *, void *), "_MI_VENC_ParseNalu", 2, NULL, buf), "");
    line("sstar_mi_so_version_string", 0, "%s", dlsym(lib, "sstar_mi_so_version_string") ? "there" : "missing");
}

/* ---- the frame-parsing helper on bytes of our own ---- */

struct nal { unsigned type, offset, length, slice; };
struct pack {
    unsigned long long phys;
    unsigned char *va;
    unsigned len;
    unsigned long long pts;
    unsigned char frame_end;
    unsigned type, offset, nals;
    unsigned char qp;
    int poc;
    unsigned gradient;
    struct nal nal[8];
};
struct stream { struct pack *packs; unsigned count, seq; int buf; unsigned info[14]; };

static char *pack_text(const struct pack *p, int bytes)
{
    static char s[500];
    char *e = s;

    e += sprintf(e, "len=%u end=%u type=%u nals=%u slice=%u qp=%u poc=%d grad=%u off=%u", p->len, p->frame_end, p->type,
                 p->nals, p->nal[0].slice, p->qp, p->poc, p->gradient, p->offset);
    for (unsigned i = 0; i < p->nals && i < 8; i++)
        e += sprintf(e, " [%u %u %u]", p->nal[i].type, p->nal[i].offset, p->nal[i].length);
    if (bytes)
        sprintf(e, " crc=%08x", crc32(p->va, p->len, 0));
    return s;
}

/* `data` as a frame's first pack: a fresh pack marked 0xee where the parser does not write */
static void parse(const char *what, int codec, const unsigned char *data, unsigned len)
{
    struct pack p;
    struct stream s = { &p, 1 };

    memset(&p, 0xee, sizeof p);
    p.len = len;
    p.va = (unsigned char *)data;
    p.nals = 0xee;
    int rc = CALL(int (*)(int, void *, const void *), "_MI_VENC_ParseNalu", codec, &s, data);
    line(what, rc, "type=%x nals=%x %s", p.type, p.nals, hex(p.nal, 32));
}

static void parses(void)
{
    static const unsigned char h264[] = { 0, 0, 0, 1, 0x67, 1, 2, 3, 0, 0, 1, 0x68, 4, 5, 0, 0, 0, 1, 0x06, 9, 0, 0, 1,
                                          0x65, 7, 7, 7, 7, 7, 7 };
    static const unsigned char h265[] = { 0, 0, 0, 1, 0x40, 1, 0, 0, 0, 1, 0x42, 1, 9, 0, 0, 1, 0x44, 1, 0, 0, 0, 1,
                                          0x4e, 1, 8, 0, 0, 0, 1, 0x26, 1, 6, 6, 6 };
    static const unsigned char tight[] = { 0, 0, 1, 0x67, 0, 0, 1, 0x68, 0, 0, 1, 0x65, 1, 1, 1, 1, 1 };
    static const unsigned char unknown[] = { 0, 0, 0, 1, 0x67, 1, 0, 0, 0, 1, 0x7f, 5, 5, 5, 5, 5, 5 };
    static const unsigned char unknown265[] = { 0, 0, 0, 1, 0x40, 1, 0, 0, 0, 1, 0x60, 1, 5, 5, 5, 5, 5 };
    unsigned char many[64] = { 0 }, big[2000];

    parse("ParseNalu H264 SPS PPS SEI IDR", 2, h264, sizeof h264);
    parse("ParseNalu H265 VPS SPS PPS SEI IDR", 3, h265, sizeof h265);
    parse("ParseNalu H264 three-byte codes back to back", 2, tight, sizeof tight);
    parse("ParseNalu H264 unknown type", 2, unknown, sizeof unknown);
    parse("ParseNalu H265 unknown type", 3, unknown265, sizeof unknown265);
    parse("ParseNalu H264 three bytes", 2, h264, 3);
    parse("ParseNalu H265 three bytes", 3, h265, 3);
    parse("ParseNalu H264 four bytes", 2, h264, 4);
    parse("ParseNalu H264 five bytes", 2, h264, 5);
    parse("ParseNalu JPEG", 4, h264, sizeof h264);
    for (int i = 0; i < 10; i++)
        memcpy(many + 5 * i, (unsigned char[]){ 0, 0, 1, 0x06, 0 }, 5);
    parse("ParseNalu H264 ten SEI", 2, many, sizeof many);
    memset(big, 0x11, sizeof big);
    memcpy(big + 1790, (unsigned char[]){ 0, 0, 0, 1, 0x65 }, 5);
    parse("ParseNalu H264 slice near the scan's end", 2, big, sizeof big);
    memcpy(big + 1700, (unsigned char[]){ 0, 0, 1, 0x67 }, 4);
    parse("ParseNalu H264 SPS then slice near the end", 2, big, sizeof big);
}

/* ---- channels ---- */

static void jpeg_attr(unsigned *a, unsigned w, unsigned h)
{
    memset(a, 0, 19 * 4);
    a[0] = 4, a[1] = w, a[2] = h, a[4] = 1, a[5] = w, a[6] = h;
    a[10] = 7, a[11] = 30, a[12] = 1, a[13] = 80;
}

static void h26x_attr(unsigned *a, unsigned codec, unsigned w, unsigned h)
{
    memset(a, 0, 19 * 4);
    a[0] = codec, a[1] = w, a[2] = h, a[4] = codec == 2, a[5] = 1, a[6] = w, a[7] = h;
    a[10] = codec == 2 ? 1 : 8, a[11] = 30, a[13] = 30, a[14] = 1, a[15] = 2000000;
}

static int plain(const char *tag, const char *call, int dev, int chn, void *p, int show)
{
    char name[64], what[96];
    int rc;

    snprintf(name, sizeof name, "MI_VENC_%s", call);
    snprintf(what, sizeof what, "%s %s", tag, call);
    rc = CALL(f_dcp, name, dev, chn, p);
    line(what, rc, "%s", show ? hex(p, show) : "");
    return rc;
}

/* each parameter read, written back as read, then read after a value of the callers' kind */
static void params(const char *tag, int dev, int chn)
{
    static const struct { const char *name; int words; } p[] = {
        { "H264SliceSplit", 2 }, { "H264InterPred", 4 }, { "H264IntraPred", 4 }, { "H264Trans", 3 },
        { "H264Entropy", 2 }, { "H264Dblk", 3 }, { "H264Vui", 7 }, { "H265SliceSplit", 2 }, { "H265InterPred", 8 },
        { "H265IntraPred", 4 }, { "H265Trans", 3 }, { "H265Dblk", 3 }, { "H265Vui", 7 }, { "RcParam", 14 },
        { "RefParam", 3 }, { "FrameLostStrategy", 4 }, { "SuperFrameCfg", 4 }, { "RcPriority", 1 },
        { "IntraRefresh", 3 }, { "Crop", 5 }, { "RoiBgFrameRate", 2 }, { "H264IdrPicId", 2 }, { "JpegParam", 0x22 },
        { "ChnAttr", 19 },
    };
    char call[64];
    unsigned v[0x22];

    for (unsigned i = 0; i < sizeof p / sizeof *p; i++) {
        memset(v, 0x5a, sizeof v);              /* what a Get leaves of the caller's when it fails or does not copy */
        snprintf(call, sizeof call, "Get%s", p[i].name);
        if (plain(tag, call, dev, chn, v, p[i].words))
            continue;
        snprintf(call, sizeof call, "Set%s", p[i].name);
        plain(tag, call, dev, chn, v, 0);
    }
    plain(tag, "SetH264SliceSplit", dev, chn, (unsigned[]){ 1, 15 }, 0);
    plain(tag, "GetH264SliceSplit", dev, chn, (unsigned[2]){ 0 }, 2);
    plain(tag, "SetH265SliceSplit", dev, chn, (unsigned[]){ 1, 15 }, 0);
    plain(tag, "SetH264Trans", dev, chn, (unsigned[]){ 0, 0, 13 }, 0);
    plain(tag, "GetH264Trans", dev, chn, (unsigned[3]){ 0 }, 3);
    plain(tag, "SetH264Trans", dev, chn, (unsigned[]){ 1, 0, 0 }, 0);
    plain(tag, "SetH265Trans", dev, chn, (unsigned[]){ 0, 2, 0 }, 0);
    plain(tag, "SetH265Trans", dev, chn, (unsigned[]){ 0, 0, 5 }, 0);
    plain(tag, "GetH265Trans", dev, chn, (unsigned[3]){ 0 }, 3);
    plain(tag, "SetH264Dblk", dev, chn, (unsigned[]){ 1, 2, 3 }, 0);
    plain(tag, "GetH264Dblk", dev, chn, (unsigned[3]){ 0 }, 3);
    plain(tag, "SetRcPriority", dev, chn, (unsigned[]){ 2 }, 0);
    plain(tag, "SetSuperFrameCfg", dev, chn, (unsigned[]){ 2, 2000000, 1000000, 0 }, 0);
    plain(tag, "GetSuperFrameCfg", dev, chn, (unsigned[4]){ 0 }, 4);
    plain(tag, "SetSuperFrameCfg", dev, chn, (unsigned[4]){ 0 }, 0);
    plain(tag, "SetFrameLostStrategy", dev, chn, (unsigned[]){ 1, 1000000, 0, 3 }, 0);
    plain(tag, "GetFrameLostStrategy", dev, chn, (unsigned[4]){ 0 }, 4);
    plain(tag, "SetFrameLostStrategy", dev, chn, (unsigned[4]){ 0 }, 0);
    plain(tag, "SetRefParam", dev, chn, (unsigned[]){ 1, 0, 0 }, 0);
    plain(tag, "SetCrop", dev, chn, (unsigned[]){ 1, 3, 0, 64, 64 }, 0);
    plain(tag, "SetCrop", dev, chn, (unsigned[5]){ 0 }, 0);
    plain(tag, "SetRoiCfg", dev, chn, (unsigned[]){ 0, 1, 40, 0, 0, 64, 64 }, 0);
    plain(tag, "SetRoiCfg", dev, chn, (unsigned[]){ 16, 1, 0, 0, 0, 64, 64 }, 0);
    {
        unsigned roi[7];
        char what[96];

        for (unsigned idx = 0; idx < 17; idx += 16) {
            memset(roi, 0x5a, sizeof roi);
            snprintf(what, sizeof what, "%s GetRoiCfg %u", tag, idx);
            int rc = CALL(int (*)(int, int, unsigned, void *), "MI_VENC_GetRoiCfg", dev, chn, idx, roi);
            line(what, rc, "%s", hex(roi, 7));
        }
    }
    plain(tag, "SetInputSourceConfig", dev, chn, (unsigned[]){ 4 }, 0);
    plain(tag, "SetInputSourceConfig", dev, chn, (unsigned[]){ 0 }, 0);
    plain(tag, "SetSmartDetInfo", dev, chn, (unsigned[10]){ 0 }, 0);
    plain(tag, "SetIntraRefresh", dev, chn, (unsigned[]){ 1, 16, 30 }, 0);
    plain(tag, "GetIntraRefresh", dev, chn, (unsigned[3]){ 0 }, 3);
    plain(tag, "SetIntraRefresh", dev, chn, (unsigned[3]){ 0 }, 0);
    {
        char what[96];
        unsigned n = 0x5a;

        snprintf(what, sizeof what, "%s SetMaxStreamCnt 4", tag);
        line(what, CALL(f_dcw, "MI_VENC_SetMaxStreamCnt", dev, chn, 4), "");
        snprintf(what, sizeof what, "%s GetMaxStreamCnt", tag);
        line(what, CALL(f_dcp, "MI_VENC_GetMaxStreamCnt", dev, chn, &n), "%u", n);
        snprintf(what, sizeof what, "%s EnableIdr", tag);
        line(what, CALL(f_dcb, "MI_VENC_EnableIdr", dev, chn, 1), "");
        snprintf(what, sizeof what, "%s RequestIdr unstarted", tag);
        line(what, CALL(f_dcb, "MI_VENC_RequestIdr", dev, chn, 0), "");
        snprintf(what, sizeof what, "%s InsertUserData", tag);
        line(what, CALL(int (*)(int, int, void *, unsigned), "MI_VENC_InsertUserData", dev, chn, "microcam", 8), "");
        snprintf(what, sizeof what, "%s InsertUserData too long", tag);
        line(what, CALL(int (*)(int, int, void *, unsigned), "MI_VENC_InsertUserData", dev, chn, "microcam", 0x401), "");
    }
}

/* one NV12 picture into the channel's input port: a gradient moved by `k` */
static int feed(const char *what, int dev, int chn, int k)
{
    MI_SYS_ChnPort_t port = { E_MI_MODULE_ID_VENC, dev, chn, 0 };
    MI_SYS_BufConf_t conf;
    MI_SYS_BUF_HANDLE h;
    void *va = 0;
    int r;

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
    MI_SYS_FrameData_t *f = &held_info.stFrameData;
    unsigned size = f->u32BufSize, st = f->u32Stride[0];

    if (!MI_SYS_Mmap(f->phyAddr[0], size, &va, 0)) {
        unsigned char *py = va, *pc = py + (f->phyAddr[1] - f->phyAddr[0]);

        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++)
                py[y * st + x] = (x + y + 7 * k) & 0xff;
        for (int y = 0; y < H / 2; y++)
            for (int x = 0; x < W; x++)
                pc[y * st + x] = x & 1 ? 128 + (y & 31) : 128 - (x & 63);
        MI_SYS_FlushInvCache(va, size);
        MI_SYS_Munmap(va, size);
    }
    held_info.u64Pts = 1000 + k;
    r = MI_SYS_ChnInputPortPutBufPa(h, &held_info, 0);
    held = -1;
    line(what, r, "");
    return r;
}

/* GetStream with `count` packs, each pack printed, the stream's own fields, then ReleaseStream */
static void get_frame(const char *what, int dev, int chn, unsigned count, int wait_ms, int release)
{
    struct pack p[16];
    struct stream s;
    char w[120];

    memset(p, 0x5a, sizeof p);
    memset(&s, 0x5a, sizeof s);
    s.packs = p, s.count = count;
    int rc = CALL(int (*)(int, int, void *, int), "MI_VENC_GetStream", dev, chn, &s, wait_ms);
    unsigned n = 0;

    while (rc == 0 && n < count && n < 16) {
        int end = p[n].frame_end;

        n++;
        if (end)
            break;
    }
    line(what, rc, "seq=%u buf=%s info=%s", s.seq, s.buf ? "set" : "0", hex(s.info, 14));
    for (unsigned i = 0; i < n; i++) {
        snprintf(w, sizeof w, "%s pack %u", what, i);
        line(w, 0, "%s pts=%llu", pack_text(&p[i], 1), p[i].pts);
    }
    if (!release)
        return;
    s.count = n;
    snprintf(w, sizeof w, "%s ReleaseStream", what);
    rc = CALL(f_dcp, "MI_VENC_ReleaseStream", dev, chn, &s);
    line(w, rc, "seq=%u buf=%s", s.seq, s.buf ? "set" : "0");
}

/* A frame of several records, the second one's read refused: the first goes back or stays taken (the caller is not
 * told how many it holds, so it releases one), and the rest of the frame is read as after any other. */
static void refused_second(const char *tag, int dev, int chn)
{
    struct pack p[16];
    struct stream s;
    char what[96];

    snprintf(what, sizeof what, "%s frame for the refused read in", tag);
    if (feed(what, dev, chn, 10))
        return;
    memset(p, 0x5a, sizeof p);
    memset(&s, 0x5a, sizeof s);
    s.packs = p, s.count = 16;
    reads_seen = given_back = 0;
    refuse_read_no = 2;
    int rc = CALL(int (*)(int, int, void *, int), "MI_VENC_GetStream", dev, chn, &s, 1000);
    refuse_read_no = 0;
    snprintf(what, sizeof what, "%s GetStream second record refused", tag);
    line(what, rc, "buf=%s records given back=%d", s.buf ? "set" : "0", given_back);
    s.count = 1;
    snprintf(what, sizeof what, "%s ReleaseStream after the refusal", tag);
    line(what, CALL(f_dcp, "MI_VENC_ReleaseStream", dev, chn, &s), "buf=%s", s.buf ? "set" : "0");
    for (int j = 0; j < 6; j++) {
        snprintf(what, sizeof what, "%s refused read, the rest of the frame %d", tag, j);
        get_frame(what, dev, chn, 1, 100, 1);
    }
}

static void encode(const char *tag, int dev, int chn, int frames, int codec)
{
    char what[96];

    snprintf(what, sizeof what, "%s StartRecvPic", tag);
    line(what, CALL(f_dc, "MI_VENC_StartRecvPic", dev, chn), "");
    snprintf(what, sizeof what, "%s StartRecvPicEx", tag);
    line(what, CALL(f_dcp, "MI_VENC_StartRecvPicEx", dev, chn, (int[]){ -1 }), "");
    snprintf(what, sizeof what, "%s GetStream none yet", tag);
    get_frame(what, dev, chn, 4, 0, 0);
    snprintf(what, sizeof what, "%s GetStream no packs", tag);
    {
        struct stream s = { NULL, 4, 7 };
        int rc = CALL(int (*)(int, int, void *, int), "MI_VENC_GetStream", dev, chn, &s, 0);

        line(what, rc, "seq=%x", s.seq);
        s.packs = (struct pack *)&s, s.count = 0, s.seq = 7;
        snprintf(what, sizeof what, "%s GetStream count 0", tag);
        rc = CALL(int (*)(int, int, void *, int), "MI_VENC_GetStream", dev, chn, &s, 0);
        line(what, rc, "seq=%x", s.seq);
        snprintf(what, sizeof what, "%s GetStream wait -2", tag);
        rc = CALL(int (*)(int, int, void *, int), "MI_VENC_GetStream", dev, chn, &s, -2);
        line(what, rc, "seq=%x", s.seq);
        s.buf = 0;
        snprintf(what, sizeof what, "%s ReleaseStream nothing held", tag);
        line(what, CALL(f_dcp, "MI_VENC_ReleaseStream", dev, chn, &s), "seq=%x", s.seq);
    }
    for (int k = 0; k < frames; k++) {
        snprintf(what, sizeof what, "%s frame %d in", tag, k);
        if (feed(what, dev, chn, k))
            break;
        snprintf(what, sizeof what, "%s frame %d", tag, k);
        get_frame(what, dev, chn, k == 2 ? 1 : 16, 1000, 1);
        if (k == 2) {
            /* the rest of the frame read on with one pack a call */
            for (int j = 0; j < 4; j++) {
                snprintf(what, sizeof what, "%s frame %d rest %d", tag, k, j);
                get_frame(what, dev, chn, 1, 100, 1);
            }
        }
        if (k == 1 && codec != 4) {
            snprintf(what, sizeof what, "%s RequestIdr", tag);
            line(what, CALL(f_dcb, "MI_VENC_RequestIdr", dev, chn, 0), "");
        }
    }
    snprintf(what, sizeof what, "%s Query", tag);
    {
        unsigned q[10];

        int rc = CALL(f_dcp, "MI_VENC_Query", dev, chn, q);
        line(what, rc, "left_pics=%u frames=%u packs=%u", q[0], q[2], q[4]);
    }
    snprintf(what, sizeof what, "%s GetFd", tag);
    {
        int a = CALL(f_dc, "MI_VENC_GetFd", dev, chn), b = CALL(f_dc, "MI_VENC_GetFd", dev, chn);

        line(what, 0, "%s %s", a > 0 ? "fd" : "none", a == b ? "same again" : "another");
        snprintf(what, sizeof what, "%s CloseFd", tag);
        line(what, CALL(f_dc, "MI_VENC_CloseFd", dev, chn), "");
        snprintf(what, sizeof what, "%s GetFd after CloseFd", tag);
        b = CALL(f_dc, "MI_VENC_GetFd", dev, chn);
        line(what, 0, "%s", a == b ? "same" : "another");
    }
    snprintf(what, sizeof what, "%s ResetChn started", tag);
    line(what, CALL(f_dc, "MI_VENC_ResetChn", dev, chn), "");
    snprintf(what, sizeof what, "%s StopRecvPic", tag);
    line(what, CALL(f_dc, "MI_VENC_StopRecvPic", dev, chn), "");
    snprintf(what, sizeof what, "%s ResetChn", tag);
    line(what, CALL(f_dc, "MI_VENC_ResetChn", dev, chn), "");
    snprintf(what, sizeof what, "%s DupChn", tag);
    line(what, CALL(f_dc, "MI_VENC_DupChn", dev, chn), "");
    {
        struct pack p;
        struct stream s = { &p, 1, 7, 1 };

        snprintf(what, sizeof what, "%s ReleaseStream after DupChn", tag);
        line(what, CALL(f_dcp, "MI_VENC_ReleaseStream", dev, chn, &s), "seq=%x", s.seq);
    }
    snprintf(what, sizeof what, "%s frame after DupChn in", tag);
    if (!feed(what, dev, chn, 9)) {
        snprintf(what, sizeof what, "%s frame after DupChn", tag);
        get_frame(what, dev, chn, 16, 1000, 1);
    }
    if (codec == 2 || codec == 3)
        refused_second(tag, dev, chn);
    snprintf(what, sizeof what, "%s StopRecvPic again", tag);
    line(what, CALL(f_dc, "MI_VENC_StopRecvPic", dev, chn), "");
}

/* the custom QP maps and the histogram on the H.264 channel */
static void maps(const char *tag, int dev, int chn)
{
    typedef int (*f_alloc)(int, int, unsigned long long *, void **);
    typedef int (*f_apply)(int, int, unsigned long long);
    unsigned long long pa[3] = { 0 };
    void *va[3] = { 0 };
    char what[96];
    void *histo = NULL;

    snprintf(what, sizeof what, "%s GetLastHistoStaticInfo off", tag);
    line(what, CALL(f_dcp, "MI_VENC_GetLastHistoStaticInfo", dev, chn, &histo), "%s", histo ? "copy" : "none");
    snprintf(what, sizeof what, "%s SetAdvCustRcAttr histo", tag);
    line(what, CALL(f_dcp, "MI_VENC_SetAdvCustRcAttr", dev, chn, (unsigned char[]){ 1, 0, 0, 1 }), "");
    snprintf(what, sizeof what, "%s GetLastHistoStaticInfo on", tag);
    {
        int rc = CALL(f_dcp, "MI_VENC_GetLastHistoStaticInfo", dev, chn, &histo);
        line(what, rc, "%s", rc == 0 && histo ? hex(histo, 12) : "");
    }
    snprintf(what, sizeof what, "%s ReleaseHistoStaticInfo", tag);
    line(what, CALL(f_dc, "MI_VENC_ReleaseHistoStaticInfo", dev, chn), "");
    for (int i = 0; i < 2; i++) {
        snprintf(what, sizeof what, "%s AllocCustomMap %d", tag, i);
        int rc = CALL(f_alloc, "MI_VENC_AllocCustomMap", dev, chn, &pa[i], &va[i]);
        line(what, rc, "%s", rc ? "" : i && pa[1] == pa[0] ? "the same map" : "a map");
    }
    if (va[0])
        memset(va[0], 0, 64);
    snprintf(what, sizeof what, "%s ApplyCustomMap first", tag);
    line(what, CALL(f_apply, "MI_VENC_ApplyCustomMap", dev, chn, pa[0]), "");
    snprintf(what, sizeof what, "%s AllocCustomMap after apply", tag);
    {
        int rc = CALL(f_alloc, "MI_VENC_AllocCustomMap", dev, chn, &pa[2], &va[2]);
        line(what, rc, "%s", rc ? "" : pa[2] == pa[0] ? "the applied map" : "the other map");
    }
    snprintf(what, sizeof what, "%s ApplyCustomMap other", tag);
    line(what, CALL(f_apply, "MI_VENC_ApplyCustomMap", dev, chn, pa[2]), "");
    snprintf(what, sizeof what, "%s ApplyCustomMap not a map", tag);
    line(what, CALL(f_apply, "MI_VENC_ApplyCustomMap", dev, chn, 0x1000ULL), "");
    snprintf(what, sizeof what, "%s FreeCustomMap", tag);
    line(what, CALL(f_dc, "MI_VENC_FreeCustomMap", dev, chn), "");
    snprintf(what, sizeof what, "%s FreeCustomMap again", tag);
    line(what, CALL(f_dc, "MI_VENC_FreeCustomMap", dev, chn), "");
}

static int create(const char *tag, int dev, int chn, unsigned *a)
{
    char what[96];
    int rc;

    snprintf(what, sizeof what, "%s CreateChn", tag);
    line(what, rc = CALL(f_dcp, "MI_VENC_CreateChn", dev, chn, a), "");
    snprintf(what, sizeof what, "%s CreateChn again", tag);
    line(what, CALL(f_dcp, "MI_VENC_CreateChn", dev, chn, a), "");
    return rc;
}

static void destroy(const char *tag, int dev, int chn)
{
    char what[96];

    snprintf(what, sizeof what, "%s DestroyChn", tag);
    line(what, CALL(f_dc, "MI_VENC_DestroyChn", dev, chn), "");
    snprintf(what, sizeof what, "%s DestroyChn again", tag);
    line(what, CALL(f_dc, "MI_VENC_DestroyChn", dev, chn), "");
}

int main(int argc, char **argv)
{
    unsigned a[19];

    if (argc < 2) {
        fprintf(stderr, "usage: venclibcalls <libmi_venc.so>\n");
        return 2;
    }
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGHUP, on_signal);
    MI_SYS_Init(0);
    lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        printf("dlopen: %s\n", dlerror());
        return 1;
    }
    checks();
    parses();
    /* every parameter call on a channel 9 of each codec */
    jpeg_attr(a, W, H);
    if (!create("JPEG", 8, 9, a)) {
        params("JPEG", 8, 9);
        destroy("JPEG", 8, 9);
    }
    h26x_attr(a, 2, W, H);
    if (!create("H264", 0, 9, a)) {
        params("H264", 0, 9);
        maps("H264", 0, 9);
        destroy("H264", 0, 9);
    }
    h26x_attr(a, 3, W, H);
    if (!create("H265", 0, 9, a)) {
        params("H265", 0, 9);
        destroy("H265", 0, 9);
    }
    /* encoding on channel 5, the H.26x ones by slice */
    jpeg_attr(a, W, H);
    if (!create("JPEG enc", 8, 5, a)) {
        line("JPEG enc SetMaxStreamCnt", CALL(f_dcw, "MI_VENC_SetMaxStreamCnt", 8, 5, 3), "");
        encode("JPEG enc", 8, 5, 4, 4);
        /* a call that sent device 0 in the device's place reached channel 5 of device 0, which is not made here */
        line("JPEG enc ApplyCustomMap", CALL(int (*)(int, int, unsigned long long), "MI_VENC_ApplyCustomMap", 8, 5, 0x1000ULL), "");
        destroy("JPEG enc", 8, 5);
    }
    h26x_attr(a, 2, W, H);
    a[5] = 0;                                   /* by slice: a record a slice */
    if (!create("H264 enc", 0, 5, a)) {
        plain("H264 enc", "SetH264SliceSplit", 0, 5, (unsigned[]){ 1, 8 }, 0);
        encode("H264 enc", 0, 5, 4, 2);
        destroy("H264 enc", 0, 5);
    }
    h26x_attr(a, 3, W, H);
    a[5] = 0;                                   /* by slice: a record a slice */
    if (!create("H265 enc", 0, 5, a)) {
        plain("H265 enc", "SetH265SliceSplit", 0, 5, (unsigned[]){ 1, 8 }, 0);
        encode("H265 enc", 0, 5, 4, 3);
        destroy("H265 enc", 0, 5);
    }
    /* the device, last: the descriptor closes when the library's count of devices returns to 0 */
    line("CreateDev 1", CALL(int (*)(int, void *), "MI_VENC_CreateDev", 1, (unsigned[]){ 1920, 1080 }), "");
    line("CreateDev 1 again", CALL(int (*)(int, void *), "MI_VENC_CreateDev", 1, (unsigned[]){ 1920, 1080 }), "");
    line("DestroyDev 1", CALL(int (*)(int), "MI_VENC_DestroyDev", 1), "");
    line("DestroyDev 1 again", CALL(int (*)(int), "MI_VENC_DestroyDev", 1), "");
    line("DestroyDev 1 third", CALL(int (*)(int), "MI_VENC_DestroyDev", 1), "");
    line("DestroyDev 9 never made", CALL(int (*)(int), "MI_VENC_DestroyDev", 9), "");
    MI_SYS_Exit(0);
    return 0;
}
