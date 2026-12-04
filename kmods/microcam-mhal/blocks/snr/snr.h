/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * SNR, the sensor interface of mhal: what a loadable sensor driver and mhal exchange, and the per-pad state behind it.
 * Specification: docs/firmware/components/mhal-csi-snr.md §2 (the sensor ABI), §3 (SNR).
 */
#ifndef MHAL_SNR_H
#define MHAL_SNR_H

#include <linux/mutex.h>
#include <linux/printk.h>
#include <linux/stddef.h>
#include <linux/timer.h>
#include <linux/types.h>
#include <microcam_linux.h>

#include <mhal/core.h>
#include <mhal/snr_if.h>
#include <mhal/vif_if.h>

#define SNR_PADS	4
#define SNR_PLANES	4
#define SNR_SLOTS	(1 + SNR_PLANES)	/* slot 0: the pad's sensor, slot 1 + p: plane p of an HDR sensor */

/* ---- the sensor ABI (layout family A: the 2588-byte handle) ---- */

/* One mode of the sensor. */
struct snr_mode {
	u32 crop_w, crop_h;
	u32 fps_max, fps_min;
	u32 crop_x, crop_y;
	u32 out_w, out_h;
	char desc[32];
	u32 min_frame_lines;
	u32 row_time;
};

/* The driver's I2C settings: the format and the 8-bit slave address mhal reads. */
struct snr_i2c_cfg {
	u32 mode;
	u32 fmt;		/* 0 A8D8, 1 A16D8, 2 A8D16, 3 A16D16 */
	u32 speed;
	u16 slave;		/* 8-bit form: the 7-bit address << 1 */
	u16 unused;
};

struct snr_reg_pair {
	u16 reg;
	u16 val;
};

struct snr_reg_burst {
	u16 reg;
	u16 *vals;
};

/* The I2C functions mhal hands the driver (48 bytes). */
struct snr_i2c_ops {
	u32 unused0[2];
	u32 pad;
	int (*open)(struct snr_i2c_ops *ops, struct snr_i2c_cfg *cfg);
	int (*close)(struct snr_i2c_ops *ops, struct snr_i2c_cfg *cfg);
	int (*write)(struct snr_i2c_ops *ops, struct snr_i2c_cfg *cfg, u32 reg, u32 val);
	int (*read)(struct snr_i2c_ops *ops, struct snr_i2c_cfg *cfg, u32 reg, u16 *val);
	int (*write_list)(struct snr_i2c_ops *ops, struct snr_i2c_cfg *cfg, const struct snr_reg_pair *list, int n);
	int (*write_burst)(struct snr_i2c_ops *ops, struct snr_i2c_cfg *cfg, const struct snr_reg_burst *b, int n);
	int (*read_burst)(struct snr_i2c_ops *ops, struct snr_i2c_cfg *cfg, const struct snr_reg_burst *b, int n);
	int (*read_list)(struct snr_i2c_ops *ops, struct snr_i2c_cfg *cfg, struct snr_reg_pair *list, int n);
	u32 unused2c;
};

/* The pins, clocks and receiver settings mhal hands the driver (68 bytes). */
struct snr_if_ops {
	u32 unused0[2];
	int (*pwdn)(u32 pad, u32 level);
	int (*reset)(u32 pad, u32 level);
	int (*mclk)(u32 pad, u32 on, u32 freq);
	int (*query_mclk)(u32 pad, u32 freq);
	int (*query_lanes)(u32 pad, u32 *lanes);
	int (*io_pad)(u32 pad, u32 bus, u32 cfg);
	int (*csi_clk)(u32 pad, u32 clk);
	int (*csi_lanes)(u32 pad, u16 lanes, u8 on);
	int (*csi_long_packet)(u32 pad, u16 w0, u16 w1, u16 w2);
	u32 unused2c;
	int (*csi_skip)(u32 pad, u8 clk_ns, u8 data_ns);
	int (*hdr_mode)(u32 pad, u32 mode, u8 on);
	int (*yuv_swap)(u32 pad, u8 swap);
	int (*skip_frame)(u32 pad, u32 fps, u32 frames);
	u32 unused40;
};

struct snr_sensor;
typedef int (*snr_drv_init_fn)(struct snr_sensor *s);

/* The sensor handle: filled by the driver's init function; mhal reads its fields and calls back. */
struct snr_sensor {
	u32 version;
	char name[32];
	u32 drv_handle;
	void *drv_data;
	u32 unused2c;
	struct snr_i2c_cfg i2c_cfg;
	struct snr_i2c_ops *i2c;
	struct snr_if_ops *pins;
	u32 gain_delay, shutter_delay, gain_ctrl_num, shutter_ctrl_num;
	u32 reset_pol, pwdn_pol, vsync_pol, hsync_pol, pclk_pol;
	u32 unused6c;
	u32 bayer;
	u32 rgbir;
	u32 bus;		/* 0 parallel, 1 MIPI, 2 BT601, 3 BT656, 4 BT1120 */
	u32 precision;
	u32 unused80;
	u32 orient;
	u32 pad;
	u32 unused8c;
	u32 mode_count;
	u32 mode_cur;
	struct snr_mode modes[31];
	u32 intf_attr[11];	/* MIPI: lanes, data format, YUV order, hsync mode, sampling delay, HDR mode, VC count … */
	u32 mclk;
	u32 unused980[2];
	u32 w988;		/* handed on to MI as it is */
	int (*power_on)(struct snr_sensor *s, u32 pad);
	int (*power_off)(struct snr_sensor *s, u32 pad);
	int (*init)(struct snr_sensor *s);
	int (*post_init)(struct snr_sensor *s, u32 pad);
	int (*release)(struct snr_sensor *s);
	void *suspend, *resume, *pattern;
	int (*get_id)(struct snr_sensor *s, u32 *id);
	int (*get_mode)(struct snr_sensor *s, u32 idx, struct snr_mode **m);
	int (*get_cur_mode)(struct snr_sensor *s, u32 *idx, struct snr_mode **m);
	int (*set_mode)(struct snr_sensor *s, u32 idx);
	int (*get_orient)(struct snr_sensor *s, u32 *orient);
	int (*set_orient)(struct snr_sensor *s, u32 orient);
	void *get_cap;
	int (*ae_notify)(struct snr_sensor *s, u32 status);
	int (*get_shutter)(struct snr_sensor *s, u32 *us);
	int (*set_shutter)(struct snr_sensor *s, u32 us);
	int (*get_gain)(struct snr_sensor *s, u32 *gain);
	int (*set_gain)(struct snr_sensor *s, u32 gain);
	void *get_shutter_range;
	int (*get_gain_range)(struct snr_sensor *s, u32 *min, u32 *max);
	int (*get_fps)(struct snr_sensor *s);
	int (*set_fps)(struct snr_sensor *s, u32 fps);
	void *set_gain_cal, *set_gain_linearity;
	int (*get_shutter_info)(struct snr_sensor *s, void *info);
	int (*get_mode_count)(struct snr_sensor *s, u32 *n);
	int (*custom)(struct snr_sensor *s, u32 cmd, void *buf);
	void *get_src_type;
	int (*get_src_attr)(struct snr_sensor *s, u32 plane, void *attr);
	int (*set_src_attr)(struct snr_sensor *s, u32 plane, void *attr);
	u32 (*try_gain)(struct snr_sensor *s, u32 gain);
	u32 (*try_shutter)(struct snr_sensor *s, u32 us);
	int (*switch_id)(struct snr_sensor *s, u32 id);
	int (*get_switch_id)(struct snr_sensor *s, u32 *id);
};

#define SNR_AT(field, off) _Static_assert(offsetof(struct snr_sensor, field) == (off), #field)
SNR_AT(drv_data, 0x28); SNR_AT(i2c_cfg, 0x30); SNR_AT(i2c, 0x40); SNR_AT(pins, 0x44); SNR_AT(gain_delay, 0x48);
SNR_AT(reset_pol, 0x58); SNR_AT(bayer, 0x70); SNR_AT(bus, 0x78); SNR_AT(precision, 0x7c); SNR_AT(pad, 0x88);
SNR_AT(mode_count, 0x90); SNR_AT(modes, 0x98); SNR_AT(intf_attr, 0x950); SNR_AT(mclk, 0x97c); SNR_AT(w988, 0x988);
SNR_AT(power_on, 0x98c); SNR_AT(get_id, 0x9ac); SNR_AT(ae_notify, 0x9c8); SNR_AT(get_fps, 0x9e4);
SNR_AT(get_shutter_info, 0x9f4); SNR_AT(custom, 0x9fc); SNR_AT(get_src_attr, 0xa04); SNR_AT(switch_id, 0xa14);
_Static_assert(sizeof(struct snr_sensor) == 0xa1c, "sensor handle");
_Static_assert(sizeof(struct snr_mode) == 72, "mode");
_Static_assert(sizeof(struct snr_i2c_ops) == 48, "i2c ops");
_Static_assert(sizeof(struct snr_if_ops) == 68, "if ops");

/* A lens motor's handle (0x54 bytes); its pin table is never filled. */
struct snr_vcm;
typedef int (*snr_vcm_init_fn)(struct snr_vcm *v);
struct snr_vcm {
	char name[32];
	struct snr_i2c_cfg i2c_cfg;
	u32 unused30;
	struct snr_i2c_ops *i2c;
	void *pins;
	int (*power_on)(struct snr_vcm *v, u32 pad);
	int (*power_off)(struct snr_vcm *v, u32 pad);
	int (*init)(struct snr_vcm *v);
	int (*set_pos)(struct snr_vcm *v, u32 pos);
	int (*get_pos)(struct snr_vcm *v, u32 *pos);
	int (*get_range)(struct snr_vcm *v, u32 *min, u32 *max);
};
_Static_assert(sizeof(struct snr_vcm) == 0x54, "vcm handle");

/* ---- SNR's state ---- */

/* A pad: its registered sensors and lens motor, and what a running sensor holds. */
struct snr_pad_state {
	struct mutex lock;		/* held over a driver call */
	struct snr_sensor *sensor[SNR_SLOTS];
	struct snr_vcm *vcm;
	u8 planes;			/* plane mode: calls go to the plane sensors */
	void *frame_cb[4];		/* ISRCB handles of the frame events */
};

extern struct snr_pad_state snr_pad[SNR_PADS];
void snr_pads_reset(void);
extern u8 snr_bus_of_pad[SNR_PADS];

#define snr_err(fmt, ...) pr_err("snr: " fmt, ##__VA_ARGS__)

/* the sensor of slot 0 or, in plane mode, of plane 0 … 3 */
static inline bool snr_pad_ok(u32 pad)
{
	return pad < SNR_PADS;
}

/* snr_i2c.c */
/* A driver's I2C table and the bus it was attached to: the bus stays the pad's bus of that moment. */
struct snr_i2c_link {
	struct snr_i2c_ops ops;
	u8 bus;
};

void snr_i2c_attach(u32 pad, struct snr_i2c_link *t);
int WriteRegisterPair(u32 bus, u32 slave, u32 reg, u32 val, u32 fmt);
int ReadRegisterPair(u32 bus, u32 slave, u32 reg, u16 *val, u32 fmt);
int ReadRegisterBurst(u32 bus, u32 slave, u32 reg, u8 *buf, u32 n, u32 fmt);
/* An access a caller describes in full (the ISP, the debug commands): slave, address and data widths, register. */
struct snr_i2c_req {
	u32 slave;
	u32 reg_bytes;
	u32 val_bytes;
	u32 speed;
	u32 reg;
	u32 val;
};

int DrvSensorI2cRead(u32 pad, struct snr_i2c_req *req);
int DrvSensorI2cWrite(u32 pad, struct snr_i2c_req *req);

/* snr_ops.c */
int DrvSensorInit(u32 pad);
int DrvSensorDeInit(u32 pad);
int DrvSensorSetGain(u32 chn, u32 gain);
int DrvSensorAeNotify(u32 chn, u32 status);
int DrvSensorGetID(u32 pad, u32 *id);
int DrvSensorSetFPS(u32 pad, u32 fps);
int DrvSensorGetFPS(u32 pad, u32 *fps);
bool snr_read_fps(u32 pad, u32 *fps);
int DrvSensorSetUs(u32 chn, u32 us);
int DrvSensorGetPlaneMode(u32 pad, u32 *mode);
int snr_set_plane_mode(u32 pad, u8 on);
int snr_set_mode(u32 pad, u32 idx);
int snr_get_mode_count(u32 pad, u32 *n);
int snr_get_mode(u32 pad, u32 idx, void *out);
int snr_get_cur_mode(u32 pad, u32 *idx, void *out);
struct snr_mode *snr_cur_mode(u32 pad);
int snr_custom(u32 pad, u32 cmd, void *buf);
int snr_get_src_attr(u32 pad, u32 plane, u32 *attr);
int snr_set_src_attr(u32 pad, u32 plane, const u32 *attr);
int snr_switch_id(u32 pad, u32 id);
int snr_get_switch_id(u32 pad, u32 *id);
struct snr_sensor *snr_plane_sensor(u32 pad, u32 plane);
u32 snr_known_bus(const struct snr_sensor *s);
struct snr_sensor *snr_info_sensor(u32 pad);
u32 snr_plane_count(u32 pad);
u32 snr_hdr_mode(u32 pad);
struct snr_bus_info;
int DrvSensorGetInfo(u32 pad, struct snr_bus_info *info);
int DrvSensorGetOrien(u32 pad, u32 *orient);
int DrvSensorSetOrien(u32 pad, u32 orient);
int DrvVcmSetPos(u32 chn, u32 pos);
int DrvVcmGetCurPos(u32 chn, u32 *pos);
int DrvVcmGetMinMaxPos(u32 chn, u32 *min, u32 *max);

/* snr_evt.c */
int snr_wq_start(void);
void snr_wq_stop(void);
void snr_frame_event(void *chn);
void snr_monitor(u32 pad, bool on);
void snr_skip_init(void);
int snr_skip_frames(u32 pad, u32 fps, u32 frames);

/* snr_dev.c */
int DrvSensorShowInfo(char *buf, u32 size);

/* snr_early.c */
void snr_self_test(void);

/* CSI entry points (mhal-csi-snr.md §4). */
int Drv_CSISetClk(u32 pad, u32 khz);
int Drv_CSISetHDRMode(u32 pad, u32 type, u8 on);
int Drv_CSIQueryLaneNum(u32 pad, u32 *lanes);
int Drv_CSISetLane(u32 pad, u16 lanes, u8 on);
int Drv_CSISetLongPacket(u32 pad, u16 w0, u16 w1, u16 w2);
int Drv_CSISetClkDataSkip(u32 pad, u8 clk_ns, u8 data_ns);
int Drv_CSISetYUVOrderSwap(u32 pad, u8 swap);

/* snr_early.c */
int rtk_sensor_early_init_check_ready(void);
int DrvEarlyInitGetStatus(void);
int DrvSensorEarlyInitSync(u32 pad);
u32 EXT_log_2(u32 x);
#ifndef MC_KERNEL_INTLOG10
u32 intlog10(u32 x);
#endif

/* snr_mhal.c */
struct snr_mi_plane;
struct snr_pad_info;
int MHal_SNR_SensorEnable(u32 pad);
int MHal_SNR_SensorDisable(u32 pad);
int MHal_SNR_GetInfo(u32 pad, struct snr_pad_info *out);
int MHal_SNR_GetPlaneInfo(u32 pad, u32 plane, struct snr_mi_plane *out);
int MHal_SNR_SetPlaneMode(u32 pad, u32 on);
int MHal_SNR_GetFPS(u32 pad, u32 *fps);
int MHal_SNR_GetFPS_x1000(u32 pad, u32 *fps);
int MHal_SNR_SetFPS(u32 pad, u32 fps);
int MHal_SNR_SetFPS_x1000(u32 pad, u32 fps);
int MHal_SNR_QueryResCount(u32 pad, u32 *n);
int MHal_SNR_GetRes(u32 pad, u8 idx, void *out);
int MHal_SNR_GetCurRes(u32 pad, u8 *idx, void *out);
int MHal_SNR_SetRes(u32 pad, u8 idx);
int MHal_SNR_GetOrien(u32 pad, u8 *mirror, u8 *flip);
int MHal_SNR_SetOrien(u32 pad, u8 mirror, u8 flip);
int MHal_SNR_CustFunction(u32 pad, u32 cmd, void *buf);
int MHal_SNR_GetAnadecSrcAttr(u32 pad, u32 plane, u32 *attr);
int MHal_SNR_SetAnadecSrcAttr(u32 pad, u32 plane, u32 *attr);
int MHal_SNR_GetSwitchSensorId(u32 pad, u32 *id);
int MHal_SNR_SwitchSensor(u32 pad, u32 id);
int MHal_SNR_GetEarlyInitSnrInfo(u32 pad, u32 *out);

/* snr_ops.c */
int DrvSensorExist(u32 pad);
int DrvSensorTryShutter(u32 chn, u32 us);
int DrvSensorTryGain(u32 chn, u32 gain);
int DrvSensorGetShutterInfo(u32 chn, void *info);
int DrvSensorGetAEMinMaxGain(u32 chn, u32 *min, u32 *max);

/* snr_reg.c */
int DrvSensorHandleVer(u32 major, u32 minor);
int DrvSensorIFVer(u32 major, u32 minor);
int DrvSensorI2CVer(u32 major, u32 minor);
int DrvRegisterSensorDriverEx(u32 pad, snr_drv_init_fn init_fn, void *drv_data);
int DrvRegisterSensorDriver(u32 pad, snr_drv_init_fn init_fn);
int DrvRegisterPlaneDriverEx(u32 pad, u32 plane, snr_drv_init_fn init_fn, void *drv_data);
int DrvRegisterPlaneDriver(u32 pad, u32 plane, snr_drv_init_fn init_fn);
int DrvRegisterSensorI2CSlaveID(u32 pad, u32 slave);
int DrvRegisterPlaneI2CSlaveID(u32 pad, u32 plane, u32 slave);
int DrvSensorRelease(u32 pad);
int DrvRegisterVcmDriver(u32 pad, snr_vcm_init_fn init_fn);
int DrvReleaseVcmDriver(u32 pad);

#endif /* MHAL_SNR_H */
