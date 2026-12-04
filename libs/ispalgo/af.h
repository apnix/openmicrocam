/* libispalgo: internal state and API declarations for Auto Focus (AF). */
#ifndef ISPALGO_AF_H
#define ISPALGO_AF_H

#include <stdint.h>
#include "ispalgo.h"

struct af_hw_roi_mode {
    uint32_t mode;
    uint32_t vert_blocks;
};

struct af_hw_win_rect {
    uint16_t sx, sy, ex, ey;
};

struct af_attr_cfg {
    uint32_t state;       /* 0 run, != 0 pause */
    uint32_t mode;        /* 0 auto, 1 manual */
    uint16_t manual_pos;
    uint16_t manual_pad;
    uint32_t algo;        /* 0 one-shot, 1 continuous */
};

struct af_motor_cfg {
    uint16_t min_pos;
    uint16_t max_pos;
    uint16_t min_step;
    uint16_t max_step;
};

struct af_acc_weight_cfg {
    uint8_t  win_x;
    uint8_t  win_y;
    uint8_t  pad2[2];
    uint32_t equal_en;
    uint8_t  win_wgt[256];
    uint32_t iirh_blend_en;
    uint8_t  blend_iirl;
    uint8_t  blend_sblv;
    uint8_t  blend_sblh;
    uint8_t  pad10f;
};

struct af_oneshot_cfg {
    uint32_t acc_sel;
    uint16_t motor_step;
    uint16_t pad;
};

struct af_scene_cfg {
    uint32_t pre_sel;
    uint8_t  pre_ae_diff_oft, pre_ae_diff_slp;
    uint8_t  pre_ae_cnt_oft,  pre_ae_cnt_slp;
    uint8_t  pre_af_diff_oft, pre_af_diff_slp;
    uint8_t  pre_af_cnt_oft,  pre_af_cnt_slp;
    uint32_t focus_sel;
    uint8_t  focus_ae_diff, focus_ae_cnt;
    uint8_t  focus_af_diff, focus_af_cnt;
    uint8_t  stable_cnt_th;
    uint8_t  pad[3];
};

struct af_search_start_cfg {
    uint16_t step;
    uint16_t dir_pos_th;
    uint32_t acc_sel;
};

struct af_search_cfg {
    uint8_t minmax_oft;
    uint8_t minmax_slp;
    uint8_t dec_cnt_peak;
    uint8_t nowfake_peak;
    uint8_t dec_cnt_wrong;
    uint8_t nowfake_wrong;
};

struct af_ctx {
    const af_init  *init_p;
    const af_input *in;
    af_output      *out;

    uint32_t dev, chn;
    uint8_t  start_delay;
    uint32_t fsm_state;
    uint32_t prev_fsm_state;
    uint16_t dbg_level;
    uint16_t rate_x10;
    uint8_t  speed_class;

    /* Lens hardware bounds and motor state */
    uint16_t hw_min_pos, hw_max_pos, hw_min_step, hw_max_step;
    uint16_t cur_pos, next_pos;
    uint16_t hist_pos[4];
    uint16_t ever_min, ever_max;
    uint16_t approach_pos;
    uint16_t step;
    int8_t   dir;
    uint32_t in_range;
    uint32_t at_boundary;

    /* Per-window accumulators (256 windows = 16x16) */
    uint32_t acc_win[5][256]; /* 0:IIRH, 1:IIRL, 2:SBLV, 3:SBLH, 4:Luma */
    uint32_t acc_ysat[256];

    /* Snapshots */
    int32_t  pre_sel;
    uint32_t pre_luma[256];
    uint32_t pre_af[256];
    int32_t  focus_sel;
    uint32_t focus_luma[256];
    uint32_t focus_af[256];

    /* Reduced one-value accumulators and 4-frame histories */
    uint64_t one_val[5];      /* 0:IIRH, 1:IIRL, 2:SBLV, 3:SBLH, 4:Luma */
    uint32_t hist_one[4][4];  /* [kind 0..3][age 0..3] */

    /* Local extremes tracker */
    int32_t  loc_sel;
    uint32_t loc_max;
    uint16_t loc_max_pos;
    uint32_t loc_before_max;
    uint16_t loc_before_pos;
    uint32_t loc_after_max;
    uint16_t loc_after_pos;
    uint32_t loc_new_max;
    uint32_t loc_min;
    uint32_t loc_fake_max;

    /* One-shot & scene-change state */
    uint32_t os_at_min;
    uint32_t os_swept;
    uint32_t cur_unstable;
    uint32_t ever_unstable;
    uint8_t  stable_cnt;

    /* Continuous search state */
    uint32_t start_acc;
    uint16_t start_pos;
    uint8_t  ratio_minmax;
    uint8_t  ratio_start;
    uint8_t  ratio_now;
    uint8_t  ratio_nowfake;
    uint8_t  ratio_peak_th;
    uint32_t hill_type;
    uint8_t  inc_cnt;
    uint8_t  dec_cnt;
    uint32_t ever_rev;
    uint32_t peak_found;
    uint8_t  settle_cnt;

    /* Cached HW config blobs (0x1c01..0x1c09) */
    struct af_hw_roi_mode hw_roi;
    struct af_hw_win_rect hw_win[16];
    uint8_t               hw_filter[0x54];
    uint8_t               hw_filter_sq[0x34];
    uint8_t               hw_yparam[4]; /* 3 bytes used + 1 zero pad */
    uint32_t              hw_source;
    uint8_t               hw_prefilter[0x0c];
    uint8_t               hw_ymap[0x1c];
    uint8_t               hw_ldg[0x28];

    /* Algorithm config (0x1c29..0x1c2f) */
    struct af_attr_cfg         attr;
    struct af_motor_cfg        motor;
    struct af_acc_weight_cfg   acc_wgt;
    struct af_oneshot_cfg      oneshot;
    struct af_scene_cfg        scene;
    struct af_search_start_cfg search_start;
    struct af_search_cfg       search;

    /* QueryInfo (0x1c30) */
    uint32_t focus_done;
    uint32_t info_pos;
};

int af_api_set(struct af_ctx *af, int id, unsigned len, void *data);
int af_api_get(struct af_ctx *af, int id, unsigned len, void *data);

#endif
