/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#ifndef MICROCAM_MHAL_ISP_ABI_H
#define MICROCAM_MHAL_ISP_ABI_H

#include <linux/bug.h>
#include <linux/stddef.h>
#include <linux/types.h>
#include <linux/mutex.h>
#include <linux/semaphore.h>
#include <mhal/core.h>
#include <mhal/cmdq_if.h>
#include <mhal/isp_if.h>

/* A mutex and a semaphore in the room the vendor's layout gives them. */
struct isp_mutex {
	struct mutex lock;
	u8 room[0x28 - sizeof(struct mutex)];
};

struct isp_sem {
	struct semaphore sem;
	u8 room[0x20 - sizeof(struct semaphore)];
};

/* [R] isp-2-ispmid-mload-ispscl.md §§2, 3.2, 10 and 11, the ARM32 mhal.ko and the MI caller. */
struct isp_mem_ops {
	int (*alloc)(u32 owner, const char *name, u32 size, u64 *addr);
	int (*free)(u32 owner, u64 addr);
	void *(*map)(u64 addr, u32 size, u8 cached);
	void (*unmap)(void *va);
	void (*flush)(void *va, u32 size);
};

/* The tables MLOAD loads into the ISP's SRAMs, in the order of its table ids. */
enum iq_mload_id {
	IQ_ML_FPN, IQ_ML_FPN_P1, IQ_ML_ALSC, IQ_ML_GAMMA_YUV, IQ_ML_GAMMA_16_TO_16,
	IQ_ML_SDC, IQ_ML_WDR_NONLINEAR, IQ_ML_WDR_LINEAR, IQ_ML_WDR_HW,
	IQ_ML_WDR_CURVE, IQ_ML_WDR_CURVE_PREV, IQ_ML_WDR_ALPHA, IQ_ML_WDR_SAT,
	IQ_ML_GAMMA_RGB, IQ_ML_COUNT,
};

/*
 * MLOAD's frame buffer, and the image of it the IQ fills: each table in the SRAM's own entry layout, at a 16-byte
 * boundary (MLOAD's address registers count 16-byte units).
 */
#define IQ_ML_TABLE(name, bytes) u8 name[bytes] __aligned(16)
struct iq_mload_tables {
	IQ_ML_TABLE(fpn, 0x204);
	IQ_ML_TABLE(fpn_p1, 0x204);
	IQ_ML_TABLE(alsc, 0xe58);
	IQ_ML_TABLE(gamma_yuv, 0x800);
	IQ_ML_TABLE(gamma_16_to_16, 0x800);
	IQ_ML_TABLE(sdc, 0x400);
	IQ_ML_TABLE(wdr_nonlinear, 0x44);
	IQ_ML_TABLE(wdr_linear, 0x44);
	IQ_ML_TABLE(wdr_hw, 0x800);
	IQ_ML_TABLE(wdr_curve, 0x40);
	IQ_ML_TABLE(wdr_curve_prev, 0x40);
	IQ_ML_TABLE(wdr_alpha, 0x44);
	IQ_ML_TABLE(wdr_sat, 0x44);
	IQ_ML_TABLE(gamma_rgb, 0x800);
};
#undef IQ_ML_TABLE

/* The IQ's image of MLOAD's buffer, then which tables changed. */
struct iq_mload_shadow {
	struct iq_mload_tables table;
	u8 dirty[IQ_ML_COUNT];
};

struct isp_instance_id {
	u32 dev, channel;
};

struct isp_early_attr {
	u32 version, size;
	u8 data[0x40];
};

enum isp_input_type {
	ISP_INPUT_YUV = 1, ISP_INPUT_BAYER, ISP_INPUT_VIF,
};

struct isp_input_cfg {
	u32 bind, pixel, precision, reserved0;
	u32 width, height, input, hdr, nr3d, fbc;
	u32 wdma, sensor;
	u8 ack_tie, reserved1[3];
	u32 pass, field, reserved2;
	u32 imi;
};

struct isp_instance {
	u32 dev, x, y, width, height, input, pixel, precision;
	struct isp_mem_ops memory;
	u32 hdr, channel, nr3d, rotation;
	struct isp_early_attr early;
	s32 sensor, wdma;
	u8 ack_tie, reserved0[3];
	u32 fbc, reserved1, imi;
};

enum isp_open_mode {
	ISP_OPEN_REALTIME = 0, ISP_OPEN_REALTIME_HDR, ISP_OPEN_BAYER,
	ISP_OPEN_BAYER_HDR, ISP_OPEN_YUV = 5,
};

struct isp_open_attr {
	u32 dev, reserved0[2];
	u32 width, height, pixel, bayer, mode, hdr, yuv_order;
	const struct isp_mem_ops *memory;
	u32 channel;
	u32 crop_x, crop_y, crop_w, crop_h, out_w, out_h;
	u32 imi, open_imi;
	s32 sensor, wdma;
	u32 nr3d, rotation;
	u8 ack_tie, reserved1[3];
	struct isp_early_attr early;
};

struct isp_dma_port {
	u8 enable, reserved0[3];
	u32 pixel;
	u64 address[3];
	u32 pitch[3], reserved1;
	u64 meta;
};

struct isp_ext_dma_port {
	struct isp_dma_port image;
	u8 crop, reserved;
	u16 x, y, width, height;
};

/* 68-byte ExtWdma configuration passed by value to DrvIsp_ExtWdmaActConfig. */
struct isp_ext_wdma_cfg {
	u32 width, height, reserved0, reserved1, node;
	u32 addr0, addr1, pitch0, pitch1;
	u16 enable, ext_fmt, reserved2, crop_en;
	u32 crop_x, crop_y, crop_w, crop_h;
	u8 comp_en, req_cnt, reserved3, req_len, reserved4, req_thd, reserved5, node9_flag;
};

struct isp_process_desc {
	u64 address[3];
	u32 pitch[3], reserved0;
	u64 meta;
	u8 reserved1[0x48];
	struct isp_ext_dma_port ext;
	struct isp_dma_port ir;
};

struct isp_chn;
struct isp_channel;

/* A DMA buffer mid keeps: where it is and how big, then the picture it holds. */
struct mid_dma_buf {
	u32 pa, miu, size;
	void *va;
	u32 stride, width, height;
};

/* frame's two CMDQ batch buffers: one DMA area in two items, the one filling and the one sent. */
struct cq_reg_masked;
struct isp_mid_batches {
	struct cq_reg_masked *base;
	void *pool;
	u32 pa, miu, bytes, item_bytes;
	void *items[2];
	bool pending[2];
	u32 count[2];
	u32 slot;		/* the item filling */
};

struct isp_mid_abi {
	/* The channels. */
	struct isp_channel *channel[32];
	u32 cus3a[32];
	u32 ctrl_next[32];	/* per channel, the next open's nCtrlFlag when bit 31 is set (dbg writes it) */
	u32 active_channel;
	s32 simple_count;
	u32 ctx_seq, last_fence, done_count;

	/* The locks, the workers and the VIF's callbacks. */
	struct isp_mutex process_lock;
	u8 sensor_worker[0x5c];
	void *vif_callback[8];

	/* Memory. */
	struct isp_mem_ops memory;
	struct mid_dma_buf hdr_buf;

	/* The command engine and the MLOAD writer. */
	struct cq_iface *service, *target;
	struct slave_service { struct cq_iface *interface; s32 id; } index_service;	/* frame's index-mode CMDQ slave */
	struct isp_mid_batches batches;
	u32 batch_mode, largest_batch, command_count;
	void *frame_ring;
	struct isp_mload_writer writer;
};
extern struct isp_mid_abi g_tIspMidHandler;

struct isp_fe_command {
	u32 dev, mode, channel, reserved[2];
};

struct isp_fe_event {
	u32 frame, ae, awb, af, reopen;
};

struct isp_ae_block { u8 r, g, b, y; };
struct isp_awb_block { u8 r, g, b; };

struct isp_stats_area {
	struct isp_ae_block ae[1024];
	struct isp_awb_block awb[128 * 90];
	u16 histogram[2][256];
	u8 af[0x1c00];
	struct isp_awb_block awb_short[128 * 90];
	u16 histogram_short[256], rgbir[256];
	u8 ne[0x240], reserved[0x40];
};

struct isp_cus_ae_stats {
	u32 blocks_x, blocks_y;
	struct isp_ae_block block[128 * 90];
};

struct isp_cus_awb_stats {
	u32 blocks_x, blocks_y;
	struct isp_awb_block block[128 * 90];
};

struct isp_exposure { u32 shutter, sensor_gain, isp_gain; };

struct isp_cus_ae_result {
	u32 size, change;
	struct isp_exposure long_exp, short_exp;
	s32 bv;
	u32 avg_y, hdr_ratio, aperture, deband_fps, weight_y;
};

struct isp_cus_ae_init {
	u32 size;
	u8 sensor_id[32];
	u32 shutter, shutter_step, shutter_min, shutter_max;
	u32 sensor_gain, sensor_gain_min, sensor_gain_max;
	u32 isp_gain, isp_gain_max;
	u32 aperture, fps;
	u32 short_shutter_step, short_shutter_min, short_shutter_max;
	u32 short_sensor_gain_min, short_sensor_gain_max;
	u32 blocks_x, blocks_y;
};

struct isp_cus_ae_info {
	u32 size, hist1, hist2, blocks_x, blocks_y, averages;
	struct isp_exposure long_exp, short_exp;
	u32 previous_avg_y;
	u8 hdr;
	u32 aperture, fps, previous_weight_y;
} __packed;

struct isp_cus_awb_info {
	u32 size, blocks_x, blocks_y, r, g, b, averages;
	u8 hdr;
	u32 short_averages;
	s32 bv;
	u32 weight_y;
} __packed;

struct isp_cus_af_info { u32 size, minimum, maximum, current_pos; };
struct isp_cus_af_result { u32 size, change, next_pos; };
struct isp_cus_af_statistics {
	struct isp_af_record {
		u8 iir1[16][5], iir2[16][5], luma[16][5], fir_v[16][5], fir_h[16][5];
		u8 y_sat[16][3];
	} record[16];
};
struct isp_cus_af_filter { u16 coefficients[42]; u8 geometry[56]; };
struct isp_cus_af_y { u8 r, g, b; };
struct isp_cus_af_filter_sq { u8 bytes[52]; };
struct isp_cus_af_prefilter { u8 bytes[12]; };
struct isp_cus_af_y_map { u8 bytes[28]; };
struct isp_cus_af_ldg { u8 bytes[40]; };
struct isp_cus_stats_window { u8 bytes[10]; };
struct isp_cus_image_resolution { u8 bytes[16]; };
struct isp_cus_out_image { u8 bytes[20]; };
struct isp_cus_hdr_raw { u8 bytes[24]; };
struct isp_cus_i2c { u8 bytes[24]; };
struct isp_cus_raw_image { u32 node, miu; };

struct isp_cus_awb_result {
	u32 size, change, r, g, b, ct;
};

struct isp_cus_3a_enable { u8 ae, awb, af; };
struct isp_cus_awb_sample { u32 blocks_x, blocks_y, ratio; };
struct isp_cus_af_window { u32 index, x0, y0, x1, y1; };
struct isp_cus_af_mode { u32 mode, vertical_blocks; };
struct isp_cus_crop { u16 x, y, width, height; };

struct isp_frame_info {
	u64 pts;
	u32 shutter, gain, ct, reserved;
};

enum isp_cus_id {
	ISP_CUS_AE_AVG = 0x2e01, ISP_CUS_HIST0, ISP_CUS_HIST1,
	ISP_CUS_AE_INIT, ISP_CUS_AE_INFO, ISP_CUS_AE_RESULT, ISP_CUS_AWB_AVG,
	ISP_CUS_ENABLE, ISP_CUS_AWB_INFO, ISP_CUS_AWB_RESULT,
	ISP_CUS_AE_BLOCKS, ISP_CUS_AWB_SAMPLE, ISP_CUS_AF_STATS, ISP_CUS_AF_WINDOW,
	ISP_CUS_AF_FILTER, ISP_CUS_AF_FILTER_SQ, ISP_CUS_AF_MODE, ISP_CUS_HIST_WINDOW,
	ISP_CUS_RESOLUTION, ISP_CUS_OUT_IMAGE, ISP_CUS_OUT_COUNT, ISP_CUS_HDR_RAW,
	ISP_CUS_FRAME_INFO, ISP_CUS_SENSOR_I2C, ISP_CUS_AWB_SHORT, ISP_CUS_RAW_IMAGE,
	ISP_CUS_RGBIR_HIST = 0x2e1e,
	ISP_CUS_AF_INFO = 0x2e20, ISP_CUS_AF_RESULT, ISP_CUS_AE_CROP, ISP_CUS_AWB_CROP,
	ISP_CUS_AF_Y, ISP_CUS_AF_SOURCE, ISP_CUS_AF_PRE, ISP_CUS_AF_Y_MAP, ISP_CUS_AF_LDG,
};

static inline void isp_abi_check(void)
{
	BUILD_BUG_ON(sizeof(struct isp_mem_ops) != 0x14);
	BUILD_BUG_ON(sizeof(struct isp_mload_writer) != 0x14);
	BUILD_BUG_ON(sizeof(struct isp_ext_wdma_cfg) != 0x44);
	BUILD_BUG_ON(sizeof(struct ispscl_yuv2b_cfg) != 0x28);
	BUILD_BUG_ON(sizeof(struct isp_instance) != 0xa4);
	BUILD_BUG_ON(offsetof(struct isp_instance, memory) != 0x20);
	BUILD_BUG_ON(offsetof(struct isp_instance, early) != 0x44);
	BUILD_BUG_ON(offsetof(struct isp_instance, imi) != 0xa0);
	BUILD_BUG_ON(sizeof(struct isp_input_cfg) != 0x44);
	BUILD_BUG_ON(offsetof(struct isp_input_cfg, input) != 0x18);
	BUILD_BUG_ON(offsetof(struct isp_input_cfg, imi) != 0x40);
	BUILD_BUG_ON(sizeof(struct isp_open_attr) != 0xac);
	BUILD_BUG_ON(offsetof(struct isp_open_attr, memory) != 0x28);
	BUILD_BUG_ON(offsetof(struct isp_open_attr, early) != 0x64);
	BUILD_BUG_ON(sizeof(struct isp_process_desc) != 0xf8);
	BUILD_BUG_ON(offsetof(struct isp_process_desc, ext) != 0x78);
	BUILD_BUG_ON(offsetof(struct isp_process_desc, ir) != 0xc0);
	BUILD_BUG_ON(offsetof(struct isp_ext_dma_port, x) != 0x3a);
	BUILD_BUG_ON(sizeof(struct isp_fe_command) != 20);
	BUILD_BUG_ON(sizeof(struct isp_fe_event) != 20);
	BUILD_BUG_ON(sizeof(struct isp_stats_area) != 0x14480);
	BUILD_BUG_ON(offsetof(struct isp_stats_area, awb_short) != 0xb700);
	BUILD_BUG_ON(offsetof(struct isp_stats_area, ne) != 0x14200);
	BUILD_BUG_ON(sizeof(struct isp_cus_ae_stats) != 46088);
	BUILD_BUG_ON(sizeof(struct isp_cus_awb_stats) != 34568);
	BUILD_BUG_ON(sizeof(struct isp_cus_ae_init) != 108);
	BUILD_BUG_ON(sizeof(struct isp_cus_ae_info) != 65);
	BUILD_BUG_ON(sizeof(struct isp_cus_awb_info) != 41);
	BUILD_BUG_ON(sizeof(struct isp_cus_af_statistics) != 7168);
	BUILD_BUG_ON(sizeof(struct isp_cus_af_filter) != 140);
	BUILD_BUG_ON(sizeof(struct isp_cus_ae_result) != 56);
	BUILD_BUG_ON(sizeof(struct isp_cus_awb_result) != 24);
	BUILD_BUG_ON(sizeof(struct isp_frame_info) != 24);
}

struct isp_ae;
struct isp_ae_init;
struct isp_ae_in;
struct isp_ae_out;
struct isp_awb;
struct isp_awb_in;
struct isp_awb_out;
struct iq_cfg;
struct iq_ctx;
struct iq_input;
struct iq_shadow;
struct isp_attr;
struct isp_window;
struct isp_ae_grid;
struct isp_awb_grid;
typedef void (*isp_event_fn)(void *data, u32 event_arg);

/* The ISP exports by owning part, each part in name order. */

/* iqreg */
u32 DrvIsp_ApplyShadow(void *isp, int arg2, int arg3, u32 arg4);
u32 DrvIsp_ApplySimpleBayerShadow(void *isp, int arg2, u32 arg3, u32 arg4);
u32 DrvIsp_ApplyWdrEfRatio(void);

/* hal */
u32 DrvIsp_ApplyDGain(void *isp, u16 *arg2, int arg3, u32 arg4, u32 arg5, u32 arg6);
void DrvIsp_ApplyIspBypassMode(void *isp);
void DrvIsp_ChangeCmdqIF(void *isp, const struct isp_mload_writer *writer);
bool DrvIsp_CheckChipCapability(u32 width, u32 height);
u32 DrvIsp_CheckHdrCapability(void);
int DrvIsp_CheckIrq(void *isp, u32 mode, u32 *status);
bool DrvIsp_CheckLineBufferCapability(u32 arg1, u32 *arg2);
bool DrvIsp_CheckRotationCapability(u32 arg1);
void DrvIsp_ClrCmdqIrq(void *isp, u32 id);
void DrvIsp_ConfigAckTie1(void *isp, u32 on);
int DrvIsp_ConfigIspPipeSrcMux(void *isp, u32 pipe, u32 source, u32 channel);
int DrvIsp_EnableIrq(void *isp, u32 mode, u32 on);
void DrvIsp_ForceCmdqIrq(void *isp, u32 id, u32 force);
u32 DrvIsp_GetCmdqBuffSizePerFrame(void);
u32 DrvIsp_GetDbgInputLineCnt(void *isp);
u16 DrvIsp_GetDebugFenceID(void *isp, u32 id);
u32 DrvIsp_GetFrameDoneIrqsCnt(u32 channel);
void *DrvIsp_GetHandle(void);
u32 DrvIsp_GetIrqNum(void);
u32 DrvIsp_GetIrqsCnt(u32 irq);
u32 DrvIsp_GetIspCmdqTrigBusId(void *isp, u32 id);
u32 DrvIsp_GetIspInputMask(void *isp, u32 pipe);
u32 DrvIsp_GetSensorFrameCount(void);
u16 DrvIsp_GetVpeCmdqFenceId(void);
u32 DrvIsp_GetYuvPipeId(void);
void DrvIsp_HDREnable(void *isp, u32 on);
u32 DrvIsp_Init_Cfg_CameraOpen(void *isp);
u32 DrvIsp_InitHw(void *isp, u32 arg2, u32 arg3, u32 arg4);
int DrvIsp_InOutModeConfig(void *isp, const struct isp_attr *in);
void DrvIsp_MaskCmdqIrq(void *isp, u32 id, u32 mask);
int DrvIsp_PollCmdqIrq(void *isp, u32 id, u32 timeout_ns);
int DrvIsp_PowerOff(void *isp, u32 frame_mode);
u32 DrvIsp_PowerOffYuvPipe(void *isp);
int DrvIsp_PowerOn(void *isp, u32 frame_mode);
void DrvIsp_RDMA_GetMiuReqParam(int arg1, int arg2, u8 *arg3, u8 *arg4);
u32 DrvIsp_ReadDramId(void);
u32 DrvIsp_ReadResolutionId(void);
int DrvIsp_RegisterCallback(void *isp, u32 slot, isp_event_fn fn, void *data);
int DrvIsp_ResetIp(void *isp, u32 flags);
u32 DrvIsp_Resume(void);
void DrvIsp_SaveDebugValue(void *isp, u32 gain);
int DrvIsp_SetDebugFenceID(void *isp, u32 id, u16 value);
u8 DrvIsp_SetIspInputMask(void *isp, u32 pipe, u8 mask);
void DrvIsp_SetWdrClk(void *isp, u8 on);
u32 DrvIsp_Suspend(void);
u32 DrvIsp_Vif_GetHdrChOffset(void);
u32 DrvIsp_Vif_GetInputMask(void *isp);
u8 DrvIsp_Vif_InputMask(void *isp, u32 channel, u8 mask);
void DrvIsp_WDMA_GetMiuReqParam(u16 node, u16 ring, u16 comp, u8 *req, u8 *burst);
int DrvIspEnableHwRegShadow(void *isp, u32 pipe, u32 enable);
void IspDriverEarlyInit(void);
void IspDriverFinalRelease(void);
void IspDriverThreadWqFlush(void);
u32 IspDriverThreadWqStatusFuncCounter(void);
u32 IspDriverThreadWqStatusNumWorks(void);
u32 IspDriverThreadWqStatusTimeoutCounter(void);
u32 IspDriverThreadWqStatusWorkCounter(void);

/* dma */
u32 DrvIsp_3DNR_CalHistBufSize(const void *cfg);
u32 DrvIsp_3DNR_CalRefBufSize(const void *cfg);
void DrvIsp_3DNR_PV_Enable(void *isp);
u32 DrvIsp_DeinitSwIfWdma(void *isp);
void DrvIsp_DMA_CompressEnable(void *isp, u32 en);
void DrvIsp_DMA_DoubleBuffEnable(void *isp, u32 arg2, int arg3);
void DrvIsp_DMA_FbcEnable(void *isp, u32 arg2, u32 arg3);
u32 DrvIsp_DMA_FbcInit(void *isp, int arg2);
void DrvIsp_DMA_FbcVsyncSelection(void *isp, u32 select);
void DrvIsp_DMA_FbdEnable(void *isp, u32 arg2, u32 arg3);
void DrvIsp_DMA_FbdFrameWidth(void *isp, u32 arg2, u32 arg3);
void DrvIsp_DMA_RingBufferEnable(void *isp, u32 arg2, u32 arg3);
void DrvIsp_DMA_RingBufferSetSize(void *isp, u32 arg2, u32 arg3);
void DrvIsp_DMA_WdmaFifoConfig(void *isp, u32 mode);
void DrvIsp_DNREngineClockEnable(void *isp, u32 pipe, u32 on);
void DrvIsp_DNREngineDeInit(void *isp, u32 pipe);
void DrvIsp_DNREngineEnable(void *isp, u32 pipe, u32 en);
u32 DrvIsp_DNREngineInit(void *isp, u32 arg2, u16 *arg3);
void DrvIsp_DNREngineParallelMode(void *isp, u32 on);
void DrvIsp_DNREngineSoftwareResetFor1stFrame(void *isp, u32 pipe, u32 en);
u32 DrvIsp_DNRMIUSel(void *isp, u32 arg2, u32 arg3, u32 arg4);
void DrvIsp_DNRReadIQNoiseEst(void *isp, u32 pipe, void *out, const u16 *buf);
u32 DrvIsp_ExtWdmaActConfig(void *isp, struct isp_ext_wdma_cfg cfg);
u32 DrvIsp_ExtWdmaActDisable(void *isp, int arg2, int arg3);
void DrvIsp_GetDbgRotBaseAddr(void *isp);
u16 DrvIsp_GetRdmaFenceID(void *isp, u32 id);
void DrvIsp_HDRReadDynamicAlign(void *isp, u32 pipe, u16 *out);
u32 DrvIsp_IMI_Enable(void *isp, u32 on, u32 addr);
u32 DrvIsp_IMI_GetWidthLimit(void);
u32 DrvIsp_IMI_ReservedSize(void);
u32 DrvIsp_InitSwIfWdma(void *isp);
u32 DrvIsp_IrqRotProcFramePeriod(void *isp);
u32 DrvIsp_IsExtWdma2(void);
u32 DrvIsp_IsExtWdma420(void);
u32 DrvIsp_IsExtWdmaActEnable(void *isp);
u32 DrvIsp_IsHwPost3DNR(void);
int DrvIsp_MotionCalBufSize(u32 arg1, int arg2);
void DrvIsp_MotionEngineDeInit(void *isp);
u32 DrvIsp_MotionEngineInit(void *isp, u8 *arg2);
u32 DrvIsp_MotionRdmaGetMiuReqNum(void);
u32 DrvIsp_NE_CalBufSize(void);
void DrvIsp_NE_EngineDeInit(void *isp);
u32 DrvIsp_NE_EngineInit(void *isp, void *rot_cfg, void *mot_cfg);
u32 DrvIsp_NE_IsSupported(void);
u32 DrvIsp_RawFetchPipeConfig(void *isp, u32 arg2, u32 *arg3);
u32 DrvIsp_RawFetchPipeDisable(void *isp, u32 pipe);
u32 DrvIsp_RawFetchPipeTrigger(void *isp, u32 pipe);
u32 DrvIsp_RawFetchPipeUpdateAddr(void *isp, u32 arg2, u32 arg3);
int DrvIsp_RawFetchPitchAddrConfig(void *isp, u32 node, u32 width, u32 height, u32 format,
				   u32 addr, u32 compress, u32 eighth, u32 pitch, u16 start);
u32 DrvIsp_RawStorePipeConfig(void *isp, u32 arg2, u32 *arg3);
u32 DrvIsp_RawStorePipeDisable(void *isp, u32 pipe);
u32 DrvIsp_RawStorePipeTrigger(void *isp, u32 arg2, u32 arg3);
u32 DrvIsp_RawStorePipeUpdateAddr(void *isp, u32 arg2, u32 arg3);
int DrvIsp_RawStorePitchAddrConfig(void *isp, u32 node, u32 on, u32 width, u32 height,
				   u32 format, u32 addr, u32 compress, u32 ping_pong);
void DrvIsp_RdmaMiuSel(void *isp, u32 arg2, u32 arg3);
void DrvIsp_RdmaSetFrameIndexMode(void *isp, u32 arg2, u32 arg3);
void DrvIsp_RdmaUpdateBaseAddrEx(void *isp, u32 pipe, u32 addr, u32 idx);
u32 DrvIsp_ReadWDRTbl(void *isp, u32 arg2, int arg3, u32 arg4);
u32 DrvIsp_ROT_GetMiuReqNum(void);
void DrvIsp_ROTEngineDeInit(void *isp);
u32 DrvIsp_ROTEngineInit(void *isp, u32 *arg2);
bool DrvIsp_RotEngineIsEnable(u32 arg1);
void DrvIsp_ROTSetFramePeriod(void *isp, u32 period, u32 width, u32 height);
int DrvIsp_SetRdmaFenceID(void *isp, u32 id, u16 value);
void DrvIsp_WdmaMiuSel(void *isp, u32 arg2, u32 arg3);
void DrvIsp_WdmaSetFrameIndexMode(void *isp, u32 arg2, u32 arg3);
void DrvIsp_WdmaUpdateBaseAddrEx(void *isp, u32 pipe, u32 addr, u32 idx);
void DrvIsp_WDRMultipleFrameEnable(void *isp, u32 en);
u32 DrvIsp_WDRReadDefogStatic(void *isp, void *out);
void DrvIsp_WDRSetWdrGlobalSize(void *isp, s16 arg2, s16 arg3, u32 arg4);
void DrvIsp_WDRSetWdrLocalSize(void *isp);
void DrvIsp_WDRSetWdrLocalSizeEX(void *isp, u16 w, u16 h, u8 bx, u8 by);
void DrvIsp_WDRSetWdrMloadBuffer(void *isp, u32 addr);

/* stats */
u32 DrvIsp_3A_StatisticConfig(void *isp, struct isp_attr *attr);
u32 DrvIsp_3A_StatisticDisable(void *isp);
u32 DrvIsp_AWB_GetSourceSelect(void *isp, u32 *source);
u32 DrvIsp_AWB_GetStatsEnable(void *isp, u8 *on);
u32 DrvIsp_AWB_SourceSelect(void *isp, u32 source);
u32 DrvIsp_AWB_StatisticConfigHDR(void *isp, struct isp_attr *attr, u32 src);
u32 DrvIsp_AWB_StatsEnable(void *isp, u32 on);
u32 DrvIsp_AWB_SwitchHwBuffForHdrPipe(void *isp, int arg2);
u32 DrvIsp_BufferPtrAssign(void *isp, int arg2, int *arg3, u32 arg4);
u32 DrvIsp_CopyStatisBufInfo(void *isp, void **region);
u32 DrvIsp_GetAfFilterAttr(void *isp, u16 *coefficients);
u32 DrvIsp_GetAfFilterSq(void *isp, u8 *cfg);
u32 DrvIsp_GetAfLdg(void *isp, void *ldg);
u32 DrvIsp_GetAfPreFilter(void *isp, void *filter);
u32 DrvIsp_GetAfROIMode(void *isp, u32 *mode, int *rows);
u32 DrvIsp_GetAfSource(void *isp, u8 *source);
u32 DrvIsp_GetAfWin(void *isp, u32 *arg2, u32 arg3);
u32 DrvIsp_GetAfYMap(void *isp, void *map);
u32 DrvIsp_GetAfYParam(void *isp, u8 *arg2, u8 *arg3, u8 *arg4);
u32 DrvIsp_GetHistoWins(void *isp, u16 *arg2, int arg3);
u32 DrvIsp_GetStatisBufInfo(void *isp, void *out);
u32 DrvIsp_Histo_GetSourceSelect(void *isp, u32 *source);
u32 DrvIsp_Histo_GetStatsEnable(void *isp, u8 *on, u32 window);
u32 DrvIsp_Histo_StatisticConfigHDR(void *isp, const struct isp_attr *attr, u32 src);
u32 DrvIsp_Histo_StatsEnable(void *isp, u32 on, int window);
u32 DrvIsp_Histo_SwitchHwBuffForHdrPipe(void *isp, u32 long_frame);
u32 DrvIsp_HWBufferAllocSize(void);
u32 DrvIsp_HWBufferAssign(void *isp, u32 miu, void *va);
u32 DrvIsp_SetAeWin(void *isp, const struct isp_ae_grid *grid, const struct isp_window *window,
		    const struct isp_window *bounds);
u32 DrvIsp_SetAfFilterAttr(void *isp, const u16 *coefficients);
u32 DrvIsp_SetAfFilterSq(void *isp, char *cfg);
u32 DrvIsp_SetAfLdg(void *isp, u8 *ldg);
u32 DrvIsp_SetAfPreFilter(void *isp, const void *filter);
u32 DrvIsp_SetAfROIMode(void *isp, int mode, int rows);
u32 DrvIsp_SetAfSource(void *isp, u8 *source);
u32 DrvIsp_SetAfWin(void *isp, int *arg2, int arg3, u32 arg4, u32 arg5);
u32 DrvIsp_SetAfYMap(void *isp, u8 *map);
u32 DrvIsp_SetAfYParam(void *isp, u32 arg2, u16 arg3, u32 arg4);
u32 DrvIsp_SetAwbWin(void *isp, struct isp_awb_grid *grid, const struct isp_window *window,
		     const struct isp_window *bounds);
u32 DrvIsp_SetHistoAttr(void *isp, u32 arg2, u32 arg3, u8 *arg4, u16 *arg5);
u32 DrvIsp_SetHistoWins(void *isp, u16 *arg2, int arg3);
void DrvIsp_Statistics1MiuSel(void *isp, u32 miu);
void DrvIsp_StatisticsMloadMiuSel(void *isp);

/* dbg */
void DrvIsp_Dump_Reg(int arg1);

/* 3a */
struct isp_ae *AeInit(struct iq_cfg *cfg, const struct isp_ae_init *attr, const struct isp_ae_in *in,
		struct isp_ae_out *out);
int AeInitParamConversion(struct isp_ae *ae, const struct isp_ae_init *attr);
int AeRelease(struct isp_ae *ae);
struct isp_awb *AwbInit(struct iq_cfg *cfg, const struct isp_awb_in *in, struct isp_awb_out *out);
int AwbRelease(struct isp_awb *awb);
int DoAe(struct isp_ae *ae, const struct isp_ae_in *in, struct isp_ae_out *out);
int DoAwb(struct isp_awb *awb, const struct isp_awb_in *in, struct isp_awb_out *out);
int DrvAlgo_IF_AE_SetFlicker(struct isp_ae *ae, const u32 *flicker);

/* iq */
u32 Cfg_GetDbgBufSize(const struct iq_cfg *cfg);
u32 cfg_InitBinInfo(struct iq_cfg *cfg, const void *file);
int Cfg_InitDbgBuf(struct iq_cfg **cfg);
int cfg_ReleaseDBGInfo(struct iq_cfg **cfg);
int cfg_setcfgbyenum(struct iq_cfg *cfg, u32 item, const void *value);
int DoIq(struct iq_ctx *ctx, const struct iq_input *in, struct iq_shadow *shadow);
int DoIqPerFrame(struct iq_ctx *ctx, const struct iq_input *in, struct iq_shadow *shadow);
struct iq_ctx *IqInit(struct iq_cfg *cfg, const struct iq_input *in, struct iq_shadow *shadow);
int IqRelease(struct iq_ctx *ctx);
u32 IspAlgoReadIqBinH(void *data, size_t size);

/* api */
int CameraIspAssignMetadataBuffer(u32 channel, void *data);
int DrvAlgo_IF_ApiGet(u32 id, struct isp_ae *ae, struct isp_awb *awb, void *af, struct iq_ctx *iq,
		u32 size, void *data);
int DrvAlgo_IF_ApiSet(u32 id, struct isp_ae *ae, struct isp_awb *awb, void *af, struct iq_ctx *iq,
		u32 size, void *data);
int DrvAlgo_IF_IQ_ForceTrigIQ(struct iq_ctx *iq, u32 mode, u32 ip);
int DrvAlgo_IF_IQ_SetMirrorFlip(struct iq_ctx *iq, const u32 *rotation);
int MHalIspApiGet(u32 dev, u32 channel, u32 id, u32 size, void *data);
int MHalIspApiSet(u32 dev, u32 channel, u32 id, u32 size, void *data);
int MHalVpeIspAssignMetadataBuffer(struct isp_instance *instance, void *data);

/* frame */
int CameraIsp_SetNextFramePTS(const u64 *pts);
int MHalVpeIspNextFramePTS(struct isp_instance *instance, struct cq_iface *cmdq, const u64 *pts);

/* mid. CameraOpen, CameraClose, CameraInit and CameraDeInit return the result of their last
 * call: MhalCameraOpen, isp_mid_close_channel, isp_cmdq_acquire, DrvIsp_Suspend. */
int CameraClose(void);
u32 CameraDeInit(void);
int CameraInit(void);
int CameraIsp_GetIrqNum(u32 *irq);
int CameraIspCheckIrq(u32 mode, u32 *status);
int CameraIspConfigAckTie1(u32 channel, u32 on);
int CameraIspEnableIrq(u32 mode, u32 on);
int CameraOpen(u32 mode);
int MhalCameraOpen(struct isp_open_attr *attr);
int MHalVpeCreateIspInstance(const struct isp_mem_ops *ops, const struct isp_instance_id *id,
		struct isp_instance **instance);
int MHalVpeDestroyIspInstance(struct isp_instance *instance);
u32 MHalVpeIspCheckIrq(u32 context, u32 mode);
int MHalVpeIspClearIrq(u32 context, u32 mode);
bool MHalVpeIspConfigAckTie1(struct isp_instance *instance, u8 ack_tie);
int MHalVpeIspDbgLevel(const u8 *level);
int MHalVpeIspDeInit(void);
int MHalVpeIspEnableIrq(u32 context, u32 mode, u32 on);
int MHalVpeIspGetCaps(struct isp_instance *instance, u32 *caps);
int MHalVpeIspGetIrqNum(u32 dev, u32 *irq);
int MHalVpeIspInit(void);
/* Returns the mutex unlock's result, not isp_mid_close_channel's. */
int MHalVpeIspInputClose(struct isp_instance *instance);
int MHalVpeIspInputConfig(struct isp_instance *instance, const struct isp_input_cfg *cfg);
int MHalVpeIspRotationConfig(struct isp_instance *instance, const u32 *rotation);
int MHalVpeIspSnrEarlyInitParam(struct isp_instance *instance, const struct isp_early_attr *attr);

/* fmode */
u32 CameraRawFetch(u32 arg1, u32 arg2, int arg3, u32 arg4);
u32 CameraRawFetchTrigger(u32 arg1, int arg2);
u32 CameraRawStore(int arg1, int arg2, u32 *arg3);
int MHalVpeIspExtDmaPortConfig(struct isp_instance *instance, const struct isp_ext_dma_port *port);
int MHalVpeIspProcess(struct isp_instance *instance, struct cq_iface *cmdq,
		const struct isp_process_desc *desc);

#endif
