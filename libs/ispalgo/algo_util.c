/* libispalgo: interpolation and APEX conversions (double log2/pow). */
#include <math.h>
#include "algo_util.h"

int32_t interp_s32(int32_t x0, int32_t x1, int32_t y0, int32_t y1, int32_t x)
{
    if (x0 == x1)
        return y0;
    int32_t xmin = x0 < x1 ? x0 : x1;
    int32_t xmax = x0 > x1 ? x0 : x1;
    int32_t ymin = x0 <= x1 ? y0 : y1;
    int32_t ymax = x0 <= x1 ? y1 : y0;
    if (x <= xmin)
        return ymin;
    if (x >= xmax)
        return ymax;
    int64_t num = ((int64_t)(x - x0) * (int64_t)(y1 - y0)) << 10;
    int64_t q = num / (int64_t)(x1 - x0);
    return (int32_t)((q >> 10) + y0);
}

uint64_t interp_u64(uint64_t x0, uint64_t x1, uint64_t y0, uint64_t y1, uint64_t x)
{
    if (x0 == x1)
        return y0;
    uint64_t xmin = x0 < x1 ? x0 : x1;
    uint64_t xmax = x0 > x1 ? x0 : x1;
    uint64_t ymin = x0 <= x1 ? y0 : y1;
    uint64_t ymax = x0 <= x1 ? y1 : y0;
    if (x <= xmin)
        return ymin;
    if (x >= xmax)
        return ymax;
    uint64_t dx = x >= x0 ? x - x0 : x0 - x;
    uint64_t dy = ymax - ymin;
    uint64_t q = ((dx * dy) << 10) / (xmax - xmin);
    uint64_t step = q >> 10;
    return y0 <= y1 ? y0 + step : y0 - step;
}

int32_t interp_lut(const struct algo_lut *lut, int32_t x)
{
    uint16_t n = lut->n;
    if (n == 0)
        return lut->y[0];
    int32_t x_first = lut->x[0];
    int32_t x_last  = lut->x[n - 1];
    if (x_first < x_last) {
        if (x <= x_first)
            return lut->y[0];
        if (x >= x_last)
            return lut->y[n - 1];
        for (uint16_t i = 0; i + 1 < n; i++) {
            int32_t d0 = x - lut->x[i];
            int32_t d1 = x - lut->x[i + 1];
            if (d0 >= 0 && d1 < 0)
                return interp_s32(lut->x[i], lut->x[i + 1], lut->y[i], lut->y[i + 1], x);
        }
    } else {
        if (x >= x_first)
            return lut->y[0];
        if (x <= x_last)
            return lut->y[n - 1];
        for (uint16_t i = 0; i + 1 < n; i++) {
            int32_t d0 = x - lut->x[i];
            int32_t d1 = x - lut->x[i + 1];
            if (d0 < 0 && d1 >= 0)
                return interp_s32(lut->x[i], lut->x[i + 1], lut->y[i], lut->y[i + 1], x);
        }
    }
    return lut->y[0];
}

int32_t us_to_tv(uint32_t us)
{
    double v = us > 1 ? (double)us / 1e6 : 1e-6;
    return (int32_t)(int64_t)(log2(v) * -16384.0 + 0.5);
}

int32_t gain_to_sv(uint32_t gain)
{
    double v = gain > 1 ? ((double)gain * 100.0) / 3200.0 : 0.03125;
    return (int32_t)(int64_t)(log2(v) * 16384.0);
}

int32_t iso_to_sv(uint32_t iso)
{
    double v = iso > 1 ? (double)iso / 3.125 : 0.32;
    return (int32_t)(int64_t)(log2(v) * 16384.0);
}

int32_t fn_to_av(uint32_t fn_x10)
{
    double v = fn_x10 > 1 ? (double)fn_x10 / 10.0 : 0.1;
    double l = log2(v) * 16384.0;
    return (int32_t)(int64_t)(l + l + 0.5);
}

uint32_t tv_to_us(int32_t tv)
{
    double d = pow(2.0, -((double)tv * (1.0 / 16384.0))) * 1e6 + 0.5;
    return d > 0.0 ? (uint32_t)(int64_t)d : 0;
}

uint32_t sv_to_gain(int32_t sv)
{
    double d = ((pow(2.0, (double)sv * (1.0 / 16384.0)) * 3.125) / 100.0) * 1024.0;
    return d > 0.0 ? (uint32_t)(int64_t)d : 0;
}

uint32_t av_to_fn(int32_t av)
{
    double d = pow(2.0, (double)av * (1.0 / 32768.0)) * 10.0 + 0.5;
    return d > 0.0 ? (uint32_t)(int64_t)d : 0;
}

struct apex_rec plain_to_apex(uint16_t fn_x10, uint32_t us, uint32_t iso, uint32_t lv_x10)
{
    struct apex_rec r;
    r.av  = fn_to_av(fn_x10);
    r.tv  = us_to_tv(us);
    r.ssv = iso_to_sv(iso);
    r.dsv = 0;
    r.bv  = (int32_t)(int64_t)(((double)lv_x10 * 16384.0 + 5.0) / 10.0 - 81920.0);
    return r;
}
