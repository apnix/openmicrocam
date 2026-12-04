/* libispalgo: contrast-detection Auto Focus (AF) — HW defaults, accumulators, OneShot, Continuous, API. */
#include <stdlib.h>
#include <string.h>
#include "af.h"

/* External hardware setters provided by libmi_isp (or test harness). */
extern int MI_ISP_CUS3A_SetAFRoiMode(int dev, int chn, void *p);
extern int MI_ISP_CUS3A_SetAFWindow(int dev, int chn, void *p);
extern int MI_ISP_CUS3A_SetAFFilter(int dev, int chn, void *p);
extern int MI_ISP_CUS3A_SetAFFilterSq(int dev, int chn, void *p);
extern int MI_ISP_CUS3A_SetAFYParam(int dev, int chn, void *p);
extern int MI_ISP_CUS3A_SetAFSource(int dev, int chn, void *p);
extern int MI_ISP_CUS3A_SetAFPreFilter(int dev, int chn, void *p);
extern int MI_ISP_CUS3A_SetAFYMap(int dev, int chn, void *p);
extern int MI_ISP_CUS3A_SetAFLdg(int dev, int chn, void *p);

/* ---- Motor Helpers ---- */

static void motor_update_status(struct af_ctx *af)
{
    uint16_t pos = af->cur_pos;
    if (pos < af->motor.min_pos) {
        af->in_range    = 0;
        af->at_boundary = (pos == af->motor.max_pos) ? 1u : 0u;
    } else {
        af->in_range    = (pos <= af->motor.max_pos) ? 1u : 0u;
        af->at_boundary = (pos == af->motor.min_pos || pos == af->motor.max_pos) ? 1u : 0u;
    }
}

static void motor_update_hist(struct af_ctx *af)
{
    af->hist_pos[3] = af->hist_pos[2];
    af->hist_pos[2] = af->hist_pos[1];
    af->hist_pos[1] = af->hist_pos[0];
    af->hist_pos[0] = af->cur_pos;
}

static void motor_update_ever(struct af_ctx *af)
{
    if (af->cur_pos < af->ever_min) af->ever_min = af->cur_pos;
    if (af->cur_pos > af->ever_max) af->ever_max = af->cur_pos;
}

static void motor_reset_ever(struct af_ctx *af)
{
    af->ever_min = af->motor.max_pos;
    af->ever_max = af->motor.min_pos;
}

static void motor_move_dir_step(struct af_ctx *af)
{
    uint32_t st = af->step;
    if (st >= af->motor.max_step)
        st = af->motor.max_step;
    int32_t dst = (int32_t)af->cur_pos + (int32_t)af->dir * (int32_t)st;
    if (dst < (int32_t)af->motor.min_pos) dst = af->motor.min_pos;
    if (dst > (int32_t)af->motor.max_pos) dst = af->motor.max_pos;
    af->next_pos = (uint16_t)dst;
}

static void motor_move_to(struct af_ctx *af, uint16_t target, uint16_t max_step)
{
    int32_t cur = af->cur_pos;
    int32_t dir = (cur < (int32_t)target) ? 1 : -1;
    int32_t d   = (int32_t)target - cur;
    if (d < 0) d = -d;
    uint32_t st = (uint32_t)d & 0xffffu;
    if (st >= max_step) st = max_step;
    int32_t dst = cur + dir * (int32_t)st;
    if (dst < (int32_t)af->motor.min_pos) dst = af->motor.min_pos;
    if (dst > (int32_t)af->motor.max_pos) dst = af->motor.max_pos;
    af->next_pos = (uint16_t)dst;
}

/* ---- Accumulators ---- */

static const uint32_t *acc_win_ptr(const struct af_ctx *af, int32_t sel)
{
    if (sel >= 1 && sel <= 4)
        return af->acc_win[sel];
    return af->acc_win[0];
}

static const uint32_t *acc_hist_ptr(const struct af_ctx *af, int32_t sel)
{
    if (sel >= 1 && sel <= 3)
        return af->hist_one[sel];
    return af->hist_one[0];
}

static uint32_t read_u40_shr8(const uint8_t *p)
{
    return (uint32_t)p[1] | ((uint32_t)p[2] << 8) | ((uint32_t)p[3] << 16) | ((uint32_t)p[4] << 24);
}

static void acc_update_all(struct af_ctx *af)
{
    uint32_t ny = af->acc_wgt.win_y;
    uint32_t nx = af->acc_wgt.win_x;
    if (!ny || !nx || !af->in || !af->in->stats)
        return;

    const uint8_t *base = af->in->stats;
    for (uint32_t r = 0; r < ny; r++) {
        const uint8_t *rec = base + r * 0x1c0u;
        for (uint32_t c = 0; c < nx; c++) {
            uint32_t k = ((r & 0xfu) * 16u + c) & 0xffu;
            af->acc_win[0][k] = read_u40_shr8(rec + 0x000 + c * 5u);
            af->acc_win[1][k] = read_u40_shr8(rec + 0x050 + c * 5u);
            af->acc_win[4][k] = read_u40_shr8(rec + 0x0a0 + c * 5u);
            af->acc_win[2][k] = read_u40_shr8(rec + 0x0f0 + c * 5u);
            af->acc_win[3][k] = read_u40_shr8(rec + 0x140 + c * 5u);
            const uint8_t *ys = rec + 0x190 + c * 4u;
            af->acc_ysat[k] = (uint32_t)ys[0] | ((uint32_t)ys[1] << 8) | ((uint32_t)ys[2] << 16);
        }
    }
}

static void acc_update_one(struct af_ctx *af)
{
    uint64_t sum[5] = { 0, 0, 0, 0, 0 };
    uint32_t ny = af->acc_wgt.win_y;
    uint32_t nx = af->acc_wgt.win_x;

    if (ny != 0) {
        uint16_t wsum = 0;
        for (uint32_t r = 0; r < ny; r++) {
            if (nx == 0)
                continue;
            if (af->acc_wgt.equal_en == 1) {
                for (uint32_t c = 0; c < nx; c++) {
                    uint32_t k = ((r * 16u) + c) & 0xffu;
                    for (int m = 0; m < 5; m++)
                        sum[m] += af->acc_win[m][k];
                }
                wsum = (uint16_t)(wsum + nx);
            } else {
                for (uint32_t c = 0; c < nx; c++) {
                    uint32_t k = ((r * 16u) + c) & 0xffu;
                    uint32_t w = af->acc_wgt.win_wgt[k];
                    wsum = (uint16_t)(wsum + w);
                    for (int m = 0; m < 5; m++)
                        sum[m] += (uint32_t)(af->acc_win[m][k] * w);
                }
            }
        }
        uint32_t div = wsum ? wsum : 1u;
        for (int m = 0; m < 5; m++)
            af->one_val[m] = sum[m] / div;
    } else {
        for (int m = 0; m < 5; m++)
            af->one_val[m] = 0;
    }

    if (af->acc_wgt.iirh_blend_en != 0) {
        uint64_t a = af->acc_wgt.blend_iirl;
        uint64_t b = af->acc_wgt.blend_sblv;
        uint64_t c = af->acc_wgt.blend_sblh;
        uint64_t v1 = (a * af->one_val[0] + (256u - a) * af->one_val[1] + 128u) >> 8;
        uint64_t v2 = (b * v1             + (256u - b) * af->one_val[2] + 128u) >> 8;
        af->one_val[0] = (c * v2          + (256u - c) * af->one_val[3] + 128u) >> 8;
    }
}

static void acc_update_pre_snap(struct af_ctx *af, int32_t sel)
{
    const uint32_t *src = acc_win_ptr(af, sel);
    af->pre_sel = sel;
    uint32_t ny = af->acc_wgt.win_y, nx = af->acc_wgt.win_x;
    for (uint32_t r = 0; r < ny; r++) {
        for (uint32_t c = 0; c < nx; c++) {
            uint32_t k = ((r & 0xfu) * 16u + c) & 0xffu;
            af->pre_luma[k] = af->acc_win[4][k];
            af->pre_af[k]   = src[k];
        }
    }
}

static void acc_reset_pre_snap(struct af_ctx *af)
{
    af->pre_sel = -1;
    uint32_t ny = af->acc_wgt.win_y, nx = af->acc_wgt.win_x;
    for (uint32_t r = 0; r < ny; r++) {
        for (uint32_t c = 0; c < nx; c++) {
            uint32_t k = ((r & 0xfu) * 16u + c) & 0xffu;
            af->pre_luma[k] = 0;
            af->pre_af[k]   = 0;
        }
    }
}

static void acc_update_focus_snap(struct af_ctx *af, int32_t sel)
{
    const uint32_t *src = acc_win_ptr(af, sel);
    af->focus_sel = sel;
    uint32_t ny = af->acc_wgt.win_y, nx = af->acc_wgt.win_x;
    for (uint32_t r = 0; r < ny; r++) {
        for (uint32_t c = 0; c < nx; c++) {
            uint32_t k = ((r & 0xfu) * 16u + c) & 0xffu;
            af->focus_luma[k] = af->acc_win[4][k];
            af->focus_af[k]   = src[k];
        }
    }
}

static void acc_reset_focus_snap(struct af_ctx *af)
{
    af->focus_sel = -1;
    uint32_t ny = af->acc_wgt.win_y, nx = af->acc_wgt.win_x;
    for (uint32_t r = 0; r < ny; r++) {
        for (uint32_t c = 0; c < nx; c++) {
            uint32_t k = ((r & 0xfu) * 16u + c) & 0xffu;
            af->focus_luma[k] = 0;
            af->focus_af[k]   = 0;
        }
    }
}

static void acc_update_hist_one(struct af_ctx *af)
{
    for (int m = 0; m < 4; m++) {
        memmove(&af->hist_one[m][1], &af->hist_one[m][0], 12);
        af->hist_one[m][0] = (uint32_t)af->one_val[m];
    }
}

static void acc_reset_hist_one(struct af_ctx *af)
{
    memset(af->hist_one, 0, sizeof af->hist_one);
}

static void acc_update_local_one(struct af_ctx *af, int32_t sel)
{
    const uint32_t *h = acc_hist_ptr(af, sel);
    uint32_t v = h[0], vp = h[1];
    if (af->loc_new_max == 1) {
        af->loc_after_max = v;
        af->loc_after_pos = af->hist_pos[1];
        af->loc_new_max   = 0;
    }
    if (v > af->loc_max) {
        af->loc_max        = v;
        af->loc_max_pos    = af->hist_pos[1];
        af->loc_before_max = vp;
        af->loc_before_pos = af->hist_pos[2];
        af->loc_new_max    = 1;
    }
    if (v < af->loc_min)
        af->loc_min = v;
    if (v > af->loc_fake_max)
        af->loc_fake_max = v;
}

static void acc_reset_local_one(struct af_ctx *af)
{
    uint16_t mn = af->motor.min_pos;
    af->loc_sel        = -1;
    af->loc_max        = 0;
    af->loc_max_pos    = mn;
    af->loc_before_max = 0;
    af->loc_before_pos = mn;
    af->loc_after_max  = 0;
    af->loc_after_pos  = mn;
    af->loc_new_max    = 0;
    af->loc_min        = 0xffffffffu;
    af->loc_fake_max   = 0;
}

static void af_trigger(struct af_ctx *af)
{
    af->os_at_min     = 0;
    af->os_swept      = 0;
    af->cur_unstable  = 0;
    af->ever_unstable = 0;
    af->stable_cnt    = 0;
    acc_reset_pre_snap(af);
    acc_reset_focus_snap(af);
    acc_reset_hist_one(af);
    acc_reset_local_one(af);
    af->focus_done     = 0;
    af->prev_fsm_state = af->fsm_state;
    af->fsm_state      = 3;
}

/* ---- Continuous & OneShot Algorithms ---- */

static int acc_check_unstable(const struct af_ctx *af, const uint32_t *cur, const uint32_t *ref,
                              uint32_t diff_pct, uint32_t cnt_pct)
{
    uint32_t ny = af->acc_wgt.win_y;
    uint32_t nx = af->acc_wgt.win_x;
    if (ny == 0)
        return 0;

    uint32_t changed = 0;
    for (uint32_t r = 0; r < ny; r++) {
        for (uint32_t c = 0; c < nx; c++) {
            uint32_t k = ((r & 0xfu) * 16u + c) & 0xffu;
            uint32_t a = cur[k], b = ref[k];
            uint32_t diff = a >= b ? a - b : b - a;
            uint32_t mx   = a >= b ? a : b;
            uint64_t thr  = ((uint64_t)mx * (uint64_t)diff_pct) / 100ULL;
            if ((thr >> 32) == 0 && (uint32_t)thr < diff)
                changed++;
        }
    }
    uint32_t total = ny * nx;
    return changed > (cnt_pct * total) / 100u;
}

static int check_scene(struct af_ctx *af)
{
    uint32_t p1 = af->hist_pos[1], p2 = af->hist_pos[2];
    uint32_t delta = p1 >= p2 ? p1 - p2 : p2 - p1;
    const uint32_t *pre_ptr   = acc_win_ptr(af, (int32_t)af->scene.pre_sel);
    const uint32_t *focus_ptr = acc_win_ptr(af, (int32_t)af->scene.focus_sel);

    int unstable;
    if (af->focus_sel == (int32_t)af->scene.focus_sel) {
        uint32_t ae_d = af->scene.focus_ae_diff > 99 ? 99 : af->scene.focus_ae_diff;
        uint32_t ae_c = af->scene.focus_ae_cnt  > 99 ? 99 : af->scene.focus_ae_cnt;
        uint32_t af_d = af->scene.focus_af_diff > 99 ? 99 : af->scene.focus_af_diff;
        uint32_t af_c = af->scene.focus_af_cnt  > 99 ? 99 : af->scene.focus_af_cnt;
        int u1 = acc_check_unstable(af, af->acc_win[4], af->focus_luma, ae_d, ae_c);
        int u2 = acc_check_unstable(af, focus_ptr,      af->focus_af,   af_d, af_c);
        unstable = u1 | u2;
    } else {
        uint32_t ae_d = delta * af->scene.pre_ae_diff_slp + af->scene.pre_ae_diff_oft;
        uint32_t ae_c = delta * af->scene.pre_ae_cnt_slp  + af->scene.pre_ae_cnt_oft;
        uint32_t af_d = delta * af->scene.pre_af_diff_slp + af->scene.pre_af_diff_oft;
        uint32_t af_c = delta * af->scene.pre_af_cnt_slp  + af->scene.pre_af_cnt_oft;
        if (ae_d > 99) ae_d = 99;
        if (ae_c > 99) ae_c = 99;
        if (af_d > 99) af_d = 99;
        if (af_c > 99) af_c = 99;
        int u1 = acc_check_unstable(af, af->acc_win[4], af->pre_luma, ae_d, ae_c);
        int u2 = acc_check_unstable(af, pre_ptr,        af->pre_af,   af_d, af_c);
        unstable = u1 | u2;
    }

    acc_update_pre_snap(af, (int32_t)af->scene.pre_sel);
    af->cur_unstable = unstable ? 1u : 0u;
    if (unstable) {
        af->ever_unstable = 1;
        af->stable_cnt    = 0;
        acc_reset_focus_snap(af);
        if (af->fsm_state != 2) {
            af->prev_fsm_state = af->fsm_state;
            af->fsm_state      = 2;
        }
    } else {
        af->stable_cnt++;
    }

    if (af->ever_unstable == 1 && af->stable_cnt == af->scene.stable_cnt_th) {
        af->ever_unstable = 0;
        return 1;
    }
    return 0;
}

static void fsm_search_start(struct af_ctx *af)
{
    uint32_t v0 = acc_hist_ptr(af, (int32_t)af->search_start.acc_sel)[0];
    motor_reset_ever(af);
    acc_reset_local_one(af);
    af->ratio_minmax  = 0;
    af->ratio_start   = 0;
    af->ratio_now     = 0;
    af->ratio_nowfake = 0;
    af->ratio_peak_th = 0;
    af->hill_type     = 0;
    af->inc_cnt       = 0;
    af->dec_cnt       = 0;
    af->ever_rev      = 0;
    af->peak_found    = 0;

    af->dir  = (af->cur_pos < af->search_start.dir_pos_th) ? 1 : -1;
    af->step = af->search_start.step;
    acc_update_local_one(af, (int32_t)af->search_start.acc_sel);

    af->start_acc      = v0;
    af->start_pos      = af->hist_pos[1];
    af->prev_fsm_state = af->fsm_state;
    af->fsm_state      = 4;
}

static void calc_acc_ratios(struct af_ctx *af)
{
    uint32_t now = acc_hist_ptr(af, (int32_t)af->search_start.acc_sel)[0];
    uint32_t mx  = af->loc_max;
    if (mx != 0) {
        af->ratio_minmax = (uint8_t)(((uint64_t)(mx - af->loc_min)   * 100ULL) / mx);
        af->ratio_start  = (uint8_t)(((uint64_t)(mx - af->start_acc) * 100ULL) / mx);
        af->ratio_now    = (uint8_t)(((uint64_t)(mx - now)           * 100ULL) / mx);
    }
    if (af->loc_fake_max != 0)
        af->ratio_nowfake = (uint8_t)(((uint64_t)(af->loc_fake_max - now) * 100ULL) / af->loc_fake_max);

    uint32_t range = (uint32_t)(af->motor.max_pos - af->motor.min_pos) & 0xffffu;
    uint32_t swept = (uint32_t)(af->ever_max - af->ever_min) & 0xffffu;
    int32_t slope_term = range ? ((int32_t)(range - swept) * (int32_t)af->search.minmax_slp) / (int32_t)range : 0;
    int32_t th = slope_term + (int32_t)af->search.minmax_oft + (int32_t)af->speed_class;
    if (th < 0)  th = 0;
    if (th > 99) th = 99;
    af->ratio_peak_th = (uint8_t)th;
}

static void fsm_search(struct af_ctx *af)
{
    acc_update_local_one(af, (int32_t)af->search_start.acc_sel);
    calc_acc_ratios(af);

    /* Up/down hill status */
    const uint32_t *h = acc_hist_ptr(af, (int32_t)af->search_start.acc_sel);
    if (h[0] < h[1]) {
        af->hill_type = 1;
        af->dec_cnt++;
        af->inc_cnt = 0;
    } else if (h[0] > h[1]) {
        af->dec_cnt = 0;
        if (h[0] >= af->loc_max) {
            af->hill_type = 2;
            af->inc_cnt++;
        }
    }

    int is_peak = (af->ratio_minmax >= af->ratio_peak_th) &&
                  (af->ratio_start != 0 || af->ever_rev == 1) &&
                  ((uint32_t)af->dec_cnt >= (uint32_t)af->search.dec_cnt_peak + af->speed_class ||
                   af->ratio_nowfake >= af->search.nowfake_peak);
    int all_done = (!is_peak && af->ever_rev == 1 && af->at_boundary == 1);

    if (is_peak || all_done) {
        if (is_peak)
            af->peak_found = 1;
        af->prev_fsm_state = af->fsm_state;
        af->fsm_state      = 5;

        uint32_t half = af->step > 3 ? (af->step >> 1) : 1u;
        uint32_t pk   = af->loc_max_pos;
        if (af->cur_pos < pk) {
            uint32_t tgt = pk + half;
            if (tgt > af->motor.max_pos) tgt = af->motor.max_pos;
            af->approach_pos = (uint16_t)tgt;
        } else {
            int32_t tgt = (int32_t)pk - (int32_t)half;
            if (tgt < (int32_t)af->motor.min_pos) tgt = af->motor.min_pos;
            af->approach_pos = (uint16_t)tgt;
        }
        acc_reset_local_one(af);
        acc_update_local_one(af, (int32_t)af->scene.focus_sel);
        motor_move_to(af, af->approach_pos, (uint16_t)half);
        return;
    }

    /* Wrong-direction check (only while not yet reversed) */
    if (af->ever_rev == 0) {
        int wrong = ((uint32_t)af->dec_cnt >= (uint32_t)af->search.dec_cnt_wrong + af->speed_class) ||
                    (af->ratio_nowfake >= af->search.nowfake_wrong) ||
                    (af->cur_pos == af->motor.max_pos && af->dir == 1) ||
                    (af->cur_pos == af->motor.min_pos && af->dir == -1);
        if (wrong) {
            af->ever_rev     = 1;
            af->dir          = (int8_t)(-af->dir);
            af->loc_fake_max = 0;
        }
    }
    motor_move_dir_step(af);
}

static void fsm_focused(struct af_ctx *af)
{
    acc_update_local_one(af, (int32_t)af->scene.focus_sel);
    uint16_t tgt = af->approach_pos;
    if (af->cur_pos == tgt) {
        uint16_t pk = af->loc_max_pos;
        if (af->cur_pos == pk) {
            if (af->settle_cnt != 0) {
                af->settle_cnt--;
                return;
            }
            af->settle_cnt = 2;
            acc_update_focus_snap(af, (int32_t)af->scene.focus_sel);
            af->prev_fsm_state = af->fsm_state;
            af->fsm_state      = 6;
            return;
        }
        af->approach_pos = pk;
        tgt = pk;
    }
    uint16_t half = af->step > 3 ? (af->step >> 1) : 1u;
    motor_move_to(af, tgt, half);
}

static void algo_continuous(struct af_ctx *af)
{
    if (af->in_range == 0) {
        uint16_t pos = af->cur_pos;
        if (pos < af->motor.min_pos)      pos = af->motor.min_pos;
        else if (pos > af->motor.max_pos) pos = af->motor.max_pos;
        motor_move_to(af, pos, af->motor.max_step);
        return;
    }
    if (af->cur_pos != af->next_pos) {
        motor_move_to(af, af->next_pos, af->motor.max_step);
        return;
    }

    acc_update_hist_one(af);
    if (check_scene(af) == 1) {
        af->focus_done     = 0;
        af->prev_fsm_state = af->fsm_state;
        af->fsm_state      = 3;
        fsm_search_start(af);
        return;
    }

    switch (af->fsm_state) {
    case 2:
        af->step = 0;
        break;
    case 3:
        fsm_search_start(af);
        break;
    case 4:
        fsm_search(af);
        break;
    case 5:
        fsm_focused(af);
        break;
    case 6:
    case 7:
        af->focus_done = 1;
        af->step       = 0;
        break;
    default:
        break;
    }
}

static void algo_oneshot(struct af_ctx *af)
{
    if (af->os_at_min == 0) {
        if (af->cur_pos != af->motor.min_pos) {
            motor_move_to(af, af->motor.min_pos, af->motor.max_step);
            return;
        }
        af->os_at_min = 1;
        acc_reset_hist_one(af);
        acc_reset_local_one(af);
    }
    if (af->os_swept == 0) {
        if (af->cur_pos != af->motor.max_pos) {
            acc_update_hist_one(af);
            acc_update_local_one(af, (int32_t)af->oneshot.acc_sel);
            af->dir  = 1;
            af->step = af->oneshot.motor_step;
            motor_move_dir_step(af);
            return;
        }
        af->focus_done = 1;
        af->os_swept   = 1;
    }
    if (af->cur_pos != af->loc_max_pos)
        motor_move_to(af, af->loc_max_pos, af->motor.max_step);
}

/* ---- HW Setters (0x1c01..0x1c09) ---- */

static int hw_set_win(struct af_ctx *af, const void *data)
{
    memcpy(af->hw_win, data, sizeof af->hw_win);
    for (int i = 0; i < 16; i++) {
        struct { uint8_t idx; uint8_t pad[3]; uint32_t sx, sy, ex, ey; } w;
        memset(&w, 0, sizeof w);
        w.idx = (uint8_t)i;
        w.sx  = af->hw_win[i].sx;
        w.sy  = af->hw_win[i].sy;
        w.ex  = af->hw_win[i].ex;
        w.ey  = af->hw_win[i].ey;
        if (MI_ISP_CUS3A_SetAFWindow((int)af->dev, (int)af->chn, &w) != 0)
            return -1;
    }
    return 0;
}

static void init_hw_defaults(struct af_ctx *af)
{
    /* 0x1c01 ROI mode */
    af->hw_roi.mode        = 0;
    af->hw_roi.vert_blocks = 1;

    /* 0x1c02 4x4 window grid */
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 4; c++) {
            struct af_hw_win_rect *w = &af->hw_win[r * 4 + c];
            w->sx = (uint16_t)(c * 256);
            w->sy = (uint16_t)(r * 256);
            w->ex = (uint16_t)(c * 256 + 255);
            w->ey = (uint16_t)(r * 256 + 255);
        }
    }

    /* 0x1c03 Filter attr (84 bytes) */
    static const uint16_t def_filter[42] = {
        0x0025, 0x0000, 0x0225, 0x00eb, 0x0031, 0x0000, 0x03ff, 0x0000, 0x03ff,
        0x0013, 0x0000, 0x0213, 0x00fa, 0x003b, 0x0000, 0x03ff, 0x0000, 0x03ff,
        0x0001, 0x0025, 0x0000, 0x0225, 0x0019, 0x001c,
        0x0001, 0x0020, 0x0000, 0x0220, 0x00a9, 0x0000,
        0x0001, 0x0013, 0x0000, 0x0213, 0x00c9, 0x0024,
        0x0001, 0x0011, 0x0000, 0x0211, 0x00db, 0x001e,
    };
    memcpy(af->hw_filter, def_filter, sizeof def_filter);

    /* 0x1c04 FilterSq (52 bytes) */
    static const uint8_t def_sq[52] = {
        0x00, 0x00, 0xff, 0x03,
        0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x06, 0x07, 0x07, 0x06, 0x06, 0x06,
        0x07, 0x06, 0x06, 0x07, 0x06, 0x06, 0x00, 0x00,
        0x20, 0x00, 0x20, 0x01, 0x20, 0x03, 0x80, 0x04,
        0x20, 0x06, 0x00, 0x08, 0x80, 0x0c, 0x20, 0x0f,
        0xff, 0x11, 0x7f, 0x18, 0x1f, 0x1c, 0xff, 0x1f,
    };
    memcpy(af->hw_filter_sq, def_sq, sizeof def_sq);

    /* 0x1c05 YParam (3 bytes + 0 pad) */
    af->hw_yparam[0] = 0x4c;
    af->hw_yparam[1] = 0x4b;
    af->hw_yparam[2] = 0x1d;
    af->hw_yparam[3] = 0;

    /* 0x1c06 Source */
    af->hw_source = 2;

    /* 0x1c07 PreFilter (12 zero bytes) */
    memset(af->hw_prefilter, 0, sizeof af->hw_prefilter);

    /* 0x1c08 YMap (28 bytes) */
    static const uint8_t def_ymap[28] = {
        0x00, 0x00, 0x04, 0x04, 0x04, 0x04, 0x06, 0x07, 0x08, 0x09,
        0x00, 0x00, 0x48, 0x00, 0x87, 0x00, 0xb7, 0x00, 0xde, 0x00,
        0x54, 0x01, 0xf5, 0x01, 0xd2, 0x02, 0xff, 0x03,
    };
    memcpy(af->hw_ymap, def_ymap, sizeof def_ymap);

    /* 0x1c09 Ldg (40 bytes) */
    static const uint8_t def_ldg[40] = {
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x2c, 0x01,
        0xff, 0x03, 0xff, 0x03, 0xff, 0x03, 0xff, 0x03,
        0xff, 0xff, 0x28, 0x28, 0x28, 0x28, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    };
    memcpy(af->hw_ldg, def_ldg, sizeof def_ldg);

    /* Push all 9 defaults to libmi_isp */
    MI_ISP_CUS3A_SetAFRoiMode((int)af->dev, (int)af->chn, &af->hw_roi);
    hw_set_win(af, af->hw_win);
    MI_ISP_CUS3A_SetAFFilter((int)af->dev, (int)af->chn, af->hw_filter);
    MI_ISP_CUS3A_SetAFFilterSq((int)af->dev, (int)af->chn, af->hw_filter_sq);
    MI_ISP_CUS3A_SetAFYParam((int)af->dev, (int)af->chn, af->hw_yparam);
    MI_ISP_CUS3A_SetAFSource((int)af->dev, (int)af->chn, &af->hw_source);
    MI_ISP_CUS3A_SetAFPreFilter((int)af->dev, (int)af->chn, af->hw_prefilter);
    MI_ISP_CUS3A_SetAFYMap((int)af->dev, (int)af->chn, af->hw_ymap);
    MI_ISP_CUS3A_SetAFLdg((int)af->dev, (int)af->chn, af->hw_ldg);
}

/* ---- Entry Points ---- */

void *AfInit(void *cfg, const af_init *p, const af_input *in, af_output *out)
{
    (void)cfg;
    struct af_ctx *af = calloc(1, sizeof *af);
    if (!af)
        return NULL;

    af->init_p = p;
    af->in     = in;
    af->out    = out;
    if (p) {
        af->dev = p->dev;
        af->chn = p->chn;
    }
    if (out) {
        out->change   = 0;
        out->next_pos = p ? p->cur_pos : 0;
    }

    init_hw_defaults(af);

    uint16_t min_p  = p ? (uint16_t)p->min_pos : 0;
    uint16_t max_p  = p ? (uint16_t)p->max_pos : 0;
    uint16_t one_s  = p ? (uint16_t)p->one     : 0;
    uint16_t rng_s  = p ? (uint16_t)p->range   : 0;
    uint16_t cur_p  = p ? (uint16_t)p->cur_pos : 0;

    af->focus_done = 0;
    af->info_pos   = 320;

    af->attr.state      = 0;
    af->attr.mode       = 0;
    af->attr.manual_pos = min_p;
    af->attr.algo       = 1;

    af->motor.min_pos  = 320;
    af->motor.max_pos  = 700;
    af->motor.min_step = one_s;
    af->motor.max_step = 50;

    af->acc_wgt.win_x         = 16;
    af->acc_wgt.win_y         = 1;
    af->acc_wgt.equal_en      = 1;
    memset(af->acc_wgt.win_wgt, 0xff, sizeof af->acc_wgt.win_wgt);
    af->acc_wgt.iirh_blend_en = 0;
    af->acc_wgt.blend_iirl    = 255;
    af->acc_wgt.blend_sblv    = 255;
    af->acc_wgt.blend_sblh    = 255;

    af->oneshot.acc_sel    = 2;
    af->oneshot.motor_step = 10;

    af->scene.pre_sel         = 0;
    af->scene.pre_ae_diff_oft = 20; af->scene.pre_ae_diff_slp = 5;
    af->scene.pre_ae_cnt_oft  = 20; af->scene.pre_ae_cnt_slp  = 0;
    af->scene.pre_af_diff_oft = 20; af->scene.pre_af_diff_slp = 0;
    af->scene.pre_af_cnt_oft  = 20; af->scene.pre_af_cnt_slp  = 0;
    af->scene.focus_sel       = 1;
    af->scene.focus_ae_diff   = 100; af->scene.focus_ae_cnt   = 20;
    af->scene.focus_af_diff   = 10;  af->scene.focus_af_cnt   = 20;
    af->scene.stable_cnt_th   = 15;

    af->search_start.step       = 10;
    af->search_start.dir_pos_th = 400;
    af->search_start.acc_sel    = 2;

    af->search.minmax_oft    = 1;
    af->search.minmax_slp    = 0;
    af->search.dec_cnt_peak  = 20;
    af->search.nowfake_peak  = 5;
    af->search.dec_cnt_wrong = 20;
    af->search.nowfake_wrong = 5;

    af->speed_class    = 0;
    af->start_delay    = 30;
    af->hw_min_pos     = min_p;
    af->hw_max_pos     = max_p;
    af->hw_min_step    = one_s;
    af->hw_max_step    = rng_s;
    af->cur_pos        = cur_p;
    af->next_pos       = cur_p;
    af->fsm_state      = 3;
    af->prev_fsm_state = 0;
    af->rate_x10       = 300;
    af->ever_min       = max_p;
    af->ever_max       = min_p;
    af->approach_pos   = min_p;
    af->step           = one_s;
    af->dir            = 1;
    af->in_range       = 0;
    af->at_boundary    = 0;

    acc_reset_pre_snap(af);
    acc_reset_focus_snap(af);
    acc_reset_hist_one(af);
    acc_reset_local_one(af);

    af->start_pos  = cur_p;
    af->settle_cnt = 2;
    return af;
}

int DoAf(void *h, const af_input *in, af_output *out)
{
    struct af_ctx *af = h;
    if (!af || !in || !out)
        return -1;

    af->in  = in;
    af->out = out;
    if (!in->debug || in->debug->enable == 0)
        return 0;

    if (af->start_delay != 0) {
        af->start_delay--;
        return 0;
    }

    af->dbg_level = (uint16_t)in->debug->level;
    af->cur_pos   = (uint16_t)in->cur_pos;
    af->rate_x10  = (uint16_t)(in->rate * 10u);
    int32_t sc    = 3 - (int32_t)(af->rate_x10 / 100u);
    if (sc < 0) sc = 0;
    if (sc > 2) sc = 2;
    af->speed_class = (uint8_t)sc;

    motor_update_status(af);
    motor_update_hist(af);
    motor_update_ever(af);
    acc_update_all(af);
    acc_update_one(af);

    af->info_pos = af->cur_pos;

    if (af->attr.state == 0) {
        if (af->attr.mode == 0) {
            if (af->attr.algo == 0)
                algo_oneshot(af);
            else if (af->attr.algo == 1)
                algo_continuous(af);
        } else if (af->attr.mode == 1) {
            af->next_pos = af->attr.manual_pos;
        }
    }

    out->change   = (af->cur_pos != af->next_pos) ? 1u : 0u;
    out->next_pos = af->next_pos;
    return 0;
}

int AfRelease(void *h)
{
    free(h);
    return 0;
}

/* ---- API Set & Get (0x1c01..0x1c09, 0x1c29..0x1c30) ---- */

static unsigned af_id_size(int id, int is_get)
{
    switch (id) {
    case 0x1c01: return 8;
    case 0x1c02: return 0x80;
    case 0x1c03: return 0x54;
    case 0x1c04: return 0x34;
    case 0x1c05: return 3;
    case 0x1c06: return 4;
    case 0x1c07: return 0x0c;
    case 0x1c08: return 0x1c;
    case 0x1c09: return 0x28;
    case 0x1c29: return 0x10;
    case 0x1c2a: return 8;
    case 0x1c2b: return 0x110;
    case 0x1c2c: return 8;
    case 0x1c2d: return 0x18;
    case 0x1c2e: return 8;
    case 0x1c2f: return 6;
    case 0x1c30: return is_get ? 8u : 0u;
    default:     return 0;
    }
}

int af_api_set(struct af_ctx *af, int id, unsigned len, void *data)
{
    unsigned want = af_id_size(id, 0);
    if (want == 0)
        return 0xf;
    if (len != want)
        return 0xe;
    if (!af) {
        if (data)
            memset(data, 0, len);
        return 6;
    }

    switch (id) {
    case 0x1c01:
        memcpy(&af->hw_roi, data, 8);
        return MI_ISP_CUS3A_SetAFRoiMode((int)af->dev, (int)af->chn, data);
    case 0x1c02:
        return hw_set_win(af, data);
    case 0x1c03:
        memcpy(af->hw_filter, data, 0x54);
        return MI_ISP_CUS3A_SetAFFilter((int)af->dev, (int)af->chn, data);
    case 0x1c04:
        memcpy(af->hw_filter_sq, data, 0x34);
        return MI_ISP_CUS3A_SetAFFilterSq((int)af->dev, (int)af->chn, data);
    case 0x1c05:
        memcpy(af->hw_yparam, data, 3);
        return MI_ISP_CUS3A_SetAFYParam((int)af->dev, (int)af->chn, data);
    case 0x1c06:
        memcpy(&af->hw_source, data, 4);
        return MI_ISP_CUS3A_SetAFSource((int)af->dev, (int)af->chn, data);
    case 0x1c07:
        memcpy(af->hw_prefilter, data, 0x0c);
        return MI_ISP_CUS3A_SetAFPreFilter((int)af->dev, (int)af->chn, data);
    case 0x1c08:
        memcpy(af->hw_ymap, data, 0x1c);
        return MI_ISP_CUS3A_SetAFYMap((int)af->dev, (int)af->chn, data);
    case 0x1c09:
        memcpy(af->hw_ldg, data, 0x28);
        return MI_ISP_CUS3A_SetAFLdg((int)af->dev, (int)af->chn, data);
    case 0x1c29: {
        struct af_attr_cfg a;
        memcpy(&a, data, sizeof a);
        if (a.mode == 1 && (a.manual_pos < af->motor.min_pos || a.manual_pos > af->motor.max_pos))
            return -1;
        af->attr = a;
        af_trigger(af);
        return 0;
    }
    case 0x1c2a: {
        struct af_motor_cfg m;
        memcpy(&m, data, sizeof m);
        if (m.min_pos < af->hw_min_pos || m.min_pos > af->hw_max_pos ||
            m.max_pos < af->hw_min_pos || m.max_pos > af->hw_max_pos || m.min_pos > m.max_pos)
            return -1;
        if (m.min_step < af->hw_min_step || m.min_step > af->hw_max_step ||
            m.max_step < af->hw_min_step || m.max_step > af->hw_max_step || m.min_step > m.max_step)
            return -1;
        af->motor = m;
        af_trigger(af);
        return 0;
    }
    case 0x1c2b: {
        const uint8_t *b = data;
        if (b[1] > 1 && (af->hw_roi.mode == 0 || af->hw_roi.vert_blocks < b[1]))
            return -1;
        memcpy(&af->acc_wgt, data, 0x110);
        af_trigger(af);
        return 0;
    }
    case 0x1c2c: {
        struct af_oneshot_cfg o;
        memcpy(&o, data, sizeof o);
        if (o.motor_step < af->motor.min_step || o.motor_step > af->motor.max_step)
            return -1;
        af->oneshot = o;
        if (af->attr.algo == 0)
            af_trigger(af);
        return 0;
    }
    case 0x1c2d:
        memcpy(&af->scene, data, 0x18);
        if (af->attr.algo == 1)
            af_trigger(af);
        return 0;
    case 0x1c2e: {
        struct af_search_start_cfg s;
        memcpy(&s, data, sizeof s);
        if (s.step < af->motor.min_step || s.step > af->motor.max_step)
            return -1;
        if (s.dir_pos_th < af->motor.min_pos || s.dir_pos_th > af->motor.max_pos)
            return -1;
        af->search_start = s;
        if (af->attr.algo == 1)
            af_trigger(af);
        return 0;
    }
    case 0x1c2f:
        memcpy(&af->search, data, 6);
        if (af->attr.algo == 1)
            af_trigger(af);
        return 0;
    default:
        return 0xf;
    }
}

int af_api_get(struct af_ctx *af, int id, unsigned len, void *data)
{
    unsigned want = af_id_size(id, 1);
    if (want == 0)
        return 0xf;
    if (len != want)
        return 0xe;
    if (!af) {
        if (data)
            memset(data, 0, len);
        return 6;
    }

    switch (id) {
    case 0x1c01: memcpy(data, &af->hw_roi,       8);     return 0;
    case 0x1c02: memcpy(data, af->hw_win,        0x80);  return 0;
    case 0x1c03: memcpy(data, af->hw_filter,     0x54);  return 0;
    case 0x1c04: memcpy(data, af->hw_filter_sq,  0x34);  return 0;
    case 0x1c05: memcpy(data, af->hw_yparam,     3);     return 0;
    case 0x1c06: memcpy(data, &af->hw_source,    4);     return 0;
    case 0x1c07: memcpy(data, af->hw_prefilter,  0x0c);  return 0;
    case 0x1c08: memcpy(data, af->hw_ymap,       0x1c);  return 0;
    case 0x1c09: memcpy(data, af->hw_ldg,        0x28);  return 0;
    case 0x1c29: memcpy(data, &af->attr,         0x10);  return 0;
    case 0x1c2a: memcpy(data, &af->motor,        8);     return 0;
    case 0x1c2b: memcpy(data, &af->acc_wgt,      0x110); return 0;
    case 0x1c2c: memcpy(data, &af->oneshot,      8);     return 0;
    case 0x1c2d: memcpy(data, &af->scene,        0x18);  return 0;
    case 0x1c2e: memcpy(data, &af->search_start, 8);     return 0;
    case 0x1c2f: memcpy(data, &af->search,       6);     return 0;
    case 0x1c30: {
        uint32_t *w = data;
        w[0] = af->focus_done;
        w[1] = af->info_pos;
        return 0;
    }
    default:
        return 0xf;
    }
}
