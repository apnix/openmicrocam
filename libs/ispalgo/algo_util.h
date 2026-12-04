/* libispalgo: shared interpolation, lookup tables and APEX exposure math. */
#ifndef ALGO_UTIL_H
#define ALGO_UTIL_H

#include <stdint.h>

#define APEX_BASE 16384

/* Piecewise-linear lookup table matching the IQ-file / API 0x84-byte layout. */
struct algo_lut {
    uint16_t n;
    uint16_t pad;
    int32_t  y[16];
    int32_t  x[16];
};

/* APEX exposure record (all values scaled by 16384). */
struct apex_rec {
    int32_t tv;
    int32_t ssv;
    int32_t dsv;
    int32_t av;
    int32_t bv;
};

int32_t  interp_s32(int32_t x0, int32_t x1, int32_t y0, int32_t y1, int32_t x);
uint64_t interp_u64(uint64_t x0, uint64_t x1, uint64_t y0, uint64_t y1, uint64_t x);
int32_t  interp_lut(const struct algo_lut *lut, int32_t x);

int32_t  us_to_tv(uint32_t us);
int32_t  gain_to_sv(uint32_t gain);
int32_t  iso_to_sv(uint32_t iso);
int32_t  fn_to_av(uint32_t fn_x10);

uint32_t tv_to_us(int32_t tv);
uint32_t sv_to_gain(int32_t sv);
uint32_t av_to_fn(int32_t av);

struct apex_rec plain_to_apex(uint16_t fn_x10, uint32_t us, uint32_t iso, uint32_t lv_x10);

#endif
