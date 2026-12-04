/* libcus3a: runs AE, AWB and AF algorithms for the ISP channels in user space. Per device one thread waits for the
 * frame events of /dev/isp_fe, gives each running algorithm the statistics of its channel and hands the results back to
 * the kernel; the application's AE / AWB / AF API calls reach the running algorithm through the API agent below.
 * The layouts here are the interface the callers (libmi_isp, customer algorithms) and the kernel share with us. */
#ifndef CUS3A_H
#define CUS3A_H

#include <stdint.h>
#include "ispalgo.h"

#define CUS3A_DEVS 2
#define CUS3A_CHNS 16

enum { ALGO_AE, ALGO_AWB, ALGO_AF, ALGO_KINDS };
enum { ADAPTOR_BUILTIN, ADAPTOR_CUSTOMER, ADAPTOR_SLOTS };

#define CTRL_REOPEN     0x69      /* ctrl id: the camera was opened again */
#define CTRL_AE_LEVEL   0x3000    /* the built-in adaptor's debug level words */
#define CTRL_AWB_LEVEL  0x3001
#define CTRL_AF_LEVEL   0x3003
#define TO_KERNEL       0xA0078008u  /* agent answer: "not mine, issue the ioctl" */

/* What a caller registers per algorithm kind. AWB init is called with the context only. */
typedef struct {
    void *ctx;
    int  (*init)(void *ctx, void *param);
    void (*release)(void *ctx);
    void (*run)(void *ctx, const void *info, void *result);
    int  (*ctrl)(void *ctx, int id, void *param);
} algo_iface;

/* The block an algorithm's ctrl gets for an API id. */
typedef struct {
    uint32_t get;           /* 0 set, 1 get */
    uint32_t unused1;
    uint32_t len;
    uint32_t id;
    uint32_t chn;
    uint32_t unused5;
    int32_t  status;        /* the algorithm's answer; the agent does not pass it on */
    void    *data;
} algo_ctrl;

/* The header libmi_isp passes to the API agent. */
typedef struct {
    uint32_t head;
    uint32_t len;
    uint32_t id;
    uint32_t chn;
    uint32_t dev;
    uint32_t tail;
} api_header;

/* ---- kernel side (CUS3A ids 0x2Exx) ---- */
typedef struct {            /* 0x2E04, 108 bytes */
    uint32_t size;
    uint8_t  sensor_id[32];
    uint32_t shutter, shutter_step, shutter_min, shutter_max;
    uint32_t sgain, sgain_min, sgain_max;
    uint32_t igain, igain_max;
    uint32_t fn_x10, fps;
    uint32_t s_shutter_step, s_shutter_min, s_shutter_max;
    uint32_t s_sgain_min, s_sgain_max;
    uint32_t blk_x, blk_y;
} k_ae_limits;

typedef struct __attribute__((packed)) {   /* 0x2E05, 65 bytes */
    uint32_t size;
    uint32_t hist1, hist2;  /* pointers, unused */
    uint32_t blk_x, blk_y;
    uint32_t avgs;
    uint32_t shutter, sgain, igain;
    uint32_t s_shutter, s_sgain, s_igain;
    uint32_t pre_avg_y;
    uint8_t  hdr_mode;
    uint32_t fn_x10;
    uint32_t fps;
    uint32_t pre_weight_y;
} k_ae_status;

typedef struct {            /* 0x2E06, 56 bytes */
    uint32_t size, change;
    uint32_t shutter, sgain, igain;
    uint32_t s_shutter, s_sgain, s_igain;
    uint32_t bv, avg_y, hdr_ratio, fn_x10, deband_fps, weight_y;
} k_ae_result;

typedef struct __attribute__((packed)) {   /* 0x2E09, 41 bytes */
    uint32_t size;
    uint32_t blk_x, blk_y;
    uint32_t r, g, b;
    uint32_t avgs;
    uint8_t  hdr;
    uint32_t avgs_short;
    uint32_t bv;
    uint32_t weight_y;
} k_awb_status;

typedef struct {            /* 0x2E0A, 24 bytes */
    uint32_t size, change, r, g, b, ct;
} k_awb_result;

typedef struct {            /* 0x2E20 and isp_fe mode 3, 16 bytes */
    uint32_t size, min_pos, max_pos, cur_pos;
} k_af_status;

typedef struct {            /* 0x2E21, 12 bytes */
    uint32_t size, change, next_pos;
} k_af_result;

/* ---- algorithm side ---- */
typedef struct {            /* run input of an AE, 0x48 */
    uint32_t size;
    void    *hist1, *hist2;
    uint32_t blk_x, blk_y;
    void    *avgs;
    uint32_t shutter, sgain, igain;
    uint32_t s_shutter, s_sgain, s_igain;
    uint32_t pre_avg_y;
    uint8_t  hdr_mode;
    uint32_t fn_x10;
    uint32_t fps;
    uint32_t pre_weight_y;
    void    *ir_hist;
} ae_info;

typedef struct {            /* run result of an AE, 0x3c */
    uint32_t size, change;
    uint32_t shutter, sgain, igain;
    uint32_t s_shutter, s_sgain, s_igain;
    uint32_t bv, avg_y, hdr_ratio, fn_x10, deband_fps, weight_y;
    uint32_t spare;
} ae_result;

typedef struct {            /* run input of an AWB, 0x2c */
    uint32_t size;
    uint32_t blk_x, blk_y;
    uint32_t r, g, b;
    void    *avgs;
    uint8_t  hdr;
    void    *avgs_short;
    uint32_t bv;
    uint32_t weight_y;
} awb_info;

typedef struct {            /* run result of an AWB, 0x18 */
    uint32_t size, change, r, g, b, ct;
} awb_result;

typedef struct {            /* init parameter of an AF, 0x118 */
    uint32_t size;
    uint8_t  unused[0x100];
    uint32_t cur_pos, min_pos, max_pos;
    uint32_t one;
    uint32_t range;
} af_init_param;

typedef struct {            /* run input of an AF, 0x14 */
    uint32_t size;
    void    *stats;
    uint32_t cur_pos, min_pos, max_pos;
} af_info;

typedef struct {            /* run result of an AF, 0x0c */
    uint32_t size, change, next_pos;
} af_result;

/* the frame loop, cus3a.c */
int  CUS3A_RegInterfaceEX(int dev, int chn, unsigned adaptor, int kind, const algo_iface *iface);

/* the built-in adaptor, builtin.c */
int Sigma3AGetAeInterface(int dev, int chn, algo_iface *iface);
int Sigma3AGetAwbInterface(int dev, int chn, algo_iface *iface);
int Sigma3AGetAfInterface(int dev, int chn, algo_iface *iface);

/* the vendor's libmi_isp, resolved in the process */
int MI_ISP_AE_GetAeHwAvgStats(int dev, int chn, void *data);
int MI_ISP_AE_GetHisto0HwStats(int dev, int chn, void *data);
int MI_ISP_AE_GetHisto1HwStats(int dev, int chn, void *data);
int MI_ISP_AE_GetRgbIrHistoHwStats(int dev, int chn, void *data);
int MI_ISP_AWB_GetAwbHwAvgStats(int dev, int chn, void *data);
int MI_ISP_AWB_GetAwbHwAvgStatsShort(int dev, int chn, void *data);
int MI_ISP_CUS3A_Enable(int dev, int chn, void *data);
int MI_ISP_CUS3A_GetAeInitStatus(int dev, int chn, void *data);
int MI_ISP_CUS3A_GetAeStatus(int dev, int chn, void *data);
int MI_ISP_CUS3A_SetAeParam(int dev, int chn, void *data);
int MI_ISP_CUS3A_GetAwbStatus(int dev, int chn, void *data);
int MI_ISP_CUS3A_SetAwbParam(int dev, int chn, void *data);
int MI_ISP_CUS3A_GetAfStatus(int dev, int chn, void *data);
int MI_ISP_CUS3A_SetAfParam(int dev, int chn, void *data);
int MI_ISP_GetIspRoot(int dev, int chn, void *data);

#endif
