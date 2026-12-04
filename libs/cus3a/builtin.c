/* libcus3a: the built-in adaptor, which runs libispalgo's AE, AWB and AF as the channel's algorithms. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cus3a.h"

struct builtin {
    int        dev, chn;
    void      *ae;
    ae_output  ae_out;
    ae_debug   ae_dbg;
    uint32_t   ae_frames;
    void      *awb;
    awb_output awb_out;
    awb_debug  awb_dbg;
    uint32_t   awb_frames;
    void      *af;
    af_output  af_out;
    af_debug   af_dbg;
};

static struct builtin ctxs[CUS3A_DEVS][CUS3A_CHNS];

/* The IQ file of the 3A: <isp root>/iqfile<n>.bin, the root /config/iqfile unless libmi_isp names another. */
int LoadIqFile(void **cfg, int n)
{
    char root[256], path[300];
    snprintf(root, sizeof root, "/config/iqfile");
    if (MI_ISP_GetIspRoot(0, 0, path) == 0)
        snprintf(root, sizeof root, "%s", path);
    snprintf(path, sizeof path, "%s/iqfile%d.bin", root, n);
    *cfg = NULL;
    FILE *f = fopen(path, "rb");
    if (!f) {
        printf("cus3a: no IQ file %s\n", path);
        return -1;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    void *buf = size > 0 ? malloc(size) : NULL;
    int ok = buf && fread(buf, size, 1, f) == 1;
    fclose(f);
    if (ok && IspLoadIqCfg(cfg, buf, size) == 0) {
        free(buf);
        return 0;
    }
    free(buf);
    if (*cfg)
        IspFreeIqCfg(cfg);
    printf("cus3a: IQ file %s not taken\n", path);
    return -1;
}

void FreeIqFile(void **cfg) { IspFreeIqCfg(cfg); }

/* ---- AE ---- */

int SigmaAeInit(struct builtin *c, const k_ae_limits *k)
{
    ae_init_param p;
    memset(&p, 0, sizeof p);
    p.sensor_id[0] = k->sensor_id[0];
    p.fn_x10 = k->fn_x10;
    p.shutter_min = k->shutter_min;
    p.sgain_min = k->sgain_min;
    p.s_shutter_min = k->s_shutter_min;
    p.s_sgain_min = k->s_sgain_min;
    p.size = sizeof p;
    p.fps = k->fps;
    p.shutter = k->shutter;
    p.shutter_step = k->shutter_step;
    p.s_shutter_step = k->s_shutter_step;
    p.sgain = k->sgain;
    p.igain = k->igain;
    p.igain_max = k->igain_max;
    p.shutter_max = k->shutter_max;
    p.sgain_max = k->sgain_max;
    p.s_shutter_max = k->s_shutter_max;
    p.s_sgain_max = k->s_sgain_max;

    c->ae_dbg = (ae_debug){ 1, 0 };
    /* what the first frames report until the AE has run */
    c->ae_out.fn_x10 = 18;
    c->ae_out.cur_y = 100;
    c->ae_out.shutter = 300;
    c->ae_out.sgain = c->ae_out.igain = 1024;
    c->ae_out.s_shutter = 30;
    c->ae_out.s_sgain = c->ae_out.s_igain = 1024;

    ae_input in;
    memset(&in, 0, sizeof in);
    in.blk_x = k->blk_x;
    in.blk_y = k->blk_y;
    in.debug = &c->ae_dbg;
    void *cfg = NULL;
    LoadIqFile(&cfg, 0);
    c->ae = AeInit(cfg, &p, &in, &c->ae_out);
    FreeIqFile(&cfg);
    c->ae_frames = 0;
    return 0;
}

void SigmaAeRun(struct builtin *c, const ae_info *info, ae_result *r)
{
    if (!c || !info) {
        printf("cus3a: AE run without its context\n");
        return;
    }
    r->size = sizeof *r;
    r->change = 0;
    r->shutter = c->ae_out.shutter;
    r->sgain = c->ae_out.sgain;
    r->igain = c->ae_out.igain;
    r->s_shutter = c->ae_out.s_shutter;
    r->s_sgain = c->ae_out.s_sgain;
    r->s_igain = c->ae_out.s_igain;
    r->bv = c->ae_out.bv;
    r->avg_y = c->ae_out.cur_y / 10;
    r->hdr_ratio = 0;
    c->ae_frames++;
    if (!c->ae)
        return;
    ae_input in;
    memset(&in, 0, sizeof in);
    in.size = sizeof in;
    in.hist = info->hist1;
    in.hist2 = info->hist2;
    in.ir_hist = info->ir_hist;
    in.blk_x = info->blk_x;
    in.blk_y = info->blk_y;
    in.avgs = info->avgs;
    in.fn_x10 = info->fn_x10 ? info->fn_x10 : 18;
    in.shutter = info->shutter;
    in.sgain = info->sgain;
    in.igain = info->igain;
    in.s_shutter = info->s_shutter;
    in.s_sgain = info->s_sgain;
    in.s_igain = info->s_igain;
    in.prev_cur_y = c->ae_out.cur_y;
    in.pre_avg_y = info->pre_avg_y * 10;
    in.hdr_mode = info->hdr_mode;
    in.debug = &c->ae_dbg;
    in.fps = info->fps;
    DoAe(c->ae, &in, &c->ae_out);
    r->size = sizeof *r;
    r->change = c->ae_out.change;
    r->shutter = c->ae_out.shutter;
    r->sgain = c->ae_out.sgain;
    r->igain = c->ae_out.igain;
    r->s_shutter = c->ae_out.s_shutter;
    r->s_sgain = c->ae_out.s_sgain;
    r->s_igain = c->ae_out.s_igain;
    r->bv = c->ae_out.bv;
    r->avg_y = c->ae_out.avg_y / 10;
    r->hdr_ratio = 0;
    r->fn_x10 = c->ae_out.fn_x10;
    r->deband_fps = c->ae_out.deband_fps;
    r->weight_y = c->ae_out.s_cur_y / 10;
}

void SigmaAeRelease(struct builtin *c)
{
    if (c->ae)
        AeRelease(c->ae);
    c->ae = NULL;
}

/* The control of one kind: its debug-level word, or the API id handed to libispalgo with that kind's handle. */
static int kind_ctrl(int id, int level_id, int32_t *level, void *h, int which, algo_ctrl *blk)
{
    if (id == CTRL_REOPEN)
        return 0;
    if (!blk)
        return -1;
    if (id == level_id) {
        if (blk->get)
            *(int32_t *)blk->data = *level;
        else
            *level = *(int32_t *)blk->data;
        blk->status = 0;
        return 0;
    }
    if (!h)
        return -1;
    void *hs[3] = { NULL, NULL, NULL };
    hs[which] = h;
    blk->status = blk->get ? DrvAlgo_IF_ApiGet(id, hs[0], hs[1], hs[2], NULL, blk->len, blk->data)
                           : DrvAlgo_IF_ApiSet(id, hs[0], hs[1], hs[2], NULL, blk->len, blk->data);
    return 0;
}

int SigmaAeCtrl(struct builtin *c, int id, algo_ctrl *blk)
{
    if (!c && id != CTRL_REOPEN)
        return -1;
    return kind_ctrl(id, CTRL_AE_LEVEL, c ? &c->ae_dbg.level : NULL, c ? c->ae : NULL, 0, blk);
}

/* ---- AWB ---- */

int SigmaAwbInit(struct builtin *c, void *unused)
{
    (void)unused;
    c->awb_dbg.enable = 1;
    c->awb_dbg.level = 0;
    awb_input in;
    memset(&in, 0, sizeof in);
    in.init_r = in.init_g = in.init_b = 1024;
    void *cfg = NULL;
    int loaded = LoadIqFile(&cfg, 0) == 0;
    c->awb = AwbInit(cfg, &in, &c->awb_out);
    if (loaded)
        FreeIqFile(&cfg);
    c->awb_frames = 0;
    return 0;
}

/* The AWB computes on every third frame; the frames between repeat its gains with no change. */
void SigmaAwbRun(struct builtin *c, const awb_info *info, awb_result *r)
{
    r->size = sizeof *r;
    r->change = 0;
    r->r = c->awb_out.r;
    r->g = c->awb_out.gr;
    r->b = c->awb_out.b;
    r->ct = c->awb_out.ct;
    uint32_t n = c->awb_frames++;
    if (n % 3 || !c->awb)
        return;
    awb_input in;
    memset(&in, 0, sizeof in);
    in.size = sizeof in;
    in.frame = c->awb_frames;
    in.bv = info->bv;
    in.weight_y = info->weight_y;
    in.hdr = info->hdr;
    in.crop[0] = 1;
    in.crop[1] = 1;
    in.crop[2] = 1920;
    in.crop[3] = 1080;
    in.blk_x = 128;
    in.blk_y = 90;
    in.sample[0] = 4;
    in.sample[1] = 2;
    in.sample_low[0] = 10;
    in.sample_low[1] = 8;
    in.avgs = info->avgs;
    in.avgs_short = info->avgs_short;
    in.debug = &c->awb_dbg;
    DoAwb(c->awb, &in, &c->awb_out);
    r->change = 1;
    r->r = c->awb_out.r;
    r->g = c->awb_out.gr;
    r->b = c->awb_out.b;
    r->ct = c->awb_out.ct;
}

void SigmaAwbRelease(struct builtin *c)
{
    if (!c)
        return;
    if (c->awb)
        AwbRelease(c->awb);
    c->awb = NULL;
}

int SigmaAwbCtrl(struct builtin *c, int id, algo_ctrl *blk)
{
    if (!c && id != CTRL_REOPEN)
        return -1;
    return kind_ctrl(id, CTRL_AWB_LEVEL, c ? &c->awb_dbg.level : NULL, c ? c->awb : NULL, 1, blk);
}

/* ---- AF: created at its first frame, when the lens range is known; no IQ file. The init parameter is unused. ---- */

int SigmaAfInit(struct builtin *c, void *unused)
{
    (void)unused;
    c->af = NULL;
    memset(&c->af_out, 0, sizeof c->af_out);
    return 0;
}

int _SigmaAfInit(struct builtin *c, const af_info *info)
{
    c->af_dbg = (af_debug){ 1, 0 };
    af_init p = { info->min_pos, info->max_pos, 1, info->max_pos - info->min_pos, info->cur_pos,
                  (uint32_t)c->dev, (uint32_t)c->chn };
    af_input in;
    memset(&in, 0, sizeof in);
    in.rate = 30;
    in.stats = info->stats;
    in.cur_pos = info->cur_pos;
    in.debug = &c->af_dbg;
    af_output out = { 0, 0 };
    c->af = AfInit(NULL, &p, &in, &out);
    return 0;
}

void SigmaAfRun(struct builtin *c, const af_info *info, af_result *r)
{
    if (!c->af)
        _SigmaAfInit(c, info);
    af_input in;
    memset(&in, 0, sizeof in);
    in.rate = 30;
    in.stats = info->stats;
    in.cur_pos = info->cur_pos;
    in.debug = &c->af_dbg;
    af_output out = { 0, 0 };
    DoAf(c->af, &in, &out);
    r->change = 1;
    r->next_pos = out.next_pos;
}

void SigmaAfRelease(struct builtin *c)
{
    if (!c)
        return;
    AfRelease(c->af);
    c->af = NULL;
}

int SigmaAfCtrl(struct builtin *c, int id, algo_ctrl *blk)
{
    if (!c && id != CTRL_REOPEN)
        return -1;
    return kind_ctrl(id, CTRL_AF_LEVEL, c ? &c->af_dbg.level : NULL, c ? c->af : NULL, 2, blk);
}

/* ---- the interfaces: one context per (device, channel) for all three kinds ---- */

static struct builtin *ctx_of(int dev, int chn)
{
    struct builtin *c = &ctxs[dev][chn];
    c->dev = dev;
    c->chn = chn;
    return c;
}

#define IFACE(i, c, kind) do { (i)->ctx = (c); \
    (i)->init = (int (*)(void *, void *))Sigma##kind##Init; \
    (i)->release = (void (*)(void *))Sigma##kind##Release; \
    (i)->run = (void (*)(void *, const void *, void *))Sigma##kind##Run; \
    (i)->ctrl = (int (*)(void *, int, void *))Sigma##kind##Ctrl; } while (0)

int Sigma3AGetAeInterface(int dev, int chn, algo_iface *i)  { IFACE(i, ctx_of(dev, chn), Ae); return 0; }
int Sigma3AGetAwbInterface(int dev, int chn, algo_iface *i) { IFACE(i, ctx_of(dev, chn), Awb); return 0; }
int Sigma3AGetAfInterface(int dev, int chn, algo_iface *i)  { IFACE(i, ctx_of(dev, chn), Af); return 0; }
