/* libispalgo: internal state and API declarations for Auto White Balance (AWB). */
#ifndef ISPALGO_AWB_H
#define ISPALGO_AWB_H

#include <stdint.h>
#include "ispalgo.h"
#include "iqcfg.h"

struct awb_poly {
    int32_t pt[8]; /* P0(x,y), P1(x,y), P2(x,y), P3(x,y) in 100*R/G, 100*B/G space */
};

struct awb_area_accum {
    uint32_t count;
    uint32_t wgt_sum;
    uint32_t eff_wgt;
    uint32_t lv_wgt;
    uint32_t sum_r;
    uint32_t sum_g;
    uint32_t sum_b;
};

struct awb_light_pt {
    uint16_t ct;
    uint16_t rgain;
    uint16_t bgain;
};

struct awb_user_entry {
    uint16_t wr_gain;
    uint16_t wb_gain;
    uint8_t  area_size;
    uint32_t exclude;
    uint32_t valid;
    struct awb_poly poly;
};

struct awb_ctx {
    const struct iq_cfg *cfg;
    const awb_input     *in;
    awb_output          *out;

    /* Frame & LV tracking */
    int32_t  lv_x10;         /* round(BV*10/16384) + 50, clamped 0..200 */
    uint32_t first_frame;
    uint32_t start_frame;
    uint32_t cur_frame;
    uint16_t ct;

    /* Per-frame statistics */
    uint32_t              gw_count;
    uint32_t              gw_sum_r, gw_sum_g, gw_sum_b;
    struct awb_area_accum area_stat[10];
    struct awb_area_accum hp_stat[19];
    struct awb_area_accum user_stat[4];
    uint32_t              valid_blks;
    uint8_t               top_light[3]; /* L1, L2, L3 (10 = none) */
    uint8_t               top_user;     /* 0..3, 4 = none */

    /* Gains, history & convergence */
    uint32_t sm_r, sm_gr, sm_gb, sm_b;
    uint32_t out_r, out_gr, out_gb, out_b;
    uint32_t hist_r[8], hist_b[8];
    uint32_t target_r, target_b;
    uint32_t init_r, init_gr, init_gb, init_b;
    uint8_t  converged;
    uint8_t  conv_steps;
    uint32_t force_upd;

    /* Mode & tuning */
    uint32_t state;         /* 0 auto, 1 MWB, 2 CT-MWB, 4 hold, 5 resume */
    uint32_t api_state;     /* 0 run, 1 pause */
    uint32_t api_mode;      /* 0 auto, 1 MWB, 2 CT-MWB */
    uint8_t  conv_speed;
    uint8_t  conv_thd;
    uint8_t  conv_out_thd;
    uint32_t alg_mode;      /* 0 gray-world, 1 normal, 2 balance, 3 MultiLS */
    uint32_t adv_mode;      /* 0 off, 1 user extra areas enabled */
    uint8_t  r_strength;
    uint8_t  b_strength;
    uint16_t max_rg, min_rg, max_bg, min_bg;

    /* LV tables [10 lights][18 LV steps] */
    uint16_t lv_ct_wgt[10][18];
    uint16_t prefer_r[10][18];
    uint16_t prefer_b[10][18];
    uint16_t dl_ratio[10][18];
    uint16_t wp_wgt[10];
    uint32_t weight_win[81];

    /* Manual & user extra areas */
    uint16_t              mwb_r, mwb_gr, mwb_gb, mwb_b;
    uint32_t              ct_mwb;
    uint32_t              extra_lt_en;
    struct awb_user_entry user_area[4];

    /* Light areas & light table */
    uint16_t            first_area;
    uint16_t            last_area;
    struct awb_poly     golden_area[10];
    struct awb_poly     cali_area[10];
    struct awb_poly     hp_area[19];
    const struct awb_poly *active_area; /* points to golden_area or cali_area */
    struct awb_light_pt light_tbl[10];

    /* Sampling & luminance limits */
    uint8_t  dbg_level;
    uint16_t step_x, step_y;
    uint16_t lum_max, lum_min;
    uint16_t count_thd;
    uint8_t  jump_frames;
    uint8_t  mix_third_thd;
    uint16_t low_lux_thd;
    uint16_t cur_sample[2];
    uint16_t low_lux_blk_x, low_lux_blk_y;

    /* Unit calibration */
    uint32_t cali_en;
    uint16_t cali_mode;
    uint32_t cali_g1_r, cali_g1_b, cali_u1_r, cali_u1_b;
    uint32_t cali_g2_r, cali_g2_b, cali_u2_r, cali_u2_b;

    /* MultiLS */
    uint32_t mls_en;
    uint8_t  mls_sens;
    uint8_t  mls_strength;
    uint16_t mls_ccm_lo[9];
    uint16_t mls_ccm_hi[9];
    uint32_t mls_detected;
    uint32_t mls_ccm_force;
    uint8_t  mls_peak1, mls_peak2;
    int8_t   mls_tgt_r, mls_tgt_b;
    int8_t   mls_cur_r, mls_cur_b;
    int8_t   mls_prev_r, mls_prev_b;
    uint16_t dyn_ct_wgt[10];
    uint16_t dyn_ct_tgt[10];
    uint32_t wp_score[10];
    uint8_t  wp_idx;
    uint8_t  wp_sw_cnt;

    /* Day/night detection */
    uint32_t dn_en;
    int32_t  dn_bv_thd;
    uint32_t dn_score_thd;
    uint32_t dn_n2d;
    uint32_t dn_score;

    /* Stabilizer */
    uint32_t stab_en;
    uint16_t stab_glb_thd;
    uint16_t stab_cnt_thd;
    uint16_t stab_force_thd;
    uint32_t stab_ref_r, stab_ref_b;
    uint32_t gw_r, gw_b;
    uint16_t stab_cnt;

    /* Last applied gains (for QueryInfo) */
    uint32_t applied_r, applied_gr, applied_gb, applied_b;
};

int awb_api_set(struct awb_ctx *awb, int id, unsigned len, void *data);
int awb_api_get(struct awb_ctx *awb, int id, unsigned len, void *data);

#endif
