/* libispalgo: internal state and helpers for Auto Exposure (AE). */
#ifndef ISPALGO_AE_H
#define ISPALGO_AE_H

#include <stdint.h>
#include "algo_util.h"
#include "iqcfg.h"
#include "ispalgo.h"

struct expo_point {
    uint16_t fn_x10;
    uint16_t pad;
    uint32_t shutter;
    uint32_t tgain;
    uint32_t sgain;
};

struct plain_expo_tbl {
    uint16_t          n;
    uint16_t          min_dg;
    uint16_t          min_sg;
    uint16_t          min_us;
    uint32_t          max_dg;
    uint32_t          max_sg;
    uint32_t          max_us;
    struct expo_point pts[16];
    uint64_t          energy[16];
};

struct apex_expo_tbl {
    uint16_t        n;
    struct apex_rec row[18]; /* 0..15 entries, 16 = first, 17 = last */
};

struct expo_channel {
    uint32_t sg, prev_sg;
    uint32_t dg, prev_dg;
    uint32_t tg, prev_tg;
    uint32_t shutter, prev_shutter;
    uint16_t fn_x10, prev_fn_x10;
    uint64_t cur_e, next_e;
    uint32_t step_ratio;
    uint32_t at_limit;
    /* User limits: fn_hi from table max (row 0), fn_lo from min (last row);
     * API 0x1409 maps (min, max) to (fn_lo, fn_hi) both ways. */
    uint16_t fn_hi, fn_lo;
    uint16_t min_dg, min_sg, min_us;
    uint32_t max_dg, max_sg, max_us;
    /* Sensor hardware limits from ae_init_param. */
    uint16_t hw_min_us, hw_min_sg;
    uint32_t hw_max_us, hw_max_sg, hw_step, hw_max_dg;
};

struct win_grid {
    uint8_t   nx, ny, x0, y0, x1, y1;
    uint8_t   bx[33], by[33];
    uint32_t  wy, ay;
    uint32_t *cnt, *sum, *avg, *sorted;
};

/* Matches API 0x140f payload layout (296 bytes). */
struct ae_strategy_cfg {
    uint32_t        mode;
    uint32_t        weight;
    struct algo_lut upper;
    struct algo_lut lower;
    uint32_t        bt_strength, bt_sens;
    uint32_t        dt_strength, dt_sens;
    uint32_t        auto_strength, auto_sens;
};

struct ae_strategy_ex_cfg {
    uint32_t        enable;
    uint32_t        mode;
    uint32_t        priority;
    struct algo_lut bt_thd;
    struct algo_lut bt_pct;
    struct algo_lut bt_tgt;
    struct algo_lut bt_down;
    struct algo_lut dt_thd;
    struct algo_lut dt_pct;
    struct algo_lut dt_tgt;
    struct algo_lut dt_up;
};

struct ae_flicker_ex_cfg {
    uint32_t enable;
    uint32_t op_type;
    uint8_t  amp_sens;
    uint8_t  score_thd;
    uint8_t  refresh_cycles;
    uint8_t  valid_times;
    uint32_t flicker_type;
};

struct ae_manual_plain {
    uint16_t fn_x10;
    uint32_t sg, dg, shutter;
};

struct ae_pending {
    int                       dirty;
    uint32_t                  ev_grad;
    int32_t                   ev_comp;
    uint16_t                  thd_out, thd_in;
    struct algo_lut           conv_speed;
    struct ae_strategy_cfg    stgy;
    struct ae_strategy_ex_cfg stgy_ex;
    uint32_t                  dn_enable;
    int32_t                   dn_bv_thd;
    uint32_t                  dn_vsb_thd;
    uint32_t                  flicker_freq;
    uint32_t                  flicker_mode;
    struct ae_flicker_ex_cfg  flicker_ex;
    struct plain_expo_tbl     long_tbl_copy;
    struct plain_expo_tbl     short_tbl_copy;
    struct ae_manual_plain    man_long_plain;
    struct ae_manual_plain    man_short_plain;
    struct apex_rec           man_long_apex;
    struct apex_rec           man_short_apex;
    uint32_t                  wgt_type;
    uint8_t                   wgt_tbl[3][1024];
    uint32_t                  exp_mode;
    uint32_t                  rgbir_enable;
    uint16_t                  rgbir_max_y;
    uint16_t                  rgbir_min_comp;
    uint32_t                  stab_enable;
    uint16_t                  stab_diff_thd;
    uint16_t                  stab_percent;
};

struct ae_ctx {
    const struct iq_cfg  *cfg;
    const ae_init_param  *init_p;
    const ae_input       *in;
    ae_output            *out;

    uint32_t state;       /* 0 INIT, 1 RUN, 2 re-init, 3 paused, 4 resume->0 */
    uint32_t exp_mode;    /* 0 Auto, 1 AV, 2 SV, 3 TV, 4 Manual */
    uint32_t frame_cnt;
    uint32_t force_upd;
    uint16_t dbg_level;

    /* Target & EV */
    struct algo_lut target_lut;
    uint32_t        bv_target;
    uint32_t        smooth_target;
    uint32_t        upper_bound;
    uint32_t        lower_bound;
    struct algo_lut ev_ratio_lut;
    uint32_t        final_target;
    uint32_t        ev_grad;
    int32_t         ev_comp;
    uint32_t        ev_ratio;
    uint16_t        thd_in, thd_out;
    uint16_t        conv_speed_cur;
    struct algo_lut conv_speed_lut;

    /* Flicker */
    uint32_t                 flicker_freq;   /* 1 = 60Hz, 0 = 50Hz */
    uint32_t                 flicker_mode;   /* 0 auto, 1 disable, 2 manual */
    uint32_t                 flicker_strict;
    struct ae_flicker_ex_cfg flicker_ex;     /* note: amp_sens stores (100 - AMPSENSITIVITY) when live */
    uint8_t                  flk_dbg;
    uint8_t                  flk_armed;
    uint8_t                  flk_valid;
    uint16_t                 flk_score;
    uint32_t                 flk_phase;
    uint32_t                 flk_low_cnt;
    uint8_t                  flk_k;
    uint8_t                  flk_cycles;
    uint32_t                 flk_strip_max[8];
    uint32_t                 flk_strip_min[8];
    uint16_t                 flk_hits;
    uint8_t                  flk_fps;
    uint32_t                 flk_row_cur[32];
    uint32_t                 flk_row_ref[32];
    int32_t                  flk_amp[16];
    uint32_t                 flk_strip_cur[8][32];
    uint32_t                 flk_strip_ref[8][32];
    uint32_t                 deband_sv_flag;
    uint32_t                 deband_gain_ratio;
    uint32_t                 flk_start_delay;
    int32_t                  flk_start_step;
    uint32_t                 flk_start_score60;
    uint32_t                 flk_start_score50;

    /* Tables and segments */
    struct plain_expo_tbl long_plain;
    struct plain_expo_tbl short_plain;
    struct apex_expo_tbl  long_apex;
    struct apex_expo_tbl  short_apex;
    uint8_t               seg_b, seg_d;
    int32_t               seg_bv;
    uint8_t               s_seg_b, s_seg_d;
    int32_t               s_seg_bv;

    /* Exposure state */
    struct expo_channel ch_long;
    struct expo_channel ch_short;
    struct apex_rec     prev_ap, cur_ap, next_ap, s_next_ap;
    struct apex_rec     man_ap, s_man_ap;

    /* Status & luminances */
    uint8_t  is_stable;
    uint8_t  was_converged;
    uint8_t  at_boundary;
    uint8_t  active_set;
    uint8_t  high_bv_cnt;
    uint32_t conv_frames;
    int32_t  bv;
    int32_t  lv_x10;
    uint32_t cur_y[2];
    uint32_t avg_y[2];
    uint32_t smooth_y;
    struct algo_lut hdr_ratio_lut;
    uint8_t  hist_max_y;
    uint8_t  ir_hist_max_y;

    /* Metering weights & grids */
    uint32_t        wgt_type;
    uint8_t         wgt_tbl[3][1024];
    struct win_grid grid[2];
    uint16_t        hist[128];
    uint16_t        ir_hist[256];
    uint32_t        hist_total;
    uint32_t        ir_hist_total;

    /* Smoothing, linearity, time buffer */
    int32_t         delta_ev;
    uint32_t        expo_ratio;
    uint32_t        init_shutter, init_gain, init_fn;
    uint32_t        linearity_err;
    struct algo_lut tgt_smooth_lut;
    uint32_t        tb_enable, tb_conv_y, tb_frames;
    uint32_t        tb_hi_thd, tb_hi_cnt, tb_lo_thd, tb_lo_cnt;

    /* Scene target strategies */
    struct ae_strategy_cfg    stgy;
    struct algo_lut           stgy_bt_pct, stgy_bt_tgt;
    struct algo_lut           stgy_dt_pct, stgy_dt_tgt;
    uint32_t                  stgy_bt_str, stgy_bt_sens;
    uint32_t                  stgy_dt_str, stgy_dt_sens;
    uint32_t                  stgy_auto_str, stgy_auto_sens;
    uint32_t                  stgy_target;
    struct ae_strategy_ex_cfg stgy_ex;
    uint16_t                  ex_gm_ratio;
    uint16_t                  ex_upper, ex_lower;
    uint16_t                  ex_bt_cnt, ex_dt_cnt;
    uint16_t                  ex_bt_y, ex_dt_y;
    uint8_t                   ex_bt_bound, ex_dt_bound;
    uint16_t                  ex_max_down, ex_max_up;
    uint16_t                  ex_gm_hist[4];

    /* Dynamic range & tone balance */
    struct algo_lut dr_bt_pct, dr_dt_pct;
    uint32_t        dr_bt_sort_wt, dr_dt_sort_wt;
    uint32_t        dr_x16384;
    uint32_t        enable_stretch;
    struct algo_lut tb_bt_pct, tb_bt_tgt, tb_bt_by_bv, tb_bt_blk_wt;
    struct algo_lut tb_hl_pct, tb_hl_tgt;
    struct algo_lut tb_mt_pct, tb_mt_tgt;
    struct algo_lut tb_dt_pct, tb_dt_tgt;
    uint32_t        tb_dt_sort_wt;
    uint32_t        tb_dt_smooth;
    uint32_t        tb_target;

    /* Misc & calibration */
    uint32_t bad_stat_cnt;
    uint32_t hist_type;
    uint32_t fast_converge;
    uint32_t shutter_comp_sg;
    uint32_t min_fps_x1000;
    uint32_t deband_fps_x1000;
    uint32_t dn_mode_word;
    uint32_t tbl_trim;
    uint32_t cali_iso100, cali_min_iso, cali_bv_off, cali_av_off;

    /* RGB-IR */
    uint8_t  rgbir_en;
    uint8_t  rgbir_comp_frame;
    uint8_t  rgbir_phase;
    uint16_t rgbir_ratio;
    uint16_t rgbir_latched;
    uint16_t rgbir_min_comp;
    uint16_t rgbir_ir_tgt;
    uint16_t rgbir_max_y;
    uint16_t rgbir_ir_adj, rgbir_ir_avg, rgbir_ir_top, rgbir_vis_top;
    int32_t  rgbir_offset;

    /* Stabilizer / motion */
    uint32_t stab_en;
    uint16_t stab_diff_thd, stab_percent;
    uint32_t motion_state;
    uint16_t motion_cnt, motion_period;
    uint8_t  prev_blocks[1024 * 4];

    /* Day/night */
    uint32_t dn_en;
    int32_t  dn_bv_thd;
    uint32_t dn_vsb_thd;
    uint32_t dn_flag;

    /* Pending API shadow */
    struct ae_pending pend;
};

/* Internal cross-file AE functions */
int      ae_set_plain_table(struct ae_ctx *ae, struct plain_expo_tbl *tbl, int is_short);
uint32_t ae_tbl_count(const struct ae_ctx *ae, int is_short);
int32_t  ae_get_bv(struct ae_ctx *ae);
int32_t  ae_get_lv(struct ae_ctx *ae);
int      ae_is_converged(struct ae_ctx *ae);
int      ae_is_reach_boundary(const struct ae_ctx *ae);
int      ae_is_stable(struct ae_ctx *ae);

void ae_do_debanding(struct ae_ctx *ae, struct apex_rec *ap, struct expo_channel *ch);
void ae_flicker_startup(struct ae_ctx *ae);
void ae_flicker_runtime(struct ae_ctx *ae);

void ae_commit_api(struct ae_ctx *ae);
int  ae_api_set(struct ae_ctx *ae, int id, unsigned len, void *data);
int  ae_api_get(struct ae_ctx *ae, int id, unsigned len, void *data);

#endif
