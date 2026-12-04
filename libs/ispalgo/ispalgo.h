/* libispalgo: auto exposure, auto white balance and contrast auto focus for the SigmaStar ISP, configured from the
 * IQ file. This header is the library's interface: the entry points and the structs its callers pass. */
#ifndef ISPALGO_H
#define ISPALGO_H

#include <stdint.h>

typedef struct {                /* 0x5c */
    char     sensor_id[32];
    uint16_t fn_x10;
    uint16_t shutter_min;       /* µs */
    uint16_t sgain_min;         /* 1024 = 1x */
    uint16_t s_shutter_min;     /* HDR short frame */
    uint16_t s_sgain_min;
    uint16_t pad;
    uint32_t size;
    uint32_t fps;
    uint32_t shutter;
    uint32_t shutter_step;
    uint32_t s_shutter_step;
    uint32_t sgain;
    uint32_t igain;
    uint32_t igain_max;
    uint32_t shutter_max;
    uint32_t sgain_max;
    uint32_t s_shutter_max;
    uint32_t s_sgain_max;
} ae_init_param;

typedef struct { int32_t enable, level; } ae_debug;

typedef struct {                /* 0x58 */
    uint32_t  size;
    uint16_t *hist;             /* 128 bins of luma */
    uint16_t *hist2;
    uint16_t *ir_hist;          /* 256 bins */
    uint32_t  blk_x, blk_y;
    uint8_t  *avgs;             /* blk_x * blk_y x {R, G, B, Y} */
    uint8_t  *avgs_short;       /* HDR short frame; NULL when linear */
    uint16_t  fn_x10, pad;
    uint32_t  shutter, sgain, igain;
    uint32_t  s_shutter, s_sgain, s_igain;
    uint32_t  prev_cur_y;
    uint32_t  pre_avg_y;
    uint32_t  unused44, unused48;
    uint8_t   hdr_mode, pad4d[3];
    ae_debug *debug;
    uint32_t  fps;
} ae_input;

typedef struct {                /* 0x90 */
    uint32_t size;
    uint32_t change;
    uint32_t shutter, sgain, igain;
    uint32_t s_shutter, s_sgain, s_igain;
    int32_t  bv;
    uint32_t cur_y;             /* Y x 10, weighted */
    uint32_t avg_y;
    uint32_t s_cur_y;
    uint32_t s_avg_y;
    uint32_t target;
    uint32_t stable;
    uint32_t at_limit;
    uint16_t hdr_lut_n, pad42;
    uint32_t bv_hist[16];
    uint32_t deband_fps;
    uint16_t fn_x10;
    uint8_t  hist_top;
    uint8_t  pad8b;
    uint16_t gamma_blend;       /* Strategy-EX blend ratio + 1 */
    uint16_t pad8e;
} ae_output;

typedef struct { int32_t enable, mwb_enable, mwb_r, mwb_b, level; } awb_debug;

typedef struct {                /* 0x48 */
    uint32_t   size;
    uint32_t   frame;
    int32_t    bv;
    uint32_t   weight_y;
    uint16_t   unused10;
    uint8_t    hdr, pad13;
    uint16_t   init_r, init_g, init_b, pad1a;
    uint32_t   crop[4];          /* x, y, w, h */
    uint16_t   blk_x, blk_y;
    uint16_t   sample[2];        /* normal light */
    uint16_t   sample_low[2];    /* low light */
    uint32_t   unused38;
    uint8_t   *avgs;             /* 128 x 90 x {R, G, B} */
    uint8_t   *avgs_short;
    awb_debug *debug;
} awb_input;

typedef struct {                /* 0x44 */
    uint32_t window[5];         /* crop and blocks proposed for the next frame */
    uint8_t  unused14[14];
    uint16_t r, gr, gb, b;
    uint16_t ct;
    uint32_t ccm_update;
    uint16_t ccm[9];
    uint16_t pad42;
} awb_output;

typedef struct { uint32_t min_pos, max_pos, one, range, cur_pos, dev, chn; } af_init;
typedef struct { int32_t enable, level; } af_debug;
typedef struct {                /* 0x18 */
    uint32_t  unused0, unused4;
    uint32_t  rate;
    void     *stats;            /* 16 x AF_STATS_PARAM_t */
    uint32_t  cur_pos;
    af_debug *debug;
} af_input;
typedef struct { uint32_t change, next_pos; } af_output;

void *AeInit(void *cfg, const ae_init_param *p, const ae_input *in, ae_output *out);
int   DoAe(void *h, const ae_input *in, ae_output *out);
int   AeRelease(void *h);
void *AwbInit(void *cfg, const awb_input *in, awb_output *out);
int   DoAwb(void *h, const awb_input *in, awb_output *out);
int   AwbRelease(void *h);
void *AfInit(void *cfg, const af_init *p, const af_input *in, af_output *out);
int   DoAf(void *h, const af_input *in, af_output *out);
int   AfRelease(void *h);
int   DrvAlgo_IF_ApiSet(int id, void *ae, void *awb, void *af, void *iq, unsigned len, void *data);
int   DrvAlgo_IF_ApiGet(int id, void *ae, void *awb, void *af, void *iq, unsigned len, void *data);
int   IspLoadIqCfg(void **cfg, const void *file, unsigned size);
void  IspFreeIqCfg(void **cfg);
const char *IspAlgoVerInfo(void);

#endif
