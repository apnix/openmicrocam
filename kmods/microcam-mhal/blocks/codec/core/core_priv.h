/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/* Part "core" of the codec group, private: the one codec device and what its files share. */
#ifndef CODEC_CORE_PRIV_H
#define CODEC_CORE_PRIV_H

#include <mhal/core.h>
#include <linux/atomic.h>
#include <linux/cdev.h>
#include <linux/interrupt.h>
#include <linux/mutex.h>
#include "../include/codec.h"
#include "../include/w5.h"

#define CODEC_CLKS	3		/* 0 vce (CLK_vhe), 1 vcpu (CLK_mfe), 2 axi (CLK_ven_axi): §2.2 */

/* MHAL return codes the device exports give */
#define MH_OK		0
#define MH_BAD_ARG	3
#define MH_NULL		6
#define MH_UNSUPP	8
#define MH_NOMEM	0xc
#define MH_NOT_UP	0x10

/* what a side's device handle is: the pointer CreateDevice hands out */
struct codec_side_dev {
	enum codec_side side;
	int users;
	u32 opened;			/* when its first user came, by cc.opened: dev_info lists the devices so */
	bool mma_set;
	struct codec_consumer cons;
	bool recover;			/* reason 0x1000 since the last post-reset: the firmware asks to be resumed (§9) */
	u32 resets[3];			/* post-resets by the mark they met: 0 none, 1 the encoder's, 2 the decoder's;
					   dev_info shows 0 and 1 [R] */
};

struct codec_core {
	struct platform_device *pdev;
	int irq;
	struct clk *clk[CODEC_CLKS];
	u32 rate_req[CODEC_CLKS];	/* the rates the sysfs knobs and the defaults ask for */
	u32 rate[CODEC_CLKS];		/* the parent rate each clock was given */
	u32 rate_max;			/* 480 MHz */
	bool venpll_ok;
	bool clk_on;
	bool rate_cap;			/* the OTP flag (§2.3) */
	dev_t devt;
	struct cdev cdev;
	struct device *cdevice;
	struct mutex lock;		/* the device mutex */
	atomic_t pre_count, post_count;
	atomic_t in_isr;
	bool fw_up;			/* firmware loaded and the VPU brought up */
	bool ask_other;			/* no handshake since the last VPU bring-up */
	bool protect_on;
	char protect_heap[0x40];
	struct codec_buf common;	/* "vcodec_dev" */
	enum codec_side common_side;	/* whose callbacks it came from */
	struct w5_mem mem;
	struct codec_limits lim;
	u32 sram_base, sram_size;
	struct codec_side_dev side[CODEC_SIDES];
	bool proc_on;
	u32 opened;
	bool fw_uart;			/* fw_log_ctrl: the firmware's UART on its pads */
};
extern struct codec_core cc;

/* dev.c */
int  codec_hw_up(struct codec_side_dev *d);
void codec_hw_down(struct codec_side_dev *d);
void codec_vpu_down(void);		/* VPU deinit and the common buffer freed */
void codec_preset(void);
int  codec_fw_load(struct codec_side_dev *d);
void codec_clocks_on(void);
void codec_clocks_off(void);
bool codec_side_has_inst(enum codec_side s);
void codec_set_rate(int i, u32 hz);

/* sysfs.c */
int  codec_sys_init(void);
void codec_sys_exit(void);

/* ramlog.c */
void codec_ramlog_attach(const struct w5_region *region);
void codec_ramlog_detach(void);
void codec_ramlog_exit(void);
ssize_t codec_ramlog_show(struct device *dev, struct device_attribute *attr, char *buf);
ssize_t codec_ramlog_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count);

/* proc.c */
void codec_proc_up(void);
void codec_proc_down(void);

/* irq.c */
irqreturn_t codec_irq_entry(int irq, void *data);
int  codec_reset_pre(enum codec_side s);
int  codec_reset_post(enum codec_side s);
void codec_resume(void);

/* the platform's file calls (cam_fs_wrapper), which the firmware load uses */

/* exports.c */
int MHAL_VDEC_CreateDevice(u32 id, void **dev);
int MHAL_VDEC_DestroyDevice(void *dev);
int MHAL_VDEC_SetDevConfig(void *dev, u32 id, void *p);
int MHAL_VDEC_GetDevConfig(void *dev, u32 id, void *p);

#endif
