/* libispalgo: Auto Exposure (AE) — metering, targets, exposure program, HDR and RGB-IR. */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "ae.h"

/* ---- Helpers ---- */

static int cmp_s32(const void *a, const void *b)
{
    int32_t va = *(const int32_t *)a;
    int32_t vb = *(const int32_t *)b;
    return va - vb;
}

static uint32_t iabs32(int32_t v)
{
    return v < 0 ? (uint32_t)(-v) : (uint32_t)v;
}

static void init_lut(struct algo_lut *lut, uint16_t n, const int32_t *y, const int32_t *x)
{
    memset(lut, 0, sizeof *lut);
    lut->n = n;
    for (uint16_t i = 0; i < n; i++) {
        lut->y[i] = y[i];
        lut->x[i] = x[i];
    }
}

uint32_t ae_tbl_count(const struct ae_ctx *ae, int is_short)
{
    uint32_t n = is_short ? (uint8_t)ae->short_apex.n : (uint8_t)ae->long_apex.n;
    if (ae->dn_mode_word != 4 && ae->dn_mode_word != 7)
        n = (n - ae->tbl_trim) & 0xffu;
    return n;
}

static void init_bv_from_channel(struct ae_ctx *ae)
{
    struct expo_channel *ch = &ae->ch_long;
    int32_t ssv = gain_to_sv(ch->sg);
    int32_t tv  = us_to_tv(ch->shutter);
    int32_t av  = fn_to_av(ch->fn_x10);

    ch->prev_sg      = ssv > 0 ? (uint32_t)ssv : 0;
    ch->prev_shutter = tv > 0 ? (uint32_t)tv : 0;
    ae->lv_x10       = 0;

    ae->cur_ap.av  = av;
    ae->cur_ap.tv  = tv;
    ae->cur_ap.ssv = ssv;
    ae->cur_ap.dsv = 0;
    ae->cur_ap.bv  = (tv + av) - ssv;
}

static int convert_expo_table(struct apex_expo_tbl *dst, const struct plain_expo_tbl *src)
{
    if (!dst || !src || src->n == 0)
        return -1;
    dst->n = src->n;
    for (uint16_t i = 0; i < src->n && i < 16; i++) {
        const struct expo_point *pt = &src->pts[i];
        int32_t av  = fn_to_av(pt->fn_x10);
        int32_t tv  = us_to_tv(pt->shutter);
        int32_t ssv = gain_to_sv(pt->sgain);
        int32_t tsv = gain_to_sv(pt->tgain);
        int32_t dsv = tsv - ssv;
        dst->row[i].av  = av;
        dst->row[i].tv  = tv;
        dst->row[i].ssv = ssv;
        dst->row[i].dsv = dsv;
        dst->row[i].bv  = (av + tv) - tsv;
    }
    dst->row[16] = dst->row[0];
    dst->row[17] = dst->row[dst->n - 1];
    return 0;
}

int ae_set_plain_table(struct ae_ctx *ae, struct plain_expo_tbl *tbl, int is_short)
{
    struct expo_channel   *ch   = is_short ? &ae->ch_short : &ae->ch_long;
    struct plain_expo_tbl *live = is_short ? &ae->short_plain : &ae->long_plain;
    struct plain_expo_tbl *copy = is_short ? &ae->pend.short_tbl_copy : &ae->pend.long_tbl_copy;
    struct apex_expo_tbl  *apex = is_short ? &ae->short_apex : &ae->long_apex;

    uint32_t min_dg = 0, max_dg = 0;
    uint32_t min_sg = 0, max_sg = 0;
    uint32_t min_us = 0x4240, max_us = 0;
    uint32_t max_fn = 10, min_fn = 220;

    if (tbl->n == 0) {
        tbl->min_dg = 0;
        tbl->min_sg = 0;
        tbl->min_us = 0x4240;
        tbl->max_dg = 0;
        tbl->max_sg = 0;
        tbl->max_us = 0;
    } else {
        min_dg = 0x40000;
        min_sg = 0x40000;
        min_us = 1000000;
        for (uint16_t i = 0; i < tbl->n && i < 16; i++) {
            const struct expo_point *pt = &tbl->pts[i];
            if (pt->sgain == 0)
                return -1;
            uint32_t dg = (pt->tgain << 10) / pt->sgain;
            uint32_t us = pt->shutter;
            uint32_t fn = pt->fn_x10;
            uint32_t sg = pt->sgain;

            if (dg > max_dg) max_dg = dg;
            if (dg <= min_dg) min_dg = dg;
            if (us > max_us) max_us = us;
            if (us <= min_us) min_us = us;
            if (fn <= min_fn) min_fn = fn;
            if (fn > max_fn)  max_fn = fn;
            if (max_dg > ch->hw_max_dg) max_dg = ch->hw_max_dg;
            if (sg > max_sg)  max_sg = sg;
            if (sg <= min_sg) min_sg = sg;

            uint64_t num = (uint64_t)pt->tgain * (uint64_t)us * 1024ULL;
            uint32_t fn2 = fn * fn;
            tbl->energy[i] = fn2 ? num / fn2 : 0;
        }
        tbl->min_dg = (uint16_t)min_dg;
        tbl->min_sg = (uint16_t)min_sg;
        tbl->min_us = (uint16_t)min_us;
        tbl->max_dg = max_dg;
        tbl->max_sg = max_sg;
        tbl->max_us = max_us;

        if (min_sg < ch->hw_min_sg || max_sg > ch->hw_max_sg ||
            min_us < ch->hw_min_us || max_us > ch->hw_max_us)
            return -1;
    }

    ch->min_dg = (uint16_t)min_dg;
    ch->max_dg = max_dg;
    ch->fn_hi  = (uint16_t)max_fn;
    ch->min_sg = (uint16_t)min_sg;
    ch->max_sg = max_sg;
    ch->min_us = (uint16_t)min_us;
    ch->max_us = max_us;
    ch->fn_lo  = (uint16_t)min_fn;

    *live = *tbl;
    *copy = *tbl;
    convert_expo_table(apex, tbl);
    ae->force_upd = 1;
    return 0;
}

static void setup_win_grid(struct ae_ctx *ae, int set, uint32_t w, uint32_t hgt,
                           int32_t xoff, int32_t yoff, uint16_t req_nx, uint16_t req_ny)
{
    uint32_t blk_x = ae->in->blk_x;
    uint32_t blk_y = ae->in->blk_y;
    if (w < 4) w = 4;
    if (w > 1024) w = 1024;
    if (hgt < 4) hgt = 4;
    if (hgt > 1024) hgt = 1024;

    uint32_t roi_w = ((blk_x * w + 512u) & 0x3ffffffu) >> 10;
    if (roi_w > blk_x)
        roi_w = blk_x & 0xffff;
    else {
        roi_w &= 0xffff;
        if (roi_w < req_nx) roi_w = req_nx;
    }

    uint32_t roi_h = (blk_y * hgt + 512u) >> 10;
    if ((roi_h & 0xffff) > blk_y)
        roi_h = blk_y & 0xffff;
    else {
        roi_h &= 0xffff;
        if (roi_h < req_ny) roi_h = req_ny;
    }

    uint32_t x0 = (uint32_t)xoff + ((blk_x - roi_w) >> 1);
    if (x0 >= blk_x) x0 = blk_x;
    uint32_t x1 = roi_w + (x0 & 0xffff);
    if (x1 > blk_x) x1 = blk_x;

    int32_t y0_s = (yoff * (int16_t)blk_y) / 90 + (((int32_t)(blk_y - roi_h)) >> 1);
    uint32_t y0;
    if ((uint32_t)y0_s > blk_y)
        y0 = blk_y & 0xffff;
    else if (y0_s < 0)
        y0 = 0;
    else
        y0 = (uint32_t)y0_s & 0xffff;
    uint32_t y1 = roi_h + y0;
    if (y1 > blk_y) y1 = blk_y;

    struct win_grid *g = &ae->grid[set];
    uint8_t nx = req_nx > 32 ? 32 : (req_nx == 0 ? 1 : (uint8_t)req_nx);
    uint8_t ny = req_ny > 32 ? 32 : (req_ny == 0 ? 1 : (uint8_t)req_ny);
    g->nx = nx;
    g->ny = ny;
    g->x0 = (uint8_t)x0;
    g->y0 = (uint8_t)y0;
    g->x1 = (uint8_t)x1;
    g->y1 = (uint8_t)y1;

    /* Both axes use req_ny / 2 as the rounding bias. */
    uint32_t acc = req_ny >> 1;
    for (uint8_t i = 0; i < nx; i++) {
        int32_t step = (int32_t)acc / (int32_t)req_nx;
        int32_t pos = (int32_t)g->x0 + step;
        if (pos > (int32_t)g->x1) g->bx[i] = g->x1;
        else if (step < 0)        g->bx[i] = g->x0;
        else                      g->bx[i] = (uint8_t)pos;
        acc += (uint32_t)g->x1 - (uint32_t)g->x0;
    }
    g->bx[nx] = g->x1;

    acc = req_ny >> 1;
    for (uint8_t i = 0; i < ny; i++) {
        int32_t step = (int32_t)acc / (int32_t)req_ny;
        int32_t pos = (int32_t)g->y0 + step;
        if (pos > (int32_t)g->y1) g->by[i] = g->y1;
        else if (step < 0)        g->by[i] = g->y0;
        else                      g->by[i] = (uint8_t)pos;
        acc += (uint32_t)g->y1 - (uint32_t)g->y0;
    }
    g->by[ny] = g->y1;
}

/* ---- Histogram & Percentile Engine ---- */

struct hist_req {
    uint32_t out_y10;
    uint32_t out_y40;
    uint32_t peak_pos;
    uint32_t peak_cnt;
    uint32_t out_share;
    uint32_t mode;       /* 0: share -> mean Y; 1: bounds -> share & mean */
    uint32_t dir;        /* 0: from bright end; 1: from dark end */
    uint32_t excl_en;
    uint32_t share;      /* per-mille */
    uint32_t excl_share; /* per-mille */
    uint32_t bound_lo;
    uint32_t bound_hi;
    uint32_t cross_pos;
    uint32_t y_range;
    uint32_t bins;
    uint32_t total;
    const uint16_t *hist;
};

static void calc_histogram(struct hist_req *r)
{
    uint32_t bins = r->bins;
    uint32_t w    = r->y_range / bins;
    uint32_t tot  = r->total;
    r->peak_pos = 0;
    r->peak_cnt = 0;

    if (r->mode == 1) {
        uint32_t lo = (r->bound_lo + (w >> 1)) / w;
        uint32_t hi = (r->bound_hi + (w >> 1)) / w;
        r->out_share = 0;
        uint32_t cnt_all = 0, sum_all = 0, cnt_ex = 0, sum_ex = 0;

        if (r->dir == 0) {
            if (hi <= lo)
                r->excl_en = 0;
            if (bins - 1 <= lo) {
                r->out_y10 = 470;
                r->out_y40 = 1880;
                r->out_share = tot ? (tot >> 1) / tot : 0;
                return;
            }
            for (uint32_t i = bins - 1; i > lo; i--) {
                uint32_t c = r->hist[i];
                cnt_all += c;
                if (c > r->peak_cnt) {
                    r->peak_pos = w * (i + 1) - 1;
                    r->peak_cnt = c;
                }
                uint32_t term = (i + 1) * c * 10;
                sum_all += term;
                if (i > hi && r->excl_en == 1) {
                    cnt_ex += c;
                    sum_ex += term;
                }
            }
        } else {
            if (lo <= hi)
                r->excl_en = 0;
            if (r->bound_lo + (w >> 1) < w) {
                r->out_y10 = 470;
                r->out_y40 = 1880;
                r->out_share = tot ? (tot >> 1) / tot : 0;
                return;
            }
            for (uint32_t i = 0; i < lo; i++) {
                uint32_t c = r->hist[i];
                cnt_all += c;
                if (c > r->peak_cnt) {
                    r->peak_pos = w * i;
                    r->peak_cnt = c;
                }
                uint32_t term = i * c * 10;
                sum_all += term;
                if (i < hi && r->excl_en == 1) {
                    cnt_ex += c;
                    sum_ex += term;
                }
            }
        }
        r->out_share = tot ? (cnt_all * 1000u + (tot >> 1)) / tot : 0;
        uint32_t kept = cnt_all - cnt_ex;
        if (kept == 0) {
            r->out_y10 = 470;
            r->out_y40 = 1880;
        } else {
            uint32_t y40 = ((kept >> 1) + w * (sum_all - sum_ex) * 4u) / kept;
            r->out_y40 = y40;
            r->out_y10 = (y40 + 2u) >> 2;
        }
        return;
    }

    if (r->mode != 0)
        return;

    uint32_t target_n = (r->share * tot + 500u) / 1000u;
    uint32_t excl_n   = 0;
    if (r->excl_en == 1) {
        excl_n = (r->excl_share * tot + 500u) / 1000u;
        if (target_n < excl_n)
            excl_n = 0;
    }

    if (bins == 0) {
        r->out_y10 = 470;
        r->out_y40 = 1880;
        return;
    }

    uint32_t acc = 0, sum = 0, ex_acc = 0, ex_sum = 0;
    if (r->dir == 0) {
        for (int32_t i = (int32_t)bins - 1; i >= 0; i--) {
            uint32_t c = r->hist[i];
            uint32_t idx = (uint32_t)i + 1u;
            if (c > r->peak_cnt) {
                r->peak_pos = w * idx - 1u;
                r->peak_cnt = c;
            }
            if (acc + c >= target_n) {
                sum += idx * (target_n - acc) * 10u;
                r->cross_pos = (uint32_t)i * w;
                acc = target_n;
                break;
            }
            uint32_t term = idx * c * 10u;
            sum += term;
            uint32_t next_ex = ex_acc + c;
            if (ex_acc < excl_n && excl_n < next_ex) {
                ex_sum += idx * (excl_n - ex_acc) * 10u;
                ex_acc = excl_n;
            } else if (next_ex < excl_n) {
                ex_sum += term;
                ex_acc = next_ex;
            }
            acc += c;
        }
    } else {
        for (uint32_t i = 0; i < bins; i++) {
            uint32_t c = r->hist[i];
            if (c > r->peak_cnt) {
                r->peak_pos = w * i;
                r->peak_cnt = c;
            }
            if (acc + c >= target_n) {
                sum += i * (target_n - acc) * 10u;
                r->cross_pos = i * w;
                acc = target_n;
                break;
            }
            uint32_t term = i * c * 10u;
            sum += term;
            uint32_t next_ex = ex_acc + c;
            if (ex_acc < excl_n && excl_n < next_ex) {
                ex_sum += i * (excl_n - ex_acc) * 10u;
                ex_acc = excl_n;
            } else if (next_ex < excl_n) {
                ex_sum += term;
                ex_acc = next_ex;
            }
            acc += c;
        }
    }

    uint32_t kept = acc - ex_acc;
    if (kept == 0) {
        r->out_y10 = 470;
        r->out_y40 = 1880;
    } else {
        uint32_t y40 = ((kept >> 1) + w * (sum - ex_sum) * 4u) / kept;
        r->out_y40 = y40;
        r->out_y10 = (y40 + 2u) >> 2;
    }
}

static uint32_t sort_y_by_pcent(const struct ae_ctx *ae, int set, int from_bright, uint32_t pcent)
{
    const struct win_grid *g = &ae->grid[set];
    int32_t cells = (int32_t)g->nx * (int32_t)g->ny;
    int32_t q = cells ? (1000 / cells) : 1;
    if (q < 1)
        q = 1;

    int32_t k   = (int32_t)(pcent / (uint32_t)q);
    uint32_t rem = pcent % (uint32_t)q;
    if (pcent < (uint32_t)q)
        k = 1;

    uint32_t sum = 0;
    if (cells > 0) {
        if (!from_bright) {
            if (k == 0) {
                sum = g->sorted[0] * rem;
            } else {
                int32_t i = 0;
                for (; i < k; i++) {
                    sum += g->sorted[i] * (uint32_t)q;
                    if (i + 1 >= cells)
                        goto done;
                }
                sum += g->sorted[i] * rem;
            }
        } else {
            int32_t idx = cells - 1;
            for (int32_t c = 0; c < k; c++) {
                sum += g->sorted[idx] * (uint32_t)q;
                idx--;
                if (idx < 0)
                    goto done;
            }
            sum += g->sorted[idx] * rem;
        }
    }
done:;
    uint32_t div = pcent ? pcent : 1;
    return (sum + (pcent >> 1)) / div;
}

/* ---- Scene Measurement ---- */

static int measure_scene(struct ae_ctx *ae)
{
    const ae_input *in = ae->in;
    int sets = in->avgs_short ? 2 : 1;

    for (int s = 0; s < sets; s++) {
        struct win_grid *g = &ae->grid[s];
        size_t n = (size_t)g->nx * (size_t)g->ny;
        memset(g->cnt, 0, n * sizeof(uint32_t));
        memset(g->sum, 0, n * sizeof(uint32_t));
    }

    memcpy(ae->hist, in->hist, sizeof ae->hist);
    if (in->ir_hist)
        memcpy(ae->ir_hist, in->ir_hist, sizeof ae->ir_hist);
    else
        memset(ae->ir_hist, 0, sizeof ae->ir_hist);

    /* Luma histogram total and top non-empty bin. */
    uint32_t tot = 0;
    uint8_t  top = 0;
    int      found = 0;
    for (int i = 127; i >= 0; i--) {
        uint16_t v = ae->hist[i];
        tot += v;
        if (!found && v != 0) {
            found = 1;
            top = (uint8_t)(i * 2 + 1);
        }
    }
    ae->hist_total = tot;
    ae->hist_max_y = top;

    if (ae->rgbir_en) {
        uint32_t itot = 0;
        uint8_t  itop = 0;
        int      ifound = 0;
        for (int i = 255; i >= 0; i--) {
            uint16_t v = ae->ir_hist[i];
            itot += v;
            if (!ifound && v != 0) {
                ifound = 1;
                itop = (uint8_t)i;
            }
        }
        ae->ir_hist_total = itot;
        ae->ir_hist_max_y = itop;
    }

    for (int s = 0; s < sets; s++) {
        struct win_grid *g = &ae->grid[s];
        const uint8_t *avgs = (s == 0) ? in->avgs : in->avgs_short;
        if (g->nx && g->ny) {
            for (uint8_t cy = 0; cy < g->ny; cy++) {
                for (uint8_t cx = 0; cx < g->nx; cx++) {
                    uint32_t cell = (uint32_t)cy * g->nx + cx;
                    for (uint16_t by = g->by[cy]; by < g->by[cy + 1]; by++) {
                        for (uint16_t bx = g->bx[cx]; bx < g->bx[cx + 1]; bx++) {
                            uint16_t idx = (uint16_t)((uint16_t)in->blk_x * by + bx);
                            g->cnt[cell]++;
                            g->sum[cell] += avgs[(uint32_t)idx * 4u + 3u];
                        }
                    }
                }
            }
        }
    }

    for (int s = 0; s < sets; s++) {
        struct win_grid *g = &ae->grid[s];
        g->wy = 0;
        g->ay = 0;
        uint32_t ncells = (uint32_t)g->nx * (uint32_t)g->ny;
        uint32_t wsum = 0;
        const uint8_t *wt = ae->wgt_tbl[ae->wgt_type];
        if (g->ny) {
            for (uint8_t cy = 0; cy < g->ny; cy++) {
                for (uint8_t cx = 0; cx < g->nx; cx++) {
                    uint32_t cell = (uint32_t)cy * g->nx + cx;
                    uint32_t cnt = g->cnt[cell] & 0xffffu;
                    uint32_t w = (s == 0) ? wt[(uint32_t)cy * 32u + cx] : 1u;
                    wsum += w;
                    if (cnt != 0) {
                        uint16_t y10 = (cnt == 1)
                            ? (uint16_t)(g->sum[cell] * 10u)
                            : (uint16_t)((g->sum[cell] * 10u + (cnt >> 1)) / cnt);
                        g->sorted[cell] = y10;
                        g->avg[cell]    = y10;
                        g->wy += w * y10;
                        g->ay += y10;
                    }
                }
            }
            if (wsum)
                g->wy = (g->wy + (wsum >> 1)) / wsum;
            if (ncells)
                g->ay = (g->ay + (ncells >> 1)) / ncells;
        }
        qsort(g->sorted, ncells, sizeof(uint32_t), cmp_s32);
    }

    ae->cur_y[0]   = ae->grid[0].wy;
    ae->cur_y[1]   = ae->grid[1].wy;
    ae->avg_y[0]   = ae->grid[0].ay;
    ae->avg_y[1]   = ae->grid[1].ay;
    ae->active_set = 0;

    if (ae->rgbir_en) {
        struct hist_req req;
        memset(&req, 0, sizeof req);
        req.mode    = 0;
        req.dir     = 0;
        req.excl_en = 0;
        req.share   = 1000;
        req.y_range = 256;
        req.bins    = 256;
        req.total   = ae->ir_hist_total;
        req.hist    = ae->ir_hist;
        calc_histogram(&req);
        ae->rgbir_ir_avg = (uint16_t)req.out_y10;
        int32_t diff = (int32_t)((req.out_y10 & 0xffffu) * 10000u) - ae->rgbir_offset;
        if (diff < 0)
            diff = -diff;
        ae->rgbir_ir_adj = (uint16_t)(diff / (int32_t)ae->rgbir_ratio);

        req.share = 10;
        calc_histogram(&req);
        ae->rgbir_ir_top = (uint16_t)req.out_y10;

        req.bins  = 128;
        req.total = ae->hist_total;
        req.hist  = ae->hist;
        calc_histogram(&req);
        ae->rgbir_vis_top = (uint16_t)((req.out_y10 << 10) / ae->ch_long.dg);
    } else {
        ae->rgbir_ir_adj  = 0;
        ae->rgbir_ir_avg  = 0;
        ae->rgbir_ir_top  = 0;
        ae->rgbir_vis_top = 0;
    }
    return 0;
}

int32_t ae_get_bv(struct ae_ctx *ae)
{
    double y = ae->avg_y[0] > 1 ? (double)ae->avg_y[0] : 1.0;
    int32_t bv = (int32_t)(int64_t)(log2(y) * 16384.0 - 145432.85365252095)
                 + ((ae->cur_ap.tv + ae->cur_ap.av) - (ae->cur_ap.ssv + ae->cur_ap.dsv));
    if (ae->dn_en == 1 && bv < ae->dn_bv_thd)
        ae->dn_flag = 1;
    else
        ae->dn_flag = 0;
    return bv;
}

int32_t ae_get_lv(struct ae_ctx *ae)
{
    int32_t bv = ae_get_bv(ae);
    double lv = (double)(bv + 81920) * 10.0 * (1.0 / 16384.0) + 0.5;
    if (lv >= 200.0)
        return 200;
    if (lv < 0.0)
        return 0;
    return (int32_t)(int64_t)lv;
}

static void motion_detect(struct ae_ctx *ae)
{
    if (ae->stab_en != 1)
        return;
    const uint8_t *avgs = ae->in->avgs;
    uint16_t cnt = 0;
    for (int i = 0; i < 1024; i++) {
        int32_t d = (int32_t)avgs[i * 4 + 3] - (int32_t)ae->prev_blocks[i * 4 + 3];
        if (d < 0) d = -d;
        if ((uint32_t)d > ae->stab_diff_thd)
            cnt++;
    }
    ae->motion_cnt = cnt;
    uint32_t limit = (uint32_t)(((uint64_t)ae->stab_percent * 1024ULL) / 100ULL);
    if (cnt > limit) {
        ae->motion_state = 1;
        return;
    }
    if (ae->motion_period == 0 || (ae->conv_frames % ae->motion_period) != 0) {
        ae->motion_state = 0;
        return;
    }
    uint32_t cy = ae->cur_y[ae->active_set];
    uint32_t hi = ae->final_target + ae->thd_out;
    if (hi > 2550) hi = 2550;
    uint32_t lo = ae->final_target - ae->thd_out;
    if (lo < 10) lo = 10;
    if (cy <= hi && cy >= (lo & 0xffffu))
        ae->motion_state = 0;
    else
        ae->motion_state = 2;
}

int ae_is_converged(struct ae_ctx *ae)
{
    if (ae->bv < 0x20000 || ae->linearity_err > 30)
        ae->high_bv_cnt = 0;
    else
        ae->high_bv_cnt++;

    uint32_t cy  = ae->cur_y[ae->active_set];
    uint16_t thd = (ae->is_stable == 1) ? ae->thd_out : ae->thd_in;
    uint32_t hi  = ae->final_target + thd;
    if (hi > 2550) hi = 2550;
    uint32_t lo  = ae->final_target - thd;
    if (lo < 10) lo = 10;

    int conv;
    if (cy > hi || cy < (lo & 0xffffu)) {
        if (ae->is_stable == 1 && ae->stab_en == 1 && ae->motion_state == 0)
            conv = 1;
        else
            conv = (ae->high_bv_cnt >= 30);
    } else {
        conv = 1;
    }

    if (ae->rgbir_en) {
        int32_t margin = (ae->is_stable == 1) ? 100 : 50;
        uint32_t ir_top = ae->rgbir_ir_top;
        uint16_t ratio  = ae->rgbir_ratio;
        int ir_ok;
        if (ir_top > (uint32_t)ae->rgbir_ir_tgt + (uint32_t)margin)
            ir_ok = 0;
        else if ((int32_t)ir_top < (int32_t)ae->rgbir_ir_tgt - margin)
            ir_ok = (ratio >= 9500);
        else
            ir_ok = 1;

        uint32_t both = (uint32_t)ae->rgbir_vis_top + ir_top;
        int both_bad = (both > (uint32_t)ae->rgbir_max_y + (uint32_t)margin) ||
                       ((int32_t)both < (int32_t)ae->rgbir_max_y - margin && ratio < 9500);
        if (both_bad && (ae->rgbir_latched != ratio || ae->rgbir_min_comp != ratio) && !ir_ok)
            conv = 0;
    }
    return conv;
}

int ae_is_reach_boundary(const struct ae_ctx *ae)
{
    uint32_t n = ae_tbl_count(ae, 0);
    if (n == 0)
        return 0;
    int32_t cur_sv = ae->cur_ap.ssv + ae->cur_ap.dsv;
    if (ae->prev_ap.ssv + ae->prev_ap.dsv != cur_sv ||
        ae->prev_ap.av != ae->cur_ap.av ||
        ae->prev_ap.tv != ae->cur_ap.tv)
        return 0;

    const struct apex_rec *t0 = &ae->long_apex.row[0];
    const struct apex_rec *tl = &ae->long_apex.row[n - 1];
    int32_t tol;
    if (ae->seg_b == 0 && ae->seg_d == 0) {
        tol = (cur_sv - (t0->ssv + t0->dsv)) + (ae->cur_ap.tv - t0->tv);
    } else if (ae->seg_d == n - 1 && ae->seg_b == n - 1) {
        tol = ((tl->ssv + tl->dsv) - cur_sv) + (tl->tv - ae->cur_ap.tv);
    } else if (ae->seg_d == ae->seg_b) {
        tol = 0;
    } else {
        tol = 16;
    }

    if ((int32_t)iabs32(ae->cur_ap.bv - tl->bv) <= tol)
        return 1;
    if ((int32_t)iabs32(ae->cur_ap.bv - t0->bv) <= tol)
        return 1;
    return 0;
}

int ae_is_stable(struct ae_ctx *ae)
{
    ae->at_boundary = (uint8_t)ae_is_reach_boundary(ae);
    if (ae_is_converged(ae))
        return 1;
    return ae->at_boundary != 0;
}

/* ---- Scene Targets ---- */

static void calc_dynamic_range(struct ae_ctx *ae)
{
    struct hist_req req;
    memset(&req, 0, sizeof req);
    req.mode    = 0;
    req.dir     = 0;
    req.excl_en = 0;
    req.y_range = 256;
    req.bins    = 128;
    req.total   = ae->hist_total;
    req.hist    = ae->hist;

    uint32_t bp = (uint32_t)interp_lut(&ae->dr_bt_pct, ae->bv);
    req.share = bp;
    calc_histogram(&req);
    uint32_t b_hist = req.out_y10;
    uint32_t b_sort = sort_y_by_pcent(ae, 0, 1, bp);
    uint32_t yb = (ae->dr_bt_sort_wt * b_sort + b_hist * (1024u - ae->dr_bt_sort_wt) + 512u) >> 10;

    uint32_t dp = (uint32_t)interp_lut(&ae->dr_dt_pct, ae->bv);
    req.dir   = 1;
    req.share = dp;
    calc_histogram(&req);
    uint32_t d_hist = req.out_y10;
    uint32_t d_sort = sort_y_by_pcent(ae, 0, 0, dp);
    uint32_t yd_raw = ae->dr_dt_sort_wt * d_sort + d_hist * (1024u - ae->dr_dt_sort_wt) + 512u;
    uint32_t yd = (yd_raw > 0x3ffu) ? (yd_raw >> 10) : 1u;

    ae->dr_x16384 = (yb << 14) / yd;
}

static uint32_t clamp_strategy_bounds(struct ae_ctx *ae, uint32_t tgt)
{
    int32_t up = interp_lut(&ae->stgy.upper, ae->bv);
    int32_t lo = interp_lut(&ae->stgy.lower, ae->bv);
    int32_t hi = (int32_t)ae->bv_target + up;
    int32_t mn = (int32_t)ae->bv_target - lo;
    if (hi > 2550) hi = 2550;
    if (mn < 10)   mn = 10;
    ae->upper_bound = (uint32_t)hi;
    ae->lower_bound = (uint32_t)mn;
    if (tgt > (uint32_t)hi) return (uint32_t)hi;
    if (tgt < (uint32_t)mn) return (uint32_t)mn;
    return tgt;
}

static uint32_t calc_strategy_btdt(struct ae_ctx *ae)
{
    struct hist_req req;
    memset(&req, 0, sizeof req);
    req.y_range = 256;
    req.bins    = 128;
    req.total   = ae->hist_total;
    req.hist    = ae->hist;
    uint32_t cy = ae->cur_y[ae->active_set];

    if (ae->stgy.mode == 0) {
        req.mode = 0; req.dir = 0; req.excl_en = 0;
        int32_t p = interp_lut(&ae->stgy_bt_pct, ae->bv);
        p = interp_s32(0, 1024, p, 10, (int32_t)ae->stgy_bt_sens);
        int32_t t = interp_lut(&ae->stgy_bt_tgt, (int32_t)ae->dr_x16384);
        t = interp_s32(0, 1024, t, (int32_t)ae->bv_target, (int32_t)ae->stgy_bt_str);
        req.share = (uint32_t)p;
        calc_histogram(&req);
        uint32_t yh = req.out_y10;
        uint32_t t_bt = ((uint32_t)t * cy + (yh >> 1)) / (yh ? yh : 1u);
        if (t_bt >= ae->bv_target)
            ae->stgy_target = ae->bv_target;
        else
            ae->stgy_target = (ae->stgy.weight * t_bt + ae->bv_target * (1024u - ae->stgy.weight) + 512u) >> 10;
    } else if (ae->stgy.mode == 1) {
        req.mode = 0; req.dir = 1; req.excl_en = 0;
        int32_t p = interp_lut(&ae->stgy_dt_pct, ae->bv);
        p = interp_s32(0, 1024, p, 900, (int32_t)ae->stgy_dt_sens);
        int32_t t = interp_lut(&ae->stgy_dt_tgt, ae->bv);
        t = interp_s32(0, 1024, t, 40, (int32_t)ae->stgy_dt_str);
        req.share = (uint32_t)p;
        calc_histogram(&req);
        uint32_t yh = req.out_y40;
        uint32_t t_dt = ((yh >> 1) + (uint32_t)t * cy * 4u) / (yh ? yh : 1u);
        if (t_dt <= ae->bv_target)
            ae->stgy_target = ae->bv_target;
        else
            ae->stgy_target = (ae->stgy.weight * t_dt + ae->bv_target * (1024u - ae->stgy.weight) + 512u) >> 10;
    }

    ae->stgy_target = clamp_strategy_bounds(ae, ae->stgy_target);
    return ae->stgy_target;
}

static void calc_tone_balance_target(struct ae_ctx *ae)
{
    struct hist_req req;
    uint32_t cy = ae->cur_y[ae->active_set];

    /* 1. Bright tone */
    memset(&req, 0, sizeof req);
    req.mode = 0; req.dir = 0; req.excl_en = 0;
    req.y_range = 256; req.bins = 128; req.total = ae->hist_total; req.hist = ae->hist;

    struct algo_lut tmp = ae->tb_bt_pct;
    for (uint16_t i = 0; i < tmp.n && i < 16; i++)
        tmp.y[i] = interp_s32(0, 1024, tmp.y[i], 10, (int32_t)ae->stgy_auto_sens);
    uint32_t p_b = (uint32_t)interp_lut(&tmp, ae->bv);
    req.share = p_b;
    calc_histogram(&req);
    uint32_t bt_hist_y = req.out_y10;

    int32_t bv_prob = interp_lut(&ae->tb_bt_by_bv, ae->bv);
    int32_t bt_last = ae->tb_bt_tgt.n ? ae->tb_bt_tgt.y[ae->tb_bt_tgt.n - 1] : 0;
    int32_t bt_first = ae->tb_bt_tgt.y[0];
    int32_t v = interp_s32(0, 1024, bt_last, bt_first, bv_prob);
    int32_t denom = bt_last < 1 ? 1 : bt_last;
    uint32_t scale = ((uint32_t)v << 10) / (uint32_t)denom;
    if (scale > 1024) scale = 1024;
    int32_t dr_tgt = interp_lut(&ae->tb_bt_tgt, (int32_t)ae->dr_x16384);
    uint32_t scaled = ((uint32_t)dr_tgt * scale + 512u) >> 10;
    if (scaled < ae->bv_target) scaled = ae->bv_target;
    uint32_t t_b_lvl = (uint32_t)interp_s32(0, 1024, (int32_t)scaled, (int32_t)ae->bv_target, (int32_t)ae->stgy_auto_str);

    uint32_t bt_sort_y = sort_y_by_pcent(ae, 0, 1, p_b);
    uint32_t blk_wt = (uint32_t)interp_lut(&ae->tb_bt_blk_wt, ae->bv);
    uint32_t yb = (bt_hist_y * (1024u - blk_wt) + bt_sort_y * blk_wt + 512u) >> 10;
    if (yb == 0) yb = 1;
    uint32_t t_b = (t_b_lvl * cy + (yb >> 1)) / yb;

    /* 2. Mid tone (mode 0, from bright end, exclusion ON with (1000 - p_m)/2) */
    memset(&req, 0, sizeof req);
    req.mode = 0; req.dir = 0; req.excl_en = 1;
    req.y_range = 256; req.bins = 128; req.total = ae->hist_total; req.hist = ae->hist;

    tmp = ae->tb_mt_pct;
    for (uint16_t i = 0; i < tmp.n && i < 16; i++)
        tmp.y[i] = interp_s32(0, 1024, tmp.y[i], 900, (int32_t)ae->stgy_auto_sens);
    int32_t p_m = interp_lut(&tmp, ae->bv);
    req.share = (uint32_t)p_m;
    req.excl_share = (uint32_t)(1000 - p_m) >> 1;

    tmp = ae->tb_mt_tgt;
    for (uint16_t i = 0; i < tmp.n && i < 16; i++)
        tmp.y[i] = interp_s32(0, 1024, tmp.y[i], 40, (int32_t)ae->stgy_auto_str);
    uint32_t t_m_lvl = (uint32_t)interp_lut(&tmp, ae->bv);
    calc_histogram(&req);
    uint32_t ym = req.out_y10 ? req.out_y10 : 1u;
    uint32_t t_m = (t_m_lvl * cy + (ym >> 1)) / ym;

    /* 3. Dark tone */
    memset(&req, 0, sizeof req);
    req.mode = 0; req.dir = 1; req.excl_en = 0;
    req.y_range = 256; req.bins = 128; req.total = ae->hist_total; req.hist = ae->hist;

    tmp = ae->tb_dt_pct;
    for (uint16_t i = 0; i < tmp.n && i < 16; i++)
        tmp.y[i] = interp_s32(0, 1024, tmp.y[i], 900, (int32_t)ae->stgy_auto_sens);
    uint32_t p_d = (uint32_t)interp_lut(&tmp, ae->bv);
    req.share = p_d;

    tmp = ae->tb_dt_tgt;
    for (uint16_t i = 0; i < tmp.n && i < 16; i++)
        tmp.y[i] = interp_s32(0, 1024, tmp.y[i], 40, (int32_t)ae->stgy_auto_str);
    uint32_t t_d_lvl = (uint32_t)interp_lut(&tmp, ae->bv);
    calc_histogram(&req);
    uint32_t dt_sort_y = sort_y_by_pcent(ae, 0, 0, p_d);
    uint32_t yd4 = (req.out_y40 * (1024u - ae->tb_dt_sort_wt) + 512u + ae->tb_dt_sort_wt * dt_sort_y * 4u) >> 10;
    if (yd4 == 0) yd4 = 1;
    uint32_t t_d = ((yd4 >> 1) + t_d_lvl * cy * 4u) / yd4;
    if (t_d > 2550) t_d = 2550;
    if (ae->fast_converge == 0)
        ae->tb_dt_smooth = (ae->tb_dt_smooth * 3u + 2u + t_d) >> 2;
    else
        ae->tb_dt_smooth = t_d;

    /* 4. Highlight limit */
    uint32_t p_h = (uint32_t)interp_lut(&ae->tb_hl_pct, ae->bv);
    uint32_t t_h_lvl = (uint32_t)interp_lut(&ae->tb_hl_tgt, ae->bv);
    memset(&req, 0, sizeof req);
    req.mode = 0; req.dir = 0; req.excl_en = 0;
    req.share = p_h;
    req.y_range = 256; req.bins = 128; req.total = ae->hist_total; req.hist = ae->hist;
    calc_histogram(&req);
    uint32_t t_h;
    if (req.out_y10 == 0)
        t_h = ae->bv_target;
    else
        t_h = (t_h_lvl * cy + (req.out_y10 >> 1)) / req.out_y10;
    if (t_h < 100)  t_h = 100;
    if (t_h > 2000) t_h = 2000;

    uint32_t comb = ae->tb_dt_smooth;
    if (t_m > comb) comb = t_m;
    if (t_d_lvl > comb) comb = t_d_lvl;
    if (t_h < comb) comb = t_h;
    if (t_b > comb) comb = t_b;

    ae->tb_target = clamp_strategy_bounds(ae, comb);
}

static uint32_t calc_scene_target(struct ae_ctx *ae)
{
    uint32_t tgt = ae->bv_target;
    calc_dynamic_range(ae);
    if (ae->stgy.mode == 2) {
        if (ae->enable_stretch == 1) {
            calc_tone_balance_target(ae);
            tgt = ae->tb_target;
        }
    } else {
        tgt = calc_strategy_btdt(ae);
    }
    return tgt;
}

static void calc_strategy_ex_target(struct ae_ctx *ae)
{
    uint32_t thd_bt = (uint32_t)interp_lut(&ae->stgy_ex.bt_thd, ae->bv);
    uint32_t thd_dt = (uint32_t)interp_lut(&ae->stgy_ex.dt_thd, ae->bv);
    uint32_t tgt_bt = (uint32_t)interp_lut(&ae->stgy_ex.bt_tgt, ae->bv);
    uint32_t tgt_dt = (uint32_t)interp_lut(&ae->stgy_ex.dt_tgt, ae->bv);
    int32_t  up     = interp_lut(&ae->stgy_ex.dt_up, ae->bv);
    int32_t  down   = interp_lut(&ae->stgy_ex.bt_down, ae->bv);

    int32_t hi = (int32_t)ae->bv_target + up;
    int32_t lo = (int32_t)ae->bv_target - down;
    if (hi > 2550) hi = 2550;
    if (lo < 10)   lo = 10;
    ae->ex_upper = (uint16_t)hi;
    ae->ex_lower = (uint16_t)lo;

    /* ToneY */
    struct hist_req req;
    memset(&req, 0, sizeof req);
    req.mode = 0; req.dir = 0; req.excl_en = 0;
    req.y_range = 256; req.bins = 128; req.total = ae->hist_total; req.hist = ae->hist;
    req.share = (uint32_t)interp_lut(&ae->stgy_ex.bt_pct, ae->bv);
    calc_histogram(&req);
    ae->ex_bt_y     = (uint16_t)req.out_y10;
    ae->ex_bt_bound = (uint8_t)req.cross_pos;

    req.dir   = 1;
    req.share = (uint32_t)interp_lut(&ae->stgy_ex.dt_pct, ae->bv);
    calc_histogram(&req);
    ae->ex_dt_y     = (uint16_t)req.out_y10;
    ae->ex_dt_bound = (uint8_t)req.cross_pos;

    /* CntPcntx10 */
    uint16_t bt_sum = 0;
    if (thd_bt < 256) {
        for (int b = 127; b >= (int)(thd_bt >> 1); b--)
            bt_sum = (uint16_t)(bt_sum + ae->hist[b]);
        ae->ex_bt_cnt = (uint16_t)(((uint32_t)bt_sum * 1000u) / 33909u);
    } else {
        ae->ex_bt_cnt = 0;
    }
    uint16_t dt_sum = 0;
    uint32_t dt_bin = (thd_dt & 0xffffu) >> 1;
    for (uint32_t b = 0; b <= dt_bin && b < 128; b++)
        dt_sum = (uint16_t)(dt_sum + ae->hist[b]);
    ae->ex_dt_cnt = (uint16_t)(((uint32_t)dt_sum * 1000u) / 33909u);

    uint32_t cy = ae->cur_y[ae->active_set];
    uint32_t t_bt, t_dt;
    if (ae->stgy_ex.mode == 1) {
        uint32_t ybt = ae->ex_bt_y < 10 ? 10 : ae->ex_bt_y;
        uint32_t ydt = ae->ex_dt_y < 10 ? 10 : ae->ex_dt_y;
        t_bt = (cy * (tgt_bt & 0xffffu) + (ybt >> 1)) / ybt;
        t_dt = (cy * (tgt_dt & 0xffffu) + (ydt >> 1)) / ydt;
    } else {
        uint32_t ybt = ae->ex_bt_bound ? ae->ex_bt_bound : 1u;
        uint32_t ydt = ae->ex_dt_bound ? ae->ex_dt_bound : 1u;
        t_bt = (cy * (thd_bt & 0xffffu) + (ybt >> 1)) / ybt;
        t_dt = (cy * (thd_dt & 0xffffu) + (ydt >> 1)) / ydt;
    }

    uint32_t d = ae->bv_target;
    uint32_t pick;
    if (ae->stgy_ex.priority == 1) {
        if (t_dt >= d || t_dt > t_bt)
            pick = t_dt;
        else
            pick = t_bt <= d ? t_bt : d;
    } else {
        if (t_bt <= d || t_bt < t_dt)
            pick = t_bt;
        else
            pick = t_dt > d ? t_dt : d;
    }
    if (pick > ae->ex_upper) pick = ae->ex_upper;
    else if (pick < ae->ex_lower) pick = ae->ex_lower;
    ae->smooth_target = pick;
}

static void update_gm_blend_ratio(struct ae_ctx *ae)
{
    uint16_t out_val = ae->ex_gm_hist[2];
    ae->ex_gm_hist[3] = ae->ex_gm_hist[2];
    ae->ex_gm_hist[2] = ae->ex_gm_hist[1];
    ae->ex_gm_hist[1] = ae->ex_gm_hist[0];
    if (ae->stgy_ex.enable == 1) {
        uint32_t d  = ae->bv_target;
        uint32_t ts = ae->smooth_target;
        if (ts > d) {
            uint16_t denom = ae->ex_max_up ? ae->ex_max_up : 1;
            ae->ex_gm_hist[0] = (uint16_t)(512 + (((ts - d) * 512u + (denom >> 1)) / denom));
        } else if (ts < d) {
            uint16_t denom = ae->ex_max_down ? ae->ex_max_down : 1;
            ae->ex_gm_hist[0] = (uint16_t)(512 - (((d - ts) * 512u + (denom >> 1)) / denom));
        } else {
            ae->ex_gm_hist[0] = 512;
        }
    } else {
        ae->ex_upper = 0;
        ae->ex_lower = 0;
        ae->ex_bt_cnt = 0;
        ae->ex_dt_cnt = 0;
        ae->ex_bt_y = 0;
        ae->ex_dt_y = 0;
        ae->ex_gm_hist[0] = 512;
    }
    ae->ex_gm_ratio = out_val;
}

/* ---- Convergence & Exposure Calculation ---- */

static uint32_t check_linearity(const struct apex_rec *prev, const struct apex_rec *cur,
                                uint32_t prev_y, uint32_t cur_y)
{
    int32_t pbv = (prev->tv + prev->av) - (prev->ssv + prev->dsv);
    int32_t cbv = (cur->tv + cur->av) - (cur->ssv + cur->dsv);
    int32_t cmd_ev = pbv - cbv;
    double lc = log2(cur_y > 1 ? (double)cur_y : 1.0) * 16384.0;
    double lp = log2(prev_y > 1 ? (double)prev_y : 1.0) * 16384.0;
    int32_t obs_ev = (int32_t)(int64_t)(lc - lp);
    return iabs32(obs_ev - cmd_ev);
}

static int check_time_buffer(struct ae_ctx *ae)
{
    uint32_t cy = ae->cur_y[ae->active_set];
    uint32_t thd = (cy < ae->tb_conv_y) ? ae->tb_lo_thd : ae->tb_hi_thd;
    uint32_t lim = (cy < ae->tb_conv_y) ? ae->tb_lo_cnt : ae->tb_hi_cnt;
    if (ae->tb_enable != 0 && ae->force_upd != 1) {
        if (iabs32((int32_t)(cy - ae->tb_conv_y)) < thd)
            return ae->tb_frames > lim;
    }
    uint32_t mx = ae->tb_lo_cnt > ae->tb_hi_cnt ? ae->tb_lo_cnt : ae->tb_hi_cnt;
    ae->tb_frames = mx + 1;
    return 1;
}

static void calc_smooth_expo(struct ae_ctx *ae)
{
    uint32_t t = ae->final_target > 2550 ? 2550 : ae->final_target;
    uint32_t y = ae->cur_y[ae->active_set];
    ae->conv_speed_lut.x[1] = (int32_t)t;
    ae->conv_speed_lut.x[2] = (int32_t)t;

    int32_t sp = interp_lut(&ae->conv_speed_lut, (int32_t)y);
    uint32_t speed = (sp < 11) ? 10u : (uint32_t)(uint16_t)sp;
    ae->conv_speed_cur = (uint16_t)speed;

    uint32_t max_thd = ae->thd_out >= ae->thd_in ? ae->thd_out : ae->thd_in;
    int32_t  delta = (int32_t)t - (int32_t)y;
    int32_t  step  = ((int32_t)speed * delta + 512) >> 10;
    int32_t  min_step = (int32_t)(speed * max_thd) >> 10;
    if (min_step < 3)
        min_step = 3;

    if ((int32_t)iabs32(step) < min_step && delta != 0) {
        int32_t mag = (int32_t)iabs32(delta);
        if (mag > min_step) mag = min_step;
        step = delta > 0 ? mag : -mag;
    }

    uint32_t new_y = (uint32_t)((int32_t)y + step);
    uint32_t base  = y;
    uint32_t eff_y;
    if (ae->fast_converge == 1) {
        ae->smooth_y = t;
        eff_y = new_y < t ? t : new_y;
        ae->expo_ratio = base ? (eff_y << 10) / base : 1024;
    } else {
        ae->smooth_y = new_y;
        if (base < 10) base = 10;
        uint32_t cand = (uint32_t)((int32_t)base + step);
        eff_y = cand < new_y ? new_y : cand;
        ae->expo_ratio = (eff_y << 10) / base;
    }

    double l_eff  = (eff_y > 1) ? log2((double)eff_y) * 16384.0 : 0.0;
    double l_base = (base > 1)  ? log2((double)base)  * 16384.0 : 0.0;
    ae->delta_ev = (int32_t)(int64_t)(l_eff - l_base);
}

static void calc_rgbir_smooth_expo(struct ae_ctx *ae)
{
    uint32_t t = ae->final_target > 2550 ? 2550 : ae->final_target;
    uint32_t y = ae->cur_y[ae->active_set];
    uint32_t y_nz = y ? y : 1u;

    uint32_t r_t = (t * 10000u) / y_nz;
    uint32_t ir_top = ae->rgbir_ir_top;
    int32_t  both = (int32_t)(ae->rgbir_vis_top + ir_top);
    if (both == 0) both = 1;
    int32_t lim_a = ((int32_t)ae->rgbir_max_y * 10000) / both;
    int32_t lim_b = (int32_t)ae->rgbir_ir_tgt * 10000;
    if (ir_top != 0)
        lim_b /= (int32_t)ir_top;
    int32_t lim = lim_a < lim_b ? lim_b : lim_a;

    uint64_t rt_scaled = ((uint64_t)r_t * 10000ULL) / ae->rgbir_latched;
    uint64_t L = ((int64_t)lim <= (int64_t)rt_scaled) ? (uint64_t)(int64_t)lim : rt_scaled;

    uint64_t q = (L * 10000ULL) / (r_t ? r_t : 1u);
    uint64_t x = (q * ae->rgbir_latched) / 10000ULL;
    uint16_t R = 10000;
    if (x >= ae->rgbir_min_comp) {
        if (q * ae->rgbir_latched <= 100009999ULL)
            R = (uint16_t)x;
    } else if (ae->rgbir_min_comp <= 10000) {
        R = ae->rgbir_min_comp;
    }
    ae->rgbir_ratio = R;

    uint32_t adj_r = (uint32_t)(((uint64_t)R * (uint64_t)r_t) / ae->rgbir_latched);
    uint32_t t_ir  = (adj_r * y_nz) / 10000u;
    ae->conv_speed_lut.x[1] = (int32_t)t_ir;
    ae->conv_speed_lut.x[2] = (int32_t)t_ir;

    int32_t sp = interp_lut(&ae->conv_speed_lut, (int32_t)y);
    uint32_t speed = (sp < 11) ? 10u : ((uint32_t)(uint16_t)sp > 1024u ? 1024u : (uint32_t)(uint16_t)sp);
    ae->conv_speed_cur = (uint16_t)speed;

    uint32_t max_thd = ae->thd_out >= ae->thd_in ? ae->thd_out : ae->thd_in;
    int32_t  delta = (int32_t)t_ir - (int32_t)y;
    int32_t  step  = ((int32_t)speed * delta + 512) >> 10;
    int32_t  min_step = ((int32_t)(speed * max_thd) + 512) >> 10;
    if (min_step < 1) min_step = 1;
    if ((int32_t)iabs32(step) < min_step && delta != 0) {
        int32_t mag = (int32_t)iabs32(delta);
        if (mag > min_step) mag = min_step;
        step = delta > 0 ? mag : -mag;
    }

    uint32_t base, cand, new_y;
    if (ae->fast_converge == 1) {
        base  = y;
        cand  = (uint32_t)((int32_t)y + step);
        new_y = t_ir;
    } else {
        base  = y < 10 ? 10 : y;
        cand  = (uint32_t)((int32_t)base + step);
        new_y = (uint32_t)((int32_t)y + step);
    }

    uint32_t prod = new_y * ae->rgbir_ratio;
    uint32_t new_r;
    if (prod < t_ir) {
        new_r = 1;
    } else {
        uint32_t q_r = t_ir ? prod / t_ir : 10000;
        new_r = q_r <= 10000 ? (q_r & 0xffffu) : 10000;
    }
    if (new_r < ae->rgbir_min_comp)
        new_r = ae->rgbir_min_comp;
    ae->rgbir_ratio = (uint16_t)new_r;

    uint32_t eff_y = cand < new_y ? new_y : cand;
    ae->expo_ratio = (eff_y << 10) / (ae->fast_converge == 1 ? y_nz : base);
    ae->smooth_y   = new_y;

    double l_eff  = (eff_y > 1) ? log2((double)eff_y) * 16384.0 : 0.0;
    double l_base = (base > 1)  ? log2((double)base)  * 16384.0 : 0.0;
    ae->delta_ev = (int32_t)(int64_t)(l_eff - l_base);
}

static uint32_t calc_new_dgain_with_ir(struct ae_ctx *ae, uint32_t dg)
{
    uint32_t ndg = (dg * 10000u) / ae->rgbir_ratio;
    if (ndg > ae->ch_long.hw_max_dg) {
        ae->rgbir_ratio = (uint16_t)((dg * 10000u) / ae->ch_long.hw_max_dg);
        return ae->ch_long.hw_max_dg;
    }
    if (ndg < ae->ch_long.min_dg) {
        ae->rgbir_ratio = (uint16_t)((dg * 10000u) / ae->ch_long.min_dg);
        return ae->ch_long.min_dg;
    }
    return ndg;
}

static void apex_to_expo_val(const struct apex_rec *ap, struct expo_channel *ch)
{
    uint32_t us = tv_to_us(ap->tv);
    uint32_t fn = av_to_fn(ap->av);
    uint32_t sg = sv_to_gain(ap->ssv);
    uint32_t tg = sv_to_gain(ap->ssv + ap->dsv);
    uint32_t sg_div = sg < 1024 ? 1024 : sg;
    uint32_t dg_raw = (tg * 1024u) / sg_div;
    uint32_t dg = dg_raw <= 1024 ? 1024 : dg_raw;

    ch->prev_sg      = ch->sg;
    ch->prev_dg      = ch->dg;
    ch->prev_shutter = ch->shutter;
    ch->prev_fn_x10  = ch->fn_x10;
    ch->sg           = sg;
    ch->dg           = dg;
    ch->shutter      = us;
    ch->fn_x10       = (uint16_t)fn;
}

static void find_tbl_segment(const struct ae_ctx *ae, int is_short, int32_t bv, uint8_t *out_b, uint8_t *out_d)
{
    uint32_t n = ae_tbl_count(ae, is_short);
    const struct apex_expo_tbl *t = is_short ? &ae->short_apex : &ae->long_apex;
    if (n == 0) {
        *out_b = *out_d = 0;
        return;
    }
    if (bv >= t->row[0].bv) {
        *out_b = *out_d = 0;
    } else if (bv <= t->row[n - 1].bv) {
        *out_b = *out_d = (uint8_t)(n - 1);
    } else {
        for (uint32_t i = 0; i + 1 < n; i++) {
            if (bv < t->row[i].bv && bv >= t->row[i + 1].bv) {
                *out_b = (uint8_t)i;
                *out_d = (uint8_t)(i + 1);
                break;
            }
        }
    }
}

static void interp_apex(struct ae_ctx *ae, int32_t bv)
{
    ae->seg_bv = bv;
    find_tbl_segment(ae, 0, bv, &ae->seg_b, &ae->seg_d);
    const struct apex_rec *rb = &ae->long_apex.row[ae->seg_b];
    const struct apex_rec *rd = &ae->long_apex.row[ae->seg_d];

    ae->next_ap.av  = interp_s32(rd->bv, rb->bv, rd->av,  rb->av,  bv);
    ae->next_ap.tv  = interp_s32(rd->bv, rb->bv, rd->tv,  rb->tv,  bv);
    ae->next_ap.ssv = interp_s32(rd->bv, rb->bv, rd->ssv, rb->ssv, bv);
    ae->next_ap.dsv = interp_s32(rd->bv, rb->bv, rd->dsv, rb->dsv, bv);
    ae->next_ap.bv  = bv;

    if (ae->dbg_level & 0x10) {
        const struct expo_point *pb = &ae->long_plain.pts[ae->seg_b];
        const struct expo_point *pd = &ae->long_plain.pts[ae->seg_d];
        int linear_ok = 0;
        if (pd->fn_x10 == pb->fn_x10) {
            if (pd->shutter == pb->shutter && pd->sgain == pb->sgain)
                linear_ok = 1;
            else if ((pd->shutter == pb->shutter || pd->sgain == pb->sgain) && rd->dsv == rb->dsv)
                linear_ok = 1;
        }
        if (linear_ok) {
            uint64_t ed = ae->long_plain.energy[ae->seg_d];
            uint64_t eb = ae->long_plain.energy[ae->seg_b];
            uint64_t et = ae->ch_long.next_e;
            ae->ch_long.fn_x10  = (uint16_t)interp_u64(ed, eb, pd->fn_x10, pb->fn_x10, et);
            ae->ch_long.shutter = (uint32_t)interp_u64(ed, eb, pd->shutter, pb->shutter, et);
            ae->ch_long.sg      = (uint32_t)interp_u64(ed, eb, pd->sgain, pb->sgain, et);
            uint64_t fn2 = (uint64_t)ae->ch_long.fn_x10 * ae->ch_long.fn_x10;
            uint64_t den = (uint64_t)ae->ch_long.sg * ae->ch_long.shutter;
            uint32_t dg  = den ? (uint32_t)((et * fn2 + (den >> 1)) / den) : 1024;
            uint32_t b_dg = pb->sgain ? (uint32_t)(((uint64_t)pb->tgain << 10) / pb->sgain) : 1024;
            ae->ch_long.dg = dg > b_dg ? dg : b_dg;
            return;
        }
    }
    apex_to_expo_val(&ae->next_ap, &ae->ch_long);
}

static void interp_apex_short(struct ae_ctx *ae, int32_t bv, uint64_t es)
{
    ae->s_seg_bv = bv;
    find_tbl_segment(ae, 1, bv, &ae->s_seg_b, &ae->s_seg_d);
    const struct apex_rec *rb = &ae->short_apex.row[ae->s_seg_b];
    const struct apex_rec *rd = &ae->short_apex.row[ae->s_seg_d];

    ae->s_next_ap.av  = interp_s32(rd->bv, rb->bv, rd->av,  rb->av,  bv);
    ae->s_next_ap.tv  = interp_s32(rd->bv, rb->bv, rd->tv,  rb->tv,  bv);
    ae->s_next_ap.ssv = interp_s32(rd->bv, rb->bv, rd->ssv, rb->ssv, bv);
    ae->s_next_ap.dsv = interp_s32(rd->bv, rb->bv, rd->dsv, rb->dsv, bv);
    ae->s_next_ap.bv  = bv;

    if (ae->dbg_level & 0x10) {
        const struct expo_point *pb = &ae->short_plain.pts[ae->s_seg_b];
        const struct expo_point *pd = &ae->short_plain.pts[ae->s_seg_d];
        int linear_ok = 0;
        if (pd->fn_x10 == pb->fn_x10) {
            if (pd->shutter == pb->shutter && pd->sgain == pb->sgain)
                linear_ok = 1;
            else if ((pd->shutter == pb->shutter || pd->sgain == pb->sgain) && rd->dsv == rb->dsv)
                linear_ok = 1;
        }
        if (linear_ok) {
            uint64_t ed = ae->short_plain.energy[ae->s_seg_d];
            uint64_t eb = ae->short_plain.energy[ae->s_seg_b];
            ae->ch_short.fn_x10  = (uint16_t)interp_u64(ed, eb, pd->fn_x10, pb->fn_x10, es);
            ae->ch_short.shutter = (uint32_t)interp_u64(ed, eb, pd->shutter, pb->shutter, es);
            ae->ch_short.sg      = (uint32_t)interp_u64(ed, eb, pd->sgain, pb->sgain, es);
            uint64_t fn2 = (uint64_t)ae->ch_short.fn_x10 * ae->ch_short.fn_x10;
            uint64_t div = fn2 ? ((uint64_t)ae->ch_short.sg * ae->ch_short.shutter) / fn2 : 1;
            uint32_t dg  = div ? (uint32_t)(es / div) : 1024;
            uint32_t b_dg = pb->sgain ? (uint32_t)(((uint64_t)pb->tgain << 10) / pb->sgain) : 1024;
            ae->ch_short.dg = dg > b_dg ? dg : b_dg;
            return;
        }
    }
    apex_to_expo_val(&ae->s_next_ap, &ae->ch_short);
}

static int further_limit_aperture(const struct ae_ctx *ae)
{
    uint32_t n = ae_tbl_count(ae, 0);
    if (n == 0)
        return 0;
    if (fn_to_av(ae->ch_long.fn_hi) != ae->long_apex.row[0].av)
        return 1;
    if (fn_to_av(ae->ch_long.fn_lo) != ae->long_apex.row[n - 1].av)
        return 1;
    return 0;
}

static int32_t find_closest_av(const struct ae_ctx *ae, int32_t target_av, int dir, uint32_t n_skip)
{
    int32_t cnt = (int32_t)ae_tbl_count(ae, 0);
    const struct apex_rec *rows = ae->long_apex.row;
    int32_t idx = cnt - 1;

    if (dir == 1) {
        uint32_t found = 0;
        idx = cnt - 1;
        for (int32_t i = cnt - 1; i >= 0; i--) {
            if (rows[i].av >= target_av) {
                found = (found + 1) & 0xffu;
                if (found >= n_skip) {
                    idx = i;
                    break;
                }
            }
            idx = i - 1;
        }
        if (idx >= cnt) idx = cnt - 1;
        if (idx < 0)    idx = 0;
    } else if (dir == 2) {
        if (cnt > 0) {
            uint32_t best_diff = (uint32_t)rows[0].av;
            int32_t  best_i = 0;
            for (int32_t i = 0; i < cnt; i++) {
                uint32_t d = iabs32(rows[i].av - target_av);
                if (d < best_diff) {
                    best_diff = d;
                    best_i = i;
                }
            }
            idx = best_i;
            if (idx >= cnt) idx = cnt - 1;
            if (idx < 0)    idx = 0;
        }
    } else if (dir == 0) {
        uint32_t found = 0;
        for (int32_t i = 0; i < cnt; i++) {
            if (rows[i].av <= target_av) {
                found = (found + 1) & 0xffu;
                if (found >= n_skip) {
                    idx = i;
                    break;
                }
            }
        }
        if (idx >= cnt) idx = cnt - 1;
        if (idx < 0)    idx = 0;
    } else {
        idx = cnt > 0 ? 0 : cnt - 1;
    }

    int32_t av = rows[idx].av;
    int32_t hi_av = fn_to_av(ae->ch_long.fn_hi);
    if (hi_av < 0) hi_av = 0;
    if ((uint32_t)av > (uint32_t)hi_av)
        return hi_av;
    if (ae->ch_long.fn_lo >= 2) {
        int32_t lo_av = fn_to_av(ae->ch_long.fn_lo);
        if (lo_av < 0) lo_av = 0;
        if ((uint32_t)av < (uint32_t)lo_av)
            return lo_av;
    }
    return av;
}

static void spill_av_to_tv_sv(const struct ae_ctx *ae, struct apex_rec *ap, int32_t new_av)
{
    uint32_t n = ae_tbl_count(ae, 0);
    const struct apex_rec *t0 = &ae->long_apex.row[0];
    const struct apex_rec *tl = &ae->long_apex.row[n - 1];

    int32_t old_av = ap->av;
    ap->av = new_av;
    int32_t tv = ap->tv + (old_av - new_av);
    int32_t ssv;
    if (tv < tl->tv) {
        ap->tv = tl->tv;
        ssv = ap->ssv - (tv - tl->tv);
    } else if (tv > t0->tv) {
        ap->tv = t0->tv;
        ssv = ap->ssv - (tv - t0->tv);
    } else {
        ap->tv = tv;
        ssv = ap->ssv;
    }

    int32_t dsv;
    if (ssv < t0->ssv) {
        ap->ssv = t0->ssv;
        dsv = ap->dsv + (ssv - t0->ssv);
    } else if (ssv > tl->ssv) {
        ap->ssv = tl->ssv;
        dsv = ap->dsv + (ssv - tl->ssv);
    } else {
        ap->ssv = ssv;
        dsv = ap->dsv;
    }

    if (dsv < t0->dsv)
        ap->dsv = t0->dsv;
    else if (dsv > tl->dsv + APEX_BASE)
        ap->dsv = tl->dsv + APEX_BASE;
    else
        ap->dsv = dsv;

    ap->bv = (ap->av + ap->tv) - (ap->ssv + ap->dsv);
}

static void calc_apex_auto2(struct ae_ctx *ae, uint8_t d_idx, uint8_t b_idx, struct apex_rec *ap)
{
    if (further_limit_aperture(ae)) {
        int32_t av = find_closest_av(ae, ap->av, 2, 0);
        spill_av_to_tv_sv(ae, ap, av);
        return;
    }

    const struct apex_rec *rb = &ae->long_apex.row[b_idx];
    const struct apex_rec *rd = &ae->long_apex.row[d_idx];
    if (rb->av == rd->av) {
        ap->bv = (ap->tv + ap->av) - (ap->dsv + ap->ssv);
        return;
    }

    int32_t d_av_b = rb->av - ap->av;
    int32_t d_av_d = ap->av - rd->av;
    int32_t tv_room_d  = ap->tv - rd->tv;
    int32_t ssv_room_d = rd->ssv - ap->ssv;
    int32_t dsv_room_d = (rd->dsv - ap->dsv) + APEX_BASE;
    int32_t tv_room_b  = rb->tv - ap->tv;
    int32_t ssv_room_b = ap->ssv - rb->ssv;
    int32_t dsv_room_b = ap->dsv - rb->dsv;

    if (d_av_b <= tv_room_d + ssv_room_d + dsv_room_d && ssv_room_d + dsv_room_d >= 8192) {
        int32_t rem = d_av_b;
        int32_t new_tv;
        if (rem < tv_room_d) {
            new_tv = ap->tv - rem;
            rem    = 0;
        } else {
            new_tv = rd->tv;
            rem   -= tv_room_d;
        }
        int32_t new_ssv;
        if (rem < ssv_room_d) {
            new_ssv = ap->ssv + rem;
            rem     = 0;
        } else {
            new_ssv = rd->ssv;
            rem    -= ssv_room_d;
        }
        int32_t new_dsv = (rem < dsv_room_d) ? ap->dsv + rem : ap->dsv + dsv_room_d;
        ap->av  = rb->av;
        ap->tv  = new_tv;
        ap->ssv = new_ssv;
        ap->dsv = new_dsv;
        ap->bv  = (ap->av + ap->tv) - (ap->ssv + ap->dsv);
        return;
    }

    if (d_av_d <= tv_room_b + ssv_room_b + dsv_room_b && ssv_room_b + dsv_room_b >= 16384) {
        int32_t rem = d_av_d;
        int32_t new_tv;
        if (rem < tv_room_b) {
            new_tv = ap->tv + rem;
            rem    = 0;
        } else {
            new_tv = rb->tv;
            rem   -= tv_room_b;
        }
        int32_t new_ssv;
        if (rem < ssv_room_b) {
            new_ssv = ap->ssv - rem;
            rem     = 0;
        } else {
            new_ssv = rb->ssv;
            rem    -= ssv_room_b;
        }
        int32_t new_dsv = (rem < dsv_room_b) ? ap->dsv - rem : rb->dsv;
        ap->av  = rd->av;
        ap->tv  = new_tv;
        ap->ssv = new_ssv;
        ap->dsv = new_dsv;
        ap->bv  = (ap->av + ap->tv) - (ap->ssv + ap->dsv);
        return;
    }

    ap->bv = (ap->tv + ap->av) - (ap->dsv + ap->ssv);
}

static void calc_apex_av2(struct ae_ctx *ae, struct apex_rec *ap)
{
    uint32_t n = ae_tbl_count(ae, 0);
    const struct apex_rec *t0 = &ae->long_apex.row[0];
    const struct apex_rec *tl = &ae->long_apex.row[n - 1];
    int32_t mav = ae->man_ap.av;
    if (mav > t0->av) mav = t0->av;
    if (mav < tl->av) mav = tl->av;
    ae->man_ap.av = mav;
    int32_t av = find_closest_av(ae, mav, 2, 0);
    spill_av_to_tv_sv(ae, ap, av);
}

static void calc_apex_sv2(struct ae_ctx *ae, struct apex_rec *ap)
{
    uint32_t n = ae_tbl_count(ae, 0);
    const struct apex_rec *t0 = &ae->long_apex.row[0];
    const struct apex_rec *tl = &ae->long_apex.row[n - 1];

    int32_t mssv = ae->man_ap.ssv;
    if (mssv > tl->ssv) mssv = tl->ssv;
    if (mssv < t0->ssv) mssv = t0->ssv;
    ae->man_ap.ssv = mssv;

    int32_t mdsv = ae->man_ap.dsv;
    if (mdsv > tl->dsv) mdsv = tl->dsv;
    if (mdsv < t0->dsv) mdsv = t0->dsv;
    ae->man_ap.dsv = mdsv;

    int32_t e = (mssv + mdsv) - (ap->ssv + ap->dsv);
    ap->ssv = mssv;
    ap->dsv = mdsv;

    int32_t hi_avtv = t0->bv + t0->ssv + t0->dsv;
    int32_t lo_avtv = tl->bv + tl->ssv + tl->dsv;
    int32_t cur_avtv = ap->tv + ap->av;
    if (cur_avtv + e > hi_avtv) e = hi_avtv - cur_avtv;
    if (cur_avtv + e < lo_avtv) e = lo_avtv - cur_avtv;

    int32_t cand_tv = ap->tv + e;
    int32_t new_av;
    if (cand_tv < tl->tv || cand_tv > t0->tv)
        new_av = find_closest_av(ae, ap->av + e, e >= 0 ? 1 : 0, 0);
    else
        new_av = find_closest_av(ae, ap->av, 2, 0);

    int32_t old_av = ap->av;
    ap->av = new_av;
    int32_t tv = ap->tv + e + (new_av - old_av);
    if (tv < tl->tv) tv = tl->tv;
    else if (tv > t0->tv) tv = t0->tv;
    ap->tv = tv;
    ap->bv = (ap->av + ap->tv) - (ap->ssv + ap->dsv);
}

static void calc_apex_tv(struct ae_ctx *ae, struct apex_rec *ap)
{
    uint32_t n = ae_tbl_count(ae, 0);
    const struct apex_rec *t0 = &ae->long_apex.row[0];
    const struct apex_rec *tl = &ae->long_apex.row[n - 1];

    int32_t mtv = ae->man_ap.tv;
    if (mtv > t0->tv) mtv = t0->tv;
    if (mtv < tl->tv) mtv = tl->tv;
    ae->man_ap.tv = mtv;

    int32_t min_sv = t0->ssv + t0->dsv;
    int32_t max_sv = tl->ssv + tl->dsv;
    int32_t hi_avtv = min_sv + t0->bv;
    int32_t lo_avtv = max_sv + tl->bv;

    int32_t delta = mtv - ap->tv;
    int32_t new_avtv = mtv + ap->av;
    if (new_avtv > hi_avtv) {
        delta = hi_avtv - (ap->tv + ap->av);
        new_avtv = hi_avtv;
    }
    if (new_avtv < lo_avtv)
        delta = lo_avtv - (ap->tv + ap->av);

    ap->tv += delta;
    int32_t cur_sv = ap->ssv + ap->dsv;
    int32_t new_av;
    if (cur_sv + delta < min_sv || cur_sv + delta > max_sv)
        new_av = find_closest_av(ae, ap->av - delta, delta <= 0 ? 1 : 0, 0);
    else
        new_av = find_closest_av(ae, ap->av, 2, 0);

    int32_t old_av = ap->av;
    ap->av = new_av;
    delta += (new_av - old_av);
    int32_t sv_sum = cur_sv + delta;

    if (sv_sum < min_sv) {
        ap->ssv = t0->ssv;
        ap->dsv = t0->dsv;
    } else if (sv_sum > max_sv) {
        ap->ssv = tl->ssv;
        ap->dsv = tl->dsv;
    } else {
        int32_t ssv = ap->ssv + delta;
        int32_t rem = 0;
        if (ssv < t0->ssv) {
            rem = ssv - t0->ssv;
            ssv = t0->ssv;
        } else if (ssv > tl->ssv) {
            rem = ssv - tl->ssv;
            ssv = tl->ssv;
        }
        ap->ssv = ssv;
        ap->dsv += rem;
    }
    ap->bv = (ap->av + ap->tv) - (ap->ssv + ap->dsv);
}

static void limit_min_max(const struct ae_ctx *ae, struct apex_rec *ap, struct expo_channel *ch)
{
    if (ae->exp_mode == 4)
        return;

    double us_d = pow(2.0, -((double)ap->tv * (1.0 / 16384.0))) * 1e6;
    double tg_d = ((pow(2.0, (double)(ap->ssv + ap->dsv) * (1.0 / 16384.0)) * 3.125) / 100.0) * 1024.0;
    double sg_d = ((pow(2.0, (double)ap->ssv * (1.0 / 16384.0)) * 3.125) / 100.0) * 1024.0;

    float us_f = (float)us_d;
    float tg_f = (float)tg_d;
    float sg_f = (float)sg_d;

    float min_sg_f = (float)ch->min_sg;
    float max_sg_f = (float)ch->max_sg;
    float min_dg_f = (float)ch->min_dg;
    float max_dg_f = (float)ch->max_dg;

    float e_f = us_f * tg_f * 1024.0f;
    float sg_div = sg_f > 1024.0f ? sg_f : 1024.0f;
    float dg_f = (tg_f * 1024.0f) / sg_div;
    if (dg_f <= 1024.0f) dg_f = 1024.0f;

    float c_sg = sg_f > min_sg_f ? sg_f : min_sg_f;
    if (c_sg >= max_sg_f) c_sg = max_sg_f;

    float c_dg = dg_f > min_dg_f ? dg_f : min_dg_f;
    if (c_dg >= max_dg_f) c_dg = max_dg_f;

    float out_us, out_sg, out_dg;
    uint32_t sg_u;

    if (ae->exp_mode == 2) {
        float u = e_f / (sg_f * dg_f);
        float mn = (float)ch->min_us;
        float mx = (float)ch->max_us;
        if (u <= mn) u = mn;
        out_us = u < mx ? u : mx;
        out_sg = sg_f;
        out_dg = dg_f;
        sg_u   = sg_f > 0.0f ? (uint32_t)(int32_t)sg_d : 0;
    } else if (ae->exp_mode < 3) {
        float u = e_f / (c_sg * c_dg);
        float mn = (float)ch->min_us;
        float mx = (float)ch->max_us;
        if (u <= mn) u = mn;
        out_us = u < mx ? u : mx;

        float s = e_f / (c_dg * out_us);
        if (!(s > min_sg_f)) s = min_sg_f;
        out_sg = s < max_sg_f ? s : max_sg_f;

        float d = e_f / (out_us * out_sg);
        sg_u = out_sg > 0.0f ? (uint32_t)(int32_t)out_sg : 0;
        if (!(d > min_dg_f)) d = min_dg_f;
        out_dg = d < max_dg_f ? d : max_dg_f;
    } else if (ae->exp_mode == 3) {
        float s = e_f / (us_f * c_dg);
        if (!(s > min_sg_f)) s = min_sg_f;
        out_sg = s < max_sg_f ? s : max_sg_f;

        float d = e_f / (us_f * out_sg);
        sg_u = out_sg > 0.0f ? (uint32_t)(int32_t)out_sg : 0;
        if (!(d > min_dg_f)) d = min_dg_f;
        out_dg = d < max_dg_f ? d : max_dg_f;
        out_us = us_f;
    } else {
        out_us = out_sg = out_dg = 0.0f;
        sg_u = 0;
    }

    uint32_t dg_u = out_dg > 0.0f ? (uint32_t)(int32_t)out_dg : 0;
    uint32_t us_u = out_us > 0.0f ? (uint32_t)(int32_t)out_us : 0;
    ch->at_limit = (sg_u == ch->min_sg || sg_u == ch->max_sg ||
                    dg_u == ch->min_dg || dg_u == ch->max_dg ||
                    us_u == ch->min_us || us_u == ch->max_us);

    double tv_arg = out_us > 1.0f ? (double)out_us / 1e6 : 1e-6;
    ap->tv = (int32_t)(int64_t)(log2(tv_arg) * -16384.0 + 0.5);

    double sg_arg = out_sg > 1.0f ? ((double)out_sg * 100.0) / 3200.0 : 0.03125;
    ap->ssv = (int32_t)(int64_t)(log2(sg_arg) * 16384.0);

    float tot_f = out_sg * out_dg * (1.0f / 1024.0f);
    double tg_arg = tot_f > 1.0f ? ((double)tot_f * 100.0) / 3200.0 : 0.03125;
    int32_t sv_tot = (int32_t)(int64_t)(log2(tg_arg) * 16384.0);
    ap->dsv = sv_tot - ap->ssv;
    ap->bv  = (ap->tv + ap->av) - sv_tot;
}

static void set_exposure(struct ae_ctx *ae, struct apex_rec *ap, struct expo_channel *ch)
{
    uint32_t step = ch->hw_step ? ch->hw_step : 1u;
    uint32_t us = tv_to_us(ap->tv);
    uint32_t tg = sv_to_gain(ap->ssv + ap->dsv);
    uint32_t sg = sv_to_gain(ap->ssv);

    uint32_t q = (us * 1000u) / step;
    uint32_t q_ns = step * q + 999u;
    uint32_t new_us, quant_ns;
    if (q_ns < 1000u) {
        new_us   = 1;
        quant_ns = 1000u;
    } else {
        new_us   = q_ns / 1000u;
        quant_ns = new_us * 1000u;
    }
    uint32_t eff_ns = (quant_ns >= step) ? step * (quant_ns / step) : step;
    uint32_t ratio  = (uint32_t)(((uint64_t)us * 1024000ULL) / eff_ns);

    ch->prev_tg    = ch->tg;
    ch->step_ratio = ratio;
    uint32_t tg_scaled = tg * ratio + 512u;
    ch->tg = tg_scaled >> 10;

    uint32_t sg_div = sg < 1024 ? 1024 : sg;
    uint32_t dg;
    if (ae->shutter_comp_sg == 1 && ae->in->hdr_mode != 2) {
        uint32_t dg0 = (tg * 1024u) / sg_div;
        if (dg0 <= 1024) dg0 = 1024;
        dg = dg0;
        uint32_t dg_div = dg < 1024 ? 1024 : dg;
        sg = ((tg_scaled & 0xfffffc00u) + (dg >> 1)) / dg_div;
    } else {
        dg = ((tg_scaled & 0xfffffc00u) + (sg >> 1)) / sg_div;
    }

    if (ae->rgbir_en && ae->rgbir_comp_frame && ae->exp_mode != 4)
        dg = calc_new_dgain_with_ir(ae, dg);

    if (ae->flicker_strict != 0 || sg > ch->max_sg || sg < ch->min_sg) {
        if (sg < ch->min_sg) sg = ch->min_sg;
        else if (sg > ch->max_sg) sg = ch->max_sg;
        uint32_t sdiv = sg < 1024 ? 1024 : sg;
        dg = ((tg_scaled & 0xfffffc00u) + (sg >> 1)) / sdiv;
    }

    if (dg < 1024 || dg > ch->hw_max_dg) {
        uint32_t sdiv = sg < 1024 ? 1024 : sg;
        dg = ((sg >> 1) + tg * 1024u) / sdiv;
        if (dg < 1024) dg = 1024;
        if (dg > ch->hw_max_dg) dg = ch->hw_max_dg;
        new_us = us;
        if (ae->rgbir_en && ae->rgbir_comp_frame && ae->exp_mode != 4)
            dg = calc_new_dgain_with_ir(ae, dg);
    }

    ch->sg      = sg;
    ch->dg      = dg;
    ch->shutter = new_us;
    ch->tg      = (dg * sg) >> 10;

    if (new_us != us)
        ap->tv = us_to_tv(new_us);
    ap->ssv = gain_to_sv(ch->sg);
    int32_t sv_tot = gain_to_sv(ch->tg);
    ap->dsv = sv_tot - ap->ssv;
    ap->bv  = (ap->tv + ap->av) - sv_tot;

    if (ae->rgbir_en) {
        if (!ae->rgbir_comp_frame) {
            if (ae->rgbir_phase == 0 || (ae->rgbir_phase & 1) == 0)
                ae->rgbir_phase++;
            else
                ae->rgbir_comp_frame = 1;
        } else {
            ae->rgbir_phase      = 0;
            ae->rgbir_comp_frame = 0;
            ae->rgbir_latched    = ae->rgbir_ratio;
            uint32_t tg_now = (dg * sg) >> 10;
            ae->next_ap.dsv = gain_to_sv(tg_now) - ae->next_ap.ssv;
        }
    }
}

static void calc_pv_expo(struct ae_ctx *ae)
{
    if (ae->rgbir_en) {
        if (ae->rgbir_comp_frame) {
            calc_rgbir_smooth_expo(ae);
        } else {
            ae->delta_ev = 0;
            if (!ae->force_upd) {
                ae->next_ap = ae->cur_ap;
                return;
            }
        }
    } else {
        calc_smooth_expo(ae);
    }

    if (ae->delta_ev == 0 || ae->expo_ratio == 1024) {
        if (!ae->force_upd) {
            ae->next_ap = ae->cur_ap;
            return;
        }
    }

    int32_t d_ev = ae->delta_ev;
    if (ae->flicker_strict == 1) {
        d_ev = 0;
        ae->delta_ev   = 0;
        ae->expo_ratio = 1024;
    }

    ae->prev_ap = ae->cur_ap;
    uint32_t n = ae_tbl_count(ae, 0);
    int32_t bv_t = ae->cur_ap.bv - d_ev;
    if (n > 0) {
        if (bv_t > ae->long_apex.row[0].bv)
            bv_t = ae->long_apex.row[0].bv;
        if (bv_t < ae->long_apex.row[n - 1].bv)
            bv_t = ae->long_apex.row[n - 1].bv;
    }

    if (ae->dbg_level & 0x10) {
        uint64_t ne = (ae->ch_long.cur_e * ae->expo_ratio) / 1024ULL;
        if (n > 0) {
            if (ne < ae->long_plain.energy[0]) ne = ae->long_plain.energy[0];
            if (ne > ae->long_plain.energy[n - 1]) ne = ae->long_plain.energy[n - 1];
        }
        ae->ch_long.next_e = ne;
    }

    interp_apex(ae, bv_t);

    switch (ae->exp_mode) {
    case 0:
        calc_apex_auto2(ae, ae->seg_d, ae->seg_b, &ae->next_ap);
        if (further_limit_aperture(ae))
            apex_to_expo_val(&ae->next_ap, &ae->ch_long);
        limit_min_max(ae, &ae->next_ap, &ae->ch_long);
        ae_do_debanding(ae, &ae->next_ap, &ae->ch_long);
        break;
    case 1:
        calc_apex_av2(ae, &ae->next_ap);
        apex_to_expo_val(&ae->next_ap, &ae->ch_long);
        limit_min_max(ae, &ae->next_ap, &ae->ch_long);
        ae_do_debanding(ae, &ae->next_ap, &ae->ch_long);
        break;
    case 2:
        calc_apex_sv2(ae, &ae->next_ap);
        apex_to_expo_val(&ae->next_ap, &ae->ch_long);
        limit_min_max(ae, &ae->next_ap, &ae->ch_long);
        ae_do_debanding(ae, &ae->next_ap, &ae->ch_long);
        break;
    case 3:
        calc_apex_tv(ae, &ae->next_ap);
        apex_to_expo_val(&ae->next_ap, &ae->ch_long);
        limit_min_max(ae, &ae->next_ap, &ae->ch_long);
        break;
    case 4:
        ae->next_ap = ae->man_ap;
        ae->next_ap.bv = (ae->next_ap.av + ae->next_ap.tv) - (ae->next_ap.ssv + ae->next_ap.dsv);
        apex_to_expo_val(&ae->next_ap, &ae->ch_long);
        limit_min_max(ae, &ae->next_ap, &ae->ch_long);
        break;
    default:
        break;
    }
}

static void calc_hdr_short_sv(struct ae_ctx *ae, struct apex_rec *ap, struct expo_channel *ch)
{
    uint32_t n = ae_tbl_count(ae, 1);
    const struct apex_rec *t0 = &ae->short_apex.row[0];
    const struct apex_rec *tl = &ae->short_apex.row[n - 1];
    uint32_t old_sg = ch->sg, old_dg = ch->dg;
    int32_t e;

    if (ae->in->hdr_mode == 2) {
        e = (ae->next_ap.ssv + ae->next_ap.dsv) - (ap->ssv + ap->dsv);
        ap->ssv = ae->next_ap.ssv;
        ap->dsv = ae->next_ap.dsv;
        ch->sg  = ae->ch_long.sg;
        ch->dg  = ae->ch_long.dg;
    } else {
        int32_t mssv = ae->s_man_ap.ssv;
        if (mssv > tl->ssv) mssv = tl->ssv;
        if (mssv < t0->ssv) mssv = t0->ssv;
        ae->s_man_ap.ssv = mssv;

        e = (ae->s_man_ap.dsv + mssv) - (ap->ssv + ap->dsv);
        int32_t dsv = ae->next_ap.dsv;
        if (dsv > tl->dsv) dsv = tl->dsv;
        if (dsv < t0->dsv) dsv = t0->dsv;
        ap->ssv = mssv;
        ap->dsv = dsv;
        ch->sg  = ae->pend.man_short_plain.sg;
        ch->dg  = ae->ch_long.dg;
    }

    int32_t tv = ap->tv + e;
    if (tv < tl->tv) {
        ap->tv      = tl->tv;
        ch->shutter = ae->short_plain.pts[n - 1].shutter;
    } else if (tv > t0->tv) {
        ap->tv      = t0->tv;
        ch->shutter = ae->short_plain.pts[0].shutter;
    } else {
        ap->tv = tv;
        uint64_t denom = (uint64_t)ch->sg * ch->dg;
        if (denom < 1024) denom = 1024;
        uint64_t num = (uint64_t)old_sg * ch->shutter * old_dg;
        uint64_t q   = num / denom;
        ch->shutter  = (q <= ae->short_plain.pts[0].shutter) ? ae->short_plain.pts[0].shutter : (uint32_t)q;
    }
    ap->bv = (ap->tv + ap->av) - (ap->ssv + ap->dsv);
}

static void calc_hdr_short_tv(struct ae_ctx *ae, struct apex_rec *ap)
{
    uint32_t n = ae_tbl_count(ae, 1);
    if (n == 0)
        return;
    const struct apex_rec *t0 = &ae->short_apex.row[0];
    const struct apex_rec *tl = &ae->short_apex.row[n - 1];

    int32_t mtv = ae->s_man_ap.tv;
    if (mtv > t0->tv) mtv = t0->tv;
    if (mtv < tl->tv) mtv = tl->tv;
    ae->s_man_ap.tv = mtv;

    int32_t min_sv = t0->ssv + t0->dsv;
    int32_t max_sv = tl->ssv + tl->dsv;
    int32_t hi_avtv = t0->bv + min_sv;
    int32_t lo_avtv = tl->bv + max_sv;

    int32_t delta = mtv - ap->tv;
    int32_t new_avtv = mtv + ap->av;
    if (new_avtv > hi_avtv) {
        delta = hi_avtv - (ap->tv + ap->av);
        new_avtv = hi_avtv;
    }
    if (new_avtv < lo_avtv)
        delta = lo_avtv - (ap->tv + ap->av);

    ap->tv += delta;
    int32_t sv_sum = (ap->ssv + ap->dsv) + delta;
    if (sv_sum < min_sv) {
        ap->ssv = t0->ssv;
    } else if (sv_sum > max_sv) {
        ap->ssv = tl->ssv;
    } else {
        int32_t ssv = ap->ssv + delta;
        if (ssv < t0->ssv) ssv = t0->ssv;
        if (ssv > tl->ssv) ssv = tl->ssv;
        ap->ssv = ssv;
    }
    if (ae->in->hdr_mode == 2) {
        int32_t ssv = ae->next_ap.ssv;
        if (ssv > tl->ssv) ssv = tl->ssv;
        if (ssv < t0->ssv) ssv = t0->ssv;
        int32_t dsv = ae->next_ap.dsv;
        if (dsv > tl->dsv) dsv = tl->dsv;
        if (dsv < t0->dsv) dsv = t0->dsv;
        ap->ssv = ssv;
        ap->dsv = dsv;
    }
    ap->bv = (ap->tv + ap->av) - (ap->ssv + ap->dsv);
}

static void calc_pv_expo_short(struct ae_ctx *ae)
{
    int32_t r = interp_lut(&ae->hdr_ratio_lut, (int32_t)ae->ch_long.tg);
    double r_log = (r < 2048) ? 0.0 : log2((double)(r / 1024)) * 16384.0;
    int32_t bv_s = ae->next_ap.bv + (int32_t)(int64_t)r_log;
    uint64_t es  = r ? (ae->ch_long.next_e << 10) / (uint64_t)(int64_t)r : 0;

    interp_apex_short(ae, bv_s, es);

    switch (ae->exp_mode) {
    case 0:
    case 1:
        ae->s_next_ap.bv = (ae->s_next_ap.av + ae->s_next_ap.tv) - (ae->s_next_ap.ssv + ae->s_next_ap.dsv);
        if (ae->in->hdr_mode == 2)
            calc_hdr_short_sv(ae, &ae->s_next_ap, &ae->ch_short);
        limit_min_max(ae, &ae->s_next_ap, &ae->ch_short);
        if (ae->flicker_strict == 0)
            ae_do_debanding(ae, &ae->s_next_ap, &ae->ch_short);
        break;
    case 2:
        calc_hdr_short_sv(ae, &ae->s_next_ap, &ae->ch_short);
        apex_to_expo_val(&ae->s_next_ap, &ae->ch_short);
        limit_min_max(ae, &ae->s_next_ap, &ae->ch_short);
        if (ae->flicker_strict == 0)
            ae_do_debanding(ae, &ae->s_next_ap, &ae->ch_short);
        break;
    case 3:
        calc_hdr_short_tv(ae, &ae->s_next_ap);
        apex_to_expo_val(&ae->s_next_ap, &ae->ch_short);
        limit_min_max(ae, &ae->s_next_ap, &ae->ch_short);
        break;
    case 4:
        ae->s_next_ap = ae->s_man_ap;
        if (ae->in->hdr_mode == 2) {
            ae->s_next_ap.ssv = ae->next_ap.ssv;
            ae->s_next_ap.dsv = ae->next_ap.dsv;
        }
        ae->s_next_ap.bv = (ae->s_next_ap.av + ae->s_next_ap.tv) - (ae->s_next_ap.ssv + ae->s_next_ap.dsv);
        apex_to_expo_val(&ae->s_next_ap, &ae->ch_short);
        limit_min_max(ae, &ae->s_next_ap, &ae->ch_short);
        break;
    default:
        break;
    }
}

static void process_ae_frame(struct ae_ctx *ae)
{
    uint32_t cy = ae->cur_y[ae->active_set];
    ae->linearity_err = check_linearity(&ae->prev_ap, &ae->cur_ap, ae->in->prev_cur_y, cy);

    if (ae->stgy_ex.enable == 1) {
        calc_strategy_ex_target(ae);
    } else {
        int32_t w = interp_lut(&ae->tgt_smooth_lut, (int32_t)ae->linearity_err);
        uint32_t t = calc_scene_target(ae);
        if (ae->fast_converge == 0)
            ae->smooth_target = (uint32_t)(w * (int32_t)t + (int32_t)ae->smooth_target * (1024 - w) + 512) >> 10;
        else
            ae->smooth_target = t;
    }

    update_gm_blend_ratio(ae);

    ae->final_target = ae->smooth_target;
    if (ae->ev_comp != 0) {
        int32_t x = (ae->ev_comp << 14) / (int32_t)ae->ev_grad;
        int32_t ratio = interp_lut(&ae->ev_ratio_lut, x);
        ae->ev_ratio = (uint32_t)ratio;
        ae->final_target = (ae->smooth_target * (uint32_t)ratio + 50u) / 100u;
    }

    if (!check_time_buffer(ae)) {
        ae->tb_frames++;
        return;
    }

    if (!ae_is_converged(ae) || ae->force_upd != 0) {
        calc_pv_expo(ae);
        set_exposure(ae, &ae->next_ap, &ae->ch_long);
        if (ae->in->hdr_mode != 0) {
            calc_pv_expo_short(ae);
            if (ae->exp_mode != 4 && ae->in->hdr_mode == 2) {
                ae->ch_short.sg = ae->ch_long.sg;
                ae->ch_short.dg = ae->ch_long.dg;
                uint32_t r = (uint32_t)interp_lut(&ae->hdr_ratio_lut, (int32_t)ae->ch_long.tg);
                ae->ch_short.shutter = r ? (ae->ch_long.shutter << 10) / r : 0;
            }
            set_exposure(ae, &ae->s_next_ap, &ae->ch_short);
        }
        ae->cur_ap = ae->next_ap;
        ae->was_converged = 0;
    } else {
        ae->prev_ap   = ae->cur_ap;
        ae->tb_frames = 0;
        ae->tb_conv_y = cy;
        if (!ae->was_converged) {
            ae->was_converged = 1;
            ae->conv_frames   = 0;
        } else {
            if (ae->motion_period && (ae->conv_frames % ae->motion_period) == 2) {
                size_t bytes = (size_t)ae->in->blk_x * ae->in->blk_y * 4;
                if (bytes > sizeof ae->prev_blocks)
                    bytes = sizeof ae->prev_blocks;
                memcpy(ae->prev_blocks, ae->in->avgs, bytes);
            }
            ae->conv_frames++;
        }
    }
}

/* ---- IQ File & Defaults ---- */

static void load_lut_iq(const struct iq_cfg *cfg, unsigned e_num, unsigned e_y, unsigned e_x, struct algo_lut *lut)
{
    iq_get(cfg, e_num, &lut->n);
    iq_get(cfg, e_y, lut->y);
    iq_get(cfg, e_x, lut->x);
}

static void load_ae_from_iq(struct ae_ctx *ae)
{
    const struct iq_cfg *c = ae->cfg;
    if (!c)
        return;

    iq_get(c, 0x06, &ae->hist_type);
    iq_get(c, 0x07, &ae->cali_av_off);
    iq_get(c, 0x08, &ae->cali_bv_off);
    iq_get(c, 0x09, &ae->cali_iso100);
    iq_get(c, 0x0a, &ae->cali_min_iso);
    iq_get(c, 0x15, &ae->bv_target);
    load_lut_iq(c, 0x16, 0x17, 0x18, &ae->target_lut);
    iq_get(c, 0x19, &ae->init_shutter);
    iq_get(c, 0x1a, &ae->init_gain);
    iq_get(c, 0x1b, &ae->init_fn);
    iq_get(c, 0x1c, &ae->min_fps_x1000);
    iq_get(c, 0x1e, &ae->shutter_comp_sg);
    iq_get(c, 0x21, &ae->wgt_type);
    iq_get(c, 0x22, &ae->flicker_mode);
    ae->flicker_mode = 1; /* flicker disabled after IQ load */
    iq_get(c, 0x23, &ae->flicker_freq);
    iq_get(c, 0x24, &ae->ev_grad);
    iq_get(c, 0x25, &ae->ev_comp);
    load_lut_iq(c, 0x26, 0x27, 0x28, &ae->conv_speed_lut);
    iq_get(c, 0x29, &ae->thd_in);
    iq_get(c, 0x2a, &ae->thd_out);
    iq_get(c, 0x2b, &ae->grid[0].nx);
    iq_get(c, 0x2c, &ae->grid[0].ny);

    struct plain_expo_tbl tmp;
    memset(&tmp, 0, sizeof tmp);
    uint32_t n_tmp = 0;
    iq_get(c, 0x2d, &n_tmp);
    tmp.n = (uint16_t)n_tmp;
    iq_get(c, 0x2e, tmp.pts);
    ae_set_plain_table(ae, &tmp, 0);

    n_tmp = 0;
    iq_get(c, 0x2f, &n_tmp);
    tmp.n = (uint16_t)n_tmp;
    iq_get(c, 0x30, tmp.pts);
    ae_set_plain_table(ae, &tmp, 1);

    iq_get(c, 0x31, ae->wgt_tbl);
    load_lut_iq(c, 0x34, 0x35, 0x36, &ae->dr_bt_pct);
    load_lut_iq(c, 0x37, 0x38, 0x39, &ae->dr_dt_pct);
    iq_get(c, 0x3a, &ae->dr_bt_sort_wt);
    iq_get(c, 0x3b, &ae->dr_dt_sort_wt);

    iq_get(c, 0x43, &ae->stgy.mode);
    iq_get(c, 0x44, &ae->stgy.weight);
    load_lut_iq(c, 0x45, 0x46, 0x47, &ae->stgy.upper);
    load_lut_iq(c, 0x48, 0x49, 0x4a, &ae->stgy.lower);
    iq_get(c, 0x4b, &ae->enable_stretch);

    load_lut_iq(c, 0x4c, 0x4d, 0x4e, &ae->stgy_bt_pct);
    load_lut_iq(c, 0x4f, 0x50, 0x51, &ae->stgy_bt_tgt);
    load_lut_iq(c, 0x55, 0x56, 0x57, &ae->tb_bt_pct);
    load_lut_iq(c, 0x58, 0x59, 0x5a, &ae->tb_bt_tgt);
    load_lut_iq(c, 0x5b, 0x5c, 0x5d, &ae->tb_bt_by_bv);
    load_lut_iq(c, 0x5e, 0x5f, 0x60, &ae->tb_bt_blk_wt);
    load_lut_iq(c, 0x67, 0x68, 0x69, &ae->tb_mt_pct);
    load_lut_iq(c, 0x6a, 0x6b, 0x6c, &ae->tb_mt_tgt);
    load_lut_iq(c, 0x71, 0x72, 0x73, &ae->stgy_dt_pct);
    load_lut_iq(c, 0x74, 0x75, 0x76, &ae->stgy_dt_tgt);
    load_lut_iq(c, 0x7a, 0x7b, 0x7c, &ae->tb_dt_pct);
    load_lut_iq(c, 0x7d, 0x7e, 0x7f, &ae->tb_dt_tgt);
    iq_get(c, 0x80, &ae->tb_dt_sort_wt);

    ae->force_upd = 1;
}

static void init_channel_defaults(struct expo_channel *ch)
{
    ch->sg = ch->prev_sg = 1024;
    ch->dg = 1024;
    ch->shutter = ch->prev_shutter = 33333;
    ch->fn_x10 = 16;
    ch->step_ratio = 1024;
    ch->fn_hi = 16;
    ch->fn_lo = 16;
    ch->min_dg = 1024;
    ch->min_sg = 1024;
    ch->min_us = 1;
    ch->max_dg = 0x3fff;
    ch->max_sg = 0x100000;
    ch->max_us = 250000;
    ch->hw_min_us = 1;
    ch->hw_min_sg = 1024;
    ch->hw_max_us = 1000000000u;
    ch->hw_max_sg = 0x4e2000;
    ch->hw_step   = 0;
    ch->hw_max_dg = 0x3ffff;
}

static void init_ae_defaults(struct ae_ctx *ae)
{
    static const int32_t def_tgt_y[5] = { 400, 400, 400, 400, 400 };
    static const int32_t def_tgt_x[5] = { -98702, -85810, -58278, -20248, 8333 };
    init_lut(&ae->target_lut, 5, def_tgt_y, def_tgt_x);
    ae->bv_target = ae->smooth_target = ae->upper_bound = ae->lower_bound = 470;
    ae->final_target = 470;

    static const int32_t def_ev_y[13] = { 1, 3, 6, 12, 25, 50, 100, 135, 160, 200, 232, 265, 300 };
    static const int32_t def_ev_x[13] = { -98304, -81920, -65536, -49152, -32768, -16384, 0,
                                           16384, 32768, 49152, 65536, 81920, 98304 };
    init_lut(&ae->ev_ratio_lut, 13, def_ev_y, def_ev_x);
    ae->ev_grad  = 3;
    ae->ev_comp  = 0;
    ae->ev_ratio = 100;

    ae->thd_in         = 10;
    ae->thd_out        = 20;
    ae->conv_speed_cur = 80;
    static const int32_t def_cs_y[4] = { 200, 120, 120, 200 };
    static const int32_t def_cs_x[4] = { 100, 470, 470, 2000 };
    init_lut(&ae->conv_speed_lut, 4, def_cs_y, def_cs_x);

    ae->flicker_freq = 1;
    ae->flicker_mode = 2;
    ae->flicker_ex.enable         = 0;
    ae->flicker_ex.op_type        = 1;
    ae->flicker_ex.amp_sens       = 30; /* 100 - 70 */
    ae->flicker_ex.score_thd      = 50;
    ae->flicker_ex.refresh_cycles = 3;
    ae->flicker_ex.valid_times    = 2;
    ae->flicker_ex.flicker_type   = 0;
    ae->flk_score         = 50;
    ae->flk_k             = 5;
    ae->flk_start_delay   = 0;
    ae->flk_start_step    = 1;
    ae->flk_start_score60 = 99999;
    ae->flk_start_score50 = 99999;

    struct apex_rec man_l = plain_to_apex(16, 8333, 100, 100);
    struct apex_rec man_s = plain_to_apex(16, 833, 100, 100);
    ae->cur_ap  = man_l;
    ae->prev_ap = man_l;

    init_channel_defaults(&ae->ch_long);
    init_channel_defaults(&ae->ch_short);

    ae->bv       = 81920;
    ae->lv_x10   = 100;
    ae->smooth_y = ae->bv_target;

    static const int32_t def_hdr_y[5] = { 10240, 10240, 10240, 10240, 10240 };
    static const int32_t def_hdr_x[5] = { 1024, 2048, 4096, 8192, 16384 };
    init_lut(&ae->hdr_ratio_lut, 5, def_hdr_y, def_hdr_x);

    ae->expo_ratio   = 1024;
    ae->init_shutter = 25000;
    ae->init_gain    = 1024;
    ae->init_fn      = 16;

    static const int32_t def_ts_y[4] = { 1024, 1024, 1024, 1024 };
    static const int32_t def_ts_x[4] = { 0, 1024, 2048, 4096 };
    init_lut(&ae->tgt_smooth_lut, 4, def_ts_y, def_ts_x);

    ae->tb_enable = 0; ae->tb_conv_y = 470; ae->tb_frames = 9;
    ae->tb_hi_thd = 470; ae->tb_hi_cnt = 6; ae->tb_lo_thd = 470; ae->tb_lo_cnt = 8;

    ae->stgy_ex.enable   = 0;
    ae->stgy_ex.mode     = 1;
    ae->stgy_ex.priority = 0;
    int32_t z = 0, v;
    v = 140;  init_lut(&ae->stgy_ex.bt_thd,  1, &v, &z);
    v = 70;   init_lut(&ae->stgy_ex.bt_pct,  1, &v, &z);
    v = 1600; init_lut(&ae->stgy_ex.bt_tgt,  1, &v, &z);
    v = 0;    init_lut(&ae->stgy_ex.bt_down, 1, &v, &z);
    v = 5;    init_lut(&ae->stgy_ex.dt_thd,  1, &v, &z);
    v = 50;   init_lut(&ae->stgy_ex.dt_pct,  1, &v, &z);
    v = 10;   init_lut(&ae->stgy_ex.dt_tgt,  1, &v, &z);
    v = 0;    init_lut(&ae->stgy_ex.dt_up,   1, &v, &z);

    ae->ex_gm_ratio = 512;
    for (int i = 0; i < 4; i++)
        ae->ex_gm_hist[i] = 512;

    static const int32_t def_drb_y[2] = { 100, 120 }, def_drb_x[2] = { 0, 65536 };
    static const int32_t def_drd_y[3] = { 250, 200, 150 }, def_drd_x[3] = { -81920, -16384, 65536 };
    init_lut(&ae->dr_bt_pct, 2, def_drb_y, def_drb_x);
    init_lut(&ae->dr_dt_pct, 3, def_drd_y, def_drd_x);
    ae->dr_bt_sort_wt = 384;
    ae->dr_dt_sort_wt = 512;

    static const int32_t def_hlp_y[3] = { 500, 500, 500 }, def_hlp_x[3] = { -32768, 65536, 114688 };
    static const int32_t def_hlt_y[3] = { 1440, 1500, 1550 }, def_hlt_x[3] = { -32768, 65536, 131072 };
    init_lut(&ae->tb_hl_pct, 3, def_hlp_y, def_hlp_x);
    init_lut(&ae->tb_hl_tgt, 3, def_hlt_y, def_hlt_x);

    ae->grid[0].nx = 16; ae->grid[0].ny = 16;
    ae->grid[1].nx = 1;  ae->grid[1].ny = 1;

    ae->min_fps_x1000     = 30000;
    ae->deband_fps_x1000  = 30000;
    ae->deband_gain_ratio = 1024;
    ae->cali_iso100       = 1782;
    ae->cali_min_iso      = 57;
    ae->cali_bv_off       = 13102;
    ae->cali_av_off       = 0;

    ae->rgbir_ratio    = 10000;
    ae->rgbir_latched  = 10000;
    ae->rgbir_min_comp = 2500;
    ae->rgbir_ir_tgt   = 1800;
    ae->rgbir_max_y    = 2400;
    ae->rgbir_ir_avg   = 2550;
    ae->rgbir_ir_top   = 2550;
    ae->rgbir_vis_top  = 2550;
    ae->rgbir_offset   = -208930;

    ae->stab_diff_thd = 2;
    ae->stab_percent  = 25;
    ae->motion_state  = 2;
    ae->motion_cnt    = 1024;
    ae->motion_period = 300;

    ae->dn_en      = 0;
    ae->dn_bv_thd  = -30000;
    ae->dn_vsb_thd = 600;

    /* Load IQ items before seeding the pending shadow. */
    load_ae_from_iq(ae);

    ae->ch_long.sg       = ae->ch_long.min_sg;
    ae->ch_long.dg       = ae->ch_long.min_dg;
    ae->ch_long.shutter  = ae->ch_long.max_us;
    ae->ch_short.sg      = ae->ch_short.min_sg;
    ae->ch_short.dg      = ae->ch_short.min_dg;
    ae->ch_short.shutter = ae->ch_short.max_us;

    /* Seed pending API shadow from live state. */
    struct ae_pending *p = &ae->pend;
    p->dirty    = 0;
    p->ev_grad  = ae->ev_grad;
    p->ev_comp  = ae->ev_comp;
    p->thd_out  = ae->thd_out;
    p->thd_in   = ae->thd_in;
    p->conv_speed   = ae->conv_speed_lut;
    p->stgy         = ae->stgy;
    p->flicker_freq = ae->flicker_freq;
    p->flicker_mode = ae->flicker_mode;
    p->flicker_ex.enable         = 0;
    p->flicker_ex.op_type        = 1;
    p->flicker_ex.amp_sens       = (uint8_t)(100 - ae->flicker_ex.amp_sens);
    p->flicker_ex.score_thd      = ae->flicker_ex.score_thd;
    p->flicker_ex.refresh_cycles = ae->flicker_ex.refresh_cycles;
    p->flicker_ex.valid_times    = ae->flicker_ex.valid_times;
    p->flicker_ex.flicker_type   = 0;

    p->man_long_plain.fn_x10  = ae->ch_long.fn_x10;
    p->man_long_plain.sg      = ae->ch_long.sg;
    p->man_long_plain.dg      = ae->ch_long.dg;
    p->man_long_plain.shutter = ae->ch_long.shutter;
    p->man_short_plain.fn_x10  = ae->ch_short.fn_x10;
    p->man_short_plain.sg      = ae->ch_short.sg;
    p->man_short_plain.dg      = ae->ch_short.dg;
    p->man_short_plain.shutter = ae->ch_short.shutter;

    p->man_long_apex  = man_l;
    p->man_short_apex = man_s;
    init_bv_from_channel(ae);
    ae->man_ap   = man_l;
    ae->s_man_ap = man_s;

    p->wgt_type = ae->wgt_type;
    memcpy(p->wgt_tbl, ae->wgt_tbl, sizeof p->wgt_tbl);
    p->exp_mode       = ae->exp_mode;
    p->rgbir_enable   = 0;
    p->rgbir_max_y    = ae->rgbir_max_y;
    p->rgbir_min_comp = ae->rgbir_min_comp;
    p->dn_enable      = ae->dn_en;
    p->dn_bv_thd      = ae->dn_bv_thd;
    p->dn_vsb_thd     = ae->dn_vsb_thd;
    p->stab_enable    = ae->stab_en;
    p->stab_diff_thd  = ae->stab_diff_thd;
    p->stab_percent   = ae->stab_percent;
    p->stgy_ex        = ae->stgy_ex;
}

/* ---- Entry Points ---- */

void *AeInit(void *cfg, const ae_init_param *p, const ae_input *in, ae_output *out)
{
    struct ae_ctx *ae = calloc(1, sizeof *ae);
    if (!ae)
        return NULL;

    ae->cfg    = cfg;
    ae->init_p = p;
    ae->in     = in;
    ae->out    = out;

    init_ae_defaults(ae);

    /* Sensor limits from ae_init_param. */
    ae->ch_long.hw_min_us  = p->shutter_min;
    ae->ch_long.hw_max_us  = p->shutter_max;
    ae->ch_long.hw_min_sg  = p->sgain_min;
    ae->ch_long.hw_max_sg  = p->sgain_max;
    ae->ch_long.hw_step    = p->shutter_step;
    ae->ch_long.hw_max_dg  = p->igain_max;

    ae->ch_short.hw_min_us = p->s_shutter_min;
    ae->ch_short.hw_max_us = p->s_shutter_max;
    ae->ch_short.hw_min_sg = p->s_sgain_min;
    ae->ch_short.hw_max_sg = p->s_sgain_max;
    ae->ch_short.hw_step   = p->s_shutter_step;
    ae->ch_short.hw_max_dg = p->igain_max;

    for (int s = 0; s < 2; s++) {
        size_t n = (size_t)ae->grid[s].nx * (size_t)ae->grid[s].ny;
        ae->grid[s].cnt    = calloc(n, sizeof(uint32_t));
        ae->grid[s].sum    = calloc(n, sizeof(uint32_t));
        ae->grid[s].avg    = calloc(n, sizeof(uint32_t));
        ae->grid[s].sorted = calloc(n, sizeof(uint32_t));
    }
    setup_win_grid(ae, 0, 1024, 1024, 0, 0, ae->grid[0].nx, ae->grid[0].ny);
    setup_win_grid(ae, 1, 409,  409,  0, 0, ae->grid[1].nx, ae->grid[1].ny);

    uint32_t dg = ae->ch_long.min_dg > 1024 ? ae->ch_long.min_dg : 1024;
    if (dg > ae->ch_long.hw_max_dg) dg = ae->ch_long.hw_max_dg;
    uint32_t sg = ae->ch_long.hw_min_sg > 1024 ? ae->ch_long.hw_min_sg : 1024;
    if (sg > ae->ch_long.hw_max_sg) sg = ae->ch_long.hw_max_sg;
    uint32_t us = ae->ch_long.hw_min_us > 300 ? ae->ch_long.hw_min_us : 300;
    if (us > ae->ch_long.hw_max_us) us = ae->ch_long.hw_max_us;
    ae->ch_long.dg = dg; ae->ch_long.sg = sg; ae->ch_long.shutter = us;

    uint32_t sdg = ae->ch_short.min_dg > 1024 ? ae->ch_short.min_dg : 1024;
    if (sdg > ae->ch_short.hw_max_dg) sdg = ae->ch_short.hw_max_dg;
    uint32_t ssg = ae->ch_short.hw_min_sg > 1024 ? ae->ch_short.hw_min_sg : 1024;
    if (ssg > ae->ch_short.hw_max_sg) ssg = ae->ch_short.hw_max_sg;
    uint32_t sus = ae->ch_short.hw_min_us > 30 ? ae->ch_short.hw_min_us : 30;
    if (sus > ae->ch_short.hw_max_us) sus = ae->ch_short.hw_max_us;
    ae->ch_short.dg = sdg; ae->ch_short.sg = ssg; ae->ch_short.shutter = sus;

    out->change    = 1;
    out->shutter   = us;
    out->sgain     = sg;
    out->igain     = dg;
    out->s_shutter = sus;
    out->s_sgain   = ssg;
    out->s_igain   = sdg;
    out->bv        = ae->bv;
    out->cur_y     = ae->cur_y[ae->active_set];
    out->avg_y     = ae->avg_y[0];
    out->target    = ae->smooth_target;
    out->stable    = ae->is_stable;
    out->hist_top  = ae->hist_max_y;
    out->hdr_lut_n = ae->hdr_ratio_lut.n;
    out->pad42     = 0;
    memcpy(out->bv_hist, ae->hdr_ratio_lut.x, sizeof out->bv_hist);
    return ae;
}

int DoAe(void *h, const ae_input *in, ae_output *out)
{
    struct ae_ctx *ae = h;
    ae->in  = in;
    ae->out = out;

    if (in->blk_x != 32 || in->blk_y != 32) {
        setup_win_grid(ae, 0, 1024, 1024, 0, 0, ae->grid[0].nx, ae->grid[0].ny);
        if (ae->rgbir_en)
            setup_win_grid(ae, 1, 1024, 1024, 0, 0, ae->grid[0].nx, ae->grid[0].ny);
        else
            setup_win_grid(ae, 1, 409, 409, 0, 0, ae->grid[1].nx, ae->grid[1].ny);
    }

    uint16_t fn = in->fn_x10;
    uint16_t fn_min = fn < 10 ? 10 : fn;
    uint32_t fn2 = (uint32_t)fn * (uint32_t)fn;

    ae->ch_long.sg = ae->ch_long.prev_sg = in->sgain;
    ae->ch_long.dg = ae->ch_long.prev_dg = in->igain;
    ae->ch_long.shutter = ae->ch_long.prev_shutter = in->shutter;
    ae->ch_long.fn_x10 = fn;
    ae->ch_long.prev_fn_x10 = fn_min;
    ae->ch_long.cur_e = fn2 ? ((uint64_t)in->sgain * in->igain * in->shutter) / fn2 : 0;

    ae->ch_short.sg = ae->ch_short.prev_sg = in->s_sgain;
    ae->ch_short.dg = ae->ch_short.prev_dg = in->s_igain;
    ae->ch_short.shutter = ae->ch_short.prev_shutter = in->s_shutter;
    ae->ch_short.fn_x10 = fn;
    ae->ch_short.prev_fn_x10 = fn_min;
    ae->ch_short.cur_e = fn2 ? ((uint64_t)in->s_sgain * in->s_igain * in->s_shutter) / fn2 : 0;

    ae->min_fps_x1000 = in->fps < 3000 ? in->fps * 1000u : in->fps;
    int32_t ae_en = in->debug ? in->debug->enable : 1;
    ae->dbg_level = in->debug ? (uint16_t)in->debug->level : 0;

    ae_commit_api(ae);

    if (ae->flicker_ex.enable == 0) {
        if (ae->flicker_mode == 0 || ae->flicker_strict != 0) {
            if (ae->flicker_mode == 0)
                ae->flicker_strict = 1;
            if (ae->deband_fps_x1000 == 0) {
                if (ae->min_fps_x1000 > 55000)      ae->deband_fps_x1000 = 55000;
                else if (ae->min_fps_x1000 > 27500) ae->deband_fps_x1000 = 27500;
                else if (ae->min_fps_x1000 > 13750) ae->deband_fps_x1000 = 13750;
            }
            ae->fast_converge = 1;
            ae_flicker_startup(ae);
        }
        ae->fast_converge    = 0;
        ae->flk_valid        = 0;
        ae->deband_fps_x1000 = 0;
        ae->flk_score        = 50;
    } else {
        ae->flk_dbg = (uint8_t)((ae->dbg_level >> 8) & 1u);
        ae_flicker_runtime(ae);
        ae->fast_converge    = 0;
        ae->deband_fps_x1000 = 0;
    }

    int bad = measure_scene(ae);
    ae->bv = ae_get_bv(ae);
    ae->bv_target = (uint32_t)interp_lut(&ae->target_lut, ae->bv);
    ae->lv_x10 = (ae->bv * 10 + 8192) / 16384 + 50;
    ae->is_stable = (uint8_t)ae_is_stable(ae);
    motion_detect(ae);

    if (bad != 0 && ae->state == 1) {
        if (ae->bad_stat_cnt < 3) {
            ae->bad_stat_cnt++;
            return -1;
        }
        ae->bad_stat_cnt = 0;
    } else {
        ae->bad_stat_cnt = 0;
    }

    if (ae->state == 1) {
        if (ae_en == 1)
            process_ae_frame(ae);
    } else if (ae->state == 2) {
        ae->state = 1;
    } else if (ae->state == 0) {
        init_bv_from_channel(ae);
        ae->is_stable   = 0;
        ae->at_boundary = 0;
        set_exposure(ae, &ae->cur_ap, &ae->ch_long);
        ae->state = 1;
    }

    ae->frame_cnt++;
    if (in->hdr_mode == 0) {
        ae->ch_short.dg      = ae->ch_long.dg;
        ae->ch_short.sg      = ae->ch_long.sg;
        ae->ch_short.shutter = ae->ch_long.shutter;
    }

    out->change      = (!ae_is_converged(ae) || ae->force_upd != 0) ? 1u : 0u;
    out->shutter     = ae->ch_long.shutter;
    out->sgain       = ae->ch_long.sg;
    out->igain       = ae->ch_long.dg;
    out->s_shutter   = ae->ch_short.shutter;
    out->s_sgain     = ae->ch_short.sg;
    out->s_igain     = ae->ch_short.dg;
    out->bv          = ae->bv;
    out->cur_y       = ae->cur_y[ae->active_set];
    out->avg_y       = ae->avg_y[0];
    out->s_cur_y     = ae->cur_y[1];
    out->s_avg_y     = ae->avg_y[1];
    out->target      = ae->smooth_target;
    out->stable      = ae->is_stable;
    out->at_limit    = ae->at_boundary;
    out->hdr_lut_n   = ae->hdr_ratio_lut.n;
    out->pad42       = 0;
    memcpy(out->bv_hist, ae->hdr_ratio_lut.x, sizeof out->bv_hist);
    out->deband_fps  = ae->deband_fps_x1000;
    out->fn_x10      = ae->ch_long.fn_x10;
    out->hist_top    = ae->hist_max_y;
    out->gamma_blend = (uint16_t)(ae->ex_gm_ratio + 1u);

    ae->force_upd = 0;
    return 0;
}

int AeRelease(void *h)
{
    struct ae_ctx *ae = h;
    if (!ae)
        return 0;
    for (int s = 0; s < 2; s++) {
        free(ae->grid[s].cnt);
        free(ae->grid[s].sum);
        free(ae->grid[s].avg);
        free(ae->grid[s].sorted);
    }
    free(ae);
    return 0;
}
