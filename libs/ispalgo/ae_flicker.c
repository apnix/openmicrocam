/* libispalgo: AE flicker detection (startup and runtime) and exposure de-banding. */
#include <math.h>
#include <string.h>
#include "ae.h"

void ae_do_debanding(struct ae_ctx *ae, struct apex_rec *ap, struct expo_channel *ch)
{
    double raw_us = pow(2.0, -((double)ap->tv * (1.0 / 16384.0))) * 1e6 + 0.5;
    double tg_d   = ((pow(2.0, (double)(ap->ssv + ap->dsv) * (1.0 / 16384.0)) * 3.125) / 100.0) * 1024.0;
    double sg_d   = ((pow(2.0, (double)ap->ssv * (1.0 / 16384.0)) * 3.125) / 100.0) * 1024.0;

    ae->deband_sv_flag = (ae->exp_mode == 2);
    if (ae->flicker_mode == 1 || ae->exp_mode == 3 || ae->exp_mode == 4)
        return;

    uint32_t period = (ae->flicker_freq == 1) ? 8333u : 10000u;
    uint32_t us = raw_us > 0.0 ? (uint32_t)(int64_t)raw_us : 0;
    uint32_t new_us, ratio;
    float    ratio_f;

    if (us < period) {
        new_us  = ae->flicker_strict ? period : us;
        ratio   = 1024;
        ratio_f = 1024.0f;
    } else {
        uint32_t n = us / period;
        if (ae->flicker_strict) {
            if (ae->flicker_freq == 1) {
                if (n == 5 || n == 11)
                    n--;
                else if (n == 6 || n == 12)
                    n++;
            } else {
                if (n == 5 || n == 10 || n == 15)
                    n--;
            }
        }
        new_us = n * period;
        if (new_us == 0)
            new_us = 1;
        ratio   = (us * 1024u) / new_us;
        ratio_f = (float)ratio;
    }

    ae->deband_gain_ratio = ratio;

    float sg_f = (float)sg_d;
    float dg_f = ((float)tg_d * 1024.0f) / sg_f;
    float max_sg_f = (float)ch->hw_max_sg;
    float max_dg_f = (float)ch->hw_max_dg;

    float new_sg_f = sg_f;
    float new_dg_f = dg_f;
    if (ae->exp_mode != 2) {
        float cand_sg = sg_f * ratio_f * (1.0f / 1024.0f);
        if (cand_sg < max_sg_f) {
            new_sg_f = cand_sg;
        } else {
            new_dg_f = dg_f * ratio_f * (1.0f / 1024.0f);
        }
    } else {
        new_dg_f = dg_f * ratio_f * (1.0f / 1024.0f);
    }

    float prod = new_sg_f * new_dg_f;
    float max_prod = max_sg_f * max_dg_f;
    uint32_t final_sg, final_dg;
    float eff_sg, eff_prod;

    if (prod > max_prod) {
        final_sg = max_sg_f > 0.0f ? (uint32_t)(int32_t)max_sg_f : 0;
        final_dg = max_dg_f > 0.0f ? (uint32_t)(int32_t)max_dg_f : 0;
        eff_sg   = max_sg_f;
        eff_prod = max_prod;
    } else {
        if (new_sg_f > max_sg_f) {
            new_dg_f = prod / max_sg_f;
            new_sg_f = max_sg_f;
        }
        if (new_dg_f > max_dg_f) {
            eff_sg   = (new_sg_f * new_dg_f) / max_dg_f;
            final_dg = max_dg_f > 0.0f ? (uint32_t)(int32_t)max_dg_f : 0;
            final_sg = eff_sg > 0.0f ? (uint32_t)(int32_t)eff_sg : 0;
            eff_prod = eff_sg * max_dg_f;
        } else {
            eff_sg   = new_sg_f;
            final_sg = new_sg_f > 0.0f ? (uint32_t)(int32_t)new_sg_f : 0;
            final_dg = new_dg_f > 0.0f ? (uint32_t)(int32_t)new_dg_f : 0;
            eff_prod = new_sg_f * new_dg_f;
        }
    }

    ch->shutter = new_us;
    ch->sg      = final_sg;
    ch->dg      = final_dg;

    if (ae->dbg_level & 0x10) {
        uint64_t num = (uint64_t)final_sg * (uint64_t)final_dg * (uint64_t)new_us;
        uint32_t fn2 = (uint32_t)ch->fn_x10 * (uint32_t)ch->fn_x10;
        ae->ch_long.next_e = fn2 ? num / fn2 : 0;
    }

    if (new_us != us)
        ap->tv = us_to_tv(new_us);

    int32_t sg_i = (int32_t)eff_sg;
    double sg_v = sg_i > 1 ? ((double)sg_i * 100.0) / 3200.0 : 0.03125;
    ap->ssv = (int32_t)(int64_t)(log2(sg_v) * 16384.0);

    int32_t tg_i = (int32_t)(eff_prod * (1.0f / 1024.0f));
    double tg_v = tg_i > 1 ? ((double)tg_i * 100.0) / 3200.0 : 0.03125;
    int32_t sv_tot = (int32_t)(int64_t)(log2(tg_v) * 16384.0);
    ap->dsv = sv_tot - ap->ssv;
    ap->bv  = (ap->tv + ap->av) - sv_tot;
}

void ae_flicker_startup(struct ae_ctx *ae)
{
    uint32_t rows = ae->in->blk_y;
    uint32_t cols = ae->in->blk_x;

    if (ae->flk_start_delay < 10) {
        ae->flk_start_delay++;
        return;
    }
    if (ae->flk_start_step == 1) {
        ae->flk_start_step = 2;
        ae->flicker_freq = 1;
        ae->force_upd = 1;
        return;
    }
    if (ae->flk_start_step == 2) {
        ae->flk_start_step = 3;
        return;
    }
    if (ae->flk_start_step == 3) {
        ae->flicker_freq = 0;
        ae->force_upd = 1;
        ae->flk_start_step = 4;
        return;
    }

    const uint8_t *avgs = ae->in->avgs;
    for (uint32_t r = 0; r < rows && r < 32; r++) {
        uint32_t sum = 0;
        for (uint32_t c = 0; c < cols; c++)
            sum += avgs[(r * cols + c) * 4 + 3];
        ae->flk_row_cur[r] = sum;
    }

    uint32_t half = rows >> 1;
    if (half > 16)
        half = 16;
    if (half)
        memset(ae->flk_amp, 0, half * sizeof(int32_t));

    for (uint32_t r = 0; r < rows && r < 32; r++) {
        int32_t diff = (int32_t)ae->flk_row_cur[r] - (int32_t)ae->flk_row_ref[r];
        for (uint32_t k = 1; k <= half; k++) {
            uint32_t limit = (rows / (k * 2)) * (k * 2);
            if (r < limit) {
                if ((r / k) & 1)
                    ae->flk_amp[k - 1] -= diff;
                else
                    ae->flk_amp[k - 1] += diff;
            }
        }
    }

    uint32_t energy = 0;
    for (uint32_t k = 0; k < half; k++) {
        int32_t v = ae->flk_amp[k];
        energy += (uint32_t)(v < 0 ? -v : v);
    }

    if (ae->flk_start_step == 5) {
        if ((ae->dbg_level & 0x2000) && energy == 0) {
            ae->flk_start_score60 = 99999;
            ae->flk_start_step = 1;
            return;
        }
        if (energy < ae->flk_start_score60)
            ae->flk_start_score60 = energy;
    } else if (ae->flk_start_step == 7) {
        if ((ae->dbg_level & 0x2000) && energy == 0) {
            ae->flk_start_score50 = 99999;
            ae->flk_start_step = 3;
            return;
        }
        if (energy < ae->flk_start_score50)
            ae->flk_start_score50 = energy;
    }

    for (uint32_t r = 0; r < rows && r < 32; r++)
        ae->flk_row_ref[r] = ae->flk_row_cur[r];

    if (ae->flk_start_step == 7) {
        uint32_t pick = (ae->flk_start_score60 < ae->flk_start_score50) ? 1u : 0u;
        ae->flicker_freq = pick;
        ae->flicker_mode = 2;
        ae->pend.flicker_freq = pick;
        ae->pend.flicker_mode = 2;
        ae->force_upd = 1;
        ae->flicker_strict = 0;
        ae->flk_start_score60 = 99999;
        ae->flk_start_score50 = 99999;
        ae->flk_start_step = 1;
    } else {
        ae->flk_start_step++;
    }
}

void ae_flicker_runtime(struct ae_ctx *ae)
{
    if (ae->is_stable != 1) {
        ae->flk_armed = 0;
        ae->flk_valid = 0;
        ae->flk_phase = 0;
        return;
    }

    uint32_t fps = ae->in->fps;
    if (fps != ae->flk_fps) {
        uint32_t base = (ae->flicker_freq == 1) ? 100u : 120u;
        uint8_t k = 30;
        if (fps != 0) {
            for (uint32_t i = 1; i <= 30; i++) {
                if ((base * i) % fps == 0) {
                    k = (uint8_t)i;
                    break;
                }
            }
        }
        ae->flk_k = k;
        ae->flk_fps = (uint8_t)fps;
        ae->flk_armed = 0;
        ae->flk_valid = 0;
        ae->flk_phase = 0;
    }

    if (ae->flk_k == 1) {
        ae->flk_valid = 0;
        return;
    }

    uint32_t rows = ae->in->blk_y;
    uint32_t cols = ae->in->blk_x;
    const uint8_t *avgs = ae->in->avgs;
    uint32_t energy[8] = { 0 };

    for (uint32_t r = 0; r < rows && r < 32; r++) {
        for (uint32_t c = 0; c < cols; c++) {
            uint32_t s = c >> 2;
            if (s >= 8)
                continue;
            uint32_t yv = avgs[(r * cols + c) * 4 + 3];
            if ((c & 3) == 0)
                ae->flk_strip_cur[s][r] = yv;
            else
                ae->flk_strip_cur[s][r] += yv;
        }
        for (uint32_t s = 0; s < 8; s++) {
            int32_t d = (int32_t)ae->flk_strip_cur[s][r] - (int32_t)ae->flk_strip_ref[s][r];
            if (d < 0)
                d = -d;
            if (d > 2)
                energy[s] += (uint32_t)(d - 2);
        }
    }

    if (!ae->flk_armed) {
        ae->flk_phase++;
        if (ae->flk_phase > 2) {
            ae->flk_valid   = 0;
            ae->flk_phase   = 0;
            ae->flk_cycles  = 0;
            ae->flk_hits    = 0;
            ae->flk_low_cnt = 0;
            ae->flk_armed   = 1;
        }
        return;
    }

    if (ae->flk_phase == 0) {
        uint32_t n = rows < 32 ? rows : 32;
        for (uint32_t s = 0; s < 8; s++) {
            memcpy(ae->flk_strip_ref[s], ae->flk_strip_cur[s], n * sizeof(uint32_t));
            ae->flk_strip_max[s] = 0;
            ae->flk_strip_min[s] = 0x10000;
        }
        ae->flk_phase = 1;
        return;
    }

    if (ae->flk_phase % ae->flk_k == 0) {
        ae->flk_cycles++;
        for (uint32_t s = 0; s < 8; s++) {
            if (energy[s] < ae->flk_strip_min[s] &&
                (int32_t)ae->flk_strip_max[s] - (int32_t)energy[s] > (int32_t)ae->flicker_ex.amp_sens)
                ae->flk_hits++;
        }
        if (ae->flk_cycles == ae->flicker_ex.refresh_cycles) {
            ae->flk_valid = 1;
            int32_t sub = ((int32_t)(ae->flk_hits * 100u) >> 3) / (int32_t)ae->flk_cycles;
            uint16_t score = (uint16_t)(100 - sub);
            ae->flk_score = score;
            if (ae->flicker_ex.op_type == 0) {
                if (score > ae->flicker_ex.score_thd) {
                    ae->flk_low_cnt = 0;
                } else {
                    ae->flk_low_cnt++;
                    if (ae->flk_low_cnt >= ae->flicker_ex.valid_times) {
                        uint32_t was_50 = (ae->flicker_ex.flicker_type == 1);
                        uint32_t next_type = was_50 ? 0u : 1u;
                        ae->flk_armed = 0;
                        ae->flk_valid = 0;
                        ae->flk_low_cnt = 0;
                        ae->flk_fps = 0;
                        ae->flk_score = 100;
                        ae->force_upd = 1;
                        ae->flicker_freq = was_50;
                        ae->flicker_ex.flicker_type = next_type;
                        ae->pend.flicker_ex.flicker_type = next_type;
                    }
                }
            }
            ae->flk_hits = 0;
            ae->flk_cycles = 0;
        }
        ae->flk_phase = 0;
        return;
    }

    if (!(ae->flk_k > 2 && ae->flk_phase == 1)) {
        for (uint32_t s = 0; s < 8; s++) {
            if (energy[s] > ae->flk_strip_max[s])
                ae->flk_strip_max[s] = energy[s];
            if (energy[s] < ae->flk_strip_min[s])
                ae->flk_strip_min[s] = energy[s];
        }
    }
    ae->flk_phase++;
}
