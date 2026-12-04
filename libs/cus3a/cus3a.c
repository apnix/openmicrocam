/* libcus3a: algorithm registration per channel, the frame thread, the API agent.
 *
 * Where ours differs from the vendor's:
 * - The last CUS3A_Release stops each running algorithm before it clears the channel records.
 * - The API agent answers the running algorithm's failure (its return or its status word) in place of 0; a call no
 *   running algorithm takes still goes to the kernel.
 * - CUS3A_EnableUserspaceAE / AWB / AF switch their own kind, on and off, and tell the kernel the kinds told on so far.
 * - The AWB input's short-frame pointer is NULL without HDR; the AE's initial parameter holds zeros; CUS3A_GetAlgoStatus
 *   is void. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "cus3a.h"

const char sstar_mi_so_version_string[] = "OpenMicroCam libcus3a 1";

/* Statistics buffers; their sizes are what libmi_isp and the kernel write into them. */
#define AE_AVGS_BYTES   46096   /* {blocks x, blocks y} + 128 x 90 x {R, G, B, Y} */
#define AWB_AVGS_BYTES  34568   /* {blocks x, blocks y} + 128 x 90 x {R, G, B} */
#define AF_STATS_BYTES  0x1c00

/* /dev/isp_fe: a command written, an answer read. */
enum { FE_EVENTS = 0, FE_AF_STATS = 2, FE_AF_STATUS = 3 };
struct fe_cmd   { uint32_t dev, mode, chn, unused[2]; };
struct fe_event { uint32_t frame, ae, awb, af, reopen; };   /* one bit per channel */

/* The channel records, locks and threads are exported, so their layout is the vendor's: per channel the kinds
 * switched on through the per-kind calls, two adaptor slots of three algorithms 0x40 apart, the current adaptor
 * and the running flag of each kind. */
struct chan {
    uint8_t    legacy[ALGO_KINDS];
    uint8_t    pad0[5];
    algo_iface builtin[ALGO_KINDS];
    uint32_t   pad1;
    algo_iface customer[ALGO_KINDS];
    uint8_t    adaptor[ALGO_KINDS];
    uint8_t    running[ALGO_KINDS];
    uint8_t    told[ALGO_KINDS];    /* the kinds the kernel was last told are on (ours; the vendor's has pad here) */
    uint8_t    pad2[11];
};
_Static_assert(sizeof(struct chan) == 0x98, "channel record");

union dev_lock { pthread_mutex_t m; uint8_t room[0x1c]; };

struct chan    gCus3AChInfo[CUS3A_DEVS][CUS3A_CHNS];
union dev_lock gCus3AMutexLock[CUS3A_DEVS] = { { PTHREAD_MUTEX_INITIALIZER }, { PTHREAD_MUTEX_INITIALIZER } };
pthread_t      g_thread[CUS3A_DEVS];

struct device {
    volatile int     stop;
    int              users;
    uint8_t          ae_avgs[AE_AVGS_BYTES];
    uint16_t         hist0[128], hist1[128], ir_hist[256];
    uint8_t          awb_avgs[AWB_AVGS_BYTES], awb_short[AWB_AVGS_BYTES];
    uint8_t          af_stats[AF_STATS_BYTES];
};

static struct device devs[CUS3A_DEVS];

#define LOCK(d)  (&gCus3AMutexLock[(d) - devs].m)
#define CHANS(d) (gCus3AChInfo[(d) - devs])

static struct chan *chan_of(int dev, int chn) { return &gCus3AChInfo[dev][chn]; }
static algo_iface *slot_of(struct chan *c, unsigned adaptor, int kind)
{
    return adaptor == ADAPTOR_BUILTIN ? &c->builtin[kind] : &c->customer[kind];
}

static algo_iface *active(struct chan *c, int kind) { return slot_of(c, c->adaptor[kind], kind); }

static void stop_algo(struct chan *c, int kind)
{
    algo_iface *a = active(c, kind);
    if (c->running[kind] && a->release)
        a->release(a->ctx);
    c->running[kind] = 0;
}

/* ---- one frame of each kind ---- */

static void frame_ae(struct device *d, int dev, int chn)
{
    algo_iface *a = active(&CHANS(d)[chn], ALGO_AE);
    if (!a->run)
        return;
    if (MI_ISP_AE_GetAeHwAvgStats(dev, chn, d->ae_avgs) || MI_ISP_AE_GetHisto0HwStats(dev, chn, d->hist0)) {
        printf("cus3a: AE statistics of channel %d not read\n", chn);
        return;
    }
    if (MI_ISP_AE_GetHisto1HwStats(dev, chn, d->hist1))
        memset(d->hist1, 0, sizeof d->hist1);
    if (MI_ISP_AE_GetRgbIrHistoHwStats(dev, chn, d->ir_hist))
        memset(d->ir_hist, 0, sizeof d->ir_hist);
    k_ae_status st;
    memset(&st, 0, sizeof st);
    if (MI_ISP_CUS3A_GetAeStatus(dev, chn, &st)) {
        printf("cus3a: AE status of channel %d not read\n", chn);
        return;
    }
    ae_info in = {
        .size = sizeof(k_ae_status), .hist1 = d->hist0, .hist2 = d->hist1,
        .blk_x = st.blk_x, .blk_y = st.blk_y, .avgs = d->ae_avgs + 8,
        .shutter = st.shutter, .sgain = st.sgain, .igain = st.igain,
        .s_shutter = st.s_shutter, .s_sgain = st.s_sgain, .s_igain = st.s_igain,
        .pre_avg_y = st.pre_avg_y, .hdr_mode = st.hdr_mode, .fn_x10 = st.fn_x10, .fps = st.fps,
        .pre_weight_y = st.pre_weight_y, .ir_hist = d->ir_hist,
    };
    ae_result r = {
        .size = sizeof r, .shutter = st.shutter, .sgain = st.sgain, .igain = st.igain,
        .s_shutter = st.s_shutter, .s_sgain = st.s_sgain, .s_igain = st.s_igain,
        .avg_y = st.pre_avg_y, .fn_x10 = st.fn_x10,
    };
    a->run(a->ctx, &in, &r);
    k_ae_result k;
    memcpy(&k, &r, sizeof k);           /* the kernel's result is the algorithm's without its last word */
    k.size = sizeof k;
    if (MI_ISP_CUS3A_SetAeParam(dev, chn, &k))
        printf("cus3a: AE result of channel %d not taken\n", chn);
}

static void frame_awb(struct device *d, int dev, int chn)
{
    algo_iface *a = active(&CHANS(d)[chn], ALGO_AWB);
    if (!a->run)
        return;
    k_awb_status st;
    memset(&st, 0, sizeof st);
    if (MI_ISP_AWB_GetAwbHwAvgStats(dev, chn, d->awb_avgs) || MI_ISP_CUS3A_GetAwbStatus(dev, chn, &st)) {
        printf("cus3a: AWB statistics of channel %d not read\n", chn);
        return;
    }
    if (st.hdr && MI_ISP_AWB_GetAwbHwAvgStatsShort(dev, chn, d->awb_short)) {
        printf("cus3a: AWB short-frame statistics of channel %d not read\n", chn);
        return;
    }
    awb_info in = {
        .size = sizeof in, .blk_x = st.blk_x, .blk_y = st.blk_y, .r = st.r, .g = st.g, .b = st.b,
        .avgs = d->awb_avgs + 8, .hdr = st.hdr, .avgs_short = st.hdr ? d->awb_short + 8 : NULL,
        .bv = st.bv, .weight_y = st.weight_y,
    };
    awb_result r = { .size = sizeof r, .r = st.r, .g = st.g, .b = st.b };
    a->run(a->ctx, &in, &r);
    /* the kernel checks the header's length, not this size word, which is the AE result's */
    k_awb_result k = { sizeof(k_ae_result), r.change, r.r, r.g, r.b, r.ct };
    if (MI_ISP_CUS3A_SetAwbParam(dev, chn, &k))
        printf("cus3a: AWB result of channel %d not taken\n", chn);
}

static void frame_af(struct device *d, int fd, int dev, int chn)
{
    algo_iface *a = active(&CHANS(d)[chn], ALGO_AF);
    if (!a->run)
        return;
    struct fe_cmd cmd = { dev, FE_AF_STATUS, chn, { 0, 0 } };
    k_af_status st = { sizeof st, 0, 0, 0 };
    if (write(fd, &cmd, sizeof cmd) < 0 || read(fd, &st, sizeof st) < 0)
        memset(&st, 0, sizeof st);
    cmd.mode = FE_AF_STATS;
    if (write(fd, &cmd, sizeof cmd) < 0 || read(fd, d->af_stats, sizeof d->af_stats) < 0)
        memset(d->af_stats, 0, sizeof d->af_stats);
    af_info in = { 4, d->af_stats, st.cur_pos, st.min_pos, st.max_pos };
    af_result r = { 0, 0, 0 };
    a->run(a->ctx, &in, &r);
    k_af_result k = { sizeof k, r.change, r.next_pos };
    if (MI_ISP_CUS3A_SetAfParam(dev, chn, &k))
        printf("cus3a: AF result of channel %d not taken\n", chn);
}

/* ---- starting and stopping on the kernel's enable bits ---- */

static void start_ae(int dev, int chn, struct chan *c)
{
    algo_iface *a = active(c, ALGO_AE);
    if (a->init) {
        k_ae_limits lim;
        memset(&lim, 0, sizeof lim);
        int ret = MI_ISP_CUS3A_GetAeInitStatus(dev, chn, &lim);
        if (ret) {
            printf("cus3a: no sensor limits for channel %d yet (%d), AE waits\n", chn, ret);
            return;
        }
        lim.size = sizeof lim;
        a->init(a->ctx, &lim);
    }
    c->running[ALGO_AE] = 1;
}

static void start_awb(struct chan *c)
{
    algo_iface *a = active(c, ALGO_AWB);
    if (a->init)
        a->init(a->ctx, NULL);
    c->running[ALGO_AWB] = 1;
}

static void start_af(int dev, int chn, struct chan *c)
{
    algo_iface *a = active(c, ALGO_AF);
    if (a->init) {
        k_af_status st;
        memset(&st, 0, sizeof st);
        MI_ISP_CUS3A_GetAfStatus(dev, chn, &st);   /* fails without a lens motor driver; zeros then */
        af_init_param p;
        memset(&p, 0, sizeof p);
        p.size = sizeof p;
        p.cur_pos = st.cur_pos;
        p.min_pos = st.min_pos;
        p.max_pos = st.max_pos;
        p.one = 1;
        p.range = st.max_pos - st.min_pos;
        a->init(a->ctx, &p);
    }
    c->running[ALGO_AF] = 1;
}

static void follow_enable(struct device *d, int dev, int chn, const struct fe_event *ev)
{
    struct chan *c = &CHANS(d)[chn];
    uint32_t bit = 1u << chn;
    pthread_mutex_lock(LOCK(d));
    if ((ev->ae & bit) && !c->running[ALGO_AE])
        start_ae(dev, chn, c);
    else if (!(ev->ae & bit))
        stop_algo(c, ALGO_AE);
    if ((ev->awb & bit) && !c->running[ALGO_AWB])
        start_awb(c);
    else if (!(ev->awb & bit))
        stop_algo(c, ALGO_AWB);
    if ((ev->af & bit) && !c->running[ALGO_AF])
        start_af(dev, chn, c);
    else if (!(ev->af & bit))
        stop_algo(c, ALGO_AF);
    if (ev->reopen & bit) {
        printf("cus3a: camera of channel %d opened again\n", chn);
        for (int k = 0; k < ALGO_KINDS; k++) {
            algo_iface *a = active(c, k);
            if (c->running[k] && a->ctrl)
                a->ctrl(a->ctx, CTRL_REOPEN, NULL);
        }
    }
    pthread_mutex_unlock(LOCK(d));
}

void *Cus3A_ProcRoutine(void *arg)
{
    int dev = (int)(intptr_t)arg;
    struct device *d = &devs[dev];
    int fd = open("/dev/isp_fe", O_RDWR);
    while (!d->stop) {
        struct fe_cmd cmd = { 0, FE_EVENTS, 0, { 0, 0 } };
        struct fe_event ev = { 0, 0, 0, 0, 0 };
        if (write(fd, &cmd, sizeof cmd) < 0) { /* poll reports a bad descriptor */ }
        struct pollfd p = { fd, POLLIN, 0 };
        int n = poll(&p, 1, 1000);
        if (n == 0)
            continue;
        if (n < 0) {
            printf("cus3a: waiting for frames failed, the 3A thread of device %d ends\n", dev);
            break;
        }
        if (p.revents && read(fd, &ev, sizeof ev) < 0)
            memset(&ev, 0, sizeof ev);
        for (int chn = 0; chn < CUS3A_CHNS && !d->stop; chn++)
            follow_enable(d, dev, chn, &ev);
        for (int chn = 0; chn < CUS3A_CHNS && !d->stop; chn++) {
            if (!(ev.frame & (1u << chn)))
                continue;
            struct chan *c = &CHANS(d)[chn];
            pthread_mutex_lock(LOCK(d));
            if (c->running[ALGO_AE])
                frame_ae(d, dev, chn);
            if (c->running[ALGO_AWB] && !d->stop)
                frame_awb(d, dev, chn);
            if (c->running[ALGO_AF] && !d->stop)
                frame_af(d, fd, dev, chn);
            pthread_mutex_unlock(LOCK(d));
        }
    }
    close(fd);
    return NULL;
}

/* ---- the public calls ---- */

int CUS3A_Init(int dev)
{
    struct device *d = &devs[dev];
    if (d->users++ > 0)
        return 0;
    memset(CHANS(d), 0, sizeof gCus3AChInfo[0]);
    d->stop = 0;
    int ret = pthread_create(&g_thread[dev], NULL, Cus3A_ProcRoutine, (void *)(intptr_t)dev);
    if (ret) {
        d->users--;
        printf("cus3a: no 3A thread for device %d (%d)\n", dev, ret);
        return ret;
    }
    char name[16];
    snprintf(name, sizeof name, "3A_Proc_%d", dev);
    pthread_setname_np(g_thread[dev], name);
    struct sched_param sp = { .sched_priority = 95 };
    pthread_setschedparam(g_thread[dev], SCHED_RR, &sp);
    return 0;
}

void CUS3A_Release(int dev)
{
    struct device *d = &devs[dev];
    if (d->users <= 0 || --d->users > 0)
        return;
    d->stop = 1;
    pthread_join(g_thread[dev], NULL);
    pthread_mutex_lock(LOCK(d));
    for (int chn = 0; chn < CUS3A_CHNS; chn++)
        for (int k = 0; k < ALGO_KINDS; k++)
            stop_algo(&CHANS(d)[chn], k);
    memset(CHANS(d), 0, sizeof gCus3AChInfo[0]);
    pthread_mutex_unlock(LOCK(d));
}

int CUS3A_RegInterfaceEX(int dev, int chn, unsigned adaptor, int kind, const algo_iface *iface)
{
    if (kind < 0 || kind >= ALGO_KINDS || adaptor >= ADAPTOR_SLOTS)
        return 0;
    struct device *d = &devs[dev];
    struct chan *c = chan_of(dev, chn);
    pthread_mutex_lock(LOCK(d));
    if (c->adaptor[kind] == adaptor)
        stop_algo(c, kind);
    if (iface)
        *slot_of(c, adaptor, kind) = *iface;
    else
        memset(slot_of(c, adaptor, kind), 0, sizeof(algo_iface));
    pthread_mutex_unlock(LOCK(d));
    return 0;
}

int CUS3A_SetAlgoAdaptor(int dev, int chn, unsigned adaptor, int kind)
{
    if (kind < 0 || kind >= ALGO_KINDS || adaptor >= ADAPTOR_SLOTS)
        return 0;
    struct device *d = &devs[dev];
    struct chan *c = chan_of(dev, chn);
    pthread_mutex_lock(LOCK(d));
    if (c->adaptor[kind] != adaptor) {
        stop_algo(c, kind);
        c->adaptor[kind] = adaptor;
    }
    pthread_mutex_unlock(LOCK(d));
    return 0;
}

int CUS3A_GetAlgoAdaptor(int dev, int chn, int kind)
{
    return chan_of(dev, chn)->adaptor[kind];
}

void CUS3A_GetAlgoStatus(int dev, int chn, uint32_t status[3])
{
    struct chan *c = chan_of(dev, chn);
    for (int k = 0; k < ALGO_KINDS; k++)
        status[k] = c->running[k] != 0;
}

/* Tells the kernel which kinds of a channel are on, and keeps what it was told. */
static int tell_kernel(int dev, int chn, const uint8_t on[ALGO_KINDS])
{
    struct device *d = &devs[dev];
    struct chan *c = chan_of(dev, chn);
    uint8_t on3[ALGO_KINDS];
    pthread_mutex_lock(LOCK(d));
    memcpy(c->told, on, ALGO_KINDS);
    memcpy(on3, on, ALGO_KINDS);
    pthread_mutex_unlock(LOCK(d));
    return MI_ISP_CUS3A_Enable(dev, chn, on3);
}

/* One kind on or off in the kernel's view; the other kinds stay as the kernel was told. A kind never told on is not
 * told off. */
static void tell_kind(int dev, int chn, int kind, int on)
{
    struct device *d = &devs[dev];
    struct chan *c = chan_of(dev, chn);
    uint8_t now[ALGO_KINDS];
    pthread_mutex_lock(LOCK(d));
    memcpy(now, c->told, ALGO_KINDS);
    pthread_mutex_unlock(LOCK(d));
    if (!on && !now[kind])
        return;
    now[kind] = on;
    tell_kernel(dev, chn, now);
}

static int enable_builtin(int dev, int chn, int kind, int on,
                          int (*get)(int, int, algo_iface *))
{
    if (!on) {
        int ret = CUS3A_RegInterfaceEX(dev, chn, ADAPTOR_BUILTIN, kind, NULL);
        tell_kind(dev, chn, kind, 0);
        return ret;
    }
    algo_iface a;
    get(dev, chn, &a);
    int ret = CUS3A_RegInterfaceEX(dev, chn, ADAPTOR_BUILTIN, kind, &a);
    tell_kind(dev, chn, kind, 1);
    return ret;
}

int CUS3A_EnableUserspaceAE(int dev, int chn, int on)  { return enable_builtin(dev, chn, ALGO_AE, on, Sigma3AGetAeInterface); }
int CUS3A_EnableUserspaceAWB(int dev, int chn, int on) { return enable_builtin(dev, chn, ALGO_AWB, on, Sigma3AGetAwbInterface); }
int CUS3A_EnableUserspaceAF(int dev, int chn, int on)  { return enable_builtin(dev, chn, ALGO_AF, on, Sigma3AGetAfInterface); }

int CUS3A_CreateChannel(int dev, int chn)
{
    static const char *const kind_name[] = { "AE", "AWB", "AF" };
    int (*const enable[])(int, int, int) = { CUS3A_EnableUserspaceAE, CUS3A_EnableUserspaceAWB, CUS3A_EnableUserspaceAF };
    for (int k = 0; k < ALGO_KINDS; k++)
        if (enable[k](dev, chn, 1)) {
            printf("cus3a: built-in %s not started\n", kind_name[k]);
            return -1;
        }
    return 0;
}

int CUS3A_DestroyChannel(int dev, int chn)
{
    CUS3A_EnableUserspaceAE(dev, chn, 0);
    CUS3A_EnableUserspaceAWB(dev, chn, 0);
    CUS3A_EnableUserspaceAF(dev, chn, 0);
    return 0;
}

/* Deprecated: a customer algorithm per kind; a NULL one gives the kind back to the built-in adaptor. */
int CUS3A_RegInterface(int dev, int chn, const algo_iface *ae, const algo_iface *awb, const algo_iface *af)
{
    const algo_iface *given[ALGO_KINDS] = { ae, awb, af };
    for (int k = 0; k < ALGO_KINDS; k++) {
        if (given[k]) {
            CUS3A_RegInterfaceEX(dev, chn, ADAPTOR_CUSTOMER, k, given[k]);
            CUS3A_SetAlgoAdaptor(dev, chn, ADAPTOR_CUSTOMER, k);
        } else {
            CUS3A_SetAlgoAdaptor(dev, chn, ADAPTOR_BUILTIN, k);
        }
    }
    static const uint8_t all_on[ALGO_KINDS] = { 1, 1, 1 };
    return tell_kernel(dev, chn, all_on) ? -1 : 0;
}

/* Deprecated: replaces the current adaptor's algorithm of one kind; the kernel gets only the kinds set this way. */
static int reg_one(int dev, int chn, int kind, const algo_iface *iface)
{
    struct device *d = &devs[dev];
    struct chan *c = chan_of(dev, chn);
    pthread_mutex_lock(LOCK(d));
    stop_algo(c, kind);
    algo_iface *a = active(c, kind);
    if (iface)
        *a = *iface;
    else
        memset(a, 0, sizeof *a);
    c->legacy[kind] = iface != NULL;
    uint8_t on3[ALGO_KINDS] = { c->legacy[0], c->legacy[1], c->legacy[2] };
    pthread_mutex_unlock(LOCK(d));
    return tell_kernel(dev, chn, on3) ? -1 : 0;
}

int CUS3A_AERegInterface(int dev, int chn, const algo_iface *iface)  { return reg_one(dev, chn, ALGO_AE, iface); }
int CUS3A_AWBRegInterface(int dev, int chn, const algo_iface *iface) { return reg_one(dev, chn, ALGO_AWB, iface); }
int CUS3A_AFRegInterface(int dev, int chn, const algo_iface *iface)  { return reg_one(dev, chn, ALGO_AF, iface); }

unsigned CUS3A_GetVersion(char *text)
{
    if (text)
        memcpy(text, "CUS3A_V1.5", 11);
    return 0x10001;
}

/* ---- the API agent ---- */

/* The running algorithm's control for an API id: 1 when it took the call, with its failure (its return, else its
 * status word; 0 for none) in *answer; 0 when none runs, and the call is not served here. */
static int ctrl_algo(int dev, int chn, int kind, int id, algo_ctrl *blk, int *answer)
{
    struct device *d = &devs[dev];
    struct chan *c = chan_of(dev, chn);
    int taken = 0;
    pthread_mutex_lock(LOCK(d));
    algo_iface *a = active(c, kind);
    if (c->running[kind] && a->ctrl) {
        int rc = a->ctrl(a->ctx, id, blk);
        *answer = rc ? rc : blk ? blk->status : 0;
        taken = 1;
    }
    pthread_mutex_unlock(LOCK(d));
    return taken;
}

static int to_algo(int dev, int chn, int kind, int id, algo_ctrl *blk)
{
    int answer;
    return ctrl_algo(dev, chn, kind, id, blk, &answer) ? 0 : -1;
}

int Cus3A_ProcAeCtrl(int dev, int chn, int id, algo_ctrl *blk)  { return to_algo(dev, chn, ALGO_AE, id, blk); }
int Cus3A_ProcAwbCtrl(int dev, int chn, int id, algo_ctrl *blk) { return to_algo(dev, chn, ALGO_AWB, id, blk); }
int Cus3A_ProcAfCtrl(int dev, int chn, int id, algo_ctrl *blk)  { return to_algo(dev, chn, ALGO_AF, id, blk); }

/* Which algorithm an API id belongs to: an algorithm kind, NOBODY (answered 0 here) or KERNEL. */
enum { NOBODY = -1, KERNEL = -2 };
static int owner_of(uint32_t id)
{
    if (id >= 0x1400 && id < 0x1800) return ALGO_AE;
    if (id >= 0x1800 && id < 0x1c00) return ALGO_AWB;
    if (id >= 0x1c00 && id < 0x2000) return ALGO_AF;
    if (id == 0x240f || (id >= 0x2c03 && id <= 0x2c06)) return ALGO_AWB;   /* AWB calibration and its statistics */
    if (id == CTRL_AE_LEVEL) return ALGO_AE;
    if (id == CTRL_AWB_LEVEL) return ALGO_AWB;
    if (id == CTRL_AF_LEVEL) return ALGO_AF;
    if (id >= 0x2fff && id <= 0x3100) return NOBODY;
    return KERNEL;
}

static uint32_t agent(const api_header *h, void *data, int get)
{
    int kind = owner_of(h->id);
    if (kind == NOBODY)
        return 0;
    if (kind == KERNEL)
        return TO_KERNEL;
    algo_ctrl blk = { .get = get, .len = h->len, .id = h->id, .chn = h->chn, .data = data };
    int answer = 0;
    return ctrl_algo(h->dev, h->chn, kind, h->id, &blk, &answer) ? (uint32_t)answer : TO_KERNEL;
}

uint32_t Cus3A_SetIspApiData(const api_header *h, void *data) { return agent(h, data, 0); }
uint32_t Cus3A_GetIspApiData(const api_header *h, void *data) { return agent(h, data, 1); }
