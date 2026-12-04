/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
#ifndef MICROCAM_MHAL_ISP_DBG_H
#define MICROCAM_MHAL_ISP_DBG_H

#include "../dma/dma.h"
#include "../mid/channel.h"
#include <linux/fs.h>
#include <linux/irqreturn.h>
#include <linux/miscdevice.h>
#include <linux/poll.h>

struct isp_dbg_cmdq_mmap {
	u32 reserved0;
	u32 cmd_phy;
	void *cmd_va;
	u32 cmd_size;
	u32 reserved1[3];
	u32 mload_phy;
	void *mload_va;
	u32 mload_size;
	u32 reserved2[2];
};

/* Platform OS layer helpers used across the ISP debug consoles, beyond hal's. */

void isp_mid_set_log_mask(u32 level, u32 mask);
void *isp_mid_riu_base(void);

/* ISPMID and sibling helpers called by the debug console and raw capture paths. */
char *isp_mid_iq_directory(void);
u32 isp_mid_count_open_channels(void);
void *isp_pool_buffer_cpu(void *buf);
u32 isp_pool_high_water(void *pool);
u32 isp_mid_is_frame_mode(u32 mode);
void isp_mid_lock(void);
void isp_mid_unlock(void);
void *isp_frame_use_cmdq(void *cmdq, u32 enable);
void isp_fmode_switch_context(u32 ch);
void isp_stats_capture_3a(u32 type, void *va);
int isp_fmode_capture_size(u32 ch, u32 node, void *w, void *h, void *fmt);
int isp_fmode_capture_enable(u32 ch, u32 en, u32 miu, u32 w, u32 h, u32 node);
int isp_fmode_capture_count(u32 ch, u32 *count);
void isp_mid_configure_scaler_yuv_to_bayer(u32 dev, u32 pipe, u32 h_dn, u32 en, u32 w, u32 h, u32 bayer);
void isp_frame_mask_vif_input(u32 mode, u32 ch, u32 mask);
void isp_api_set_3a_bypass(u32 ch, u32 bypass);
int isp_hdr_alloc(u32 dev, void *open_attr, struct isp_channel *ch, void *mode_ptr);
void isp_cmdq_wait_event(void *cmdq, u32 irq_id);
void isp_frame_switch_cmdq(u32 mode);
void isp_index_cmdq_dump(u32 arg);
int isp_mid_alloc_dma(u32 dev, void *mem_ops, const char *name, u32 size,
			 u32 *phy, void **va, u32 *miu, u32 cached);
int isp_mid_free_dma(u32 dev, u32 miu, void *va, u32 size);
void isp_frame_write_mask(void *cmdq, u32 bank, u32 reg, u16 val, u16 mask);

/* Sensor / CMDQ cross-block functions called from debug commands. */
int DrvSensorSetFPS(u32 pad, u32 fps);
int DrvSensorAeNotify(u32 pad, u32 event);
int MHAL_CMDQ_InitCmdqMmapInfo(void *info);
s32 MHAL_CMDQ_GetFreeId(void);
void MHAL_CMDQ_ReleaseId(s32 id);
struct cq_iface *MHAL_CMDQ_GetSysCmdqService(s32 id, void *buf_cfg, u32 flag);
void MHAL_CMDQ_ReleaseSysCmdqService(s32 id);

/* Internal dbg cross-file entries. */
int isp_dbg_report_hw(struct isp_hal *hal, char *buf, int size);
int isp_dbg_report_device(struct isp_drv *drv, char *buf, int size);
int isp_dbg_report_irqs(char *buf, int size);
void isp_dbg_dump_registers(int bank);
void isp_dbg_configure_scaler_link(void);
void isp_dbg_configure_test_pattern(int enable, u32 width, u32 height);
int isp_dbg_capture_hdr(u32 ch, u32 en, u32 miu, u32 w, u32 h, u32 depth);
int isp_dbg_capture_raw(u32 ch, u32 pipe, u32 miu);
void isp_dbg_hdr_read_done(void *data, u32 event);
void isp_dbg_hdr_write_done(void *data, u32 event);
void isp_dbg_raw_write_done(void *data, u32 event);
void isp_dbg_alloc_cmdq(struct isp_dbg_cmdq_mmap *info);
int isp_dbg_acquire_cmdq(void);
void isp_dbg_release_cmdq(void);
void isp_dbg_set_sensor_rate(u32 pad, u32 fps);
void *isp_dbg_mload(void);
void isp_dbg_set_flags(u32 ch, u32 bit, u32 on);
void isp_dbg_ae_command(u32 ch, u32 idx, u32 val);
void isp_dbg_awb_command(u32 ch, u32 idx, u32 val);
void isp_dbg_af_command(void);
void isp_dbg_iq_command(u32 ch, u32 idx, u32 val);
int isp_dbg_report_channel(void *unused, char *buf, int size);
u8 isp_dbg_dma_requested(u32 ch, u32 *addr_out);
u32 isp_dbg_query_dma(void *ctx, void *port_cfg);
u32 isp_dbg_capture_size(u32 ch, void *out);
u32 isp_dbg_request_raw(u32 ch, const u32 *req);
u32 isp_dbg_enable_output_capture(u32 ch, const u32 *req);
u32 isp_dbg_request_hdr(u32 ch, const u32 *req);
void isp_dbg_add_node(void);

/* A line written to /dev/isp or /dev/ispmid: the command word, the numbers after it, the text itself. */
struct dbg_line {
	char *text;
	char name[32];
	int arg[4];
};

struct dbg_cmd {
	const char *name;
	void (*run)(const struct dbg_line *line);
};

int dbg_line_read(struct dbg_line *line, const char __user *ubuf, size_t len, const char *dev);
void dbg_line_free(struct dbg_line *line);
const struct dbg_cmd *dbg_cmd_find(const struct dbg_cmd *cmds, size_t n, const char *name);

/* hal_dbg.c */
struct device;
struct device_attribute;
struct file;
ssize_t isp_dbg_hw_show(struct device *dev, struct device_attribute *attr, char *buf);
ssize_t isp_dbg_irqs_show(struct device *dev, struct device_attribute *attr, char *buf);
long isp_dbg_hw_ioctl(struct file *filp, unsigned int cmd, unsigned long arg);
ssize_t isp_dbg_hw_write(struct file *filp, const char __user *ubuf, size_t len, loff_t *ppos);

/* mid_dbg.c */
ssize_t isp_dbg_channel_write(struct file *filp, const char __user *ubuf, size_t len, loff_t *ppos);
long isp_dbg_channel_ioctl(struct file *filp, unsigned int cmd, unsigned long arg);

#endif
