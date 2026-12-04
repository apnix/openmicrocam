/* libispalgo: Auto White Balance (AWB) — statistics, light selection, MultiLS, unit calibration, API. */
#include <stdlib.h>
#include <string.h>
#include "awb.h"

/* ---- Lookup Helpers ---- */

static inline uint32_t div_g_scale(uint8_t g)
{
    return g == 0 ? 25600u : (25600u + (uint32_t)(g >> 1)) / (uint32_t)g;
}

static inline unsigned map_col_cell(unsigned col)
{
    if (col < 15) return 0;
    if (col < 57) return (col - 1) / 14;
    if (col < 72) return 4;
    return (col - 2) / 14;
}

static inline unsigned map_row_cell(unsigned row)
{
    return row / 10;
}

static inline uint32_t abs_diff_u32(uint32_t a, uint32_t b)
{
    return a >= b ? a - b : b - a;
}

static inline int32_t iabs32(int32_t v)
{
    return v < 0 ? -v : v;
}

static void rb_gain_to_xy(uint32_t rg, uint32_t bg, int32_t *x, int32_t *y)
{
    *x = rg ? (int32_t)(102400 / (int32_t)rg) : 0;
    *y = bg ? (int32_t)(102400 / (int32_t)bg) : 0;
}

static uint16_t interp_lv_row(const uint16_t row[18], uint32_t lv)
{
    if (lv >= 170)
        return row[17];

    uint32_t idx = lv / 10;
    uint32_t rem = lv % 10;
    uint16_t v0  = row[idx];
    if (rem == 0)
        return v0;

    uint16_t mx = 0;
    for (int i = 0; i < 18; i++)
        if (row[i] > mx) mx = row[i];

    int32_t v = (int32_t)v0 + (int32_t)(rem * ((int32_t)row[idx + 1] - (int32_t)v0)) / 10;
    if (v < 0) return 0;
    if (v > (int32_t)mx) return mx;
    return (uint16_t)v;
}

static uint32_t smooth_by_speed(uint32_t speed, uint32_t cur, uint32_t tgt)
{
    if (speed >= 100)
        return tgt;
    uint32_t nxt = (cur * (100u - speed) + tgt * speed) / 100u;
    if (nxt == cur && tgt != cur)
        nxt = (nxt < tgt) ? nxt + 1u : nxt - 1u;
    return nxt;
}

/* ---- Light Areas & Light Table ---- */

static void rebuild_hp_areas(struct awb_ctx *awb)
{
    const struct awb_poly *src = awb->active_area;
    for (int j = 0; j < 19; j++) {
        if ((j & 1) == 0) {
            awb->hp_area[j] = src[j >> 1];
        } else {
            const struct awb_poly *a = &src[j >> 1];
            const struct awb_poly *b = &src[(j >> 1) + 1];
            for (int k = 0; k < 8; k++)
                awb->hp_area[j].pt[k] = (a->pt[k] + b->pt[k]) / 2;
        }
    }
}

static void rebuild_light_gains(struct awb_ctx *awb, const struct awb_poly areas[10])
{
    for (int i = 0; i < 10; i++) {
        int32_t sx = areas[i].pt[0] + areas[i].pt[6];
        int32_t sy = areas[i].pt[1] + areas[i].pt[3];
        awb->light_tbl[i].rgain = sx ? (uint16_t)(204800 / sx) : 0;
        awb->light_tbl[i].bgain = sy ? (uint16_t)(204800 / sy) : 0;
    }
}

static int point_in_poly(const struct awb_poly *area, int32_t x, int32_t y)
{
    const int32_t *p = area->pt;
    /* Left edge: P0 -> P1 */
    if (p[0] == p[2]) {
        if (x < p[0])
            return 0;
    } else if (p[3] != p[1]) {
        int32_t slope = ((p[2] - p[0]) * 1024) / (p[3] - p[1]);
        int32_t dx = ((y - p[1]) * slope) / 1024;
        if (x < p[0] + dx)
            return 0;
    }
    /* Right edge: P2 -> P3 */
    if (p[4] == p[6]) {
        if (x > p[4])
            return 0;
    } else if (p[7] != p[5]) {
        int32_t slope = ((p[6] - p[4]) * 1024) / (p[7] - p[5]);
        int32_t dx = ((y - p[5]) * slope) / 1024;
        if (x > p[4] + dx)
            return 0;
    }
    return p[3] <= y && y <= p[1];
}

static uint32_t find_light_area(const struct awb_poly *areas, uint32_t none,
                                int32_t x, int32_t y, uint16_t first, uint16_t last)
{
    for (uint32_t i = first; i <= last; i++) {
        if (point_in_poly(&areas[i], x, y))
            return i;
    }
    return none;
}

static int32_t area_coord_offset(int32_t v, int32_t g_ref, int32_t u_ref, int32_t scale)
{
    if (v > g_ref)
        return u_ref + (scale * (v - g_ref)) / 100;
    return u_ref - (scale * (g_ref - v)) / 100;
}

static int cali_shift_poly(struct awb_poly *p, int32_t gx, int32_t gy,
                           int32_t ux, int32_t uy, int32_t sx, int32_t sy)
{
    for (int k = 0; k < 8; k += 2) {
        p->pt[k]     = area_coord_offset(p->pt[k],     gx, ux, sx);
        if (p->pt[k] < 2)
            return -1;
        p->pt[k + 1] = area_coord_offset(p->pt[k + 1], gy, uy, sy);
        if (p->pt[k + 1] < 2)
            return -1;
    }
    return 0;
}

static int init_cali_areas(struct awb_ctx *awb)
{
    if (awb->cali_en != 1 || (awb->cali_mode != 1 && awb->cali_mode != 2)) {
        memcpy(awb->cali_area, awb->golden_area, sizeof awb->cali_area);
        return -1;
    }
    int32_t u1x = awb->cali_u1_r ? (int32_t)(102400u / awb->cali_u1_r) : 0;
    int32_t u1y = awb->cali_u1_b ? (int32_t)(102400u / awb->cali_u1_b) : 0;
    int32_t g1x = awb->cali_g1_r ? (int32_t)(102400u / awb->cali_g1_r) : 0;
    int32_t g1y = awb->cali_g1_b ? (int32_t)(102400u / awb->cali_g1_b) : 0;
    int32_t sx = 100, sy = 100;

    if (awb->cali_mode == 2) {
        int32_t g2x = awb->cali_g2_r ? (int32_t)(102400u / awb->cali_g2_r) : 0;
        int32_t g2y = awb->cali_g2_b ? (int32_t)(102400u / awb->cali_g2_b) : 0;
        if (g1x != g2x && g1y != g2y) {
            int32_t u2x = awb->cali_u2_r ? (int32_t)(102400u / awb->cali_u2_r) : 0;
            int32_t u2y = awb->cali_u2_b ? (int32_t)(102400u / awb->cali_u2_b) : 0;
            sx = ((u2x - u1x) * 100) / (g2x - g1x);
            sy = ((u1y - u2y) * 100) / (g1y - g2y);
        }
    }

    struct awb_poly tmp[10];
    memcpy(tmp, awb->golden_area, sizeof tmp);
    int res = 0;
    for (int i = 0; i < 10; i++) {
        int ok = 1;
        for (int k = 0; k < 8; k++) {
            if (awb->golden_area[i].pt[k] < 2) {
                ok = 0;
                break;
            }
        }
        if (ok) {
            res = cali_shift_poly(&tmp[i], g1x, g1y, u1x, u1y, sx, sy);
            if (res == -1)
                return -1;
        }
    }
    if (res != 0)
        return res;

    memcpy(awb->cali_area, tmp, sizeof awb->cali_area);
    rebuild_light_gains(awb, awb->cali_area);
    awb->active_area = awb->cali_area;
    rebuild_hp_areas(awb);
    return 0;
}

/* ---- Block Window Output & Statistics ---- */

static void update_block_window(struct awb_ctx *awb)
{
    const awb_input *in = awb->in;
    if ((uint32_t)awb->lv_x10 > awb->low_lux_thd) {
        if (in->sample[0] != awb->cur_sample[0] || in->sample[1] != awb->cur_sample[1]) {
            awb->cur_sample[0] = in->sample[0];
            awb->cur_sample[1] = in->sample[1];
        }
    } else {
        if (in->sample_low[0] != awb->cur_sample[0] || in->sample_low[1] != awb->cur_sample[1]) {
            awb->cur_sample[0] = in->sample_low[0];
            awb->cur_sample[1] = in->sample_low[1];
        }
    }

    uint8_t *ob = (uint8_t *)awb->out;
    memcpy(ob + 0x00, &in->size, 4);
    memcpy(ob + 0x04, in->crop, 16);
    memcpy(ob + 0x14, &in->blk_x, 2);
    memcpy(ob + 0x16, &in->blk_y, 2);
    memcpy(ob + 0x18, &awb->cur_sample[0], 2);
    memcpy(ob + 0x1a, &awb->cur_sample[1], 2);
    memcpy(ob + 0x1c, &in->sample_low[0], 2);
    memcpy(ob + 0x1e, &in->sample_low[1], 2);

    int32_t wy = (int32_t)in->weight_y;
    if (wy < 1) wy = 1;
    uint8_t ratio = (uint8_t)(300 / wy);
    if (ratio > 20) ratio = 20;
    if (ratio == 0) ratio = 1;
    ob[0x20] = ratio;
}

static void count_hp_areas(struct awb_ctx *awb, int32_t x, int32_t y, unsigned blk_idx)
{
    unsigned first2 = (unsigned)awb->first_area * 2u;
    unsigned last2  = (unsigned)awb->last_area * 2u;
    const uint8_t *long_rgb = awb->in->avgs + blk_idx * 3u;
    for (unsigned j = first2; j <= last2; j++) {
        const int32_t *p = awb->hp_area[j].pt;
        if (p[0] <= x && x <= p[4] && p[3] <= y && y <= p[1]) {
            awb->hp_stat[j].count++;
            awb->hp_stat[j].sum_r += long_rgb[0];
            awb->hp_stat[j].sum_g += long_rgb[1];
            awb->hp_stat[j].sum_b += long_rgb[2];
        }
    }
}

static void accum_frame_grid(struct awb_ctx *awb, const uint8_t *src, int is_short)
{
    uint16_t sx = awb->step_x ? awb->step_x : 1u;
    uint16_t sy = awb->step_y ? awb->step_y : 1u;
    const uint8_t *gw_src = awb->in->avgs; /* short pass still adds long RGB to gw sums */

    for (unsigned row = 0; row < 90; row += sy) {
        unsigned rcell = map_row_cell(row) * 9u;
        for (unsigned col = 0; col < 128; col += sx) {
            unsigned idx = row * 128u + col;
            const uint8_t *gwp = gw_src + idx * 3u;
            if (!is_short)
                awb->gw_count++;
            awb->gw_sum_r += gwp[0];
            awb->gw_sum_g += gwp[1];
            awb->gw_sum_b += gwp[2];

            const uint8_t *p = src + idx * 3u;
            uint32_t r = p[0], g = p[1], b = p[2];
            if (r >= awb->lum_max || r <= awb->lum_min ||
                g >= awb->lum_max || g <= awb->lum_min ||
                b >= awb->lum_max || b <= awb->lum_min)
                continue;

            uint32_t dg = div_g_scale((uint8_t)g);
            int32_t x = (int32_t)((dg * r) >> 8);
            int32_t y = (int32_t)((dg * b) >> 8);
            uint32_t w = awb->weight_win[rcell + map_col_cell(col)];

            if (awb->adv_mode == 1 && awb->extra_lt_en != 0) {
                uint32_t u = 4;
                for (uint32_t k = 0; k < 4; k++) {
                    if (awb->user_area[k].valid && point_in_poly(&awb->user_area[k].poly, x, y)) {
                        u = k;
                        break;
                    }
                }
                if (u < 4) {
                    if (awb->user_area[u].exclude == 0) {
                        struct awb_area_accum *ua = &awb->user_stat[u];
                        ua->count++;
                        ua->wgt_sum += w;
                        ua->sum_r   += w * r;
                        ua->sum_g   += w * g;
                        ua->sum_b   += w * b;
                    }
                    continue;
                }
            }

            uint32_t a = find_light_area(awb->active_area, 10, x, y,
                                         awb->first_area, awb->last_area);
            if (a < 10) {
                struct awb_area_accum *ca = &awb->area_stat[a];
                ca->count++;
                ca->wgt_sum += w;
                ca->sum_r   += w * r;
                ca->sum_g   += w * g;
                ca->sum_b   += w * b;
            }
            if (awb->alg_mode == 3 && awb->mls_en == 1)
                count_hp_areas(awb, x, y, idx);
            awb->valid_blks++;
        }
    }
}

static void collect_stats(struct awb_ctx *awb)
{
    awb->gw_count = 0;
    awb->gw_sum_r = awb->gw_sum_g = awb->gw_sum_b = 0;
    memset(awb->area_stat, 0, sizeof awb->area_stat);
    memset(awb->hp_stat,   0, sizeof awb->hp_stat);
    memset(awb->user_stat, 0, sizeof awb->user_stat);
    awb->valid_blks = 0;

    if (awb->in->avgs)
        accum_frame_grid(awb, awb->in->avgs, 0);
    if (awb->in->hdr == 1 && awb->in->avgs_short)
        accum_frame_grid(awb, awb->in->avgs_short, 1);

    if (awb->dn_en == 1) {
        uint32_t g = awb->gw_sum_g ? awb->gw_sum_g : 1u;
        uint32_t r = (awb->gw_sum_r * 100u) / g;
        uint32_t b = (awb->gw_sum_b * 100u) / g;
        uint32_t dr = abs_diff_u32(r, 100u);
        uint32_t db = abs_diff_u32(b, 100u);
        uint32_t score = dr * dr + db * db;
        awb->dn_score = score;
        awb->dn_n2d   = (score > awb->dn_score_thd) ? 1u : 0u;
    } else {
        awb->dn_n2d = 0;
    }
}

/* ---- MultiLS (AlgMode 3) ---- */

static uint16_t interp_ccm_coeff(uint32_t x, uint32_t x0, uint32_t x1, uint16_t y0_raw, uint16_t y1_raw)
{
    int32_t y0 = y0_raw > 0x1000 ? (int32_t)y0_raw - 0x2000 : (int32_t)y0_raw;
    int32_t y1 = y1_raw > 0x1000 ? (int32_t)y1_raw - 0x2000 : (int32_t)y1_raw;
    if (x > x1 || y0_raw == y1_raw)
        return y1_raw;
    if (x < x0)
        return y0_raw;
    int64_t t = (1024LL * (int64_t)(x - x0)) / (int64_t)(x1 - x0);
    int64_t num = 1024LL * y0 + t * (int64_t)(y1 - y0) + 512LL;
    int64_t v = (num >= 0) ? (num / 1024LL) : -((-num + 1023LL) / 1024LL);
    return (uint16_t)(v < 0 ? v + 0x2000 : v);
}

static void check_ref_wp(struct awb_ctx *awb)
{
    uint32_t first = awb->first_area & 0xffu;
    uint32_t last  = awb->last_area;
    if (first > last)
        return;

    uint32_t best = 10;
    for (uint32_t i = first; i <= last; i++) {
        uint32_t cnt = awb->area_stat[i].count;
        if (cnt < awb->count_thd) {
            awb->wp_score[i] = 0;
        } else {
            uint32_t sc = cnt * awb->wp_wgt[i];
            awb->wp_score[i] = sc;
            if (best >= 10 || sc > awb->wp_score[best])
                best = i;
        }
    }
    if (best == 10 || best == awb->wp_idx)
        return;

    uint32_t thr;
    if (best < 3)
        thr = 800;
    else if (iabs32((int32_t)best - (int32_t)awb->wp_idx) == 1)
        thr = 100;
    else
        thr = 800;

    uint32_t ratio = (awb->wp_score[best] * 100u) / (awb->wp_score[awb->wp_idx] + 1u);
    if (ratio > thr) {
        awb->wp_sw_cnt++;
        if (awb->wp_sw_cnt > 10) {
            awb->wp_idx = (uint8_t)best;
            for (unsigned j = 0; j < 10; j++) {
                if (j < awb->first_area || j > awb->last_area) {
                    awb->dyn_ct_tgt[j] = 10;
                } else if (j == awb->wp_idx) {
                    awb->dyn_ct_tgt[j] = 200;
                } else {
                    int32_t d = iabs32((int32_t)j - (int32_t)awb->wp_idx);
                    awb->dyn_ct_tgt[j] = (d == 1) ? 100 : (d == 2 ? 20 : 10);
                }
            }
            awb->wp_sw_cnt = 0;
        }
    }
}

static void multils_step(struct awb_ctx *awb)
{
    uint32_t sm[19] = { 0 };
    uint8_t  n_peaks = 0, p1 = 19, p2 = 19;
    uint16_t v1 = 0, v2 = 0;

    if (awb->mls_en == 1) {
        unsigned lo = (unsigned)awb->first_area * 2u;
        unsigned hi = (unsigned)awb->last_area * 2u;
        for (unsigned j = lo; j <= hi; j++) {
            uint32_t c = awb->hp_stat[j].count;
            if (j == lo)
                sm[j] = ((c * 9u + awb->hp_stat[j + 1].count) * 2u) / 20u;
            else if (j == hi)
                sm[j] = ((c * 9u + awb->hp_stat[j - 1].count) * 2u) / 20u;
            else
                sm[j] = (c * 18u + awb->hp_stat[j - 1].count + awb->hp_stat[j + 1].count) / 20u;
        }

        uint8_t peaks[19] = { 0 };
        for (unsigned j = lo; j <= hi; j++) {
            if (sm[j] < awb->count_thd)
                continue;
            int is_pk;
            if (j == lo)
                is_pk = (sm[j] >= sm[j + 1]);
            else if (j == hi)
                is_pk = (sm[j] >= sm[j - 1]);
            else
                is_pk = (sm[j] >= sm[j - 1] && sm[j] >= sm[j + 1]);
            if (is_pk)
                peaks[n_peaks++] = (uint8_t)j;
        }

        if (n_peaks < 2) {
            awb->mls_detected = 0;
        } else {
            for (unsigned i = 0; i < n_peaks; i++) {
                uint8_t idx = peaks[i];
                if (sm[idx] > v1) {
                    p1 = idx;
                    v1 = (uint16_t)sm[idx];
                }
            }
            for (unsigned i = 0; i < n_peaks; i++) {
                uint8_t idx = peaks[i];
                if (idx != p1 && sm[idx] > v2) {
                    p2 = idx;
                    v2 = (uint16_t)sm[idx];
                }
            }
        }
        awb->mls_peak1 = p1;
        awb->mls_peak2 = p2;

        if (n_peaks >= 2) {
            uint32_t ratio = v2 ? (uint32_t)v1 / (uint32_t)v2 : 0xffffffffu;
            if (ratio > awb->mls_sens) {
                awb->mls_detected = 0;
                awb->mls_tgt_r = 0;
                awb->mls_tgt_b = 0;
            } else {
                awb->mls_detected = 1;
                uint32_t fa = awb->first_area, la = awb->last_area;
                int32_t dr = iabs32((int32_t)awb->light_tbl[fa].rgain - (int32_t)awb->light_tbl[la].rgain);
                int32_t db = iabs32((int32_t)awb->light_tbl[fa].bgain - (int32_t)awb->light_tbl[la].bgain);
                int32_t w2 = (int32_t)(awb->wp_idx & 0x7fu) * 2;
                int8_t d1 = (int8_t)(w2 - (int32_t)p1);
                int8_t d2 = (int8_t)(w2 - (int32_t)p2);
                int32_t tr = 0, tb = 0;

                if (d1 < 0 && d2 < 0) {
                    int32_t gr = iabs32((int32_t)awb->light_tbl[p1 >> 1].rgain - (int32_t)awb->light_tbl[p2 >> 1].rgain);
                    int32_t gb = iabs32((int32_t)awb->light_tbl[p1 >> 1].bgain - (int32_t)awb->light_tbl[p2 >> 1].bgain);
                    if (dr) tr = (-100 * gr) / dr;
                    if (db) tb = (-100 * gb) / db;
                } else if (d1 > 0 && d2 > 0) {
                    int32_t gr = iabs32((int32_t)awb->light_tbl[p1 >> 1].rgain - (int32_t)awb->light_tbl[p2 >> 1].rgain);
                    int32_t gb = iabs32((int32_t)awb->light_tbl[p1 >> 1].bgain - (int32_t)awb->light_tbl[p2 >> 1].bgain);
                    if (dr) tr = (100 * gr) / dr;
                    if (db) tb = (100 * gb) / db;
                } else {
                    int32_t a1 = iabs32(d1), a2 = iabs32(d2);
                    if (a1 != a2 && p1 != p2) {
                        uint8_t far_p = (a2 > a1) ? p2 : p1;
                        int32_t sign  = (a2 > a1) ? (p2 > p1 ? -100 : 100) : (p1 > p2 ? -100 : 100);
                        int32_t gr = iabs32((int32_t)awb->light_tbl[awb->wp_idx].rgain -
                                            (int32_t)awb->light_tbl[far_p >> 1].rgain);
                        int32_t gb = iabs32((int32_t)awb->light_tbl[awb->wp_idx].bgain -
                                            (int32_t)awb->light_tbl[far_p >> 1].bgain);
                        if (dr) tr = (sign * gr) / dr;
                        if (db) tb = (sign * gb) / db;
                    }
                }
                awb->mls_tgt_r = (int8_t)((tr * (int32_t)awb->mls_strength) / 100);
                awb->mls_tgt_b = (int8_t)((tb * (int32_t)awb->mls_strength) / 100);
            }
        } else {
            awb->mls_tgt_r = 0;
            awb->mls_tgt_b = 0;
        }
    } else {
        awb->mls_tgt_r = 0;
        awb->mls_tgt_b = 0;
    }

    /* Ratio slow change (step +/-3 when |tgt - cur| > 2) */
    awb->mls_prev_r = awb->mls_cur_r;
    awb->mls_prev_b = awb->mls_cur_b;
    int32_t dr = (int32_t)awb->mls_tgt_r - (int32_t)awb->mls_cur_r;
    if (dr < -2)      awb->mls_cur_r = (int8_t)(awb->mls_cur_r - 3);
    else if (dr > 2)  awb->mls_cur_r = (int8_t)(awb->mls_cur_r + 3);
    else              awb->mls_cur_r = awb->mls_tgt_r;

    int32_t db = (int32_t)awb->mls_tgt_b - (int32_t)awb->mls_cur_b;
    if (db < -2)      awb->mls_cur_b = (int8_t)(awb->mls_cur_b - 3);
    else if (db > 2)  awb->mls_cur_b = (int8_t)(awb->mls_cur_b + 3);
    else              awb->mls_cur_b = awb->mls_tgt_b;

    /* CCM update */
    static const uint16_t ident[9] = { 1024, 0, 0,  0, 1024, 0,  0, 0, 1024 };
    awb->out->ccm_update = 0;

    if (awb->mls_ccm_force == 1 || awb->mls_cur_r != awb->mls_prev_r) {
        int32_t vr = awb->mls_cur_r;
        if (vr == 0) {
            awb->out->ccm[0] = 1024;
            awb->out->ccm[1] = 0;
            awb->out->ccm[2] = 0;
        } else {
            const uint16_t *ref = (vr < 0) ? awb->mls_ccm_lo : awb->mls_ccm_hi;
            uint32_t mag = (uint32_t)iabs32(vr) & 0xffu;
            for (int k = 0; k < 3; k++)
                awb->out->ccm[k] = interp_ccm_coeff(mag, 0, 100, ident[k], ref[k]);
        }
        awb->out->ccm_update = 1;
    }

    if (awb->mls_ccm_force == 1 || awb->mls_cur_b != awb->mls_prev_b) {
        int32_t vb = awb->mls_cur_b;
        if (vb == 0) {
            awb->out->ccm[6] = 0;
            awb->out->ccm[7] = 0;
            awb->out->ccm[8] = 1024;
        } else {
            const uint16_t *ref = (vb < 0) ? awb->mls_ccm_lo : awb->mls_ccm_hi;
            uint32_t mag = (uint32_t)iabs32(vb) & 0xffu;
            for (int k = 6; k < 9; k++)
                awb->out->ccm[k] = interp_ccm_coeff(mag, 0, 100, ident[k], ref[k]);
        }
        awb->out->ccm_update = 1;
    }

    awb->mls_ccm_force = 0;
}

/* ---- Light Selection & Gain Calculation ---- */

static void select_lights(struct awb_ctx *awb)
{
    for (int i = 0; i < 10; i++) {
        struct awb_area_accum *a = &awb->area_stat[i];
        if (a->sum_r == 0) a->sum_r = 1;
        if (a->sum_g == 0) a->sum_g = 1;
        if (a->sum_b == 0) a->sum_b = 1;
        if (a->count < awb->count_thd) {
            a->eff_wgt = 0;
            a->lv_wgt  = 0;
            continue;
        }
        uint16_t lw = interp_lv_row(awb->lv_ct_wgt[i], (uint32_t)awb->lv_x10);
        if (awb->alg_mode == 3) {
            uint32_t sp = awb->conv_speed;
            uint32_t dw = awb->dyn_ct_tgt[i];
            if (sp < 100)
                dw = ((100u - sp) * awb->dyn_ct_wgt[i] + sp * dw) / 100u;
            awb->dyn_ct_wgt[i] = (uint16_t)dw;
            a->eff_wgt = (dw * ((a->wgt_sum * lw) / 100u)) / 100u;
        } else {
            a->lv_wgt  = lw;
            a->eff_wgt = (a->wgt_sum * lw) / 100u;
        }
    }

    uint8_t top[3] = { 10, 10, 10 };
    for (int slot = 0; slot < 3; slot++) {
        uint8_t  best = 10;
        uint32_t best_v = 0;
        for (uint8_t i = 0; i < 10; i++) {
            int used = 0;
            for (int k = 0; k < slot; k++)
                if (top[k] == i) used = 1;
            if (used) continue;
            uint32_t v = awb->area_stat[i].eff_wgt;
            if (v > best_v) {
                best_v = v;
                best   = i;
            }
        }
        top[slot] = best;
    }
    awb->top_light[0] = top[0];
    awb->top_light[1] = top[1];
    awb->top_light[2] = top[2];
}

static void select_user_light(struct awb_ctx *awb)
{
    if (awb->adv_mode != 1 || awb->extra_lt_en == 0) {
        awb->top_user = 4;
        return;
    }
    int any = 0;
    for (int i = 0; i < 4; i++) {
        if (!awb->user_area[i].valid)
            continue;
        struct awb_area_accum *u = &awb->user_stat[i];
        if (u->sum_r == 0) u->sum_r = 1;
        if (u->sum_g == 0) u->sum_g = 1;
        if (u->sum_b == 0) u->sum_b = 1;
        if (u->count < awb->count_thd) {
            u->eff_wgt = 0;
        } else {
            u->eff_wgt = u->wgt_sum;
            any = 1;
        }
    }
    if (!any) {
        awb->top_user = 4;
        return;
    }
    uint8_t  best = 4;
    uint32_t best_v = 0;
    for (uint8_t i = 0; i < 4; i++) {
        uint32_t v = awb->user_stat[i].eff_wgt;
        if (v > best_v) {
            best_v = v;
            best   = i;
        }
    }
    awb->top_user = best;
}

static void calc_gray_world(struct awb_ctx *awb, uint32_t *rg, uint32_t *bg)
{
    uint32_t half = awb->gw_count >> 1;
    uint32_t sr = awb->gw_sum_r + half; if (sr == 0) sr = 1;
    uint32_t sg = awb->gw_sum_g + half; if (sg == 0) sg = 1;
    uint32_t sb = awb->gw_sum_b + half; if (sb == 0) sb = 1;
    *rg = (uint32_t)(((uint64_t)sg << 10) / sr);
    *bg = (uint32_t)(((uint64_t)sg << 10) / sb);
}

static void calc_gain_balance(const struct awb_ctx *awb, uint32_t *rg, uint32_t *bg)
{
    uint32_t lo = awb->first_area & 0xffu;
    uint32_t hi = awb->last_area;
    uint64_t sr = 0, sg = 0, sb = 0;
    if (lo <= hi) {
        for (uint32_t i = lo; i <= hi; i++) {
            const struct awb_area_accum *a = &awb->area_stat[i];
            uint32_t half = a->wgt_sum >> 1;
            uint64_t lw   = a->lv_wgt;
            sr += lw * (uint64_t)(a->sum_r + half);
            sg += lw * (uint64_t)(a->sum_g + half);
            sb += lw * (uint64_t)(a->sum_b + half);
        }
    }
    if (sr == 0) sr = 1;
    if (sg == 0) sg = 1;
    if (sb == 0) sb = 1;
    *rg = (uint32_t)((sg << 10) / sr);
    *bg = (uint32_t)((sg << 10) / sb);
}

static void calc_gain_normal(const struct awb_ctx *awb, uint32_t *rg, uint32_t *bg)
{
    uint8_t l1 = awb->top_light[0];
    uint8_t l2 = awb->top_light[1];
    uint8_t l3 = awb->top_light[2];

    const struct awb_area_accum *a1 = &awb->area_stat[l1];
    uint32_t h1 = a1->wgt_sum >> 1;
    uint32_t r  = (uint32_t)(((uint64_t)(a1->sum_g + h1) << 10) / (a1->sum_r + h1));
    uint32_t b  = (uint32_t)(((uint64_t)(a1->sum_g + h1) << 10) / (a1->sum_b + h1));

    if (l2 < 10) {
        const struct awb_area_accum *a2 = &awb->area_stat[l2];
        uint32_t h2 = a2->wgt_sum >> 1;
        uint32_t r2 = (uint32_t)(((uint64_t)(a2->sum_g + h2) << 10) / (a2->sum_r + h2));
        uint32_t b2 = (uint32_t)(((uint64_t)(a2->sum_g + h2) << 10) / (a2->sum_b + h2));
        uint32_t c1 = a1->eff_wgt;
        uint32_t c2 = a2->eff_wgt;
        r = (r * c1 + r2 * c2) / (c1 + c2);
        b = (b * c1 + b2 * c2) / (c1 + c2);

        if (c2 != 0 && l1 >= 1 && l1 <= 8) {
            int adj = ((l3 == (uint8_t)(l1 + 1) && l2 == (uint8_t)(l1 - 1)) ||
                       (l3 == (uint8_t)(l1 - 1) && l2 == (uint8_t)(l1 + 1)));
            if (adj) {
                const struct awb_area_accum *a3 = &awb->area_stat[l3];
                uint32_t c3 = a3->eff_wgt;
                if ((c3 * 100u) / c2 > awb->mix_third_thd && c3 != 0 && l3 < 10) {
                    /* Third light rounds with block count >> 1 rather than weight sum >> 1. */
                    uint32_t h3 = a3->count >> 1;
                    uint32_t r3 = (uint32_t)(((uint64_t)(a3->sum_g + h3) << 10) / (a3->sum_r + h3));
                    uint32_t b3 = (uint32_t)(((uint64_t)(a3->sum_g + h3) << 10) / (a3->sum_b + h3));
                    uint32_t c12 = c1 + c2;
                    r = (r * c12 + r3 * c3) / (c12 + c3);
                    b = (b * c12 + b3 * c3) / (c12 + c3);
                }
            }
        }
    }
    *rg = r;
    *bg = b;
}

static void mix_user_gain(const struct awb_ctx *awb, uint32_t *rg, uint32_t *bg)
{
    uint8_t u = awb->top_user;
    if (u >= 4)
        return;
    const struct awb_area_accum *ua = &awb->user_stat[u];
    if (ua->sum_r == 0 || ua->sum_g == 0 || ua->sum_b == 0)
        return;
    uint32_t ru = (uint32_t)(((uint64_t)ua->sum_g << 10) / ua->sum_r);
    uint32_t bu = (uint32_t)(((uint64_t)ua->sum_g << 10) / ua->sum_b);
    uint16_t wu_cnt = (uint16_t)ua->eff_wgt;
    uint32_t c1 = awb->area_stat[awb->top_light[0]].eff_wgt;
    uint32_t c2 = (awb->top_light[1] < 10) ? awb->area_stat[awb->top_light[1]].eff_wgt : 0u;
    uint16_t wc_cnt = (uint16_t)(c1 + c2);
    uint32_t tot = (uint32_t)wu_cnt + (uint32_t)wc_cnt;
    if (tot == 0)
        return;
    uint32_t wc = ((uint32_t)wc_cnt * 100u) / tot;
    uint32_t wu = ((uint32_t)wu_cnt * 100u) / tot;
    *rg = (*rg * wc + ru * wu) / 100u;
    *bg = (*bg * wc + bu * wu) / 100u;
}

static void get_user_only_gain(const struct awb_ctx *awb, uint32_t *rg, uint32_t *bg)
{
    uint8_t u = awb->top_user;
    if (u >= 4)
        return;
    const struct awb_area_accum *ua = &awb->user_stat[u];
    uint32_t half = ua->count >> 1;
    uint32_t sr = ua->sum_r + half;
    uint32_t sg = ua->sum_g + half;
    uint32_t sb = ua->sum_b + half;
    if (sr == 0 || sg == 0 || sb == 0)
        return;
    *rg = (uint32_t)(((uint64_t)sg << 10) / sr);
    *bg = (uint32_t)(((uint64_t)sg << 10) / sb);
}

static uint16_t calc_ct_by_weight(const struct awb_ctx *awb)
{
    uint32_t sum_c = 0, sum_ct = 0;
    for (int k = 0; k < 3; k++) {
        uint8_t idx = awb->top_light[k];
        if (idx < 10) {
            uint32_t c = awb->area_stat[idx].eff_wgt;
            if (c != 0) {
                sum_c  += c;
                sum_ct += c * awb->light_tbl[idx].ct;
            }
        }
    }
    if (sum_c != 0 && sum_ct != 0)
        return (uint16_t)(sum_ct / sum_c);
    return awb->ct;
}

static int check_converged(struct awb_ctx *awb)
{
    uint32_t dr = abs_diff_u32(awb->sm_r, awb->target_r);
    uint32_t db = abs_diff_u32(awb->sm_b, awb->target_b);
    uint32_t d  = dr > db ? dr : db;

    if (awb->converged == 1) {
        if (d <= awb->conv_out_thd) {
            awb->stab_cnt = 0;
            return 1;
        }
        if (awb->stab_en == 1) {
            uint32_t gr = abs_diff_u32(awb->gw_r, awb->stab_ref_r);
            uint32_t gb = abs_diff_u32(awb->gw_b, awb->stab_ref_b);
            uint32_t gd = gr > gb ? gr : gb;
            if (gd <= awb->stab_glb_thd) {
                awb->stab_cnt = 0;
                return 1;
            }
            if ((d <= awb->stab_force_thd || gd <= awb->stab_force_thd) &&
                ++awb->stab_cnt <= awb->stab_cnt_thd) {
                awb->converged = 1;
                return 1;
            }
        }
    } else if (d <= awb->conv_thd) {
        awb->converged = 1;
        awb->stab_cnt  = 0;
        return 1;
    }

    awb->converged = 0;
    return 0;
}

static void check_and_norm_gains(struct awb_ctx *awb)
{
    uint32_t r = awb->out_r & 0xffffu;
    uint32_t b = awb->out_b & 0xffffu;
    uint32_t g;

    if (r < 1024 && r < b) {
        uint32_t s = 0x100000u / (r + 1u);
        g = s & 0xffffu;
        b = ((s * b) & 0x3ffffffu) >> 10;
        r = 1024;
    } else if (b < 1024 && b < r) {
        uint32_t s = 0x100000u / (b + 1u);
        g = s & 0xffffu;
        r = ((s * r) & 0x3ffffffu) >> 10;
        b = 1024;
    } else {
        g = 1024;
    }

    if (r > 0x1fff) r = 0x1fff;
    if (r < 1024)   r = 1024;
    if (g > 0x1fff) g = 0x1fff;
    if (g < 1024)   g = 1024;
    if (b > 0x1fff) b = 0x1fff;
    if (b < 1024)   b = 1024;

    awb->out_r  = r;
    awb->out_gr = g;
    awb->out_gb = g;
    awb->out_b  = b;
}

static void apply_gains(struct awb_ctx *awb)
{
    awb->out->r  = (uint16_t)awb->out_r;
    awb->out->gr = (uint16_t)awb->out_gr;
    awb->out->gb = (uint16_t)awb->out_gb;
    awb->out->b  = (uint16_t)awb->out_b;
    awb->out->ct = awb->ct;

    awb->applied_r  = awb->out_r  & 0xffffu;
    awb->applied_gr = awb->out_gr & 0xffffu;
    awb->applied_gb = awb->out_gb & 0xffffu;
    awb->applied_b  = awb->out_b  & 0xffffu;
}

static void calc_gains_step(struct awb_ctx *awb)
{
    uint32_t rg = 1024, bg = 1024;
    uint32_t dl_r = awb->light_tbl[3].rgain;
    uint32_t dl_b = awb->light_tbl[3].bgain;

    calc_gray_world(awb, &awb->gw_r, &awb->gw_b);

    if (awb->alg_mode == 0) {
        rg = awb->gw_r;
        bg = awb->gw_b;
    } else if (awb->top_light[0] < 10) {
        if (awb->alg_mode == 2)
            calc_gain_balance(awb, &rg, &bg);
        else
            calc_gain_normal(awb, &rg, &bg);

        /* Daylight mix (L1 row only) */
        uint16_t dw = interp_lv_row(awb->dl_ratio[awb->top_light[0]], (uint32_t)awb->lv_x10);
        rg = (rg * (100u - dw) + dl_r * dw) / 100u;
        bg = (bg * (100u - dw) + dl_b * dw) / 100u;

        /* Preference gain (L1 row only) */
        uint16_t pr = interp_lv_row(awb->prefer_r[awb->top_light[0]], (uint32_t)awb->lv_x10);
        if (pr != 100) rg = (rg * pr) / 100u;
        uint16_t pb = interp_lv_row(awb->prefer_b[awb->top_light[0]], (uint32_t)awb->lv_x10);
        if (pb != 100) bg = (bg * pb) / 100u;

        if (awb->adv_mode == 1 && awb->extra_lt_en != 0 && awb->top_user < 4)
            mix_user_gain(awb, &rg, &bg);
    } else {
        rg = awb->hist_r[0];
        bg = awb->hist_b[0];
        if (awb->adv_mode == 1 && awb->extra_lt_en != 0 && awb->top_user < 4)
            get_user_only_gain(awb, &rg, &bg);
    }

    uint16_t tgt_ct = calc_ct_by_weight(awb);

    if (rg > awb->max_rg) rg = awb->max_rg;
    if (rg < awb->min_rg) rg = awb->min_rg;
    if (bg > awb->max_bg) bg = awb->max_bg;
    if (bg < awb->min_bg) bg = awb->min_bg;

    for (int i = 7; i > 0; i--) {
        awb->hist_r[i] = awb->hist_r[i - 1];
        awb->hist_b[i] = awb->hist_b[i - 1];
    }
    awb->hist_r[0] = rg;
    awb->hist_b[0] = bg;
    awb->target_r  = rg;
    awb->target_b  = bg;

    if (!check_converged(awb) || awb->force_upd == 1) {
        if (((awb->cur_frame - awb->start_frame) & 0xffffu) < awb->jump_frames) {
            awb->sm_r = rg;
            awb->sm_b = bg;
            awb->ct   = tgt_ct;
        } else {
            awb->sm_r = smooth_by_speed(awb->conv_speed, awb->sm_r, rg);
            awb->sm_b = smooth_by_speed(awb->conv_speed, awb->sm_b, bg);
            awb->ct   = (uint16_t)smooth_by_speed(awb->conv_speed, awb->ct, tgt_ct);
        }
        awb->conv_steps = 0;
        awb->force_upd  = 0;
    } else if (awb->conv_steps < 3) {
        awb->sm_r = smooth_by_speed(50, awb->sm_r, rg);
        awb->sm_b = smooth_by_speed(50, awb->sm_b, bg);
        awb->ct   = (uint16_t)smooth_by_speed(50, awb->ct, tgt_ct);
        awb->conv_steps++;
    } else if (awb->conv_steps == 3) {
        awb->stab_ref_r = awb->gw_r;
        awb->stab_ref_b = awb->gw_b;
        awb->conv_steps = 4;
    }
}

static int ct_to_gain(const struct awb_ctx *awb, uint32_t ct, uint32_t *rg, uint32_t *bg)
{
    if (ct >= awb->light_tbl[0].ct) {
        *rg = awb->light_tbl[0].rgain;
        *bg = awb->light_tbl[0].bgain;
        return 0;
    }
    int idx = -1;
    for (int i = 1; i < 10; i++) {
        if (ct >= awb->light_tbl[i].ct) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        *rg = 1;
        *bg = 1;
        return -1;
    }
    int32_t ct_lo = awb->light_tbl[idx].ct;
    int32_t span  = (int32_t)awb->light_tbl[idx - 1].ct - ct_lo;
    if (span <= 0) {
        *rg = 1;
        *bg = 1;
        return -1;
    }
    int32_t r0 = awb->light_tbl[idx].rgain;
    int32_t b0 = awb->light_tbl[idx].bgain;
    int32_t r  = r0 + ((int32_t)(ct - (uint32_t)ct_lo) * ((int32_t)awb->light_tbl[idx - 1].rgain - r0)) / span;
    int32_t b  = b0 + ((int32_t)(ct - (uint32_t)ct_lo) * ((int32_t)awb->light_tbl[idx - 1].bgain - b0)) / span;
    *rg = r < 1 ? 1u : (uint32_t)r;
    *bg = b < 1 ? 1u : (uint32_t)b;
    return 0;
}

static void process_auto_frame(struct awb_ctx *awb)
{
    if (awb->alg_mode == 3) {
        check_ref_wp(awb);
        multils_step(awb);
    }
    select_lights(awb);
    select_user_light(awb);
    calc_gains_step(awb);

    /* Gain strength */
    uint32_t r = awb->sm_r;
    uint32_t b = awb->sm_b;
    if (awb->r_strength != 128) r = (r * awb->r_strength) >> 7;
    if (awb->b_strength != 128) b = (b * awb->b_strength) >> 7;
    awb->out_r = r;
    awb->out_b = b;

    check_and_norm_gains(awb);
    apply_gains(awb);
}

/* ---- Initialization ---- */

static void load_awb_from_iq(struct awb_ctx *awb)
{
    const struct iq_cfg *cfg = awb->cfg;
    if (!cfg)
        return;

    iq_get(cfg, 0xe5, &awb->conv_speed);
    iq_get(cfg, 0xe6, &awb->conv_thd);
    iq_get(cfg, 0xe7, &awb->conv_out_thd);
    iq_get(cfg, 0xe4, &awb->count_thd);
    iq_get(cfg, 0xd8, awb->golden_area);

    awb->active_area = awb->golden_area;
    rebuild_hp_areas(awb);
    memcpy(awb->cali_area, awb->golden_area, sizeof awb->cali_area);

    uint16_t cts[10] = { 0 };
    iq_get(cfg, 0xd9, cts);
    for (int i = 0; i < 10; i++)
        awb->light_tbl[i].ct = cts[i];
    rebuild_light_gains(awb, awb->golden_area);

    iq_get(cfg, 0xe0, &awb->first_area);
    iq_get(cfg, 0xe1, &awb->last_area);
    iq_get(cfg, 0xda, awb->lv_ct_wgt);
    iq_get(cfg, 0xdc, awb->prefer_r);
    iq_get(cfg, 0xdd, awb->prefer_b);
    iq_get(cfg, 0xe2, &awb->lum_max);
    iq_get(cfg, 0xe3, &awb->lum_min);
    iq_get(cfg, 0xea, &awb->mix_third_thd);
    iq_get(cfg, 0xdb, awb->dl_ratio);
    iq_get(cfg, 0xeb, &awb->low_lux_thd);
    iq_get(cfg, 0xec, &awb->low_lux_blk_x);
    iq_get(cfg, 0xed, &awb->low_lux_blk_y);
}

static void init_awb_defaults(struct awb_ctx *awb)
{
    awb->active_area = awb->golden_area;
    load_awb_from_iq(awb);

    awb->state     = 0;
    awb->api_state = 0;
    awb->api_mode  = 0;
    awb->alg_mode  = 1;
    awb->adv_mode  = 0;
    awb->r_strength = 128;
    awb->b_strength = 128;
    awb->max_rg = 0x1fff; awb->min_rg = 0x100;
    awb->max_bg = 0x1fff; awb->min_bg = 0x100;

    for (int i = 0; i < 10; i++)
        awb->wp_wgt[i] = 100;
    for (int i = 0; i < 81; i++)
        awb->weight_win[i] = 8;

    awb->mwb_r = awb->mwb_gr = awb->mwb_gb = awb->mwb_b = 1024;
    awb->ct_mwb = 5000;
    awb->extra_lt_en = 0;
    for (int k = 0; k < 4; k++) {
        awb->user_area[k].wr_gain   = 1024;
        awb->user_area[k].wb_gain   = 1024;
        awb->user_area[k].area_size = 1;
        awb->user_area[k].exclude   = 1;
        awb->user_area[k].valid     = 0;
        for (int p = 0; p < 8; p++)
            awb->user_area[k].poly.pt[p] = 1;
    }

    awb->cali_en   = 0;
    awb->cali_mode = 0;
    awb->cali_g1_r = awb->cali_g1_b = awb->cali_u1_r = awb->cali_u1_b = 1024;
    awb->cali_g2_r = awb->cali_g2_b = awb->cali_u2_r = awb->cali_u2_b = 1024;
    init_cali_areas(awb);

    static const uint16_t ident[9]  = { 1024, 0, 0,  0, 1024, 0,  0, 0, 1024 };
    static const uint16_t ref_lo[9] = { 512, 384, 128,  0, 1024, 0,  52, 102, 870 };
    static const uint16_t ref_hi[9] = { 870, 102, 52,   0, 1024, 0,  128, 384, 512 };
    awb->mls_en        = 0;
    awb->mls_sens      = 5;
    awb->mls_strength  = 100;
    awb->mls_detected  = 0;
    awb->mls_ccm_force = 0;
    memcpy(awb->mls_ccm_lo, ref_lo, sizeof ref_lo);
    memcpy(awb->mls_ccm_hi, ref_hi, sizeof ref_hi);
    if (awb->out) {
        awb->out->ccm_update = 0;
        memcpy(awb->out->ccm, ident, sizeof ident);
    }

    static const uint16_t def_dyn[10] = { 10, 20, 100, 200, 100, 20, 10, 10, 10, 10 };
    memcpy(awb->dyn_ct_wgt, def_dyn, sizeof def_dyn);
    memcpy(awb->dyn_ct_tgt, def_dyn, sizeof def_dyn);
    awb->wp_idx    = 3;
    awb->wp_sw_cnt = 0;

    awb->dn_en        = 0;
    awb->dn_bv_thd    = -30000;
    awb->dn_score_thd = 600;
    awb->dn_n2d       = 0;
    awb->dn_score     = 0;

    awb->stab_en        = 0;
    awb->stab_glb_thd   = 64;
    awb->stab_cnt_thd   = 2;
    awb->stab_force_thd = 150;
    awb->stab_ref_r     = 0x1fff;
    awb->stab_ref_b     = 0x1fff;

    awb->dbg_level   = 0;
    awb->jump_frames = 1;
    awb->first_frame = 1;
    awb->step_x      = 2;
    awb->step_y      = 1;
    awb->ct          = awb->light_tbl[4].ct;
    awb->force_upd   = 1;
    awb->converged   = 0;
    awb->conv_steps  = 0;
    awb->lv_x10      = 100;

    /* Initial gain selection */
    uint32_t r = awb->init_r;
    uint32_t g = awb->init_gr;
    uint32_t b = awb->init_b;
    if (r == 1024 && g == 1024 && awb->init_gb == 1024 && b == 1024) {
        r = awb->light_tbl[4].rgain;
        b = awb->light_tbl[4].bgain;
    }
    awb->sm_r  = awb->out_r  = r;
    awb->sm_gr = awb->out_gr = g;
    awb->sm_gb = awb->out_gb = g;
    awb->sm_b  = awb->out_b  = b;
    for (int i = 0; i < 8; i++) {
        awb->hist_r[i] = r;
        awb->hist_b[i] = b;
    }
    awb->target_r = r;
    awb->target_b = b;

    check_and_norm_gains(awb);
    if (awb->out)
        apply_gains(awb);
}

/* ---- Entry Points ---- */

void *AwbInit(void *cfg, const awb_input *in, awb_output *out)
{
    struct awb_ctx *awb = calloc(1, sizeof *awb);
    if (!awb)
        return NULL;

    awb->cfg = cfg;
    awb->in  = in;
    awb->out = out;
    if (in) {
        awb->init_r  = in->init_r;
        awb->init_gr = in->init_g;
        awb->init_gb = in->init_g;
        awb->init_b  = in->init_b;
    }
    init_awb_defaults(awb);
    return awb;
}

int DoAwb(void *h, const awb_input *in, awb_output *out)
{
    struct awb_ctx *awb = h;
    if (!awb || !in || !out)
        return -1;

    awb->in  = in;
    awb->out = out;
    if (in->debug)
        awb->dbg_level = (uint8_t)in->debug->level;

    if (awb->first_frame == 1) {
        awb->start_frame = in->frame;
        awb->first_frame = 0;
    }
    awb->cur_frame = in->frame;

    int32_t bv10 = in->bv * 10;
    int32_t lv;
    if (bv10 >= 0x25a000) {
        lv = 200;
    } else if (bv10 < -0xcdfff) {
        lv = 0;
    } else {
        int32_t v = bv10 + 0x2000;
        if (v < 0) v = bv10 + 0x5fff;
        lv = (v >> 14) + 50;
    }
    awb->lv_x10 = lv;

    update_block_window(awb);

    switch (awb->state) {
    case 0:
        if (in->debug && in->debug->enable == 1) {
            collect_stats(awb);
            process_auto_frame(awb);
        }
        break;
    case 1:
        if (awb->mwb_r < 0x2000 && awb->mwb_gr < 0x2000 &&
            awb->mwb_gb < 0x2000 && awb->mwb_b < 0x2000) {
            awb->out_r  = awb->mwb_r;
            awb->out_gr = awb->mwb_gr;
            awb->out_gb = awb->mwb_gb;
            awb->out_b  = awb->mwb_b;
            apply_gains(awb);
        }
        awb->state = 4;
        break;
    case 2:
        ct_to_gain(awb, awb->ct_mwb, &awb->out_r, &awb->out_b);
        awb->ct = (uint16_t)awb->ct_mwb;
        check_and_norm_gains(awb);
        apply_gains(awb);
        awb->state = 4;
        break;
    case 5:
        awb->state = 0;
        break;
    default:
        break;
    }
    return 0;
}

int AwbRelease(void *h)
{
    free(h);
    return 0;
}

/* ---- API Setters & Getters ---- */

static void set_user_extra_area(struct awb_ctx *awb, const void *data)
{
    const uint8_t *b = data;
    memcpy(&awb->extra_lt_en, b, 4);
    for (int k = 0; k < 4; k++) {
        const uint8_t *e = b + 4 + k * 12;
        struct awb_user_entry *u = &awb->user_area[k];
        memcpy(&u->wr_gain, e + 0, 2);
        memcpy(&u->wb_gain, e + 2, 2);
        u->area_size = e[4];
        memcpy(&u->exclude, e + 8, 4);

        if (u->wr_gain >= 0x100 && u->wr_gain < 0x2000 &&
            u->wb_gain >= 0x100 && u->wb_gain < 0x2000 &&
            u->area_size >= 1 && u->area_size <= 32) {
            int32_t cx, cy;
            rb_gain_to_xy(u->wr_gain, u->wb_gain, &cx, &cy);
            int32_t h = u->area_size >> 1;
            int32_t o = u->area_size & 1;
            int32_t xlo = cx - h - o; if (xlo < 0) xlo = 0;
            int32_t xhi = cx + h;
            int32_t ylo = cy - h;     if (ylo < 0) ylo = 0;
            int32_t yhi = cy + h + o;
            u->poly.pt[0] = xlo; u->poly.pt[1] = yhi;
            u->poly.pt[2] = xlo; u->poly.pt[3] = ylo;
            u->poly.pt[4] = xhi; u->poly.pt[5] = ylo;
            u->poly.pt[6] = xhi; u->poly.pt[7] = yhi;
            u->valid = 1;
        } else {
            for (int p = 0; p < 8; p++)
                u->poly.pt[p] = 1;
            u->valid = 0;
        }
    }
}

static void get_user_extra_area(const struct awb_ctx *awb, void *data)
{
    uint8_t *b = data;
    memcpy(b, &awb->extra_lt_en, 4);
    for (int k = 0; k < 4; k++) {
        uint8_t *e = b + 4 + k * 12;
        const struct awb_user_entry *u = &awb->user_area[k];
        memcpy(e + 0, &u->wr_gain, 2);
        memcpy(e + 2, &u->wb_gain, 2);
        e[4] = u->area_size;
        memcpy(e + 8, &u->exclude, 4);
    }
}

static int set_golden_light_area(struct awb_ctx *awb, const void *data)
{
    const uint16_t *u = data;
    uint16_t first = u[0], last = u[1];
    if (first >= 10 || last >= 10 || first > last)
        return -1;

    uint16_t x0[10], y0[10], w[10], h[10];
    for (int i = 0; i < 10; i++) {
        x0[i] = u[2 + i * 4 + 0];
        y0[i] = u[2 + i * 4 + 1];
        w[i]  = u[2 + i * 4 + 2];
        h[i]  = u[2 + i * 4 + 3];
        if (w[i] == 0 || h[i] == 0 || h[i] > y0[i])
            return -1;
    }
    for (int i = 5; i < 9; i++)
        if (x0[i] >= x0[i + 1])
            return -1;
    for (int i = 0; i < 5; i++)
        if (y0[i + 1] >= y0[i])
            return -1;

    struct awb_poly tmp[10];
    for (int i = 0; i < 10; i++) {
        int32_t x_hi = (int32_t)x0[i] + (int32_t)w[i];
        int32_t y_lo = (int32_t)y0[i] - (int32_t)h[i];
        tmp[i].pt[0] = x0[i]; tmp[i].pt[1] = y0[i];
        tmp[i].pt[2] = x0[i]; tmp[i].pt[3] = y_lo;
        tmp[i].pt[4] = x_hi;  tmp[i].pt[5] = y_lo;
        tmp[i].pt[6] = x_hi;  tmp[i].pt[7] = y0[i];
    }

    rebuild_light_gains(awb, tmp);
    memcpy(awb->golden_area, tmp, sizeof awb->golden_area);
    awb->active_area = awb->golden_area;
    init_cali_areas(awb);
    rebuild_hp_areas(awb);
    awb->first_area = first;
    awb->last_area  = last;
    return 0;
}

static void pack_light_areas(const struct awb_poly areas[10], uint16_t *dst)
{
    for (int i = 0; i < 10; i++) {
        int32_t x0 = areas[i].pt[0];
        int32_t y0 = areas[i].pt[1];
        dst[i * 4 + 0] = (uint16_t)x0;
        dst[i * 4 + 1] = (uint16_t)y0;
        dst[i * 4 + 2] = (uint16_t)(areas[i].pt[6] - x0);
        dst[i * 4 + 3] = (uint16_t)(y0 - areas[i].pt[3]);
    }
}

static int apply_unit_cali(struct awb_ctx *awb, void *data)
{
    if (!data)
        return 0xc;
    uint8_t *b = data;
    uint8_t ver = b[0];
    if (ver != 3 && ver != 4)
        return 0xd;

    uint32_t mode = b[0x1c];
    const uint8_t *gptr = (ver == 3) ? (b + 0x38) : (b + 0x30);
    uint16_t g[8];
    memcpy(g, gptr, sizeof g);
    /* g: [0]=g1_r, [1]=g1_b, [2]=g2_r, [3]=g2_b, [4]=u1_r, [5]=u1_b, [6]=u2_r, [7]=u2_b */
    if (mode == 2) {
        if (g[2] > g[0] || g[1] > g[3] || g[6] > g[4] || g[5] > g[7])
            return -1;
    }

    awb->cali_en   = 1;
    awb->cali_g1_r = g[0];
    awb->cali_g1_b = g[1];
    awb->cali_u1_r = g[4];
    awb->cali_u1_b = g[5];
    if (mode == 2) {
        awb->cali_g2_r = g[2];
        awb->cali_g2_b = g[3];
        awb->cali_u2_r = g[6];
        awb->cali_u2_b = g[7];
    } else {
        awb->cali_g2_r = awb->cali_g2_b = awb->cali_u2_r = awb->cali_u2_b = 1024;
    }
    awb->cali_mode = (uint16_t)mode;
    return init_cali_areas(awb);
}

int awb_api_set(struct awb_ctx *awb, int id, unsigned len, void *data)
{
    if (id == 0x240f) {
        if (!awb) return 6;
        return apply_unit_cali(awb, data);
    }
    uint8_t  *b = data;
    uint32_t *w = data;

    switch (id) {
    case 0x1802: {
        if (len != 0x5b8) return 0xe;
        if (!awb) return 6;

        awb->api_state = w[0];
        if (w[0] == 1) awb->state = 4;

        awb->api_mode = w[1];
        if (awb->api_state != 1)
            awb->state = (w[1] == 1 || w[1] == 2) ? w[1] : 0u;

        uint8_t sp = b[0x10];
        if (sp == 0) sp = 1;
        if (sp > 100) sp = 100;
        awb->conv_speed = sp;

        memcpy(&awb->mwb_r,  b + 0x08, 2);
        memcpy(&awb->mwb_gr, b + 0x0a, 2);
        memcpy(&awb->mwb_gb, b + 0x0c, 2);
        memcpy(&awb->mwb_b,  b + 0x0e, 2);

        uint16_t adv;
        memcpy(&adv, b + 0x18, 2);
        if (adv < 2) awb->adv_mode = adv;

        awb->conv_thd     = b[0x11];
        awb->conv_out_thd = b[0x12];
        awb->r_strength   = b[0x1c];
        awb->b_strength   = b[0x1d];

        if (w[5] < 4) awb->alg_mode = w[5];

        uint16_t lim[4];
        memcpy(lim, b + 0x1e, 8);
        for (int i = 0; i < 4; i++) {
            if (lim[i] > 0x1fff) lim[i] = 0x1fff;
            if (lim[i] < 0x100)  lim[i] = 0x100;
        }
        if (lim[0] >= lim[1] && lim[2] >= lim[3]) {
            awb->max_rg = lim[0];
            awb->min_rg = lim[1];
            awb->max_bg = lim[2];
            awb->min_bg = lim[3];
        }

        for (int lv = 0; lv < 18; lv++) {
            uint16_t row[10];
            memcpy(row, b + 0x026 + lv * 20, 20);
            for (int lt = 0; lt < 10; lt++) awb->lv_ct_wgt[lt][lv] = row[lt];
            memcpy(row, b + 0x18e + lv * 20, 20);
            for (int lt = 0; lt < 10; lt++) awb->prefer_r[lt][lv] = row[lt];
            memcpy(row, b + 0x2f6 + lv * 20, 20);
            for (int lt = 0; lt < 10; lt++) awb->prefer_b[lt][lv] = row[lt];
        }

        /* Clamp wp_weight [1..400] in-place in caller's buffer */
        for (int i = 0; i < 10; i++) {
            uint16_t v;
            memcpy(&v, b + 0x45e + i * 2, 2);
            if (v > 400) v = 400;
            if (v == 0)  v = 1;
            memcpy(b + 0x45e + i * 2, &v, 2);
            awb->wp_wgt[i] = v;
        }
        memcpy(awb->weight_win, b + 0x474, sizeof awb->weight_win);
        awb->force_upd = 1;
        return 0;
    }
    case 0x1803:
        if (len != 0x34) return 0xe;
        if (!awb) return 6;
        set_user_extra_area(awb, data);
        return 0;
    case 0x1804: {
        if (len != 0x2c) return 0xe;
        if (!awb) return 6;
        awb->mls_en = (w[0] != 0) ? 1u : 0u;
        uint8_t sens = b[4];
        if (sens > 10) sens = 10;
        if (sens == 0) sens = 1;
        awb->mls_sens = sens;
        uint8_t str = b[5];
        if (str > 100) str = 100;
        awb->mls_strength = str;
        for (int i = 0; i < 9; i++) {
            uint16_t c1, c2;
            memcpy(&c1, b + 0x06 + i * 2, 2);
            memcpy(&c2, b + 0x18 + i * 2, 2);
            awb->mls_ccm_lo[i] = c1 > 0x1fff ? 0x1fff : c1;
            awb->mls_ccm_hi[i] = c2 > 0x1fff ? 0x1fff : c2;
        }
        awb->mls_ccm_force = 1;
        return 0;
    }
    case 0x1806:
        if (len != 4) return 0xe;
        if (!awb) return 6;
        awb->ct_mwb = w[0];
        if (awb->api_state != 1 && awb->api_mode == 2)
            awb->state = 2;
        return 0;
    case 0x1807:
        if (len != 12) return 0xe;
        if (!awb) return 6;
        awb->dn_en        = w[0];
        awb->dn_bv_thd    = (int32_t)w[1];
        awb->dn_score_thd = w[2] > 2000 ? 2000 : w[2];
        return 0;
    case 0x1809:
        if (len != 12) return 0xe;
        if (!awb) return 6;
        awb->stab_en        = w[0];
        memcpy(&awb->stab_glb_thd,   b + 4, 2);
        memcpy(&awb->stab_cnt_thd,   b + 6, 2);
        memcpy(&awb->stab_force_thd, b + 8, 2);
        return 0;
    case 0x2c03:
        if (len != 0x54) return 0xe;
        if (!awb) return 6;
        return set_golden_light_area(awb, data);
    default:
        return 0xf;
    }
}

int awb_api_get(struct awb_ctx *awb, int id, unsigned len, void *data)
{
    uint8_t  *b = data;
    uint32_t *w = data;

    switch (id) {
    case 0x1801: {
        if (len != 0x18) return 0xe;
        if (!awb) return 6;
        w[0] = awb->converged;
        uint16_t g[5] = {
            (uint16_t)awb->applied_r, (uint16_t)awb->applied_gr,
            (uint16_t)awb->applied_gb, (uint16_t)awb->applied_b, awb->ct,
        };
        memcpy(b + 0x04, g, 10);
        b[0x0e] = awb->wp_idx;
        w[4]    = awb->mls_detected;
        b[0x14] = awb->mls_peak1;
        b[0x15] = awb->mls_peak2;
        return 0;
    }
    case 0x1802: {
        if (len != 0x5b8) return 0xe;
        if (!awb) return 6;
        w[0] = awb->api_state;
        w[1] = awb->api_mode;
        memcpy(b + 0x08, &awb->mwb_r,  2);
        memcpy(b + 0x0a, &awb->mwb_gr, 2);
        memcpy(b + 0x0c, &awb->mwb_gb, 2);
        memcpy(b + 0x0e, &awb->mwb_b,  2);
        b[0x10] = awb->conv_speed;
        b[0x11] = awb->conv_thd;
        b[0x12] = awb->conv_out_thd;
        w[5]    = (uint16_t)awb->alg_mode;
        w[6]    = (uint16_t)awb->adv_mode;
        b[0x1c] = awb->r_strength;
        b[0x1d] = awb->b_strength;
        uint16_t lim[4] = { awb->max_rg, awb->min_rg, awb->max_bg, awb->min_bg };
        memcpy(b + 0x1e, lim, 8);
        for (int lv = 0; lv < 18; lv++) {
            uint16_t row[10];
            for (int lt = 0; lt < 10; lt++) row[lt] = awb->lv_ct_wgt[lt][lv];
            memcpy(b + 0x026 + lv * 20, row, 20);
            for (int lt = 0; lt < 10; lt++) row[lt] = awb->prefer_r[lt][lv];
            memcpy(b + 0x18e + lv * 20, row, 20);
            for (int lt = 0; lt < 10; lt++) row[lt] = awb->prefer_b[lt][lv];
            memcpy(b + 0x2f6 + lv * 20, row, 20);
        }
        memcpy(b + 0x45e, awb->wp_wgt, 20);
        memcpy(b + 0x474, awb->weight_win, sizeof awb->weight_win);
        return 0;
    }
    case 0x1803:
        if (len != 0x34) return 0xe;
        if (!awb) return 6;
        get_user_extra_area(awb, data);
        return 0;
    case 0x1804:
        if (len != 0x2c) return 0xe;
        if (!awb) return 6;
        if (!data) return 0xc;
        w[0] = awb->mls_en;
        b[4] = awb->mls_sens;
        b[5] = awb->mls_strength;
        memcpy(b + 0x06, awb->mls_ccm_lo, 18);
        memcpy(b + 0x18, awb->mls_ccm_hi, 18);
        return 0;
    case 0x1806:
        if (len != 4) return 0xe;
        if (!awb) return 6;
        w[0] = awb->ct_mwb;
        return 0;
    case 0x1807:
        if (len != 12) return 0xe;
        if (!awb) return 6;
        w[0] = awb->dn_en;
        w[1] = (uint32_t)awb->dn_bv_thd;
        w[2] = awb->dn_score_thd;
        return 0;
    case 0x1808:
        if (len != 12) return 0xe;
        if (!awb) return 6;
        w[1] = awb->dn_n2d;
        w[2] = awb->dn_score;
        return 0;
    case 0x1809:
        if (len != 12) return 0xe;
        if (!awb) return 6;
        w[0] = awb->stab_en;
        memcpy(b + 4, &awb->stab_glb_thd,   2);
        memcpy(b + 6, &awb->stab_cnt_thd,   2);
        memcpy(b + 8, &awb->stab_force_thd, 2);
        memset(b + 10, 0, 2);
        return 0;
    case 0x2c03: {
        if (len != 0x54) return 0xe;
        if (!awb) return 6;
        uint16_t *u = data;
        u[0] = awb->first_area;
        u[1] = awb->last_area;
        pack_light_areas(awb->golden_area, u + 2);
        return 0;
    }
    case 0x2c04: {
        if (len != 0x5a04) return 0xe;
        if (!awb || !data) return 6;
        uint16_t sx = awb->step_x ? awb->step_x : 1u;
        uint16_t sy = awb->step_y ? awb->step_y : 1u;
        uint16_t nw = (uint16_t)(128u / sx);
        if (nw > 64) nw = 64;
        uint16_t nh = (uint16_t)(90u / sy);
        uint16_t *u = data;
        u[0] = nw;
        u[1] = nh;
        uint16_t *xp = u + 2;
        uint16_t *yp = u + 2 + 5760;
        const uint8_t *avgs = (awb->in && awb->in->avgs) ? awb->in->avgs : NULL;
        unsigned out_i = 0;
        for (unsigned r = 0; r < nh; r++) {
            unsigned idx = r * sy * 128u;
            for (unsigned c = 0; c < nw; c++, idx += sx, out_i++) {
                uint16_t ox = 0, oy = 0;
                if (avgs) {
                    uint8_t rv = avgs[idx * 3 + 0];
                    uint8_t gv = avgs[idx * 3 + 1];
                    uint8_t bv = avgs[idx * 3 + 2];
                    if (rv < awb->lum_max && rv > awb->lum_min &&
                        gv < awb->lum_max && gv > awb->lum_min &&
                        bv < awb->lum_max && bv > awb->lum_min && gv != 0) {
                        uint32_t dg = div_g_scale(gv);
                        ox = (uint16_t)((dg * rv) >> 8);
                        oy = (uint16_t)((dg * bv) >> 8);
                    }
                }
                xp[out_i] = ox;
                yp[out_i] = oy;
            }
        }
        return 0;
    }
    case 0x2c05:
        if (len != 0x8700) return 0xe;
        if (!awb) return 6;
        if (awb->in && awb->in->avgs)
            memcpy(data, awb->in->avgs, 0x8700);
        return 0;
    case 0x2c06:
        if (len != 0x50) return 0xe;
        if (!awb) return 6;
        pack_light_areas(awb->cali_area, data);
        return 0;
    default:
        return 0xf;
    }
}
