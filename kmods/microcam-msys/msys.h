// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_msys — what its parts share: the records its callers hand it (their layouts are the stock kernel's, the
 * border), the DMEM list and the register reads.
 */
#ifndef MICROCAM_MSYS_H
#define MICROCAM_MSYS_H

#include <linux/types.h>
#include <linux/device.h>
#include <microcam_msys.h>

/* Every record of /dev/msys opens with a version word, 'M' 'S' in its upper half and a non-zero major in bits 15:8,
 * and closes with its own size. */
#define MSYS_TAG		0x4D530000u

struct msys_addr_rec {			/* a physical or a MIU address */
	u32 tag;
	u64 addr;
	u32 size;
} __packed;

struct msys_window_rec {		/* the register window */
	u32 tag;
	u64 addr;
	u32 len;
	u32 size;
} __packed;

struct msys_id_rec {			/* the chip's unique id */
	u32 tag;
	u64 id;
	u32 size;
} __packed;

struct msys_empty_rec {
	u32 tag;
	u32 size;
} __packed;

/* the DMA calls' records (MIU addresses) */
struct msys_dma_copy_rec { u64 src, dst; u32 len; };
struct msys_dma_fill_rec { u64 dst; u32 len, pattern; };
struct msys_dma_blit_rec { u64 src, dst; u32 src_pitch, dst_pitch, src_width, dst_width, len; };

extern struct device *msys_dev;		/* the class device mstar/msys */
extern struct device *msys_pdev;	/* the platform device: DMEM and the DMA channels */

u16 msys_rd(u32 reg);			/* a RIU register: bank << 8 | index */
void msys_wr(u32 reg, u16 v);
int msys_temperature(void);
u8 msys_chip_id(void);
void msys_flush_all(void);

int msys_dma_copy(struct msys_dma_copy_rec *c);
int msys_dma_fill(struct msys_dma_fill_rec *c);
int msys_dma_blit(struct msys_dma_blit_rec *b);
int msys_dma_init(struct device *dev);
void msys_dma_exit(void);
void msys_dmem_init(void);

int msys_find_dmem_by_name(const char *name, struct msys_dmem_rec *r);
int msys_find_dmem_by_phys(u64 phys, struct msys_dmem_rec *r);
int msys_fix_dmem(const char *name);
int msys_unfix_dmem(const char *name);
ssize_t msys_dmem_list(char *buf);
int msys_read_uuid(u64 *id);
void msys_set_rebootType(int type);
struct class *msys_get_sysfs_class(void);
u16 msys_get_rebootType(void);
u16 msys_get_chipVersion(void);
long msys_ioctl(struct file *f, unsigned int cmd, unsigned long arg);
int msys_miu_client_switch(int bist_off);
int miu_set_bist(int on, unsigned int percent);

#endif
