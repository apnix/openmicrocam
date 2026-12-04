/* libmi_gfx — the user library of the MI 2D engine (/dev/mi_gfx), a drop-in for SigmaStar's libmi_gfx.so on
 * Mercury6: the same 16 functions, the same arguments, the same answers. Each call is one ioctl of the MI wrapper
 * (mi_dev.h). The first argument of every call names the engine; there is one, and the kernel is not told it.
 * What the library adds: a missing rectangle means the whole surface, a BitBlit with no options clips to its
 * destination rectangle, and the argument checks below. */
#include <stdarg.h>
#include <stdint.h>
#include "mi_dev.h"

#define MI_IOR(nr, size)  _IOC(_IOC_READ, 'i', nr, size)
#define MI_IOW(nr, size)  _IOC(_IOC_WRITE, 'i', nr, size)
#define MI_IOWR(nr, size) _IOC(_IOC_READ | _IOC_WRITE, 'i', nr, size)

#define BAD_ARG ((int)0xA00D2003)       /* module 0x0D, ILLEGAL_PARAM */
#define NO_DEVICE 0x1f                  /* the bare number Open answers when /dev/mi_gfx does not open */

/* the caller's structs, as the API lays them out */
struct surface { uint64_t phys; uint32_t format, width, height, stride; };
struct rect { int32_t x, y; uint32_t width, height; };
struct line { uint32_t word[5]; };
struct blit_opt { uint8_t byte[0x54]; };
struct palette { uint32_t entry[256]; uint16_t first, last; };

const char sstar_mi_so_version_string[] = "OpenMicroCam mi_gfx";

static struct mi_dev gfx = MI_DEV("gfx");

/* A wrong argument is told on stdout only when /proc/mi_modules/mi_gfx/debug_level asks for errors. */
extern int _MI_PRINT_GetDebugLevel(const char *module);
static int refuse(const char *fn)
{
    if (_MI_PRINT_GetDebugLevel("gfx") >= 1)
        printf("[%s] wrong argument\n", fn);
    return BAD_ARG;
}

static struct rect whole(const struct surface *s) { return (struct rect){ 0, 0, s->width, s->height }; }

/* Open and CreateDev only open the device file (the kernel brings the engine up on its open); Close and DestroyDev
 * close it, for every user in the process. */
static int open_engine(void) { return mi_dev_fd(&gfx) < 0 ? NO_DEVICE : 0; }
int MI_GFX_Open(unsigned dev) { (void)dev; return open_engine(); }
int MI_GFX_CreateDev(unsigned dev) { (void)dev; return open_engine(); }
int MI_GFX_Close(unsigned dev) { (void)dev; return mi_dev_close(&gfx); }
int MI_GFX_DestroyDev(unsigned dev) { (void)dev; return mi_dev_close(&gfx); }

int MI_GFX_WaitAllDone(unsigned dev, uint8_t all, uint16_t fence)
{
    (void)dev;
    struct { uint8_t all, pad; uint16_t fence; } a = { all, 0, fence };
    return mi_dev_call(&gfx, __func__, MI_IOW(3, sizeof a), &a);
}

int mi_gfx_PendingDone(unsigned dev, uint16_t fence)
{
    (void)dev;
    return mi_dev_call(&gfx, __func__, MI_IOW(2, sizeof fence), &fence);
}

int MI_GFX_QuickFill(unsigned dev, struct surface *dst, struct rect *area, uint32_t colour, uint16_t *fence)
{
    (void)dev;
    if (!dst)
        return refuse(__func__);
    struct { struct surface dst; struct rect area; uint32_t colour; uint16_t fence, pad; } a = { *dst };
    a.area = area ? *area : whole(dst);
    a.colour = colour;
    int rc = mi_dev_call(&gfx, __func__, MI_IOWR(4, sizeof a), &a);
    if (rc == 0 && fence)
        *fence = a.fence;
    return rc;
}

int MI_GFX_DrawLine(unsigned dev, struct surface *dst, struct line *ln, uint16_t *fence)
{
    (void)dev;
    if (!dst || !ln)
        return refuse(__func__);
    struct { struct surface dst; struct line ln; uint16_t fence, pad; } a = { *dst, *ln };
    int rc = mi_dev_call(&gfx, __func__, MI_IOWR(5, sizeof a), &a);
    if (rc == 0 && fence)
        *fence = a.fence;
    return rc;
}

int MI_GFX_BitBlit(unsigned dev, struct surface *src, struct rect *from, struct surface *dst, struct rect *to,
                   struct blit_opt *opt, uint16_t *fence)
{
    (void)dev;
    if (!src || !dst)
        return refuse(__func__);
    struct { struct surface src; struct rect from; struct surface dst; struct rect to; struct blit_opt opt;
             uint16_t fence, pad; } a = { *src };
    a.from = from ? *from : whole(src);
    a.dst = *dst;
    a.to = to ? *to : whole(dst);
    if (opt)
        a.opt = *opt;
    else
        memcpy(a.opt.byte, &a.to, sizeof a.to);        /* none: the clip is the destination rectangle */
    int rc = mi_dev_call(&gfx, __func__, MI_IOWR(8, sizeof a), &a);
    if (rc == 0 && fence)
        *fence = a.fence;
    return rc;
}

int MI_GFX_SetPalette(unsigned dev, uint32_t format, struct palette *pal)
{
    (void)dev;
    if (!pal || format > 3 || pal->last > 0xff || pal->first > pal->last)
        return BAD_ARG;
    struct { struct palette pal; uint32_t format; } a = { *pal, format };
    return mi_dev_call(&gfx, __func__, MI_IOW(9, sizeof a), &a);
}

/* the engine-wide settings: a byte or a halfword each way */
static int get_setting(const char *fn, unsigned nr, void *out, unsigned size)
{
    if (!out)
        return refuse(fn);
    uint16_t v = 0;
    int rc = mi_dev_call(&gfx, fn, MI_IOR(nr, size), &v);
    if (rc == 0)
        memcpy(out, &v, size);
    return rc;
}

int MI_GFX_GetARGB8888To1555AlphaThreshold(unsigned dev, uint8_t *v) { (void)dev; return get_setting(__func__, 6, v, 1); }
int MI_GFX_GetARGB1555To8888AlphaValue(unsigned dev, uint8_t *v) { (void)dev; return get_setting(__func__, 0xa, v, 1); }
int MI_GFX_GetInitialScalingCoeff(unsigned dev, uint16_t *v) { (void)dev; return get_setting(__func__, 0xc, v, 2); }

int MI_GFX_SetARGB8888To1555AlphaThreshold(unsigned dev, uint8_t v)
{
    (void)dev;
    return mi_dev_call(&gfx, __func__, MI_IOW(7, sizeof v), &v);
}

int MI_GFX_SetARGB1555To8888AlphaValue(unsigned dev, uint8_t v)
{
    (void)dev;
    return mi_dev_call(&gfx, __func__, MI_IOW(0xb, sizeof v), &v);
}

int MI_GFX_SetInitialScalingCoeff(unsigned dev, uint16_t v)
{
    (void)dev;
    if (v < 1 || v > 999)
        return refuse(__func__);
    return mi_dev_call(&gfx, __func__, MI_IOW(0xd, sizeof v), &v);
}
