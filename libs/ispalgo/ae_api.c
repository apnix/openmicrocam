/* libispalgo: AE API (0x1401..0x1419) and pending-shadow commit. */
#include <math.h>
#include <string.h>
#include "ae.h"

static uint16_t clamp_fn_to_table(const struct ae_ctx *ae, uint32_t fn)
{
    uint32_t n = ae_tbl_count(ae, 0);
    if (n == 0)
        return (uint16_t)fn;
    uint32_t hi = av_to_fn(ae->long_apex.row[0].av);
    uint32_t lo = av_to_fn(ae->long_apex.row[n - 1].av);
    if (fn > hi)
        return (uint16_t)hi;
    if (fn < lo)
        return (uint16_t)lo;
    return (uint16_t)fn;
}

static void pack_stgy_ex(const struct ae_strategy_ex_cfg *s, void *dst)
{
    uint8_t *b = dst;
    memcpy(b + 0x000, &s->enable, 4);
    memcpy(b + 0x004, &s->mode, 4);
    memcpy(b + 0x008, &s->priority, 4);
    memcpy(b + 0x00c, &s->bt_thd.n, 2);
    memcpy(b + 0x010, s->bt_thd.x, 64);
    memcpy(b + 0x050, s->bt_thd.y, 64);
    memcpy(b + 0x090, s->bt_pct.y, 64);
    memcpy(b + 0x0d0, s->bt_tgt.y, 64);
    memcpy(b + 0x110, s->bt_down.y, 64);
    memcpy(b + 0x150, &s->dt_thd.n, 2);
    memcpy(b + 0x154, s->dt_thd.x, 64);
    memcpy(b + 0x194, s->dt_thd.y, 64);
    memcpy(b + 0x1d4, s->dt_pct.y, 64);
    memcpy(b + 0x214, s->dt_tgt.y, 64);
    memcpy(b + 0x254, s->dt_up.y, 64);
}

static void unpack_stgy_ex(struct ae_ctx *ae, const void *src)
{
    const uint8_t *b = src;
    struct ae_strategy_ex_cfg *s = &ae->pend.stgy_ex;
    memcpy(&s->enable, b + 0x000, 4);
    memcpy(&s->mode, b + 0x004, 4);
    memcpy(&s->priority, b + 0x008, 4);

    uint16_t bn = 0, dn = 0;
    memcpy(&bn, b + 0x00c, 2);
    memcpy(&dn, b + 0x150, 2);

    s->bt_thd.n = s->bt_pct.n = s->bt_tgt.n = s->bt_down.n = bn;
    memcpy(s->bt_thd.x,  b + 0x010, 64);
    memcpy(s->bt_pct.x,  b + 0x010, 64);
    memcpy(s->bt_tgt.x,  b + 0x010, 64);
    memcpy(s->bt_down.x, b + 0x010, 64);
    memcpy(s->bt_thd.y,  b + 0x050, 64);
    memcpy(s->bt_pct.y,  b + 0x090, 64);
    memcpy(s->bt_tgt.y,  b + 0x0d0, 64);
    memcpy(s->bt_down.y, b + 0x110, 64);

    s->dt_thd.n = s->dt_pct.n = s->dt_tgt.n = s->dt_up.n = dn;
    memcpy(s->dt_thd.x, b + 0x154, 64);
    memcpy(s->dt_pct.x, b + 0x154, 64);
    memcpy(s->dt_tgt.x, b + 0x154, 64);
    memcpy(s->dt_up.x,  b + 0x154, 64);
    memcpy(s->dt_thd.y, b + 0x194, 64);
    memcpy(s->dt_pct.y, b + 0x1d4, 64);
    memcpy(s->dt_tgt.y, b + 0x214, 64);
    memcpy(s->dt_up.y,  b + 0x254, 64);

    /* Immediate max offset update (clamp loop to 16 so malformed input cannot hang). */
    uint32_t max_d = 0, max_u = 0;
    uint16_t blim = bn > 16 ? 16 : bn;
    uint16_t dlim = dn > 16 ? 16 : dn;
    for (uint16_t i = 0; i < blim; i++) {
        uint32_t v = (uint32_t)s->bt_down.y[i];
        if (v > max_d)
            max_d = v & 0xffff;
    }
    for (uint16_t i = 0; i < dlim; i++) {
        uint32_t v = (uint32_t)s->dt_up.y[i];
        if (v > max_u)
            max_u = v & 0xffff;
    }
    ae->ex_max_down = (uint16_t)max_d;
    ae->ex_max_up   = (uint16_t)max_u;
    ae->pend.dirty  = 1;
}

void ae_commit_api(struct ae_ctx *ae)
{
    if (ae->pend.dirty != 1)
        return;

    struct ae_pending *p = &ae->pend;
    ae->ev_grad  = p->ev_grad;
    ae->exp_mode = p->exp_mode;
    ae->ev_comp  = p->ev_comp;
    ae->conv_speed_lut = p->conv_speed;
    ae->thd_in   = p->thd_in;
    ae->thd_out  = p->thd_out;

    ae->flicker_ex = p->flicker_ex;
    ae->flicker_ex.amp_sens = (uint8_t)(100 - p->flicker_ex.amp_sens);
    if (p->flicker_ex.enable == 1) {
        ae->flicker_mode = 2;
        ae->flicker_freq = (p->flicker_ex.flicker_type != 1) ? 1u : 0u;
        ae->flk_armed = 0;
        ae->flk_fps   = 0;
    } else {
        ae->flicker_freq = p->flicker_freq;
        ae->flicker_mode = p->flicker_mode;
    }

    ae->man_ap   = p->man_long_apex;
    ae->s_man_ap = p->man_short_apex;

    ae->stgy           = p->stgy;
    ae->stgy_bt_str    = p->stgy.bt_strength;
    ae->stgy_bt_sens   = p->stgy.bt_sens;
    ae->stgy_dt_str    = p->stgy.dt_strength;
    ae->stgy_dt_sens   = p->stgy.dt_sens;
    ae->stgy_auto_str  = p->stgy.auto_strength;
    ae->stgy_auto_sens = p->stgy.auto_sens;
    ae->stgy_ex        = p->stgy_ex;

    ae->wgt_type = p->wgt_type;
    memcpy(ae->wgt_tbl, p->wgt_tbl, sizeof ae->wgt_tbl);

    uint8_t ir = (uint8_t)p->rgbir_enable;
    ae->rgbir_en = ir;
    ae->rgbir_comp_frame = ir;
    if (ir)
        ae->rgbir_phase = 0;
    ae->rgbir_max_y    = p->rgbir_max_y;
    ae->rgbir_min_comp = p->rgbir_min_comp;

    ae->stab_en       = p->stab_enable;
    ae->stab_diff_thd = p->stab_diff_thd;
    ae->stab_percent  = p->stab_percent;
    if (p->stab_enable == 1) {
        ae->motion_state = 2;
        ae->motion_cnt   = 0;
    }

    ae->dn_en     = p->dn_enable;
    ae->dn_bv_thd = p->dn_bv_thd;

    p->dirty = 0;
    ae->force_upd = 1;
}

static void fill_hist_wght(const struct ae_ctx *ae, uint32_t *out)
{
    out[0] = ae->cur_y[ae->active_set];
    out[1] = ae->avg_y[0];
    for (int i = 0; i < 128; i++)
        out[2 + i] = ae->hist[i];
}

static int set_manual_expo(struct ae_ctx *ae, int is_short, const void *data)
{
    const uint8_t *b = data;
    uint16_t fn;
    uint32_t sg, dg, us;
    memcpy(&fn, b + 0, 2);
    memcpy(&sg, b + 4, 4);
    memcpy(&dg, b + 8, 4);
    memcpy(&us, b + 12, 4);

    const struct expo_channel *ch = is_short ? &ae->ch_short : &ae->ch_long;
    if (sg < ch->hw_min_sg || sg > ch->hw_max_sg || us < ch->hw_min_us || us > ch->hw_max_us)
        return 0;

    struct ae_manual_plain *mp = is_short ? &ae->pend.man_short_plain : &ae->pend.man_long_plain;
    struct apex_rec        *ap = is_short ? &ae->pend.man_short_apex  : &ae->pend.man_long_apex;
    mp->fn_x10  = fn;
    mp->sg      = sg;
    mp->dg      = dg;
    mp->shutter = us;

    ap->av  = fn_to_av(fn);
    ap->tv  = us_to_tv(us);
    ap->ssv = gain_to_sv(sg);
    uint32_t tg = (dg * sg + 512u) >> 10;
    ap->dsv = gain_to_sv(tg) - ap->ssv;
    ae->pend.dirty = 1;
    return 0;
}

static void get_manual_expo(const struct ae_ctx *ae, int is_short, void *data)
{
    const struct ae_manual_plain *mp = is_short ? &ae->pend.man_short_plain : &ae->pend.man_long_plain;
    uint8_t *b = data;
    memcpy(b + 0, &mp->fn_x10, 2);
    memcpy(b + 4, &mp->sg, 4);
    memcpy(b + 8, &mp->dg, 4);
    memcpy(b + 12, &mp->shutter, 4);
}

int ae_api_set(struct ae_ctx *ae, int id, unsigned len, void *data)
{
    if (!ae)
        return 6;
    uint32_t *w = data;
    switch (id) {
    case 0x1403: {
        if (len != 8) return 0xe;
        uint32_t grad = w[1];
        if (grad == 0) grad = 1;
        if (grad > 20) grad = 20;
        ae->pend.ev_comp = (int32_t)w[0];
        ae->pend.ev_grad = grad;
        ae->pend.dirty = 1;
        return 0;
    }
    case 0x1404:
        if (len != 4) return 0xe;
        ae->pend.exp_mode = w[0];
        ae->pend.dirty = 1;
        ae->force_upd = 1;
        return 0;
    case 0x1405:
        if (len != 16) return 0xe;
        return set_manual_expo(ae, 0, data);
    case 0x1406:
        if (len != 4) return 0xe;
        if (w[0] == 1) {
            ae->state = 3;
        } else {
            if (ae->state == 4)
                ae->state = 0;
            else if (ae->state == 3)
                ae->state = 2;
        }
        return 0;
    case 0x1407:
        if (len != 0x84) return 0xe;
        if (!data) return -1;
        memcpy(&ae->target_lut, data, sizeof ae->target_lut);
        ae->force_upd = 1;
        return 0;
    case 0x1408: {
        if (len != 40) return 0xe;
        uint32_t ti = w[0], to = w[1];
        if (ti == 0) ti = 1;
        if (ti > 255) ti = 255;
        if (to == 0) to = 1;
        if (to > 255) to = 255;
        ae->pend.thd_in  = (uint16_t)ti;
        ae->pend.thd_out = (uint16_t)to;
        ae->pend.dirty   = 1;

        const int32_t *sx = (const int32_t *)(w + 2);
        const int32_t *sy = (const int32_t *)(w + 6);
        if (sx[3] == 0 || sy[0] == 0 || sy[3] == 0)
            return -1;
        if (sy[0] > 1024 || sy[1] > 1024 || sy[2] > 1024 || sy[3] > 1024)
            return -1;
        memset(&ae->pend.conv_speed, 0, sizeof ae->pend.conv_speed);
        ae->pend.conv_speed.n = 4;
        for (int i = 0; i < 4; i++) {
            ae->pend.conv_speed.x[i] = sx[i];
            ae->pend.conv_speed.y[i] = sy[i];
        }
        return 0;
    }
    case 0x1409: {
        if (len != 32) return 0xe;
        uint32_t hw_us = ae->ch_long.hw_max_us;
        for (int i = 0; i < 2; i++) {
            if (w[i] == 0) w[i] = 1;
            if (w[i] > hw_us) w[i] = hw_us;
        }
        for (int i = 2; i < 4; i++) {
            if (w[i] < 10) w[i] = 10;
            if (w[i] > 220) w[i] = 220;
        }
        for (int i = 4; i < 8; i++) {
            if (w[i] < 1024) w[i] = 1024;
        }
        ae->ch_long.min_us = (uint16_t)w[0];
        ae->ch_long.max_us = w[1];
        ae->ch_long.fn_lo  = clamp_fn_to_table(ae, (uint16_t)w[2]);
        ae->ch_long.fn_hi  = clamp_fn_to_table(ae, (uint16_t)w[3]);

        uint32_t min_dg = (uint16_t)w[5], min_sg = (uint16_t)w[4];
        if (min_dg < 1024) min_dg = 1024;
        if (min_sg < 1024) min_sg = 1024;
        if (min_dg > ae->ch_long.hw_max_dg) min_dg = (uint16_t)ae->ch_long.hw_max_dg;
        if (min_sg > ae->ch_long.hw_max_sg) min_sg = (uint16_t)ae->ch_long.hw_max_sg;
        ae->ch_long.min_dg = (uint16_t)min_dg;
        ae->ch_long.min_sg = (uint16_t)min_sg;

        uint32_t max_dg = w[7], max_sg = w[6];
        if (max_dg < 1024) max_dg = 1024;
        if (max_sg < 1024) max_sg = 1024;
        if (max_dg > ae->ch_long.hw_max_dg) max_dg = ae->ch_long.hw_max_dg;
        if (max_sg > ae->ch_long.hw_max_sg) max_sg = ae->ch_long.hw_max_sg;
        ae->ch_long.max_dg = max_dg;
        ae->ch_long.max_sg = max_sg;
        ae->force_upd = 1;
        return 0;
    }
    case 0x140a:
    case 0x140b: {
        if (len != 0x104) return 0xe;
        struct plain_expo_tbl tbl;
        memset(&tbl, 0, sizeof tbl);
        tbl.n = (uint16_t)w[0];
        memcpy(tbl.pts, w + 1, sizeof tbl.pts);
        return ae_set_plain_table(ae, &tbl, id == 0x140b);
    }
    case 0x140c:
        if (len != 4) return 0xe;
        ae->pend.wgt_type = w[0] > 1 ? 2 : w[0];
        ae->pend.dirty = 1;
        return 0;
    case 0x140d:
        if (len != 0xc04) return 0xe;
        ae->pend.wgt_type = w[0] > 1 ? 2 : w[0];
        memcpy(ae->pend.wgt_tbl, (uint8_t *)data + 4, 3072);
        ae->pend.dirty = 1;
        return 0;
    case 0x140e: {
        if (len != 4) return 0xe;
        uint32_t v = w[0];
        if (v == 1 || v == 2) {
            ae->pend.flicker_mode = 2;
            ae->pend.flicker_freq = (v == 1) ? 1u : 0u;
        } else if (v == 3) {
            ae->pend.flicker_mode = 0;
        } else {
            ae->pend.flicker_mode = 1;
        }
        ae->pend.dirty = 1;
        return 0;
    }
    case 0x140f: {
        if (len != 0x128) return 0xe;
        const struct ae_strategy_cfg *s = data;
        if (s->upper.n == 0 || s->lower.n == 0)
            return -1;
        ae->pend.stgy = *s;
        ae->pend.dirty = 1;
        return 0;
    }
    case 0x1410: {
        if (len != 8) return 0xe;
        const uint8_t *b = data;
        memcpy(&ae->pend.rgbir_enable, b + 0, 4);
        memcpy(&ae->pend.rgbir_max_y, b + 4, 2);
        memcpy(&ae->pend.rgbir_min_comp, b + 6, 2);
        ae->pend.dirty = 1;
        return 0;
    }
    case 0x1411:
        if (len != 0x84) return 0xe;
        memcpy(&ae->hdr_ratio_lut, data, sizeof ae->hdr_ratio_lut);
        return 0;
    case 0x1412:
        if (len != 16) return 0xe;
        return set_manual_expo(ae, 1, data);
    case 0x1413: {
        if (len != 16) return 0xe;
        const uint8_t *b = data;
        uint32_t en = w[0] > 1 ? 1 : w[0];
        uint32_t op = w[1] > 1 ? 1 : w[1];
        uint8_t amp = b[8], sco = b[9], cyc = b[10], val = b[11];
        if (amp == 0) amp = 1; else if (amp > 100) amp = 100;
        if (sco == 0) sco = 1; else if (sco > 100) sco = 100;
        if (cyc == 0) cyc = 1; else if (cyc > 10)  cyc = 10;
        if (val == 0) val = 1; else if (val > 10)  val = 10;
        ae->pend.flicker_ex.enable         = en;
        ae->pend.flicker_ex.op_type        = op;
        ae->pend.flicker_ex.amp_sens       = amp;
        ae->pend.flicker_ex.score_thd      = sco;
        ae->pend.flicker_ex.refresh_cycles = cyc;
        ae->pend.flicker_ex.valid_times    = val;
        ae->pend.flicker_ex.flicker_type   = (w[3] != 0) ? 1u : 0u;
        ae->pend.dirty = 1;
        return 0;
    }
    case 0x1415: {
        if (len != 8) return 0xe;
        const uint8_t *b = data;
        uint16_t diff, pct;
        memcpy(&diff, b + 4, 2);
        memcpy(&pct,  b + 6, 2);
        if (diff > 20) diff = 20;
        if (pct > 100) pct = 100;
        ae->pend.stab_enable   = (w[0] != 0) ? 1u : 0u;
        ae->pend.stab_diff_thd = diff;
        ae->pend.stab_percent  = pct;
        ae->pend.dirty = 1;
        ae->force_upd  = 1;
        return 0;
    }
    case 0x1416:
        if (len != 0x294) return 0xe;
        unpack_stgy_ex(ae, data);
        return 0;
    case 0x1418:
        if (len != 12) return 0xe;
        ae->pend.dn_enable  = w[0];
        ae->pend.dn_bv_thd  = (int32_t)w[1];
        ae->pend.dn_vsb_thd = w[2];
        ae->pend.dirty = 1;
        ae->force_upd  = 1;
        return 0;
    default:
        return 0xf;
    }
}

int ae_api_get(struct ae_ctx *ae, int id, unsigned len, void *data)
{
    if (!ae)
        return 6;
    uint32_t *w = data;
    uint8_t  *b = data;
    switch (id) {
    case 0x1401:
        if (len != 0x208) return 0xe;
        fill_hist_wght(ae, w);
        return 0;
    case 0x1402:
        if (len != 0x23c) return 0xe;
        w[2] &= 0xffff;
        w[6] &= 0xffff;
        w[0] = (uint32_t)ae_is_stable(ae);
        w[1] = (uint32_t)ae_is_reach_boundary(ae);
        memcpy(b + 8, &ae->ch_long.fn_x10, 2);
        w[3] = ae->ch_long.sg;
        w[4] = ae->ch_long.dg;
        w[5] = ae->ch_long.shutter;
        memcpy(b + 24, &ae->ch_short.fn_x10, 2);
        w[7] = ae->ch_short.sg;
        w[8] = ae->ch_short.dg;
        w[9] = ae->ch_short.shutter;
        fill_hist_wght(ae, w + 10);
        w[140] = (uint32_t)ae_get_lv(ae);
        w[141] = (uint32_t)ae_get_bv(ae);
        w[142] = ae->smooth_target;
        return 0;
    case 0x1403:
        if (len != 8) return 0xe;
        w[0] = (uint32_t)ae->pend.ev_comp;
        w[1] = ae->pend.ev_grad;
        return 0;
    case 0x1404:
        if (len != 4) return 0xe;
        w[0] = ae->pend.exp_mode;
        return 0;
    case 0x1405:
        if (len != 16) return 0xe;
        get_manual_expo(ae, 0, data);
        return 0;
    case 0x1406:
        if (len != 4) return 0xe;
        if (ae->state < 3)
            w[0] = 0;
        else if (ae->state <= 5)
            w[0] = 1;
        return 0;
    case 0x1407:
        if (len != 0x84) return 0xe;
        if (data)
            memcpy(data, &ae->target_lut, sizeof ae->target_lut);
        return 0;
    case 0x1408:
        if (len != 40) return 0xe;
        w[0] = ae->thd_in;
        w[1] = ae->thd_out;
        for (int i = 0; i < 4; i++) {
            w[2 + i] = (uint32_t)ae->pend.conv_speed.x[i];
            w[6 + i] = (uint32_t)ae->pend.conv_speed.y[i];
        }
        return 0;
    case 0x1409:
        if (len != 32) return 0xe;
        memcpy(b + 0,  &ae->ch_long.min_us, 2);
        w[1] = ae->ch_long.max_us;
        memcpy(b + 8,  &ae->ch_long.fn_lo, 2);
        memcpy(b + 12, &ae->ch_long.fn_hi, 2);
        memcpy(b + 16, &ae->ch_long.min_sg, 2);
        memcpy(b + 20, &ae->ch_long.min_dg, 2);
        w[6] = ae->ch_long.max_sg;
        w[7] = ae->ch_long.max_dg;
        return 0;
    case 0x140a:
    case 0x140b: {
        if (len != 0x104) return 0xe;
        const struct plain_expo_tbl *t = (id == 0x140b) ? &ae->pend.short_tbl_copy : &ae->pend.long_tbl_copy;
        w[0] = t->n;
        memcpy(w + 1, t->pts, sizeof t->pts);
        return 0;
    }
    case 0x140c:
        if (len != 4) return 0xe;
        w[0] = ae->pend.wgt_type;
        return 0;
    case 0x140d:
        if (len != 0xc04) return 0xe;
        w[0] = ae->pend.wgt_type;
        memcpy(b + 4, ae->wgt_tbl, 3072);
        return 0;
    case 0x140e:
        if (len != 4) return 0xe;
        if (ae->pend.flicker_mode != 2) {
            w[0] = 0;
            return 0;
        }
        if (ae->pend.flicker_freq == 1) {
            w[0] = 1;
            return 0;
        }
        if (ae->pend.flicker_freq == 0) {
            w[0] = 2;
            return 0;
        }
        return 5;
    case 0x140f: {
        if (len != 0x128) return 0xe;
        struct ae_strategy_cfg *out = data;
        *out = ae->stgy;
        out->bt_strength   = ae->stgy_bt_str;
        out->bt_sens       = ae->stgy_bt_sens;
        out->dt_strength   = ae->stgy_dt_str;
        out->dt_sens       = ae->stgy_dt_sens;
        out->auto_strength = ae->stgy_auto_str;
        out->auto_sens     = ae->stgy_auto_sens;
        return 0;
    }
    case 0x1410:
        if (len != 8) return 0xe;
        w[0] = ae->rgbir_en;
        memcpy(b + 4, &ae->rgbir_max_y, 2);
        memcpy(b + 6, &ae->rgbir_min_comp, 2);
        return 0;
    case 0x1411:
        if (len != 0x84) return 0xe;
        memcpy(b + 0,    &ae->hdr_ratio_lut.n, 2);
        memcpy(b + 4,    ae->hdr_ratio_lut.y,  64);
        memcpy(b + 0x44, ae->hdr_ratio_lut.x,  64);
        return 0;
    case 0x1412:
        if (len != 16) return 0xe;
        get_manual_expo(ae, 1, data);
        return 0;
    case 0x1413:
        if (len != 16) return 0xe;
        w[0] = ae->pend.flicker_ex.enable;
        w[1] = ae->pend.flicker_ex.op_type;
        b[8]  = ae->pend.flicker_ex.amp_sens;
        b[9]  = ae->pend.flicker_ex.score_thd;
        b[10] = ae->pend.flicker_ex.refresh_cycles;
        b[11] = ae->pend.flicker_ex.valid_times;
        w[3]  = ae->pend.flicker_ex.flicker_type;
        return 0;
    case 0x1414:
        if (len != 12) return 0xe;
        w[0] = ae->flk_valid;
        w[1] = ae->flicker_ex.flicker_type;
        memcpy(b + 8, &ae->flk_score, 2);
        return 0;
    case 0x1415:
        if (len != 8) return 0xe;
        w[0] = ae->pend.stab_enable;
        memcpy(b + 4, &ae->pend.stab_diff_thd, 2);
        memcpy(b + 6, &ae->pend.stab_percent, 2);
        return 0;
    case 0x1416:
        if (len != 0x294) return 0xe;
        pack_stgy_ex(&ae->pend.stgy_ex, data);
        return 0;
    case 0x1417: {
        if (len != 14) return 0xe;
        uint16_t info[7] = {
            ae->ex_gm_ratio, ae->ex_upper, ae->ex_lower,
            ae->ex_bt_cnt, ae->ex_dt_cnt, ae->ex_bt_y, ae->ex_dt_y,
        };
        memcpy(data, info, 14);
        return 0;
    }
    case 0x1418:
        if (len != 12) return 0xe;
        w[0] = ae->pend.dn_enable;
        w[1] = (uint32_t)ae->pend.dn_bv_thd;
        w[2] = ae->pend.dn_vsb_thd;
        return 0;
    case 0x1419:
        if (len != 12) return 0xe;
        w[0] = ae->dn_flag;
        return 0;
    default:
        return 0xf;
    }
}
