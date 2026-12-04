/* The 2D engine's interface, one call a line: each /dev/mi_gfx ioctl with good and wrong arguments, what the engine drew
 * (a sum of the destination's block: the surface and a page past it, which a line's end reaches, gfx-ge.md §3.6), the
 * device file's view — for gfxcompare.py, which runs it on the stock mi_gfx.ko
 * and on microcam_gfx.ko and compares the lines. Prints «<call>: rc=<code> <what came back>»; tags and addresses are
 * left out, they differ by nature. microcamd holds the engine meanwhile, so a call that takes it down is not made, and
 * every setting changed is put back.
 * Calls marked UNSAFE read memory that is not there on the stock module (gfx-ge.md §3.4: a handler reads its payload
 * without one; SetPalette reads its entries from `first` whatever it is) or give its engine a rectangle's wrapped 16-bit
 * parts (§3.5; one such start hung the camera): with STOCK=1 in the environment they are not made, their line says
 * «skipped».
 * usage: [STOCK=1] gfxcalls */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include "mi.h"

#define DEV "/dev/mi_gfx"
#define PROC "/proc/mi_modules/mi_gfx/mi_gfx0"

enum { NONE, W, R, WR };
enum { I8 = 3, RGB565 = 6, ARGB1555 = 7, ARGB4444 = 8, YUV422 = 10, ARGB8888 = 11, ABGR8888 = 14, BGRA8888 = 21 };

static int fd, stock;

#define UNSAFE(what) (stock ? (line(what, 0, "skipped"), 0) : 1)

struct surf { unsigned long long addr; unsigned fmt, w, h, stride; };
struct rect { int x, y; unsigned w, h; };
struct gline { short x0, y0, x1, y1; unsigned short width; unsigned char gradient, rsv; unsigned from, to; };
struct key { unsigned char on, rsv[3]; unsigned op, fmt, from, to; };
struct opt { struct rect clip; struct key sk, dk; unsigned sop, dop, mirror, rotate, flags, sconst, dconst; };
struct fillp { struct surf s; struct rect r; unsigned colour; unsigned short tag, pad; };
struct linep { struct surf s; struct gline l; unsigned short tag, pad; };
struct blitp { struct surf src; struct rect sr; struct surf dst; struct rect dr; struct opt o; unsigned short tag, pad; };
struct palp { unsigned argb[256]; unsigned short first, last; unsigned fmt; };

/* the MI ioctl: the payload behind {len, pad, ptr} (mi-user-abi.md §3.1), the wrapper itself only when `p`; the result
 * code, or -errno */
static int raw(int dir, int nr, unsigned size, void *p, unsigned len)
{
    struct { unsigned len, pad; unsigned long long ptr; } w = { len, 0, (unsigned)(unsigned long)p };
    int r = ioctl(fd, ((unsigned)dir << 30) | (size << 16) | ('i' << 8) | nr, p ? &w : 0);
    return r == -1 ? -errno : r;
}
static int call(int dir, int nr, void *p, unsigned len) { return raw(dir, nr, len, p, len); }

static void line(const char *what, int rc, const char *more)
{
    printf("%s: rc=%08x%s%s\n", what, rc, *more ? " " : "", more);
}

struct blk { MI_PHY phy; void *va; unsigned size; };
static struct blk D, S;	/* the destination of every draw, and a source with a pattern */
#define GUARD 4096		/* the destination's block past its 64 × 32 surface: the stock module's lines draw into row 32 */

static int block(struct blk *b, unsigned size)
{
    b->size = size;
    return MI_SYS_MMA_Alloc(0, 0, size, &b->phy) || MI_SYS_Mmap(b->phy, size, &b->va, 1);
}

static unsigned long long sum(const void *p, unsigned n)
{
    const unsigned char *b = p;
    unsigned long long s = 0;
    while (n--) s = s * 31 + *b++;
    return s;
}

static int wait_tag(unsigned char all, unsigned short tag)
{
    struct { unsigned char all, rsv; unsigned short tag; } w = { all, 0, tag };
    return call(W, 3, &w, 4);
}

static struct surf surf(struct blk *b, unsigned fmt, unsigned w, unsigned h, unsigned stride)
{
    return (struct surf){ b->phy, fmt, w, h, stride };
}

static struct rect rect(int x, int y, unsigned w, unsigned h) { return (struct rect){ x, y, w, h }; }

static void clear(void)
{
    memset(D.va, 0x5a, D.size);
    MI_SYS_FlushInvCache(D.va, D.size);
}

/* the answer, and when it is 0 what the engine left in the destination once the job is done */
static void drawn(const char *what, int rc, unsigned short tag, const char *more)
{
    char s[160];
    if (rc) { line(what, rc, more); return; }
    wait_tag(0, tag);
    MI_SYS_FlushInvCache(D.va, D.size);
    snprintf(s, sizeof s, "px=%016llx%s%s", sum(D.va, D.size), *more ? " " : "", more);
    line(what, rc, s);
}

static void fill(const char *what, struct surf s, struct rect r, unsigned colour)
{
    struct fillp p = { s, r, colour };
    clear();
    drawn(what, call(WR, 4, &p, sizeof p), p.tag, "");
}

/* a line, and how many bytes of the page past the surface it changed */
static void draw_line(const char *what, struct surf s, struct gline l)
{
    struct linep p = { s, l };
    int rc;
    clear();
    rc = call(WR, 5, &p, sizeof p);
    if (!rc) {
        char more[32];
        unsigned i, past = 0;
        wait_tag(0, p.tag);
        MI_SYS_FlushInvCache(D.va, D.size);
        for (i = D.size - GUARD; i < D.size; i++) past += ((unsigned char *)D.va)[i] != 0x5a;
        snprintf(more, sizeof more, "past=%u", past);
        drawn(what, rc, p.tag, more);
    } else drawn(what, rc, p.tag, "");
}

/* a plain copy, clipped to the whole destination */
static struct opt copy(struct surf dst)
{
    struct opt o = { rect(0, 0, dst.w, dst.h) };
    o.sop = 1;
    return o;
}

/* a blit; `pixels` 0: its answer only (what it draws follows the engine's state before it) */
static struct blitp blit(const char *what, struct surf src, struct rect sr, struct surf dst, struct rect dr, struct opt o,
                         int pixels)
{
    struct blitp p = { src, sr, dst, dr, o };
    char s[128];
    int rc;
    clear();
    rc = call(WR, 8, &p, sizeof p);
    /* the source rectangle as the payload came back: a mirror moves its start */
    snprintf(s, sizeof s, "src=%ux%u/%u sr=%d,%d,%ux%u", p.src.w, p.src.h, p.src.stride, p.sr.x, p.sr.y, p.sr.w, p.sr.h);
    if (pixels) drawn(what, rc, p.tag, s);
    else { if (!rc) wait_tag(0, p.tag); line(what, rc, s); }
    return p;
}

static void get(const char *what, int nr, unsigned len)
{
    unsigned v = 0;
    char s[32];
    int rc = call(R, nr, &v, len);
    snprintf(s, sizeof s, "v=%u", v);
    line(what, rc, rc ? "" : s);
}

static void set(const char *what, int nr, unsigned v, unsigned len) { line(what, call(W, nr, &v, len), ""); }

/* the device file's read view: its first three values (the engine's users and the settings); the formats of the last
 * jobs follow microcamd's work and are left out */
static void view(const char *what)
{
    FILE *f = fopen(PROC, "r");
    char l[512], s[96];
    int v[4], ok = 0;
    if (!f) { line(what, -1, "no file"); return; }
    while (fgets(l, sizeof l, f))
        if (sscanf(l, "%d %d %d %d/1000", v, v + 1, v + 2, v + 3) == 4) ok = 1;
    fclose(f);
    snprintf(s, sizeof s, "users=%d threshold=%d alpha=%d coeff=%d", v[0], v[1], v[2], v[3]);
    line(what, ok ? 0 : -1, ok ? s : "no values");
}

static long long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

/* a call another thread makes while the main one sleeps in WaitAllDone: whether it waited for that sleep */
static void *beside(void *what)
{
    unsigned v;
    usleep(30000);
    long long t = now_ms();
    int rc = call(R, 6, &v, 1);
    line(what, rc, now_ms() - t < 50 ? "at once" : "after the wait");
    return 0;
}

/* a call refused before the engine: its answer only */
static void refused(const char *what, int nr, void *p, unsigned len)
{
    line(what, call(WR, nr, p, len), "");
}

static void palette(const char *what, unsigned fmt, unsigned first, unsigned last)
{
    static struct palp p;
    for (int i = 0; i < 256; i++) p.argb[i] = 0xff000000u | (i * 0x010305u);
    p.first = first;
    p.last = last;
    p.fmt = fmt;
    line(what, call(W, 9, &p, sizeof p), "");
}

int main(void)
{
    setvbuf(stdout, 0, _IONBF, 0);
    MI_SYS_Init(0);
    stock = getenv("STOCK") && atoi(getenv("STOCK"));
    if (block(&D, 64 * 32 * 4 + GUARD) || block(&S, 128 * 16 * 4)) { perror("memory"); return 1; }
    for (unsigned i = 0; i < S.size; i++) ((unsigned char *)S.va)[i] = i * 13 + 7;
    MI_SYS_FlushInvCache(S.va, S.size);
    fd = open(DEV, O_RDWR);
    if (fd < 0) { perror(DEV); return 1; }
    struct surf d = surf(&D, ARGB8888, 64, 32, 256), s = surf(&S, ARGB8888, 128, 16, 512);
    struct rect all = rect(0, 0, 64, 32);

    /* the wrapper */
    line("ioctl of another type", ioctl(fd, ('j' << 8) | 3, 0) == -1 ? -errno : 0, "");
    line("ioctl nr 14", raw(W, 14, 4, &d, 4), "");
    line("ioctl longer than its size", raw(W, 3, 4, &d, 8), "");
    line("ioctl writing nothing", raw(WR, 4, 0x30, &d, 0), "");
    line("Open with a payload", raw(NONE, 0, 0, &d, 0), "");
    line("Open", raw(NONE, 0, 0, 0, 0), "");
    view("view after Open");
    line("Close", raw(NONE, 1, 0, 0, 0), "");
    if (UNSAFE("QuickFill without payload")) line("QuickFill without payload", raw(WR, 4, 0x30, 0, 0), "");
    if (UNSAFE("Get threshold without payload")) line("Get threshold without payload", raw(R, 6, 1, 0, 0), "");
    view("view");

    /* the settings, each put back */
    get("Get threshold", 6, 1);
    set("Set threshold 0x80", 7, 0x80, 1);
    get("Get threshold after", 6, 1);
    set("Set threshold 1", 7, 1, 1);
    get("Get alpha", 0xa, 1);
    set("Set alpha 0x40", 0xb, 0x40, 1);
    get("Get alpha after", 0xa, 1);
    view("view with alpha 0x40");
    set("Set alpha 0", 0xb, 0, 1);
    get("Get coefficient", 0xc, 2);
    set("Set coefficient 250", 0xd, 250, 2);
    get("Get coefficient after", 0xc, 2);
    set("Set coefficient 0", 0xd, 0, 2);
    get("Get coefficient after 0", 0xc, 2);
    set("Set coefficient 500", 0xd, 500, 2);
    { unsigned short t = 7; line("PendingDone", call(W, 2, &t, 2), ""); }
    line("WaitAllDone all", wait_tag(1, 0), "");
    line("WaitAllDone tag 0", wait_tag(0, 0), "");

    /* fills */
    static const struct { const char *name; unsigned fmt, bytes; } fmts[] = {
        { "ARGB8888", ARGB8888, 4 }, { "RGB565", RGB565, 2 }, { "ARGB4444", ARGB4444, 2 }, { "ARGB1555", ARGB1555, 2 },
        { "I8", I8, 1 }, { "YUV422", YUV422, 2 }, { "ABGR8888", ABGR8888, 4 }, { "BGRA8888", BGRA8888, 4 },
        { "format 30", 30, 4 },
    };
    char what[96];
    for (unsigned i = 0; i < sizeof fmts / sizeof *fmts; i++) {
        snprintf(what, sizeof what, "QuickFill %s", fmts[i].name);
        fill(what, surf(&D, fmts[i].fmt, 64, 32, 64 * fmts[i].bytes), all, 0xc8643219);
    }
    fill("QuickFill part", d, rect(8, 4, 16, 8), 0xff336699);
    fill("QuickFill rect w 0", d, rect(8, 4, 0, 8), 1);
    fill("QuickFill rect h 0", d, rect(8, 4, 8, 0), 1);
    fill("QuickFill rect x -1", d, rect(-1, 4, 8, 8), 1);
    fill("QuickFill rect y -1", d, rect(4, -1, 8, 8), 1);
    fill("QuickFill rect x at the edge", d, rect(64, 4, 1, 8), 1);
    fill("QuickFill rect past the right", d, rect(60, 4, 5, 8), 1);
    fill("QuickFill rect past the bottom", d, rect(0, 30, 8, 3), 1);
    fill("QuickFill rect to the corner", d, rect(60, 28, 4, 4), 0xff00ff00);
    fill("QuickFill surface w 0", surf(&D, ARGB8888, 0, 32, 256), all, 1);
    fill("QuickFill surface w 0x2000", surf(&D, ARGB8888, 0x2000, 1, 256), rect(0, 0, 1, 1), 1);
    fill("QuickFill surface h 0x2000", surf(&D, ARGB8888, 1, 0x2000, 4), rect(0, 0, 1, 1), 1);
    fill("QuickFill surface w 0x1fff", surf(&D, ARGB8888, 0x1fff, 1, 0x7ffc), rect(0, 0, 4, 1), 0xff123456);

    /* lines */
    draw_line("DrawLine", d, (struct gline){ 0, 0, 63, 31, 1, 0, 0, 0xffff0000, 0xffff0000 });
    draw_line("DrawLine wide, gradient", d, (struct gline){ 2, 30, 60, 3, 3, 1, 0, 0xff0000ff, 0xffffff00 });
    draw_line("DrawLine RGB565", surf(&D, RGB565, 64, 32, 128), (struct gline){ 0, 5, 63, 5, 1, 0, 0, 0xff00ff00, 0 });
    draw_line("DrawLine to one past the edge", d, (struct gline){ 0, 0, 64, 32, 1, 0, 0, 0xffffffff, 0 });
    draw_line("DrawLine a point", d, (struct gline){ 5, 5, 5, 5, 1, 0, 0, 0xffffffff, 0 });
    draw_line("DrawLine from the edge", d, (struct gline){ 64, 0, 10, 10, 1, 0, 0, 1, 0 });
    draw_line("DrawLine to two past the edge", d, (struct gline){ 0, 0, 65, 10, 1, 0, 0, 1, 0 });
    draw_line("DrawLine from x -1", d, (struct gline){ -1, 0, 10, 10, 1, 0, 0, 1, 0 });
    draw_line("DrawLine to y past", d, (struct gline){ 0, 0, 10, 33, 1, 0, 0, 1, 0 });
    draw_line("DrawLine surface h 0", surf(&D, ARGB8888, 64, 0, 256), (struct gline){ 0, 0, 1, 1, 1, 0, 0, 1, 0 });

    /* blits */
    struct opt o = copy(d);
    blit("BitBlit copy", s, rect(0, 0, 64, 16), d, rect(0, 8, 64, 16), o, 1);
    blit("BitBlit up 2x", s, rect(0, 0, 32, 16), d, all, o, 1);
    blit("BitBlit down 2x", s, rect(0, 0, 128, 16), d, rect(0, 0, 64, 8), o, 1);
    blit("BitBlit down 4.8x (the first shrink)", surf(&S, ARGB8888, 100, 16, 512), rect(0, 0, 100, 16), d,
         rect(0, 0, 21, 16), o, 1);
    blit("BitBlit down 5.5x", s, rect(0, 0, 121, 16), d, rect(0, 0, 22, 16), o, 1);
    for (unsigned m = 1; m <= 3; m++) {
        struct opt om = o;
        om.mirror = m;
        snprintf(what, sizeof what, "BitBlit mirror %u", m);
        blit(what, s, rect(4, 2, 32, 8), d, rect(0, 0, 32, 8), om, 1);
    }
    { struct opt orot = o; orot.rotate = 1; blit("BitBlit rotate 1", s, rect(0, 0, 16, 16), d, rect(0, 0, 16, 16), orot, 1); }
    for (unsigned op = 0; op <= 7; op += op == 5 ? 2 : 1) {
        struct opt ok = o;
        ok.sk = (struct key){ 1, { 0 }, op, ARGB8888, 0x00000000, 0x80808080 };
        snprintf(what, sizeof what, "BitBlit source key op %u", op);
        blit(what, s, rect(0, 0, 64, 16), d, rect(0, 0, 64, 16), ok, 1);
    }
    { struct opt ok = o;
      ok.sk = (struct key){ 1, { 0 }, 2, ARGB8888, 0, 0x80808080 };
      ok.dk = (struct key){ 1, { 0 }, 9, ARGB8888, 0x5a5a5a5a, 0x5a5a5a5a };
      blit("BitBlit destination key op 9, source key op 2", s, rect(0, 0, 64, 16), d, rect(0, 0, 64, 16), ok, 1);
      ok.sk.on = 0;
      blit("BitBlit destination key op 9, no source key", s, rect(0, 0, 64, 16), d, rect(0, 0, 64, 16), ok, 1);
      ok.dk.op = 1;
      blit("BitBlit destination key op 1", s, rect(0, 0, 64, 16), d, rect(0, 0, 64, 16), ok, 1); }
    { struct opt ob = o;
      ob.dop = 5;
      blit("BitBlit over", s, rect(0, 0, 64, 16), d, rect(0, 0, 64, 16), ob, 1);
      ob.flags = 0x13; ob.sconst = 0x80000000;
      blit("BitBlit over at a constant alpha", s, rect(0, 0, 64, 16), d, rect(0, 0, 64, 16), ob, 1);
      ob.flags = 0x14; ob.sconst = 0;
      blit("BitBlit flags 0x14, constant 0", s, rect(0, 0, 64, 16), d, rect(0, 0, 64, 16), ob, 1);
      ob.flags = 0x1ff; ob.sconst = 0xff000000;
      blit("BitBlit flags 0x1ff", s, rect(0, 0, 64, 16), d, rect(0, 0, 64, 16), ob, 1);
      ob = o; ob.sop = 12; ob.dop = 0;
      blit("BitBlit ops 12, 0", s, rect(0, 0, 64, 16), d, rect(0, 0, 64, 16), ob, 1);
      ob.sop = 11; ob.dop = 11;
      blit("BitBlit ops 11, 11", s, rect(0, 0, 64, 16), d, rect(0, 0, 64, 16), ob, 0); }
    blit("BitBlit to RGB565", s, rect(0, 0, 64, 16), surf(&D, RGB565, 64, 32, 128), all, o, 1);
    blit("BitBlit to ARGB1555", s, rect(0, 0, 64, 16), surf(&D, ARGB1555, 64, 32, 128), all, o, 1);
    palette("SetPalette", I8, 0, 255);
    blit("BitBlit from I8", surf(&S, I8, 64, 16, 64), rect(0, 0, 64, 16), d, rect(0, 0, 64, 16), o, 1);
    palette("SetPalette part", I8, 16, 31);
    palette("SetPalette I4", 2, 0, 15);
    palette("SetPalette ARGB8888", ARGB8888, 0, 15);
    if (UNSAFE("SetPalette first 300")) palette("SetPalette first 300", I8, 300, 310);
    if (UNSAFE("SetPalette last 256")) palette("SetPalette last 256", I8, 0, 256);
    if (UNSAFE("SetPalette first past last")) palette("SetPalette first past last", I8, 9, 3);
    palette("SetPalette back", I8, 0, 255);
    { struct opt oc = o; oc.clip = rect(0, 0, 0, 8); blit("BitBlit clip w 0", s, rect(0, 0, 8, 8), d, all, oc, 1); }
    { struct opt oc = o; oc.clip = rect(70, 0, 8, 8); blit("BitBlit clip off the destination", s, rect(0, 0, 8, 8), d, all, oc, 1); }
    { struct opt oc = o; oc.clip = rect(40, 4, 40, 8);
      blit("BitBlit clip past the destination's edge", s, rect(0, 0, 8, 8), d, rect(40, 4, 8, 8), oc, 1); }
    { struct opt oc = o; oc.clip = rect(0, 0, 64, 32);
      blit("BitBlit destination rect past the edge, clipped", s, rect(0, 0, 32, 8), d, rect(48, 0, 32, 8), oc, 1); }
    { struct opt oc = o; oc.clip = rect(0, 0, 8, 8);
      blit("BitBlit destination rect and clip apart", s, rect(0, 0, 8, 8), d, rect(20, 20, 8, 8), oc, 1); }
    blit("BitBlit source rect past its surface", s, rect(120, 0, 16, 8), d, rect(0, 0, 16, 8), o, 1);
    blit("BitBlit source rect y -1", s, rect(0, -1, 16, 8), d, rect(0, 0, 16, 8), o, 1);
    blit("BitBlit source surface h 0", surf(&S, ARGB8888, 128, 0, 512), rect(0, 0, 16, 8), d, rect(0, 0, 16, 8), o, 1);
    blit("BitBlit destination surface w 0x2000", s, rect(0, 0, 16, 8), surf(&D, ARGB8888, 0x2000, 1, 256),
         rect(0, 0, 16, 1), o, 1);
    blit("BitBlit destination rect w 0", s, rect(0, 0, 16, 8), d, rect(0, 0, 0, 8), o, 1);
    /* rectangles past the engine's 16-bit coordinates, or summed past 2^32 (the stock module gives the engine their
     * wrapped parts) */
    if (UNSAFE("BitBlit destination rect x -8, clipped inside")) {
        struct blitp p = { s, rect(0, 0, 32, 8), d, rect(-8, 0, 32, 8), o };
        refused("BitBlit destination rect x -8, clipped inside", 8, &p, sizeof p); }
    if (UNSAFE("BitBlit destination rect past 0xffff")) {
        struct blitp p = { s, rect(0, 0, 32, 8), d, rect(0, 0, 0x10000, 8), o };
        refused("BitBlit destination rect past 0xffff", 8, &p, sizeof p); }
    if (UNSAFE("BitBlit clip x -4")) {
        struct opt oc = o; oc.clip = rect(-4, 0, 68, 32);
        struct blitp p = { s, rect(0, 0, 16, 8), d, rect(0, 0, 16, 8), oc };
        refused("BitBlit clip x -4", 8, &p, sizeof p); }
    if (UNSAFE("BitBlit source rect past 2^32")) {
        struct blitp p = { s, rect(8, 0, 0xfffffffcu, 8), d, rect(0, 0, 16, 8), o };
        refused("BitBlit source rect past 2^32", 8, &p, sizeof p); }
    if (UNSAFE("QuickFill rect past 2^32")) {
        struct fillp p = { d, rect(8, 4, 0xfffffffcu, 8), 1 };
        refused("QuickFill rect past 2^32", 4, &p, sizeof p); }
    { struct opt oz = { { 0 } }; blit("BitBlit no options", s, rect(0, 0, 16, 8), d, rect(0, 0, 16, 8), oz, 1); }

    /* the device file */
    int f2 = open(DEV, O_RDWR);
    view("view with a second file open");
    close(f2);
    view("view after it closed");
    { int f = open(PROC, O_WRONLY), r = f < 0 ? -1 : write(f, "getcap", 6);
      char t[32]; snprintf(t, sizeof t, "wrote=%d", r); line("getcap", 0, t); if (f >= 0) close(f); }
    view("view at the end");
    { int f = open(DEV, O_RDONLY); line("open read-only", f < 0 ? -errno : 0, ""); if (f >= 0) close(f); }
    { int f = open(DEV, O_WRONLY); line("open write-only", f < 0 ? -errno : 0, ""); if (f >= 0) close(f); }

    /* WaitAllDone on more work than its 200 ms: its answer, and a call of another thread meanwhile; then the work done
     * before its memory goes (1080p stretched to 4K takes the engine 76 ms) */
    struct blk big = { 0 }, mid = { 0 };
    if (block(&big, 3840 * 2160 * 4) || block(&mid, 1920 * 1080 * 4)) { line("WaitAllDone on 0.4 s of work", -2, "no memory"); }
    else {
        struct surf to = surf(&big, ARGB8888, 3840, 2160, 3840 * 4), from = surf(&mid, ARGB8888, 1920, 1080, 1920 * 4);
        struct opt os = copy(to);
        int rc = 0;
        for (int i = 0; i < 5 && !rc; i++) {
            struct blitp p = { from, rect(0, 0, 1920, 1080), to, rect(0, 0, 3840, 2160), os };
            rc = call(WR, 8, &p, sizeof p);
        }
        line("BitBlit 1080p to 4K, 5 times", rc, "");
        pthread_t t;
        pthread_create(&t, 0, beside, "Get threshold beside a WaitAllDone");
        line("WaitAllDone on 0.4 s of work", wait_tag(1, 0), "");
        pthread_join(t, 0);
        for (int i = 0; i < 5 && (rc = wait_tag(1, 0)); i++) ;
        line("WaitAllDone after it", rc, "");
        usleep(300000);
    }
    for (struct blk *b = &big; b; b = b == &big ? &mid : 0) {
        if (b->va) MI_SYS_Munmap(b->va, b->size);
        if (b->phy) MI_SYS_MMA_Free(0, b->phy);
    }
    close(fd);
    MI_SYS_Munmap(D.va, D.size);
    MI_SYS_Munmap(S.va, S.size);
    MI_SYS_MMA_Free(0, D.phy);
    MI_SYS_MMA_Free(0, S.phy);
    return 0;
}
