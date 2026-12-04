/* libmi_gfx, the vendor's against ours: every function with good and wrong arguments, fills, lines and blits into
 * surfaces of the tester's with the pixels they leave, the engine-wide settings read, changed and put back — in one
 * process, compared call by call by libpair.h. Fence numbers come from the engine's counter, which other users move:
 * they are not compared.
 * After the pair, ours alone: a BitBlit with no options, which the kernel refuses when the vendor's library sends it
 * (its zero clip), clips to the destination rectangle (the user, 2026-11-22) and the kernel takes it, whole surface and
 * a part of it: «decided BitBlit without options: ok» or «WRONG».
 * usage: gfxlib <the vendor's libmi_gfx.so> <ours> */
#include "libpair.h"

struct surface { uint64_t phys; uint32_t format, width, height, stride; };
struct rect { int32_t x, y; uint32_t width, height; };
struct line { int16_t x0, y0, x1, y1; uint16_t width; uint8_t gradient, pad; uint32_t from, to; };
struct opt { struct rect clip; uint8_t rest[0x44]; };
struct palette { uint32_t argb[256]; uint16_t first, last; };

int MI_GFX_Open(unsigned dev);
int MI_GFX_Close(unsigned dev);
int MI_GFX_CreateDev(unsigned dev);
int MI_GFX_DestroyDev(unsigned dev);
int MI_GFX_WaitAllDone(unsigned dev, uint8_t all, uint16_t fence);
int mi_gfx_PendingDone(unsigned dev, uint16_t fence);
int MI_GFX_QuickFill(unsigned dev, struct surface *dst, struct rect *r, uint32_t colour, uint16_t *fence);
int MI_GFX_DrawLine(unsigned dev, struct surface *dst, struct line *l, uint16_t *fence);
int MI_GFX_BitBlit(unsigned dev, struct surface *src, struct rect *from, struct surface *dst, struct rect *to,
                   struct opt *o, uint16_t *fence);
int MI_GFX_SetPalette(unsigned dev, uint32_t format, struct palette *p);
int MI_GFX_GetARGB8888To1555AlphaThreshold(unsigned dev, uint8_t *v);
int MI_GFX_SetARGB8888To1555AlphaThreshold(unsigned dev, uint8_t v);
int MI_GFX_GetARGB1555To8888AlphaValue(unsigned dev, uint8_t *v);
int MI_GFX_SetARGB1555To8888AlphaValue(unsigned dev, uint8_t v);
int MI_GFX_GetInitialScalingCoeff(unsigned dev, uint16_t *v);
int MI_GFX_SetInitialScalingCoeff(unsigned dev, uint16_t v);

int MI_SYS_MMA_Alloc(unsigned short soc, unsigned char *heap, unsigned size, uint64_t *phys);
int MI_SYS_MMA_Free(unsigned short soc, uint64_t phys);
int MI_SYS_Mmap(uint64_t phys, unsigned size, void **va, unsigned char cached);
int MI_SYS_Munmap(void *va, unsigned size);

#define SIDE 64
#define BYTES (SIDE * SIDE * 4)
#define ARGB8888 11

static struct surface src, dst;
static void *src_va, *dst_va;

static uint32_t sum(const uint8_t *p, uint32_t n)
{
    uint32_t h = 2166136261u;
    while (n--)
        h = (h ^ *p++) * 16777619u;
    return h;
}

/* the fence that came back, and the fence a wait was given */
static void vary_fence(void) { VARY("out 0-2"); VARY("io0 out 2c-2e"); VARY("io0 out a4-a6"); }

/* Bytes the kernel does not read, left as the stack had them by the vendor's library: the fence slot of a fill or a
 * line, which only the kernel writes (on a refused call it comes back as sent), with the halfword after it; the byte
 * after a wait's flag. */
static void unread_fence(void) { VARY("io0 in 2c-30"); VARY("io0 out 2c-30"); }
static void unread_pad(void) { VARY("io0 in 1-2"); VARY("io0 out 1-2"); }

static void pixels(const char *name)
{
    static uint32_t h;
    h = sum(dst_va, BYTES);
    NOTE(name, &h, 4);
}

static void scenario(void)
{
    static uint16_t fence;
    static uint8_t b, keep_threshold, keep_alpha;
    static uint16_t h, keep_coeff;
    static struct rect part = { 8, 8, 16, 16 }, outside = { 60, 0, 16, 16 }, half = { 0, 0, 32, 32 },
                       moved = { 16, 16, 32, 32 };
    static struct line ln = { 0, 0, 63, 63, 1, 0, 0, 0xffff0000, 0xff0000ff };
    static struct opt opt = { { 0, 0, SIDE, SIDE } };
    static struct palette pal;

    for (unsigned i = 0; i < SIDE * SIDE; i++)
        ((uint32_t *)src_va)[i] = 0xff000000 | i * 0x10203;
    memset(dst_va, 0, BYTES);

    DO("Open", L(MI_GFX_Open)(0), NULL, 0);
    DO("CreateDev", L(MI_GFX_CreateDev)(0), NULL, 0);
    DO("QuickFill dst NULL", L(MI_GFX_QuickFill)(0, NULL, NULL, 0, &fence), NULL, 0);
    unread_fence();
    DO("QuickFill whole", L(MI_GFX_QuickFill)(0, &dst, NULL, 0xff112233, &fence), &fence, 2);
    unread_fence();
    vary_fence();
    DO("WaitAllDone", L(MI_GFX_WaitAllDone)(0, 1, fence), NULL, 0);
    unread_pad();
    VARY("io0 in 2-4"), VARY("io0 out 2-4");
    pixels("QuickFill whole pixels");
    DO("QuickFill part", L(MI_GFX_QuickFill)(0, &dst, &part, 0xff445566, NULL), NULL, 0);
    unread_fence();
    VARY("io0 out 2c-2e");
    fence = 0;
    DO("QuickFill outside", L(MI_GFX_QuickFill)(0, &dst, &outside, 0xff445566, &fence), &fence, 2);
    unread_fence();
    DO("DrawLine NULL", L(MI_GFX_DrawLine)(0, &dst, NULL, &fence), NULL, 0);
    unread_fence();
    DO("DrawLine", L(MI_GFX_DrawLine)(0, &dst, &ln, &fence), &fence, 2);
    unread_fence();
    vary_fence();
    DO("WaitAllDone all", L(MI_GFX_WaitAllDone)(0, 1, 0), NULL, 0);
    unread_pad();
    pixels("DrawLine pixels");

    DO("BitBlit src NULL", L(MI_GFX_BitBlit)(0, NULL, NULL, &dst, NULL, &opt, &fence), NULL, 0);
    DO("BitBlit opt NULL", L(MI_GFX_BitBlit)(0, &src, NULL, &dst, NULL, NULL, &fence), NULL, 0);
    DO("BitBlit whole", L(MI_GFX_BitBlit)(0, &src, NULL, &dst, NULL, &opt, &fence), &fence, 2);
    vary_fence();
    DO("WaitAllDone after blit", L(MI_GFX_WaitAllDone)(0, 1, 0), NULL, 0);
    unread_pad();
    pixels("BitBlit whole pixels");
    memset(dst_va, 0, BYTES);
    DO("BitBlit moved", L(MI_GFX_BitBlit)(0, &src, &half, &dst, &moved, &opt, &fence), &fence, 2);
    vary_fence();
    DO("BitBlit stretched", L(MI_GFX_BitBlit)(0, &src, NULL, &dst, &half, &opt, NULL), NULL, 0);
    VARY("io0 out a4-a6");
    DO("WaitAllDone after blits", L(MI_GFX_WaitAllDone)(0, 1, 0), NULL, 0);
    unread_pad();
    pixels("BitBlit moved and stretched pixels");

    for (unsigned i = 0; i < 256; i++)
        pal.argb[i] = 0xff000000 | i * 0x010101;
    pal.first = 0, pal.last = 255;
    DO("SetPalette NULL", L(MI_GFX_SetPalette)(0, 3, NULL), NULL, 0);
    DO("SetPalette format 4", L(MI_GFX_SetPalette)(0, 4, &pal), NULL, 0);
    DO("SetPalette I8", L(MI_GFX_SetPalette)(0, 3, &pal), NULL, 0);
    DO("SetPalette I1", L(MI_GFX_SetPalette)(0, 0, &pal), NULL, 0);
    pal.last = 256;
    DO("SetPalette last 256", L(MI_GFX_SetPalette)(0, 3, &pal), NULL, 0);
    pal.first = 9, pal.last = 8;
    DO("SetPalette first > last", L(MI_GFX_SetPalette)(0, 3, &pal), NULL, 0);

    /* the engine-wide settings: read, changed, read again, put back */
    DO("GetARGB8888To1555AlphaThreshold", L(MI_GFX_GetARGB8888To1555AlphaThreshold)(0, &keep_threshold), &keep_threshold, 1);
    DO("GetARGB8888To1555AlphaThreshold NULL", L(MI_GFX_GetARGB8888To1555AlphaThreshold)(0, NULL), NULL, 0);
    DO("SetARGB8888To1555AlphaThreshold", L(MI_GFX_SetARGB8888To1555AlphaThreshold)(0, 0x40), NULL, 0);
    DO("GetARGB8888To1555AlphaThreshold set", L(MI_GFX_GetARGB8888To1555AlphaThreshold)(0, &b), &b, 1);
    DO("SetARGB8888To1555AlphaThreshold back", L(MI_GFX_SetARGB8888To1555AlphaThreshold)(0, keep_threshold), NULL, 0);
    DO("GetARGB1555To8888AlphaValue", L(MI_GFX_GetARGB1555To8888AlphaValue)(0, &keep_alpha), &keep_alpha, 1);
    DO("GetARGB1555To8888AlphaValue NULL", L(MI_GFX_GetARGB1555To8888AlphaValue)(0, NULL), NULL, 0);
    DO("SetARGB1555To8888AlphaValue", L(MI_GFX_SetARGB1555To8888AlphaValue)(0, 0x80), NULL, 0);
    DO("GetARGB1555To8888AlphaValue set", L(MI_GFX_GetARGB1555To8888AlphaValue)(0, &b), &b, 1);
    DO("SetARGB1555To8888AlphaValue back", L(MI_GFX_SetARGB1555To8888AlphaValue)(0, keep_alpha), NULL, 0);
    DO("GetInitialScalingCoeff", L(MI_GFX_GetInitialScalingCoeff)(0, &keep_coeff), &keep_coeff, 2);
    DO("GetInitialScalingCoeff NULL", L(MI_GFX_GetInitialScalingCoeff)(0, NULL), NULL, 0);
    DO("SetInitialScalingCoeff 0", L(MI_GFX_SetInitialScalingCoeff)(0, 0), NULL, 0);
    DO("SetInitialScalingCoeff 1000", L(MI_GFX_SetInitialScalingCoeff)(0, 1000), NULL, 0);
    DO("SetInitialScalingCoeff 999", L(MI_GFX_SetInitialScalingCoeff)(0, 999), NULL, 0);
    DO("GetInitialScalingCoeff set", L(MI_GFX_GetInitialScalingCoeff)(0, &h), &h, 2);
    DO("SetInitialScalingCoeff back", L(MI_GFX_SetInitialScalingCoeff)(0, keep_coeff), NULL, 0);

    DO("PendingDone", L(mi_gfx_PendingDone)(0, 5), NULL, 0);
    DO("WaitAllDone not all", L(MI_GFX_WaitAllDone)(0, 0, 0), NULL, 0);
    unread_pad();
    DO("Close", L(MI_GFX_Close)(0), NULL, 0);
    DO("Close again", L(MI_GFX_Close)(0), NULL, 0);
    DO("QuickFill after Close", L(MI_GFX_QuickFill)(0, &dst, &part, 0xff778899, &fence), &fence, 2);
    unread_fence();
    vary_fence();
    DO("WaitAllDone after Close", L(MI_GFX_WaitAllDone)(0, 1, 0), NULL, 0);
    unread_pad();
    pixels("QuickFill after Close pixels");
    DO("DestroyDev", L(MI_GFX_DestroyDev)(0), NULL, 0);
    DO("DestroyDev again", L(MI_GFX_DestroyDev)(0), NULL, 0);
}

static int surface(struct surface *s, void **va)
{
    *s = (struct surface){ 0, ARGB8888, SIDE, SIDE, SIDE * 4 };
    return MI_SYS_MMA_Alloc(0, NULL, BYTES, &s->phys) || MI_SYS_Mmap(s->phys, BYTES, va, 0);
}

int main(int argc, char **argv)
{
    if (surface(&src, &src_va) || surface(&dst, &dst_va)) {
        printf("no memory for the surfaces\n");
        return 2;
    }
    int rc = pair_main(argc, argv, scenario);
    if (argc > 2 && (pair_lib = dlopen(argv[2], RTLD_NOW | RTLD_LOCAL))) {
        static uint16_t fence;
        static struct rect to = { 16, 16, 32, 32 };

        int whole = L(MI_GFX_BitBlit)(0, &src, NULL, &dst, NULL, NULL, &fence);
        L(MI_GFX_WaitAllDone)(0, 1, 0);
        int part = L(MI_GFX_BitBlit)(0, &src, NULL, &dst, &to, NULL, &fence);
        L(MI_GFX_WaitAllDone)(0, 1, 0);
        printf("decided BitBlit without options: %s\n", whole == 0 && part == 0 ? "ok" : "WRONG");
    }
    MI_SYS_Munmap(src_va, BYTES), MI_SYS_Munmap(dst_va, BYTES);
    MI_SYS_MMA_Free(0, src.phys), MI_SYS_MMA_Free(0, dst.phys);
    return rc;
}
