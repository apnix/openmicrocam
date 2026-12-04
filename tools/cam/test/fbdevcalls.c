/*
 * fbdevcalls.c — /dev/fb0 call-by-call tester for fbdevcompare.py (stock fbdev.ko vs microcam_fbdev.ko).
 * Exercises standard Linux fbdev ioctls, mmap, all custom 'F' ioctls (layer + hardware cursor),
 * and prints one deterministic "name: rc=..." line per case.
 * Never calls FBIOSET_CURSOR_ATTRIBUTE when smem_start == 0 (stock would wipe 128 KiB at DRAM PA 0).
 */
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

struct fb_rect { uint16_t x, y, w, h; };
struct fb_alpha {
    uint8_t en, ch, zero_opaque, a0, a1, global_a, rsv;
} __attribute__((packed));
struct fb_ckey { uint8_t en, r, g, b; } __attribute__((packed));
struct fb_layer_attr {
    uint32_t x, y, dw, dh, bw, bh, tw, th;
    uint8_t premul, pad[3];
    uint32_t fmt, out_color, dst_disp, mask;
};
struct fb_cursor_attr {
    uint32_t x, y, hx, hy;
    struct fb_alpha alpha;
    struct fb_ckey ckey;
    uint8_t shown;
    uint32_t iw, ih, pitch, fmt;
    uint32_t data;
    uint16_t mask, pad;
} __attribute__((packed));

#ifndef FBIO_WAITFORVSYNC
#define FBIO_WAITFORVSYNC          _IOW('F', 0x20, uint32_t)
#endif
#define FBIOGET_SCREEN_LOCATION    _IOR('F', 0x60, struct fb_rect)
#define FBIOSET_SCREEN_LOCATION    _IOW('F', 0x61, struct fb_rect)
#define FBIOGET_SHOW               _IOR('F', 0x62, uint8_t)
#define FBIOSET_SHOW               _IOW('F', 0x63, uint8_t)
#define FBIOGET_GLOBAL_ALPHA       _IOR('F', 0x64, struct fb_alpha)
#define FBIOSET_GLOBAL_ALPHA       _IOW('F', 0x65, struct fb_alpha)
#define FBIOGET_COLORKEY           _IOR('F', 0x66, struct fb_ckey)
#define FBIOSET_COLORKEY           _IOW('F', 0x67, struct fb_ckey)
#define FBIOGET_DISPLAYLAYER_ATTR  _IOR('F', 0x68, struct fb_layer_attr)
#define FBIOSET_DISPLAYLAYER_ATTR  _IOW('F', 0x69, struct fb_layer_attr)
#define FBIOGET_CURSOR_ATTR        _IOR('F', 0x70, struct fb_cursor_attr)
#define FBIOSET_CURSOR_ATTR        _IOW('F', 0x71, struct fb_cursor_attr)

static int do_ioctl(int fd, unsigned long cmd, void *arg)
{
    errno = 0;
    int r = ioctl(fd, cmd, arg);
    return r < 0 ? -errno : r;
}

int main(void)
{
    int fd = open("/dev/fb0", O_RDWR);
    if (fd < 0) {
        printf("open /dev/fb0: rc=%d\n", -errno);
        return 1;
    }
    printf("open /dev/fb0: rc=0\n");

    /* 1. Standard fix / var info */
    struct fb_fix_screeninfo fix;
    memset(&fix, 0, sizeof(fix));
    int r = do_ioctl(fd, FBIOGET_FSCREENINFO, &fix);
    printf("FBIOGET_FSCREENINFO: rc=%d id=%s len=%u type=%u vis=%u xp=%u yp=%u yw=%u ll=%u has_pa=%d\n",
           r, fix.id, fix.smem_len, fix.type, fix.visual,
           fix.xpanstep, fix.ypanstep, fix.ywrapstep, fix.line_length, fix.smem_start != 0);

    struct fb_var_screeninfo var0;
    memset(&var0, 0, sizeof(var0));
    r = do_ioctl(fd, FBIOGET_VSCREENINFO, &var0);
    printf("FBIOGET_VSCREENINFO: rc=%d %ux%u virt=%ux%u bpp=%u rgba=%u/%u,%u/%u,%u/%u,%u/%u\n",
           r, var0.xres, var0.yres, var0.xres_virtual, var0.yres_virtual, var0.bits_per_pixel,
           var0.red.offset, var0.red.length, var0.green.offset, var0.green.length,
           var0.blue.offset, var0.blue.length, var0.transp.offset, var0.transp.length);

    /* 2. Blank & pan (first pan releases boot-logo reserve) */
    printf("FBIOBLANK: rc=%d\n", do_ioctl(fd, FBIOBLANK, (void *)0));
    struct fb_var_screeninfo pv = var0;
    pv.xoffset = 0;
    pv.yoffset = 0;
    printf("FBIOPAN_DISPLAY #1: rc=%d\n", do_ioctl(fd, FBIOPAN_DISPLAY, &pv));

    /* 3. mmap & pixel write/readback */
    void *map = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        printf("mmap: rc=%d\n", -errno);
    } else {
        uint32_t *px = (uint32_t *)map;
        uint32_t z0 = px[0];
        px[0] = 0x11223344u;
        uint32_t rd = px[0];
        px[0] = 0;
        munmap(map, 4096);
        printf("mmap: rc=0 zero=%u rw=%08x\n", z0 == 0, rd);
    }

    /* 4. Custom 'F' error checks */
    uint8_t dummy[60];
    memset(dummy, 0, sizeof(dummy));
    printf("ioctl bad type: rc=%d\n", do_ioctl(fd, _IOW('G', 0x60, uint32_t), dummy));
    printf("ioctl size>0x34: rc=%d\n", do_ioctl(fd, _IOW('F', 0x60, dummy), dummy));
    printf("ioctl unknown F: rc=%d\n", do_ioctl(fd, _IOR('F', 0x7f, uint32_t), dummy));

    /* 5. WAITFORVSYNC */
    uint32_t varg = 0;
    printf("FBIO_WAITFORVSYNC: rc=%d\n", do_ioctl(fd, FBIO_WAITFORVSYNC, &varg));

    /* 6. SHOW */
    uint8_t show = 0xaa;
    r = do_ioctl(fd, FBIOGET_SHOW, &show);
    printf("FBIOGET_SHOW init: rc=%d val=%u\n", r, show);
    show = 0;
    printf("FBIOSET_SHOW off: rc=%d\n", do_ioctl(fd, FBIOSET_SHOW, &show));
    show = 0xaa;
    r = do_ioctl(fd, FBIOGET_SHOW, &show);
    printf("FBIOGET_SHOW off: rc=%d val=%u\n", r, show);
    show = 1;
    printf("FBIOSET_SHOW on: rc=%d\n", do_ioctl(fd, FBIOSET_SHOW, &show));

    /* 7. SCREEN_LOCATION */
    struct fb_rect loc, orig_loc;
    memset(&orig_loc, 0, sizeof(orig_loc));
    r = do_ioctl(fd, FBIOGET_SCREEN_LOCATION, &orig_loc);
    printf("FBIOGET_SCREEN_LOCATION init: rc=%d %u,%u %ux%u\n", r, orig_loc.x, orig_loc.y, orig_loc.w, orig_loc.h);
    loc = (struct fb_rect){ 0, 0, 800, 600 };
    printf("FBIOSET_SCREEN_LOCATION small: rc=%d\n", do_ioctl(fd, FBIOSET_SCREEN_LOCATION, &loc));
    loc = (struct fb_rect){ 0, 0, orig_loc.w, orig_loc.h };
    printf("FBIOSET_SCREEN_LOCATION same: rc=%d\n", do_ioctl(fd, FBIOSET_SCREEN_LOCATION, &loc));
    if (orig_loc.w >= 1700 && orig_loc.h >= 960) {
        loc = (struct fb_rect){ 32, 16, 1600, 900 };
        printf("FBIOSET_SCREEN_LOCATION move: rc=%d\n", do_ioctl(fd, FBIOSET_SCREEN_LOCATION, &loc));
        memset(&loc, 0, sizeof(loc));
        r = do_ioctl(fd, FBIOGET_SCREEN_LOCATION, &loc);
        printf("FBIOGET_SCREEN_LOCATION moved: rc=%d %u,%u %ux%u\n", r, loc.x, loc.y, loc.w, loc.h);
        do_ioctl(fd, FBIOSET_SCREEN_LOCATION, &orig_loc);
    }

    /* 8. GLOBAL_ALPHA */
    struct fb_alpha a;
    memset(&a, 0, sizeof(a));
    r = do_ioctl(fd, FBIOGET_GLOBAL_ALPHA, &a);
    printf("FBIOGET_GLOBAL_ALPHA init: rc=%d en=%u ch=%u zo=%u a0=%u a1=%u ga=%u\n",
           r, a.en, a.ch, a.zero_opaque, a.a0, a.a1, a.global_a);
    a = (struct fb_alpha){ 1, 0, 0, 0, 0, 0x80, 0 };
    printf("FBIOSET_GLOBAL_ALPHA const: rc=%d\n", do_ioctl(fd, FBIOSET_GLOBAL_ALPHA, &a));
    a = (struct fb_alpha){ 1, 1, 0, 0x10, 0xf0, 0xc0, 0 };
    printf("FBIOSET_GLOBAL_ALPHA pixel: rc=%d\n", do_ioctl(fd, FBIOSET_GLOBAL_ALPHA, &a));
    memset(&a, 0, sizeof(a));
    r = do_ioctl(fd, FBIOGET_GLOBAL_ALPHA, &a);
    printf("FBIOGET_GLOBAL_ALPHA after: rc=%d en=%u ch=%u zo=%u a0=%u a1=%u ga=%u\n",
           r, a.en, a.ch, a.zero_opaque, a.a0, a.a1, a.global_a);

    /* 9. COLORKEY */
    struct fb_ckey ck = { 1, 0x11, 0x22, 0x33 };
    printf("FBIOSET_COLORKEY on: rc=%d\n", do_ioctl(fd, FBIOSET_COLORKEY, &ck));
    memset(&ck, 0, sizeof(ck));
    r = do_ioctl(fd, FBIOGET_COLORKEY, &ck);
    printf("FBIOGET_COLORKEY on: rc=%d en=%u rgb=%02x%02x%02x\n", r, ck.en, ck.r, ck.g, ck.b);
    ck = (struct fb_ckey){ 0, 0x11, 0x22, 0x33 };
    printf("FBIOSET_COLORKEY off: rc=%d\n", do_ioctl(fd, FBIOSET_COLORKEY, &ck));

    /* 10. DISPLAYLAYER_ATTRIBUTES */
    struct fb_layer_attr la;
    memset(&la, 0, sizeof(la));
    r = do_ioctl(fd, FBIOGET_DISPLAYLAYER_ATTR, &la);
    printf("FBIOGET_LAYER_ATTR init: rc=%d pos=%u,%u disp=%ux%u buf=%ux%u tim=%ux%u pre=%u fmt=%u out=%u dst=%u\n",
           r, la.x, la.y, la.dw, la.dh, la.bw, la.bh, la.tw, la.th, la.premul, la.fmt, la.out_color, la.dst_disp);
    struct fb_layer_attr bad = la;
    bad.fmt = 9;
    bad.mask = 0x20;
    printf("FBIOSET_LAYER_ATTR badfmt: rc=%d\n", do_ioctl(fd, FBIOSET_DISPLAYLAYER_ATTR, &bad));
    bad = la;
    bad.dst_disp = 0;
    bad.mask = 0x80;
    printf("FBIOSET_LAYER_ATTR dst_disp: rc=%d\n", do_ioctl(fd, FBIOSET_DISPLAYLAYER_ATTR, &bad));
    struct fb_layer_attr set_la = la;
    set_la.bw = 1280;
    set_la.bh = 720;
    set_la.fmt = 2; /* ARGB4444 */
    set_la.mask = 0x24;
    printf("FBIOSET_LAYER_ATTR 1280x720 ARGB4444: rc=%d\n", do_ioctl(fd, FBIOSET_DISPLAYLAYER_ATTR, &set_la));
    memset(&la, 0, sizeof(la));
    r = do_ioctl(fd, FBIOGET_DISPLAYLAYER_ATTR, &la);
    printf("FBIOGET_LAYER_ATTR after: rc=%d buf=%ux%u fmt=%u\n", r, la.bw, la.bh, la.fmt);

    /* 11. FBIOPUT_VSCREENINFO (format switches + errors) & FBIOPUTCMAP */
    struct fb_var_screeninfo v = var0;
    v.xres = 800; v.yres = 600; v.xres_virtual = 800; v.yres_virtual = 1200;
    v.bits_per_pixel = 16;
    v.red = (struct fb_bitfield){ 10, 5, 0 };
    v.green = (struct fb_bitfield){ 5, 5, 0 };
    v.blue = (struct fb_bitfield){ 0, 5, 0 };
    v.transp = (struct fb_bitfield){ 15, 1, 0 };
    printf("FBIOPUT_VSCREENINFO ARGB1555: rc=%d\n", do_ioctl(fd, FBIOPUT_VSCREENINFO, &v));
    v.bits_per_pixel = 24;
    printf("FBIOPUT_VSCREENINFO bpp24: rc=%d\n", do_ioctl(fd, FBIOPUT_VSCREENINFO, &v));

    /* I8 + cmap */
    v = var0;
    v.xres = 640; v.yres = 480; v.xres_virtual = 640; v.yres_virtual = 480;
    v.bits_per_pixel = 8;
    v.red = (struct fb_bitfield){ 0, 8, 0 };
    v.green = (struct fb_bitfield){ 0, 8, 0 };
    v.blue = (struct fb_bitfield){ 0, 8, 0 };
    v.transp = (struct fb_bitfield){ 0, 0, 0 };
    printf("FBIOPUT_VSCREENINFO I8: rc=%d\n", do_ioctl(fd, FBIOPUT_VSCREENINFO, &v));
    uint16_t r_pal[4] = { 0, 0x10, 0x20, 0xff };
    uint16_t g_pal[4] = { 0, 0x30, 0x40, 0xff };
    uint16_t b_pal[4] = { 0, 0x50, 0x60, 0xff };
    uint16_t a_pal[4] = { 0, 0x80, 0xc0, 0xff };
    struct fb_cmap cmap = { 0, 4, r_pal, g_pal, b_pal, a_pal };
    printf("FBIOPUTCMAP I8: rc=%d\n", do_ioctl(fd, FBIOPUTCMAP, &cmap));

    /* 12. Hardware cursor (ONLY when smem_start != 0 -> cursor PA is valid at top of fb0) */
    struct fb_cursor_attr ca;
    memset(&ca, 0, sizeof(ca));
    printf("FBIOGET_CURSOR before init: rc=%d\n", do_ioctl(fd, FBIOGET_CURSOR_ATTR, &ca));
    if (fix.smem_start != 0) {
        uint16_t icon[16 * 16];
        for (int i = 0; i < 256; i++)
            icon[i] = (uint16_t)(0x8000u | (i & 0x7fff));
        memset(&ca, 0, sizeof(ca));
        ca.iw = 129; ca.ih = 16; ca.mask = 0x01;
        printf("FBIOSET_CURSOR oversize: rc=%d\n", do_ioctl(fd, FBIOSET_CURSOR_ATTR, &ca));

        memset(&ca, 0, sizeof(ca));
        ca.x = 120; ca.y = 90; ca.hx = 2; ca.hy = 2;
        ca.alpha = (struct fb_alpha){ 1, 1, 0, 0x10, 0xf0, 0xff, 0 };
        ca.ckey = (struct fb_ckey){ 1, 0xaa, 0xbb, 0xcc };
        ca.iw = 16; ca.ih = 16; ca.pitch = 16; ca.fmt = 6;
        ca.data = (uint32_t)(uintptr_t)icon;
        ca.mask = 0x2f; /* ICON|POS|ALPHA|SHOW|COLORKEY */
        printf("FBIOSET_CURSOR init+show: rc=%d\n", do_ioctl(fd, FBIOSET_CURSOR_ATTR, &ca));

        memset(&ca, 0, sizeof(ca));
        r = do_ioctl(fd, FBIOGET_CURSOR_ATTR, &ca);
        printf("FBIOGET_CURSOR after: rc=%d pos=%u,%u hot=%u,%u shown=%u icon=%ux%u pitch=%u fmt=%u ck=%u,%02x%02x%02x\n",
               r, ca.x, ca.y, ca.hx, ca.hy, ca.shown, ca.iw, ca.ih, ca.pitch, ca.fmt,
               ca.ckey.en, ca.ckey.r, ca.ckey.g, ca.ckey.b);

        memset(&ca, 0, sizeof(ca));
        ca.x = 2; ca.y = 1; ca.mask = 0x02;
        printf("FBIOSET_CURSOR pos edge: rc=%d\n", do_ioctl(fd, FBIOSET_CURSOR_ATTR, &ca));

        memset(&ca, 0, sizeof(ca));
        ca.mask = 0x10; /* HIDE */
        printf("FBIOSET_CURSOR hide: rc=%d\n", do_ioctl(fd, FBIOSET_CURSOR_ATTR, &ca));
    }

    /* Leave fb0 hidden cleanly */
    show = 0;
    printf("FBIOSET_SHOW final off: rc=%d\n", do_ioctl(fd, FBIOSET_SHOW, &show));
    close(fd);
    return 0;
}
