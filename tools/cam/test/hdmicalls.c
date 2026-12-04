/* The HDMI transmitter's interface, one call a line: each /dev/mi_hdmi ioctl with good and wrong arguments, the device
 * file's view and commands, and what the commands left in the kernel log — for dispcompare.py, which runs it on the
 * stock mi_hdmi.ko and on microcam_hdmi.ko and compares the lines. Prints «<call>: rc=<code> <what came back>».
 * microcamd holds the module (Init and Open done, no monitor, not started); this tester's last close takes the module
 * down under it (the module's own rule), so the camera is rebooted after it. The drive currents are not set (only the
 * wrong device id is tried): their right values are not known.
 * Calls marked UNSAFE break the stock module (a call without its payload reads memory that is not there, spec §2.3; an
 * audio InfoFrame's rate past 7 stops the kernel in mhal): with STOCK=1 in the environment they are not made, their line
 * says «skipped».
 * usage: [STOCK=1] hdmicalls */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>

#define DEV "/dev/mi_hdmi"
#define PROC "/proc/mi_modules/mi_hdmi/mi_hdmi0"

static int fd, stock;

#define UNSAFE(what) (stock ? (line(what, 0, "skipped"), 0) : 1)

struct video { unsigned char on; unsigned timing, mode, out_colour, in_colour, depth; };
struct audio { unsigned char on, multi; unsigned rate, bits, coding; };
struct attr { unsigned char connected; struct video v; struct audio a; unsigned char avi, aud, spd; };
struct attrp { unsigned dev; struct attr a; };
struct avi { unsigned char overwrite, a0; unsigned colour, colorimetry, ext, quant, timing, ratio, scan, aspect; };
struct frame { unsigned kind; union { struct avi avi; unsigned audio[3]; unsigned char spd[24]; unsigned w[9]; }; };
struct setf { unsigned dev; struct frame f; };
struct getf { unsigned dev, kind; struct frame f; };
struct edidp { unsigned dev; unsigned char valid; unsigned len; unsigned char bytes[0x200]; };

/* the MI ioctl: the payload behind {len, pad, ptr} (mi-user-abi.md §3.1), no wrapper when `p` is 0; the result code,
 * or -errno */
static int call(int nr, void *p, unsigned len)
{
    struct { unsigned len, pad; unsigned long long ptr; } w = { len, 0, (unsigned)(unsigned long)p };
    int r = ioctl(fd, (3u << 30) | (len << 16) | ('i' << 8) | nr, p ? &w : 0);
    return r == -1 ? -errno : r;
}

static void line(const char *what, int rc, const char *more)
{
    printf("%s: rc=%08x%s%s\n", what, rc, *more ? " " : "", more);
}

static void on_dev(const char *what, int nr, unsigned dev)
{
    line(what, call(nr, &dev, 4), "");
}

static void attr_text(char *s, unsigned n, struct attr *a)
{
    snprintf(s, n, "connected=%u video=%u timing=%u mode=%u out=%u in=%u depth=%u audio=%u multi=%u rate=%u bits=%u "
             "coding=%u frames=%u,%u,%u", a->connected, a->v.on, a->v.timing, a->v.mode, a->v.out_colour,
             a->v.in_colour, a->v.depth, a->a.on, a->a.multi, a->a.rate, a->a.bits, a->a.coding, a->avi, a->aud, a->spd);
}

static struct attr get_attr(const char *what, unsigned dev)
{
    struct attrp p = { dev };
    char s[256];
    int rc = call(5, &p, sizeof p);
    attr_text(s, sizeof s, &p.a);
    line(what, rc, rc ? "" : s);
    return p.a;
}

static void set_attr(const char *what, unsigned dev, struct attr a)
{
    struct attrp p = { dev, a };
    line(what, call(4, &p, sizeof p), "");
}

static void get_frame(const char *what, unsigned kind)
{
    struct getf p = { 0, kind };
    char s[160];
    int rc = call(0xb, &p, sizeof p);
    snprintf(s, sizeof s, "%u %u %u %u %u %u %u %u %u", p.f.w[0], p.f.w[1], p.f.w[2], p.f.w[3], p.f.w[4], p.f.w[5],
             p.f.w[6], p.f.w[7], p.f.w[8]);
    line(what, rc, rc ? "" : s);
}

static void set_frame(const char *what, struct frame f)
{
    struct setf p = { 0, f };
    line(what, call(0xa, &p, sizeof p), "");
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

/* a command to the device file: what write() answered, and what it logged */
static void command(const char *what, const char *cmd)
{
    int log = klog_open(), f = open(PROC, O_WRONLY), r;
    char s[32];
    if (f < 0) { line(what, -1, "no file"); return; }
    r = write(f, cmd, strlen(cmd));
    close(f);
    snprintf(s, sizeof s, "wrote=%d", r < 0 ? -errno : r);
    line(what, 0, s);
    klog_since(what, log);
}

/* the device file's read view, every line from the module's own header on */
static void view(const char *what)
{
    FILE *f = fopen(PROC, "r");
    char l[512], out[4096] = "";
    int on = 0;
    if (!f) { line(what, -1, "no file"); return; }
    while (fgets(l, sizeof l, f)) {
        l[strcspn(l, "\n")] = 0;
        if (strstr(l, "HDMI0 Dev Info")) on = 1;
        if (on && *l && strlen(out) + strlen(l) + 3 < sizeof out) { strcat(out, l); strcat(out, " | "); }
    }
    fclose(f);
    line(what, on ? 0 : -1, out);
}

int main(void)
{
    stock = getenv("STOCK") && atoi(getenv("STOCK"));
    fd = open(DEV, O_RDWR);
    if (fd < 0) { perror(DEV); return 1; }

    struct attr a0 = get_attr("GetAttr", 0);
    get_attr("GetAttr dev 1", 1);
    if (UNSAFE("GetAttr without payload")) line("GetAttr without payload", call(5, 0, 0x34), "");
    {
        char s[160] = "";
        for (unsigned t = 0; t <= 0x30; t++) {
            unsigned p[3] = { 0, t, 0xff };
            int rc = call(0xd, p, 12);
            if (rc || (p[2] & 0xff) > 1) { char e[24]; snprintf(e, sizeof e, "[%u:%x]", t, rc); strcat(s, e); }
            else if (p[2] & 0xff) { char e[8]; snprintf(e, sizeof e, "%u,", t); strcat(s, e); }
        }
        line("SupportTimimg 0..48", 0, s);
    }
    {
        struct attr a = a0;
        a.v = (struct video){ 1, 16, 9, 7, 1, 3 };
        a.a = (struct audio){ 1, 1, 9, 24, 1 };
        a.avi = 1; a.aud = 0; a.spd = 1;
        set_attr("SetAttr dev 1", 1, a);
        set_attr("SetAttr ranges", 0, a);
        get_attr("GetAttr after it", 0);
        a.v.on = 0; a.v.timing = 4; a.a.on = 0; a.a.rate = 2;
        set_attr("SetAttr video and audio off", 0, a);
        get_attr("GetAttr after it", 0);
        a.v = (struct video){ 1, 9, 0, 2, 0, 0 };
        a.a = (struct audio){ 0 };
        a.avi = a.aud = a.spd = 0;
        set_attr("SetAttr back", 0, a);
        get_attr("GetAttr after it", 0);
    }
    for (unsigned k = 0; k < 4; k++) { char w[32]; snprintf(w, sizeof w, "GetInfoFrame %u", k); get_frame(w, k); }
    {
        struct frame f = { 0 };
        f.avi = (struct avi){ 1, 2, 2, 1, 0, 1, 9, 8, 2, 1 };
        set_frame("SetInfoFrame AVI", f);
        /* sample rate 3, the vendor app's: mhal's audio frame takes the rate as a table index unchecked, and rate 9
         * stopped the kernel on both modules (2026-11-21) */
        f.kind = 2; f.audio[0] = 2; f.audio[1] = 1; f.audio[2] = 3;
        set_frame("SetInfoFrame audio", f);
        /* ours refuses rate 9 and keeps the frame above */
        f.audio[2] = 9;
        if (UNSAFE("SetInfoFrame audio rate 9")) set_frame("SetInfoFrame audio rate 9", f);
        f.kind = 1; memcpy(f.spd, "VendorXProduct description", 24);
        set_frame("SetInfoFrame SPD", f);
        f.kind = 5;
        set_frame("SetInfoFrame kind 5", f);
        for (unsigned k = 0; k < 3; k++) { char w[40]; snprintf(w, sizeof w, "GetInfoFrame %u after", k); get_frame(w, k); }
        get_attr("GetAttr after the frames", 0);
        { struct setf p = { 1 }; line("SetInfoFrame dev 1", call(0xa, &p, sizeof p), ""); }
    }
    { unsigned char m[8] = { 0 }; m[4] = 1; line("SetAvMute not started", call(8, m, 8), ""); }
    {
        struct edidp p = { 0 };
        int rc = call(9, &p, sizeof p);
        char s[48]; snprintf(s, sizeof s, "valid=%u len=%u", p.valid, p.len);
        line("ForceGetEdid", rc, s);
        p.dev = 1; line("ForceGetEdid dev 1", call(9, &p, sizeof p), "");
    }
    on_dev("Start dev 1", 6, 1);
    on_dev("Start", 6, 0);
    on_dev("Start again", 6, 0);
    { unsigned char m[8] = { 0 }; m[4] = 1; line("SetAvMute 1", call(8, m, 8), ""); m[4] = 0; line("SetAvMute 0", call(8, m, 8), "");
      m[0] = 1; line("SetAvMute dev 1", call(8, m, 8), ""); }
    view("view started");
    on_dev("Stop", 7, 0);
    on_dev("Stop again", 7, 0);
    on_dev("Stop dev 1", 7, 1);
    on_dev("Close", 3, 0);
    on_dev("Close again", 3, 0);
    set_attr("SetAttr closed", 0, a0);
    on_dev("Start closed", 6, 0);
    on_dev("Stop closed", 7, 0);
    { unsigned char m[8] = { 0 }; line("SetAvMute closed", call(8, m, 8), ""); }
    on_dev("Open dev 1", 2, 1);
    on_dev("Open", 2, 0);
    { unsigned char c[16] = { 1 }; line("SetAnalogDrvCurrent dev 1", call(0xc, c, 16), ""); }

    view("view");
    command("getCap", "getCap");
    command("getEdid 0", "getEdid 0");
    command("getEdid", "getEdid");
    command("getInfoFrame avi", "getInfoFrame avi");
    command("getInfoFrame audio", "getInfoFrame audio");
    command("getInfoFrame spd", "getInfoFrame spd");
    command("getInfoFrame x", "getInfoFrame x");
    command("setInfoFrame audio", "setInfoFrame audio u32ChannelCount 6");
    command("setInfoFrame avi", "setInfoFrame avi A0Value 3");
    command("setInfoFrame avi bad", "setInfoFrame avi nothing 3");
    command("setInfoFrame spd", "setInfoFrame spd au8VendorName 2 65");
    command("Timing list", "Timing list");
    command("Timing change 99", "Timing change 99");
    command("Timing change", "Timing change");
    command("Timing x", "Timing x");
    command("setSignal On", "setSignal On");
    command("setSignal Off", "setSignal Off");
    command("setSignal x", "setSignal x");
    command("setMute On", "setMute On");
    command("setHdmiMode dvi", "setHdmiMode dvi");
    command("setHdmiMode hdmi", "setHdmiMode hdmi");
    command("help", "help");
    view("view after the commands");
    get_attr("GetAttr after the commands", 0);

    line("DeInit", call(1, 0, 0), "");
    get_attr("GetAttr deinited", 0);
    on_dev("Open deinited", 2, 0);
    get_frame("GetInfoFrame deinited", 0);
    line("DeInit again", call(1, 0, 0), "");
    line("Init", call(0, 0, 0), "");
    line("Init again", call(0, 0, 0), "");
    get_attr("GetAttr inited", 0);
    get_frame("GetInfoFrame inited", 0);
    on_dev("Open", 2, 0);
    { int f = open(DEV, O_RDONLY); line("open read-only", f < 0 ? -errno : 0, ""); if (f >= 0) close(f); }
    close(fd);
    return 0;
}
