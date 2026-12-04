/* The sensor pad's and the video input's interface, one call a line: each /dev/mi_sensor and /dev/mi_vif ioctl with good
 * and wrong arguments — for vifcompare.py, which runs it on the stock mi_sensor.ko / mi_vif.ko and on microcam_sensor.ko
 * / microcam_vif.ko and compares the lines. Prints «<call>: rc=<code> <what came back>»; addresses, times and what the
 * sensor's exposure moves are left out.
 * PHASE=live (beside microcamd): the reads of microcamd's pad 0 and VIF device 0, and the refusals that leave them as
 *   they are.
 * PHASE=own (microcamd stopped): pad 0 brought up in its smallest mode, VIF group 0 and device 0 set up around it, port 0
 *   left unbound so its frames go into DRAM, and frames taken from it. The frames are never taken down — on the stock
 *   module a port whose frames stopped may never let its last tasks go — so after its last line it leaves a child
 *   holding the devices and exits; the caller reboots the camera.
 * With OURS=1 the own phase goes on with the cases of ours alone: ptsth's window on the DRAM frames; a second stitched
 *   group (viffaults.ko in /tmp reads what mhal holds for it); the port, the device and the last close taken down while
 *   the sensor's frames stopped, each brought up again and its frames taken; EnableDev / DisableDev of a group not made.
 *   On the stock module they would hang or stop the kernel.
 * usage: PHASE=live|own [OURS=1] vifcalls */
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include "mi.h"

static int snr, vif;
#define VIF_PROC "/proc/mi_modules/mi_vif/mi_vif0"

/* the MI ioctl: the payload behind {len, pad, ptr} (mi-user-abi.md §3.1); the result code, or -1 */
static int call(int fd, int nr, void *p, unsigned len)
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

/* a call with `n` payload words, the words from `from` on printed when it succeeded */
static int words(const char *what, int fd, int nr, const unsigned *in, int n, int from)
{
    unsigned p[32] = { 0 };
    char s[400] = "", *e = s;
    int r, i;

    memcpy(p, in, n * 4);
    r = call(fd, nr, p, n * 4);
    for (i = from; !r && i < n && e < s + sizeof s - 12; i++)
        e += sprintf(e, "%s%x", e == s ? "" : " ", p[i]);
    line(what, r, s);
    return r;
}

#define W(...) ((const unsigned[]){ __VA_ARGS__ }), (int)(sizeof((const unsigned[]){ __VA_ARGS__ }) / 4)

/* ---- the sensor pad ---- */

struct res { unsigned short x, y, w, h, ow, oh; unsigned max, min; char desc[32]; } __attribute__((packed));
struct plane { unsigned id; char name[32]; unsigned short x, y, w, h; unsigned bayer, prec, hdr, shutter, gain, comp,
               pixel; };

static void res_line(const char *what, int r, const struct res *q, int idx)
{
    char s[200] = "";

    if (!r)
        snprintf(s, sizeof s, "%s%d crop %u,%u %ux%u out %ux%u fps %u..%u «%.32s»", idx < 0 ? "" : "idx ",
                 idx < 0 ? 0 : idx, q->x, q->y, q->w, q->h, q->ow, q->oh, q->min, q->max, q->desc);
    line(what, r, s);
}

static int get_res(const char *what, unsigned pad, unsigned idx, struct res *out)
{
    struct { unsigned pad; unsigned char idx, rsv[3]; struct res r; } p = { pad, idx };
    int r = call(snr, 9, &p, sizeof p);

    res_line(what, r, &p.r, -1);
    if (out)
        *out = p.r;
    return r;
}

static void cur_res(const char *what, unsigned pad)
{
    struct { unsigned pad; unsigned char idx, rsv[3]; struct res r; } p = { pad };
    int r = call(snr, 0xa, &p, sizeof p);

    res_line(what, r, &p.r, p.idx);
}

/* plane info without what the exposure moves (shutter, gains) */
static int plane_info(const char *what, unsigned pad, unsigned n, struct plane *out)
{
    struct { unsigned pad, plane; struct plane q; } p = { pad, n };
    char s[200] = "";
    int r = call(snr, 3, &p, sizeof p);

    if (!r)
        snprintf(s, sizeof s, "id %u «%.32s» %u,%u %ux%u bayer %u prec %u hdr %u pixel %#x", p.q.id, p.q.name, p.q.x,
                 p.q.y, p.q.w, p.q.h, p.q.bayer, p.q.prec, p.q.hdr, p.q.pixel);
    line(what, r, s);
    if (out)
        *out = p.q;
    return r;
}

/* a proc command: what write() said */
static void proc(const char *what, const char *file, const char *cmd)
{
    int fd = open(file, O_WRONLY);
    char s[40];
    int r;

    if (fd < 0) {
        line(what, -1, "not opened");
        return;
    }
    r = write(fd, cmd, strlen(cmd));
    snprintf(s, sizeof s, "write %d", r < 0 ? -1 : r == (int)strlen(cmd) ? 0 : r);
    close(fd);
    line(what, 0, s);
}

static void orien(const char *what, unsigned pad)
{
    unsigned p[2] = { pad, 0 };
    char s[40] = "";
    int r = call(snr, 0xd, p, 8);

    if (!r)
        snprintf(s, sizeof s, "mirror %u flip %u", p[1] & 0xff, (p[1] >> 8) & 0xff);
    line(what, r, s);
}

static void sensor_reads(const char *tag)
{
    char n[80];
    unsigned pads[] = { 0, 1, 3, 4, 9 }, i, cnt[2] = { 0, 0 };
    int r;

    for (i = 0; i < 5; i++) {
        snprintf(n, sizeof n, "%s GetPadInfo %u", tag, pads[i]);
        words(n, snr, 2, W(pads[i], 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0), 1);
    }
    snprintf(n, sizeof n, "%s GetPlaneInfo 0 0", tag); plane_info(n, 0, 0, NULL);
    snprintf(n, sizeof n, "%s GetPlaneInfo 0 1", tag); plane_info(n, 0, 1, NULL);
    snprintf(n, sizeof n, "%s GetPlaneInfo 0 4", tag); plane_info(n, 0, 4, NULL);
    snprintf(n, sizeof n, "%s GetPlaneInfo 4 0", tag); plane_info(n, 4, 0, NULL);
    snprintf(n, sizeof n, "%s GetPlaneInfo 1 0", tag); plane_info(n, 1, 0, NULL);
    snprintf(n, sizeof n, "%s QueryResCount 0", tag);
    cnt[0] = 0;
    r = call(snr, 8, cnt, 8);
    { char s[20]; snprintf(s, sizeof s, "%u", cnt[1]); line(n, r, r ? "" : s); }
    snprintf(n, sizeof n, "%s QueryResCount 4", tag); words(n, snr, 8, W(4, 0), 1);
    for (i = 0; i <= cnt[1] && i < 40; i++) {
        snprintf(n, sizeof n, "%s GetRes 0 %u", tag, i);
        get_res(n, 0, i, NULL);
    }
    snprintf(n, sizeof n, "%s GetRes 0 255", tag); get_res(n, 0, 255, NULL);
    snprintf(n, sizeof n, "%s GetRes 4 0", tag); get_res(n, 4, 0, NULL);
    snprintf(n, sizeof n, "%s GetCurRes 0", tag); cur_res(n, 0);
    snprintf(n, sizeof n, "%s GetCurRes 4", tag); cur_res(n, 4);
    snprintf(n, sizeof n, "%s GetFps 0", tag); words(n, snr, 4, W(0, 0), 1);
    snprintf(n, sizeof n, "%s GetFps 4", tag); words(n, snr, 4, W(4, 0), 1);
    snprintf(n, sizeof n, "%s GetFps 9", tag); words(n, snr, 4, W(9, 0), 1);
    snprintf(n, sizeof n, "%s GetOrien 0", tag); orien(n, 0);
    snprintf(n, sizeof n, "%s GetOrien 4", tag); orien(n, 4);
    for (i = 0; i < 5; i++) {
        snprintf(n, sizeof n, "%s GetPlaneMode %u", tag, pads[i]);
        words(n, snr, 0xf, W(pads[i], 0xff), 1);
    }
    snprintf(n, sizeof n, "%s GetAnadecSrcAttr 0 0", tag); words(n, snr, 6, W(0, 0, 1, 2, 3, 4, 5), 2);
    snprintf(n, sizeof n, "%s GetAnadecSrcAttr 0 4", tag); words(n, snr, 6, W(0, 4, 1, 2, 3, 4, 5), 2);
}

/* ---- the video input ---- */

static void vif_reads(const char *tag)
{
    char n[80];
    unsigned i;

    for (i = 0; i <= 4; i++) {
        snprintf(n, sizeof n, "%s GetDevGroupAttr %u", tag, i);
        words(n, vif, 3, W(i, 0, 0, 0, 0, 0, 0, 0), 1);
    }
    {
        unsigned devs[] = { 0, 1, 4, 15, 16 };

        for (i = 0; i < 5; i++) {
            snprintf(n, sizeof n, "%s GetDevAttr %u", tag, devs[i]);
            words(n, vif, 5, W(devs[i], 0, 0, 0, 0, 0), 1);
            snprintf(n, sizeof n, "%s GetDevStatus %u", tag, devs[i]);
            words(n, vif, 8, W(devs[i], 0, 0, 0, 0, 0), 1);
        }
    }
    snprintf(n, sizeof n, "%s GetOutputPortAttr 0 0", tag); words(n, vif, 0xa, W(0, 0, 0, 0, 0, 0, 0), 2);
    snprintf(n, sizeof n, "%s GetOutputPortAttr 0 1", tag); words(n, vif, 0xa, W(0, 1, 0, 0, 0, 0, 0), 2);
    snprintf(n, sizeof n, "%s GetOutputPortAttr 0 2", tag); words(n, vif, 0xa, W(0, 2, 0, 0, 0, 0, 0), 2);
    snprintf(n, sizeof n, "%s GetOutputPortAttr 16 0", tag); words(n, vif, 0xa, W(16, 0, 0, 0, 0, 0, 0), 2);
    snprintf(n, sizeof n, "%s GetOutputPortAttr 5 0", tag); words(n, vif, 0xa, W(5, 0, 0, 0, 0, 0, 0), 2);
}

/* Query without the counters that run on: whether the port is on, its size; how many frames started or were lost only
 * as whether any (the losses of DRAM frames depend on when the buffers came) */
#define UNTOUCHED 0xdeadbeefu
static void query(const char *what, unsigned dev, unsigned port)
{
    unsigned p[9] = { dev, port, UNTOUCHED, UNTOUCHED, UNTOUCHED, UNTOUCHED, UNTOUCHED, UNTOUCHED, UNTOUCHED };
    char s[120] = "";
    int r = call(vif, 0xd, p, sizeof p);

    if (!r)
        snprintf(s, sizeof s, "on %s starts %s fps %s vbfail %u %ux%u",
                 p[2] == UNTOUCHED ? "untouched" : (p[2] & 0xff) ? "1" : "0",
                 p[3] == UNTOUCHED ? "untouched" : p[3] ? "running" : "0",
                 p[4] == UNTOUCHED ? "untouched" : p[4] ? "some" : "0", p[6], p[7], p[8]);
    line(what, r, s);
}

/* a group attribute: interface, work mode, HDR, clock edge, mclk, scan, stitch mask */
static int group(const char *what, unsigned g, unsigned intf, unsigned work, unsigned hdr, unsigned clk)
{
    return words(what, vif, 0, W(g, intf, work, hdr, clk, 0, 0, 0), 8);
}

/* a device attribute: pixel, rect x|y<<16, w|h<<16, field, H2T1P */
static int dev_attr(const char *what, unsigned dev, unsigned pixel, unsigned x, unsigned y, unsigned w, unsigned h,
                    unsigned field, unsigned halve)
{
    return words(what, vif, 4, W(dev, pixel, x | y << 16, w | h << 16, field, halve), 6);
}

/* an output port attribute: cap x|y<<16, w|h<<16, dest w|h<<16, pixel, rate */
static int port_attr(const char *what, unsigned dev, unsigned port, unsigned x, unsigned y, unsigned w, unsigned h,
                     unsigned dw, unsigned dh, unsigned pixel, unsigned rate)
{
    return words(what, vif, 9, W(dev, port, x | y << 16, w | h << 16, dw | dh << 16, pixel, rate), 7);
}

/* a callback ioctl, its MI_VIF_CallBackParam_t {mode, irq, fn, data} behind a pointer */
static void callback(const char *what, int nr, unsigned dev, unsigned mode, unsigned irq, unsigned fn)
{
    unsigned c[5] = { mode, irq, fn, 0, 0 };

    words(what, vif, nr, W(dev, (unsigned)(unsigned long)c), 2);
}

/* viffaults.ko loaded with `arg`: its result, then unloaded */
static void faults(const char *what, const char *arg)
{
    char c[160], res[160] = "";
    FILE *f;
    int r;

    snprintf(c, sizeof c, "insmod /tmp/viffaults.ko %s", arg);
    r = system(c);
    f = fopen("/sys/module/viffaults/parameters/result", "r");
    if (f) {
        if (!fgets(res, sizeof res, f))
            res[0] = 0;
        res[strcspn(res, "\n")] = 0;
        fclose(f);
    }
    (void)!system("rmmod viffaults");
    line(what, r, res);
}

/* the sensor's pixel format as VIF takes it: its Bayer format, or its own when not Bayer */
static unsigned pixel_of(const struct plane *q)
{
    return q->bayer >= 12 ? q->pixel : 0x14 + q->prec * 12 + q->bayer;
}

static void live(void)
{
    struct plane q;
    unsigned pix;

    sensor_reads("live");
    plane_info("live plane 0", 0, 0, &q);
    pix = pixel_of(&q);
    words("live Disable 1", snr, 1, W(1), 1);
    words("live Disable 4", snr, 1, W(4), 1);
    words("live Disable 9", snr, 1, W(9), 1);
    words("live Enable 4", snr, 0, W(4), 1);
    words("live SetRes 4 0", snr, 0xb, W(4, 0), 2);
    words("live SetPlaneMode 4 0", snr, 0xe, W(4, 0), 2);
    words("live SetOrien 4", snr, 0xc, W(4, 0), 2);
    words("live SetFps 4 30", snr, 5, W(4, 30), 2);
    words("live SetFps 9 30", snr, 5, W(9, 30), 2);
    words("live SetAnadecSrcAttr 4 0", snr, 7, W(4, 0, 1, 2, 3, 4, 5), 7);
    words("live CustFunction no data", snr, 0x10, W(0, 0x77, 4, 0, 0), 5);
    {
        unsigned data = 0x5a5a5a5a;

        words("live CustFunction pad 4", snr, 0x10, W(4, 0x77, 4, (unsigned)(unsigned long)&data, 0), 5);
    }
    proc("live setmirrorflip 1", "/proc/mi_modules/mi_sensor/mi_sensor0", "setmirrorflip 1 0 0");
    proc("live setmirrorflip 4", "/proc/mi_modules/mi_sensor/mi_sensor0", "setmirrorflip 4 0 0");
    proc("live setfps 1", "/proc/mi_modules/mi_sensor/mi_sensor0", "setfps 1 30");
    proc("live setfps 4", "/proc/mi_modules/mi_sensor/mi_sensor0", "setfps 4 30");

    vif_reads("live");
    query("live Query 0 0", 0, 0);
    query("live Query 0 1", 0, 1);
    query("live Query 1 0", 1, 0);
    query("live Query 0 2", 0, 2);
    query("live Query 16 0", 16, 0);
    group("live CreateDevGroup 0 again", 0, 4, 0, 0, 2);
    group("live CreateDevGroup 4", 4, 4, 0, 0, 2);
    group("live CreateDevGroup 1 intf 5", 1, 5, 0, 0, 2);
    group("live CreateDevGroup 1 work 3", 1, 4, 3, 0, 2);
    group("live CreateDevGroup 1 hdr 5", 1, 4, 0, 5, 2);
    group("live CreateDevGroup 1 clk 3", 1, 4, 0, 0, 3);
    words("live CreateDevGroupExt 4", vif, 1, W(4, 4, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0), 13);
    words("live DestroyDevGroup 0 on", vif, 2, W(0), 1);
    words("live DestroyDevGroup 1 absent", vif, 2, W(1), 1);
    words("live DestroyDevGroup 4", vif, 2, W(4), 1);
    dev_attr("live SetDevAttr 0 on", 0, pix, 0, 0, q.w, q.h, 0, 0);
    dev_attr("live SetDevAttr 4 no group", 4, pix, 0, 0, q.w, q.h, 0, 0);
    dev_attr("live SetDevAttr 16", 16, pix, 0, 0, q.w, q.h, 0, 0);
    words("live EnableDev 16", vif, 6, W(16), 1);
    words("live DisableDev 16", vif, 7, W(16), 1);
    port_attr("live SetOutputPortAttr 0 0 on", 0, 0, 0, 0, q.w, q.h, q.w, q.h, 0x99, 0);
    words("live GetOutputPortAttr 0 0 after", vif, 0xa, W(0, 0, 0, 0, 0, 0, 0), 2);
    port_attr("live SetOutputPortAttr 0 0 back", 0, 0, 0, 0, q.w, q.h, q.w, q.h, pix, 0);
    port_attr("live SetOutputPortAttr 0 2", 0, 2, 0, 0, q.w, q.h, q.w, q.h, pix, 0);
    port_attr("live SetOutputPortAttr 16 0", 16, 0, 0, 0, q.w, q.h, q.w, q.h, pix, 0);
    port_attr("live SetOutputPortAttr 4 0 off", 4, 0, 0, 0, q.w, q.h, q.w, q.h, pix, 0);
    port_attr("live SetOutputPortAttr 0 1 rate 5", 0, 1, 0, 0, 64, 64, 64, 64, 0x2c, 5);
    port_attr("live SetOutputPortAttr 0 1 pixel 0x13", 0, 1, 0, 0, 64, 64, 64, 64, 0x13, 0);
    port_attr("live SetOutputPortAttr 0 1 1x1", 0, 1, 0, 0, 1, 1, 1, 1, 0x2c, 0);
    port_attr("live SetOutputPortAttr 0 1 outside", 0, 1, q.w - 32, 0, 64, 64, 64, 64, 0x2c, 0);
    port_attr("live SetOutputPortAttr 0 1 grown", 0, 1, 0, 0, 64, 64, 128, 64, 0x2c, 0);
    port_attr("live SetOutputPortAttr 0 1 10-bit", 0, 1, 0, 0, 64, 64, 64, 64, pix, 0);
    port_attr("live SetOutputPortAttr 0 1 12-bit GB", 0, 1, 16, 8, 64, 64, 32, 32, 0x2f, 0);
    port_attr("live SetOutputPortAttr 0 1 12-bit R0", 0, 1, 16, 8, 64, 64, 32, 32, 0x30, 0);
    port_attr("live SetOutputPortAttr 0 1 12-bit RG", 0, 1, 16, 8, 64, 64, 32, 32, 0x2c, 0);
    words("live GetOutputPortAttr 0 1 after", vif, 0xa, W(0, 1, 0, 0, 0, 0, 0), 2);
    words("live EnableOutputPort 0 0 on", vif, 0xb, W(0, 0), 2);
    words("live EnableOutputPort 0 2", vif, 0xb, W(0, 2), 2);
    words("live EnableOutputPort 16 0", vif, 0xb, W(16, 0), 2);
    words("live EnableOutputPort 4 0 off", vif, 0xb, W(4, 0), 2);
    words("live DisableOutputPort 0 2", vif, 0xc, W(0, 2), 2);
    words("live DisableOutputPort 16 0", vif, 0xc, W(16, 0), 2);
    callback("live CallBackTask_Register mode 1", 0xe, 0, 1, 0, 0x1234);
    callback("live CallBackTask_Register irq 5", 0xe, 0, 0, 5, 0x1234);
    callback("live CallBackTask_UnRegister absent", 0xf, 0, 0, 0, 0x1234);
    callback("live CallBackTask_UnRegister mode 1", 0xf, 0, 1, 0, 0x1234);
    callback("live CallBackTask_UnRegister irq 3", 0xf, 0, 0, 3, 0x1234);
    faults("live kernel callback dev 0", "event=0");
    proc("live fpsth", VIF_PROC, "fpsth 0 0 0 0");
    proc("live ptsth", VIF_PROC, "ptsth 0 0 0 0");
    proc("live erasebuffer", VIF_PROC, "erasebuffer 0 1 0");
    vif_reads("live after");
}

/* the next frames of VIF device 0's unbound port 0 for `ms`: how many, and the first one's shape */
static void frames(const char *what, int ms)
{
    MI_SYS_ChnPort_t cp = { E_MI_MODULE_ID_VIF, 0, 0, 0 };
    MI_SYS_BufInfo_t b;
    MI_SYS_BUF_HANDLE hd;
    unsigned got = 0, first[0x80 / 4], ids = 0, last_id = 0, pts_up = 1;
    unsigned long long last_pts = 0;
    char s[300];
    int t;

    for (t = 0; t < ms; t += 5) {
        memset(&b, 0, sizeof b);
        if (MI_SYS_ChnOutputPortGetBufPa(&cp, &b, &hd)) {
            usleep(5000);
            continue;
        }
        if (!got++)
            memcpy(first, &b, sizeof first);
        else {
            ids += ((unsigned *)&b)[2] != last_id;
            pts_up &= b.u64Pts > last_pts;
        }
        last_id = ((unsigned *)&b)[2];
        last_pts = b.u64Pts;
        MI_SYS_ChnOutputPortPutBufPa(hd);
    }
    if (!got) {
        line(what, -1, "no frame");
        return;
    }
    /* MI_SYS_BufInfo_t: +0xc sideband high, +0x10 kind, +0x24 format, +0x28 compress, +0x30 field, +0x34 layout,
     * +0x38 w|h, +0x60 strides, +0x6c size */
    snprintf(s, sizeof s, "%s kind %u fmt %#x compress %u field %u layout %u %ux%u stride %u size %u side-mark %u "
             "ids-move %s pts-rise %s", got >= 5 ? "frames >= 5" : "frames < 5", first[4], first[9], first[10],
             first[12], first[13], first[14] & 0xffff, first[14] >> 16, first[24], first[27], first[3] >> 28 & 1,
             ids + 1 >= got ? "yes" : "no", pts_up ? "yes" : "no");
    line(what, 0, s);
}

/* VIF device 0's port 0 frames got and put back for `ms` */
static void take(int ms)
{
    MI_SYS_ChnPort_t cp = { E_MI_MODULE_ID_VIF, 0, 0, 0 };
    MI_SYS_BufInfo_t b;
    MI_SYS_BUF_HANDLE hd;
    int t;

    for (t = 0; t < ms; t += 5) {
        if (!MI_SYS_ChnOutputPortGetBufPa(&cp, &b, &hd))
            MI_SYS_ChnOutputPortPutBufPa(hd);
        usleep(5000);
    }
}

/* a numbered mark in the kernel log; then the lines holding `pat` after it, or -1 when the mark is not there */
static int log_mark(void)
{
    static int n;
    char s[40];
    int fd = open("/dev/kmsg", O_WRONLY);

    snprintf(s, sizeof s, "vifcalls mark %d\n", ++n);
    if (fd >= 0) {
        (void)!write(fd, s, strlen(s));
        close(fd);
    }
    return n;
}

static int log_since(int mark, const char *pat)
{
    FILE *p = popen("dmesg -s 1048576", "r");	/* busybox reads only the last 16 KiB without -s */
    char l[400], m[40];
    int n = 0, seen = 0;

    snprintf(m, sizeof m, "vifcalls mark %d", mark);
    while (p && fgets(l, sizeof l, p)) {
        if (strstr(l, m)) {
            seen = 1;
            n = 0;
        } else if (seen && strstr(l, pat))
            n++;
    }
    if (p)
        pclose(p);
    return seen ? n : -1;
}

/* the kernel log's lines holding `pat` after the mark: each distinct one (the first 24) once, with its count */
static void log_lines(int mark, const char *pat)
{
    static char kinds[24][160];
    int counts[24] = { 0 }, n = 0, seen = 0, i;
    FILE *p = popen("dmesg -s 1048576", "r");
    char l[400], m[40], *t;

    snprintf(m, sizeof m, "vifcalls mark %d", mark);
    while (p && fgets(l, sizeof l, p)) {
        if (strstr(l, m)) {
            seen = 1;
            continue;
        }
        if (!seen || !strstr(l, pat))
            continue;
        t = strchr(l, ']') ? strchr(l, ']') + 2 : l;
        t[strcspn(t, "\n")] = 0;
        for (i = 0; i < n && strncmp(kinds[i], t, sizeof kinds[i] - 1); i++)
            ;
        if (i == n && n < 24)
            snprintf(kinds[n++], sizeof kinds[0], "%.159s", t);
        if (i < 24)
            counts[i]++;
    }
    if (p)
        pclose(p);
    for (i = 0; i < n; i++)
        printf("note   x%d %s\n", counts[i], kinds[i]);
}

/* ptsth set, the frames taken for 600 ms: whether a frame's PTS step was logged */
static void pts_window(const char *what, const char *cmd)
{
    char n[80];
    int m, k;

    proc(what, VIF_PROC, cmd);
    m = log_mark();
    take(600);
    k = log_since(m, "PTS step");
    snprintf(n, sizeof n, "%s log", what);
    line(n, 0, k < 0 ? "mark lost" : k ? "warned" : "silent");
}

static long long ms_now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

/* a call ended in time or not; how long it took and whether ours dropped tasks go to the details only */
static void timed(const char *what, int r, long long t0, int mark)
{
    long long ms = ms_now() - t0;
    int drops = log_since(mark, "drops its");

    line(what, r, ms < 5000 ? "ended in time" : "late");
    printf("note %s: %lld ms, tasks dropped %s\n", what, ms, drops > 0 ? "yes" : drops ? "mark lost" : "no");
    log_lines(mark, "vif");
}

/* VIF device 0 and its DRAM port brought up again (the port's attribute kept or set), then its frames */
static void port_up(const char *tag, const struct plane *q, unsigned pix)
{
    MI_SYS_ChnPort_t cp = { E_MI_MODULE_ID_VIF, 0, 0, 0 };
    char n[80];

    snprintf(n, sizeof n, "%s SetOutputPortAttr 0 0", tag);
    port_attr(n, 0, 0, 0, 0, q->w, q->h, q->w, q->h, pix, 0);
    snprintf(n, sizeof n, "%s SetChnOutputPortDepth", tag);
    line(n, MI_SYS_SetChnOutputPortDepth(0, &cp, 2, 3), "");
    snprintf(n, sizeof n, "%s EnableOutputPort 0 0", tag);
    words(n, vif, 0xb, W(0, 0), 2);
    snprintf(n, sizeof n, "%s sensor on", tag);
    words(n, snr, 0, W(0), 1);
    snprintf(n, sizeof n, "%s frames", tag);
    frames(n, 1500);
}

static void ours_alone(const struct plane *q, unsigned pix)
{
    long long t0;
    int m, r;

    /* ptsth <dev> <port> <max> <min>: a step inside the window is not logged, one below or above it is */
    pts_window("ours ptsth inside", "ptsth 0 0 4000000000 1");
    pts_window("ours ptsth below", "ptsth 0 0 0 4000000000");
    pts_window("ours ptsth above", "ptsth 0 0 1 0");
    pts_window("ours ptsth off", "ptsth 0 0 0 0");

    /* group 2 with group 3 stitched in: device 12, the second group's, gets its own frame-start callback */
    words("ours CreateDevGroup 2 stitched 2 3", vif, 0, W(2, 4, 0, 0, 2, 0, 0, 0xc), 8);
    dev_attr("ours SetDevAttr 8", 8, pix, 0, 0, q->w, q->h, 0, 0);
    words("ours EnableDev 8", vif, 6, W(8), 1);
    faults("ours stitched device 12", "stitch=12");
    words("ours DisableDev 8", vif, 7, W(8), 1);
    words("ours DestroyDevGroup 2", vif, 2, W(2), 1);

    /* the sensor's frames stopped under a DRAM port's tasks: the port, the device, the last close each end */
    words("ours hang port sensor off", snr, 1, W(0), 1);
    usleep(300000);
    m = log_mark();
    t0 = ms_now();
    r = call(vif, 0xc, (unsigned[]){ 0, 0 }, 8);
    timed("ours hang port DisableOutputPort 0 0", r, t0, m);
    port_up("ours hang port", q, pix);

    words("ours hang dev sensor off", snr, 1, W(0), 1);
    usleep(300000);
    m = log_mark();
    t0 = ms_now();
    r = call(vif, 7, (unsigned[]){ 0 }, 4);
    timed("ours hang dev DisableDev 0", r, t0, m);
    words("ours hang dev EnableDev 0", vif, 6, W(0), 1);
    port_up("ours hang dev", q, pix);

    words("ours hang close sensor off", snr, 1, W(0), 1);
    usleep(300000);
    m = log_mark();
    t0 = ms_now();
    r = close(vif);
    timed("ours hang close", r, t0, m);
    vif = open("/dev/mi_vif", O_RDWR);
    line("ours reopen", vif < 0 ? -1 : 0, "");
    /* the group is gone with the last close: its device refused until it is made again */
    words("ours EnableDev 0 no group", vif, 6, W(0), 1);
    words("ours DisableDev 0 no group", vif, 7, W(0), 1);
    group("ours CreateDevGroup 0", 0, 4, 0, 0, 2);
    dev_attr("ours SetDevAttr 0", 0, pix, 0, 0, q->w, q->h, 0, 0);
    words("ours EnableDev 0", vif, 6, W(0), 1);
    port_up("ours hang close", q, pix);
}

static void own(void)
{
    struct plane q;
    struct res r, small = { 0 };
    unsigned cnt[2] = { 0, 0 }, i, best = 0, pix;
    MI_SYS_ChnPort_t cp = { E_MI_MODULE_ID_VIF, 0, 0, 0 };

    sensor_reads("own");
    call(snr, 8, cnt, 8);
    for (i = 0; i < cnt[1] && i < 40; i++) {
        struct { unsigned pad; unsigned char idx, rsv[3]; struct res r; } p = { 0, i };

        if (!call(snr, 9, &p, sizeof p) && (!small.ow || p.r.ow * p.r.oh < small.ow * small.oh)) {
            small = p.r;
            best = i;
        }
    }
    words("own GetPlaneMode 0 before", snr, 0xf, W(0, 0xff), 1);
    words("own SetPlaneMode 0 0", snr, 0xe, W(0, 0), 2);
    words("own SetRes 0 smallest", snr, 0xb, W(0, best), 2);
    words("own Enable 0", snr, 0, W(0), 1);
    cur_res("own GetCurRes 0", 0);
    words("own GetFps 0", snr, 4, W(0, 0), 1);
    words("own SetOrien 0 1 1", snr, 0xc, W(0, 0x101), 2);
    orien("own GetOrien 0 after", 0);
    proc("own setmirrorflip 0", "/proc/mi_modules/mi_sensor/mi_sensor0", "setmirrorflip 0 0 0");
    orien("own GetOrien 0 after proc", 0);
    words("own GetPlaneMode 0", snr, 0xf, W(0, 0xff), 1);
    words("own Disable 0", snr, 1, W(0), 1);
    words("own Disable 0 again", snr, 1, W(0), 1);
    words("own Enable 0 again", snr, 0, W(0), 1);
    sensor_reads("own on");
    plane_info("own plane 0", 0, 0, &q);
    pix = pixel_of(&q);
    (void)r;

    vif_reads("own");
    port_attr("own SetOutputPortAttr 0 0 no dev", 0, 0, 0, 0, q.w, q.h, q.w, q.h, pix, 0);
    words("own EnableOutputPort 0 0 no dev", vif, 0xb, W(0, 0), 2);
    dev_attr("own SetDevAttr 0 no group", 0, pix, 0, 0, q.w, q.h, 0, 0);
    group("own CreateDevGroup 0", 0, 4, 0, 0, 2);
    group("own CreateDevGroup 0 again", 0, 4, 0, 0, 2);
    words("own GetDevGroupAttr 0", vif, 3, W(0, 0, 0, 0, 0, 0, 0, 0), 1);
    dev_attr("own SetDevAttr 0 field 3", 0, pix, 0, 0, q.w, q.h, 3, 0);
    dev_attr("own SetDevAttr 0 halve", 0, pix, 0, 0, q.w, q.h, 0, 1);
    dev_attr("own SetDevAttr 0 field 4", 0, pix, 0, 0, q.w, q.h, 4, 0);
    dev_attr("own SetDevAttr 0 halve 2", 0, 0, 0, 0, q.w, q.h, 0, 2);
    dev_attr("own SetDevAttr 0 pixel 0x11", 0, 0x11, 0, 0, q.w, q.h, 0, 0);
    dev_attr("own SetDevAttr 0 no width", 0, pix, 0, 0, 0, q.h, 0, 0);
    dev_attr("own SetDevAttr 0", 0, pix, 0, 0, q.w, q.h, 0, 0);
    words("own GetDevAttr 0", vif, 5, W(0, 0, 0, 0, 0, 0), 1);
    port_attr("own SetOutputPortAttr 0 0 dev off", 0, 0, 0, 0, q.w, q.h, q.w, q.h, pix, 0);
    words("own EnableDev 0", vif, 6, W(0), 1);
    dev_attr("own SetDevAttr 0 dev on", 0, pix, 0, 0, q.w, q.h, 0, 0);
    port_attr("own SetOutputPortAttr 0 0 crop", 0, 0, 0, 0, q.w - 16, q.h, q.w - 16, q.h, pix, 0);
    port_attr("own SetOutputPortAttr 0 0 scaled", 0, 0, 0, 0, q.w, q.h, q.w / 2, q.h, pix, 0);
    words("own EnableOutputPort 0 0 unset", vif, 0xb, W(0, 0), 2);
    port_attr("own SetOutputPortAttr 0 0", 0, 0, 0, 0, q.w, q.h, q.w, q.h, pix, 0);
    words("own GetOutputPortAttr 0 0", vif, 0xa, W(0, 0, 0, 0, 0, 0, 0), 2);
    query("own Query 0 0 port off", 0, 0);
    vif_reads("own set");
    line("own SetChnOutputPortDepth", MI_SYS_SetChnOutputPortDepth(0, &cp, 2, 3), "");
    words("own EnableOutputPort 0 0", vif, 0xb, W(0, 0), 2);
    words("own EnableOutputPort 0 0 again", vif, 0xb, W(0, 0), 2);
    frames("own frames", 1500);
    query("own Query 0 0", 0, 0);
    words("own DestroyDevGroup 0 dev on", vif, 2, W(0), 1);
    vif_reads("own running");
    if (getenv("OURS") && atoi(getenv("OURS")))
        ours_alone(&q, pix);
    printf("END\n");
    fflush(stdout);
}

int main(void)
{
    const char *phase = getenv("PHASE");

    MI_SYS_Init(0);
    snr = open("/dev/mi_sensor", O_RDWR);
    vif = open("/dev/mi_vif", O_RDWR);
    if (snr < 0 || vif < 0) {
        printf("open: sensor %d vif %d\n", snr, vif);
        return 1;
    }
    if (phase && !strcmp(phase, "own")) {
        own();
        /* the devices stay held: a child keeps the files open until the caller reboots the camera */
        if (fork() == 0) {
            setsid();
            close(0);
            close(1);
            close(2);
            for (;;)
                pause();
        }
        _exit(0);
    }
    live();
    return 0;
}
