// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Part "core" of the codec group: the platform device "venc", its clocks and voltage, the OTP cap, bridge 1629, the
 * common buffer, MIU protect, the firmware image and the life of the one device both sides share.
 * Spec: mhal-vcodec.md §2.1–§2.7, §7.1, §8.1.
 */
#include <linux/err.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/atomic.h>
#include <linux/mutex.h>
#include <microcam_linux.h>
#include <mhal/pads.h>
#include <mhal/params.h>
#include "core_priv.h"

int jpe_probe(struct platform_device *pdev);
int jpe_remove(struct platform_device *pdev);

struct codec_core cc;
int codec_mem_count;

#define RIU(bank, reg)	((void __iomem *)(0xFD000000UL + ((u32)(bank) << 9) + ((u32)(reg) << 2)))
#define BRIDGE		0x1629
#define OTP		0x101f
#define MHZ		1000000u

static const u32 venpll_rates[] = { 300, 348, 420, 468, 504, 576 };
/* the index of ven_pll among each clock's parents */
static const int venpll_parent[CODEC_CLKS] = { 0, 3, 3 };
static const u32 protect_clients[] = { 0x20, 0x21, 0x70, 0x73 };

/* ---- clocks and voltage (§2.2) -------------------------------------------------------------------------------- */
static struct clk_hw *parent_of(int i, int n)
{
	struct clk_hw *hw = cc.clk[i] ? __clk_get_hw(cc.clk[i]) : NULL;

	return hw ? clk_hw_get_parent_by_index(hw, n) : NULL;
}

static void voltage_for_rates(void)
{
	int i, mv = 900;

	for (i = 0; i < CODEC_CLKS; i++)
		if (cc.rate[i] > 384 * MHZ)
			mv = 1000;
	set_core_voltage("core_power", 2, mv);
}

/* the rate clock i runs at for a request: ven_pll tuned first when the request is one of its rates, then the lowest
 * parent at or above the request, else the highest */
void codec_set_rate(int i, u32 hz)
{
	struct clk_hw *p;
	u32 best = 0, top = 0;
	int n, k;

	if (!cc.clk[i])
		return;
	for (k = 0; k < ARRAY_SIZE(venpll_rates); k++)
		if (cc.venpll_ok && hz == venpll_rates[k] * MHZ) {
			p = parent_of(i, venpll_parent[i]);
			if (p && p->clk)
				clk_set_rate(p->clk, clk_round_rate(p->clk, hz));
		}
	for (n = 0; (p = parent_of(i, n)) != NULL; n++) {
		u32 r = clk_hw_get_rate(p);

		if (r > top)
			top = r;
		if (r >= hz && (!best || r < best))
			best = r;
	}
	cc.rate[i] = best ? best : top;
	clk_set_rate(cc.clk[i], cc.rate[i]);
	voltage_for_rates();
	if (i == 1)
		cc.mem.vcpu_hz = cc.rate[1];
}

void codec_clocks_on(void)
{
	int i;

	cc.clk_on = true;
	for (i = 0; i < CODEC_CLKS; i++) {
		if (!cc.clk[i])
			continue;
		clk_set_rate(cc.clk[i], cc.rate[i]);
		clk_prepare(cc.clk[i]);
		clk_enable(cc.clk[i]);
	}
}

/* the clocks back on their first parent and off; the voltage dropped when a rate had raised it */
void codec_clocks_off(void)
{
	struct clk_hw *p;
	int i;

	for (i = 0; cc.clk_on && i < CODEC_CLKS; i++) {
		if (!cc.clk[i])
			continue;
		p = parent_of(i, 0);
		if (p && p->clk)
			clk_set_parent(cc.clk[i], p->clk);
		clk_disable(cc.clk[i]);
		clk_unprepare(cc.clk[i]);
	}
	cc.clk_on = false;
	for (i = 0; i < CODEC_CLKS; i++)
		if (cc.rate[i] > 384 * MHZ) {
			set_core_voltage("core_power", 2, 900);
			break;
		}
}

/* one PLL, one rate: the sysfs requests made consistent before they are applied */
static void clocks_apply(void)
{
	u32 *q = cc.rate_req;
	int i, pll[CODEC_CLKS];

	for (i = 0; i < CODEC_CLKS; i++) {
		int k;

		pll[i] = 0;
		for (k = 0; k < ARRAY_SIZE(venpll_rates); k++)
			pll[i] |= q[i] == venpll_rates[k] * MHZ;
	}
	if (pll[0] && pll[1] && q[0] != q[1])
		q[1] = 384 * MHZ;
	if (pll[2] && ((pll[0] && q[2] != q[0]) || (pll[1] && q[2] != q[1])))
		q[2] = 384 * MHZ;
	for (i = 0; i < CODEC_CLKS; i++)
		codec_set_rate(i, q[i]);
	codec_clocks_on();
}

/* ---- OTP cap (§2.3, ipl.md §7.3) ------------------------------------------------------------------------------- */
static bool otp_cap(void)
{
	u16 cls = readw(RIU(OTP, 0x2e)) & 3;

	if (cls == 3) {
		u16 sub = readw(RIU(OTP, 0x2f)) & 3;

		return sub != 0 && sub != 3 && (readw(RIU(OTP, 0x2c)) & 4);
	}
	return cls && (readw(RIU(OTP, 0x26)) & 4);
}

bool codec_rate_capped(void)
{
	return cc.rate_cap;
}

u32 codec_vpu_hz(void)
{
	return cc.mem.vcpu_hz;
}

/* pixels a second within the cap: the product in 64 bits (in 32 it wraps from 4K at 259/1) */
bool codec_rate_ok(u32 w, u32 h, u32 num, u32 den)
{
	return !cc.rate_cap || div_u64((u64)w * h * num, den) <= 0x9f60000;
}

/* ---- bridge 1629 (§2.4) ------------------------------------------------------------------------------------- */
static void riu_set(u16 bank, u8 reg, u16 set, u16 keep)
{
	writew((readw(RIU(bank, reg)) & keep) | set, RIU(bank, reg));
}

void codec_preset(void)
{
	writew(0xfe, RIU(BRIDGE, 0x22));
	writew(6, RIU(BRIDGE, 0x00));
	writew(0x4040, RIU(BRIDGE, 0x01));
	riu_set(BRIDGE, 0x26, 1, 0xffff);
	riu_set(BRIDGE, 0x21, 0xfe, 0xffff);
	riu_set(BRIDGE, 0x21, 0, 0xff01);
	/* its pads, another bank; the firmware that prints on them starts later. Where the pads are pinctrl's, the
	 * firmware's UART has none in the device tree: it is not wired here */
	if (cc.fw_uart && mhal_pads_by_block())
		riu_set(0x101E, 0x54, 6, 0xfff0);
	else if (cc.fw_uart)
		pr_warn_once("codec: no firmware UART pads in the device tree\n");
	cc.mem.features = 0x10;
	cc.mem.mode = 3;
	cc.mem.vlc_size = cc.mem.cinfo_size = 0;
}

/* ---- limits and SRAM (§2.5, §7.9) ----------------------------------------------------------------------------- */
#define UP(x, n)	(((x) + (n) - 1) / (n) * (n))

static u32 sram_enc(u32 w)
{
	u32 a = DIV_ROUND_UP(w, 64) * 0x180 + UP(w, 16) * 7;
	u32 b = (DIV_ROUND_UP(w, 64) * 0x24 + UP(w, 32)) * 8;

	return max(a, b) + 0x10000;
}

static u32 sram_dec(u32 w)
{
	return 2 * (UP(w, 16) + 2 * (UP(w, 64) + 2 * UP(w, 32) + UP(w * 10 / 8, 16)));
}

u32 codec_sram_min(enum codec_side s, u32 width)
{
	return s == CODEC_ENC ? sram_enc(width) : sram_dec(width);
}

static void limits_default(void)
{
	int s;

	for (s = 0; s < CODEC_SIDES; s++) {
		cc.lim.max_w[s] = 4096;
		cc.lim.max_h[s] = 2176;
	}
	cc.lim.max_area = 0x2000000;
	cc.lim.min_w = 256;
	cc.lim.min_h = 128;
}

static void sram_update(void)
{
	cc.lim.sram_dec = 0x13000;
	cc.lim.sram_enc = sram_enc(max(cc.lim.max_w[CODEC_ENC], 4096u));
}

const struct codec_limits *codec_limits(void)
{
	return &cc.lim;
}

/* ---- memory (§2.5, §2.6) -------------------------------------------------------------------------------------- */
int codec_buf_alloc(enum codec_side s, void *owner, const char *name, u32 size, u32 size_fallback, u32 flags,
		    struct codec_buf *b)
{
	const struct codec_mma_ops *m = &cc.side[s].cons.mma;
	const char *heap = (flags & (CODEC_BUF_PROTECT_FIRST | CODEC_BUF_PROTECT_ONLY)) && cc.protect_on ? cc.protect_heap : NULL;
	u64 phys = 0;

	memset(b, 0, sizeof(*b));
	strscpy(b->name, name, sizeof(b->name));
	if (!m->alloc)
		return -ENODEV;
	if ((flags & CODEC_BUF_PROTECT_ONLY) && !heap)
		return -ENOMEM;
	if (m->alloc(owner, heap, name, size, &phys)) {
		if ((flags & CODEC_BUF_PROTECT_ONLY) || !heap || !(flags & CODEC_BUF_DMA_FALLBACK) || !size_fallback ||
		    m->alloc(owner, NULL, name, size_fallback, &phys))
			return -ENOMEM;
		heap = NULL;
		size = size_fallback;
	}
	b->cpu_phys = phys;
	b->vpu = phys;		/* the VPU is programmed with the address the callback returned [R run] */
	b->size = size;
	b->heap = heap ? CODEC_HEAP_PROTECT : CODEC_HEAP_MMA;
	if (flags & (CODEC_BUF_MAP | CODEC_BUF_ZERO)) {
		b->va = m->map ? m->map(phys, size, 0) : NULL;
		if (b->va && (flags & CODEC_BUF_ZERO)) {
			memset(b->va, 0, size);
			codec_buf_flush(s, b, 0, 0);
		}
	}
	return 0;
}

void codec_buf_free(enum codec_side s, void *owner, struct codec_buf *b)
{
	const struct codec_mma_ops *m = &cc.side[s].cons.mma;

	if (!b->size)
		return;
	if (b->va && m->unmap)
		m->unmap(b->va);
	if (m->free)
		m->free(owner, b->cpu_phys);
	memset(b, 0, sizeof(*b));
}

void codec_buf_flush(enum codec_side s, const struct codec_buf *b, u32 off, u32 len)
{
	const struct codec_mma_ops *m = &cc.side[s].cons.mma;

	if (b->va && m->flush)
		m->flush((u8 *)b->va + off, len ? len : b->size - off);
}

static void protect_on(struct codec_side_dev *d)
{
	const struct codec_mma_ops *m = &d->cons.mma;
	u32 size = (mhal_param_ven_miu_pchn + mhal_param_vde_miu_pchn) * 0x31000 + 0xea000;

	if (cc.protect_on || !m->heap_name)
		return;
	memset(cc.protect_heap, 0, sizeof(cc.protect_heap));
	if (m->heap_name(cc.protect_heap, sizeof(cc.protect_heap), 0, size) || !cc.protect_heap[0])
		return;
	if (m->miu_protect)
		m->miu_protect(cc.protect_heap, protect_clients, ARRAY_SIZE(protect_clients), 1);
	cc.protect_on = true;
}

static void protect_off(struct codec_side_dev *d)
{
	const struct codec_mma_ops *m = &d->cons.mma;

	if (!cc.protect_on)
		return;
	if (m->miu_protect)
		m->miu_protect(cc.protect_heap, protect_clients, ARRAY_SIZE(protect_clients), 0);
	if (m->heap_name)
		m->heap_name(cc.protect_heap, sizeof(cc.protect_heap), 0, ~0u);
	memset(cc.protect_heap, 0, sizeof(cc.protect_heap));
	cc.protect_on = false;
}

/* the common buffer and the regions w5 programs (w5's VPU init clears the command window itself) */
#define CODE_SIZE	0x80000
static int common_setup(enum codec_side s)
{
	static const u32 part[] = { CODE_SIZE, 0x48000, 0x1d000, 0x2000, 0x1000, 0x2000 };
	struct w5_region *reg[] = { &cc.mem.code, &cc.mem.task, &cc.mem.temp, &cc.mem.spare, &cc.mem.blk,
				    &cc.mem.ramlog };
	u32 off = 0, i;

	/* the common buffer goes through the encoder side's callbacks once that side handed them in [R run] */
	cc.common_side = cc.side[CODEC_ENC].mma_set ? CODEC_ENC : s;
	if (!cc.common.size &&
	    codec_buf_alloc(cc.common_side, NULL, "vcodec_dev", 0xea000, 0, CODEC_BUF_PROTECT_FIRST | CODEC_BUF_ZERO, &cc.common))
		return -ENOMEM;
	for (i = 0; i < ARRAY_SIZE(part); i++) {
		reg[i]->vpu = cc.common.vpu + off;
		reg[i]->va = cc.common.va ? (u8 *)cc.common.va + off : NULL;
		reg[i]->size = part[i];
		off += part[i];
	}
	cc.mem.task_count = 3;
	cc.mem.task_size = 0x18000;
	cc.mem.sram_base = cc.sram_base;
	cc.mem.sram_size = cc.sram_size;
	return 0;
}

/* ---- firmware (§2.7) ------------------------------------------------------------------------------------------ */
static const char *const fw_default[] = { "/config/venc_fw/chagall.bin", "/data/ut/chagall.bin" };

/* the image's version tag: the firmware date the driver speaks to, and 0x12 bytes on the shared-memory layout's */
#define FW_TAG		0x1008
#define FW_DATE		"22031116"
#define FW_SHM		"03"

static bool fw_tag_ok(const char *img, s32 size)
{
	const char *tag = img + FW_TAG;

	if (size < FW_TAG + 0x14) {
		pr_err("codec: firmware has no version tag\n");
		return false;
	}
	if (memcmp(tag, FW_DATE, 8)) {
		pr_err("codec: firmware version %.8s, driver " FW_DATE "\n", tag);
		return false;
	}
	if (memcmp(tag + 0x12, FW_SHM, 2))
		pr_warn("codec: firmware shared memory %.2s, driver " FW_SHM "\n", tag + 0x12);
	return true;
}

/* the image into the code region and the VPU started on it; a wrong version fails the load, the VPU tried anyway */
int codec_fw_load(struct codec_side_dev *d)
{
	const char *tried[4];
	struct file *f = NULL;
	int n = 0, i, ret = -1;
	bool tag_ok;
	s32 size;

	if (d->cons.fw_path[0])
		tried[n++] = d->cons.fw_path;
	if (mhal_param_codec_fw_path[0])
		tried[n++] = mhal_param_codec_fw_path;
	tried[n++] = fw_default[0];
	tried[n++] = fw_default[1];
	for (i = 0; i < n && !f; i++) {
		f = filp_open(tried[i], O_RDONLY, 0);
		if (IS_ERR(f))
			f = NULL;
	}
	if (!f) {
		pr_err("codec: no firmware file\n");
		return -1;
	}
	size = vfs_llseek(f, 0, SEEK_END);
	vfs_llseek(f, 0, SEEK_SET);
	if (size <= 0 || size > CODE_SIZE || common_setup(d->side))
		goto out;
	if (kernel_read(f, cc.mem.code.va, size, &f->f_pos) != size)
		goto out;
	codec_buf_flush(cc.common_side, &cc.common, 0, CODE_SIZE);
	tag_ok = fw_tag_ok(cc.mem.code.va, size);
	/* the firmware's UART at 115200 baud, 16 samples a bit, from the vcpu clock */
	cc.mem.uart_div = cc.fw_uart ? DIV_ROUND_CLOSEST(cc.mem.vcpu_hz, 115200 * 16) : 0;
	i = w5_vpu_init(&cc.mem);
	if (i != W5_OK && i != W5_CALLED_BEFORE) {
		pr_err("codec: VPU start %d\n", i);
		goto out;
	}
	cc.ask_other = true;
	if (!tag_ok)
		goto out;
	codec_ramlog_attach(&cc.mem.ramlog);
	ret = 0;
out:
	filp_close(f, NULL);
	return ret;
}

/* ---- the device's life ---------------------------------------------------------------------------------------- */
bool codec_side_has_inst(enum codec_side s)
{
	enum codec_side k;
	int i;

	for (i = 0; i < W5_INSTANCES; i++)
		if (w5_inst_owner(i, &k) && k == s)
			return true;
	return false;
}

int codec_hw_up(struct codec_side_dev *d)
{
	protect_on(d);
	if (cc.fw_up)
		return 0;
	clocks_apply();
	codec_preset();
	sram_update();
	if (codec_fw_load(d))
		return -EIO;
	cc.fw_up = true;
	return 0;
}

void codec_vpu_down(void)
{
	codec_ramlog_detach();
	w5_vpu_deinit();
	codec_buf_free(cc.side[CODEC_ENC].mma_set ? CODEC_ENC : cc.common_side, NULL, &cc.common);	/* the encoder's
												   callbacks once it gave them [R run] */
}

/* the core down whatever part of codec_hw_up ran: each step undoes only what is there */
void codec_hw_down(struct codec_side_dev *d)
{
	riu_set(BRIDGE, 0x21, 0xfe, 0xffff);
	codec_clocks_off();
	codec_vpu_down();
	cc.fw_up = false;
	protect_off(d);
}

int codec_dev_get(enum codec_side s)
{
	struct codec_side_dev *d = &cc.side[s];
	int ret = 0;

	if (!d->users++) {
		d->opened = ++cc.opened;
		codec_mem_count++;	/* a device that is up holds one record in mem_cnt [R run] */
		codec_proc_up();
		ret = codec_hw_up(d);
		if (!ret && s == CODEC_DEC)
			ret = vdec_dev_open();
		if (ret)
			codec_dev_put(s);	/* undone as by the last user's put: the VLC buffers it got, the core it
						   brought up when the other side has no device */
	}
	return ret;
}

void codec_dev_put(enum codec_side s)
{
	struct codec_side_dev *d = &cc.side[s];

	if (d->users && !--d->users) {
		codec_mem_count--;
		if (s == CODEC_DEC && cc.fw_up)
			vdec_dev_close();	/* the decoder's VLC buffers go with its device, the VPU kept or not [R] */
		/* the core is shared: it stays while the other side's device is up, with or without an instance */
		if (!cc.side[!s].users)
			codec_hw_down(d);
	}
	if (!cc.side[CODEC_ENC].users && !cc.side[CODEC_DEC].users)
		codec_proc_down();
}

bool codec_dev_up(enum codec_side s)
{
	return cc.side[s].users > 0;
}

void codec_lock(void)
{
	mutex_lock(&cc.lock);
}

void codec_unlock(void)
{
	mutex_unlock(&cc.lock);
}

/* ---- the platform device (§2.1) ------------------------------------------------------------------------------ */
/* /dev/venc: a test interface no build of this camera carries; every call refused */
static int venc_cdev_open(struct inode *i, struct file *f)
{
	pr_err("codec: /dev/venc refused (open): no test interface\n");
	return -EFAULT;
}

static long venc_cdev_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	pr_err("codec: /dev/venc refused (ioctl): no test interface\n");
	return -EFAULT;
}

static int venc_cdev_release(struct inode *i, struct file *f)
{
	pr_err("codec: /dev/venc refused (release): no test interface\n");
	return -EFAULT;
}

static const struct file_operations venc_fops = {
	.owner = THIS_MODULE,
	.open = venc_cdev_open,
	.unlocked_ioctl = venc_cdev_ioctl,
	.release = venc_cdev_release,
};

static void venc_clocks_put(void)
{
	int i;

	for (i = 0; i < CODEC_CLKS; i++) {
		if (cc.clk[i])
			clk_put(cc.clk[i]);
		cc.clk[i] = NULL;
	}
}

/* the device's state and clocks, its interrupt, then the files a user reaches it by; a refused interrupt fails it */
static int venc_dev_probe(struct platform_device *pdev)
{
	struct clk *c;
	int i, ret;

	if (!of_device_is_available(pdev->dev.of_node))
		return -ENODEV;
	cc.pdev = pdev;
	mutex_init(&cc.lock);
	atomic_set(&cc.pre_count, 0);
	atomic_set(&cc.in_isr, 0);
	for (i = 0; i < CODEC_CLKS; i++) {
		c = of_clk_get(pdev->dev.of_node, i);
		cc.clk[i] = IS_ERR(c) ? NULL : c;
	}
	cc.rate_cap = otp_cap();
	cc.irq = platform_get_irq_byname(pdev, "mhe-irq");
	ret = cc.irq < 0 ? cc.irq : request_threaded_irq(cc.irq, codec_irq_entry, NULL, 0, "codec_isr", &cc);
	if (ret) {
		pr_err("codec: interrupt %d refused (%d)\n", cc.irq, ret);
		goto no_irq;
	}
	ret = alloc_chrdev_region(&cc.devt, 0, 65, "venc");
	if (ret)
		goto no_region;
	cdev_init(&cc.cdev, &venc_fops);
	ret = cdev_add(&cc.cdev, cc.devt, 1);
	if (ret)
		goto no_cdev;
	cc.cdevice = device_create(msys_get_sysfs_class(), NULL, cc.devt, NULL, "venc");
	if (IS_ERR_OR_NULL(cc.cdevice)) {
		ret = -ENODEV;
		goto no_node;
	}
	codec_sys_init();
	codec_mem_count += CODEC_SIDES;	/* each side's device holds one record in mem_cnt from here on [R run] */
	pr_info("codec: venc up\n");
	return 0;

no_node:
	cdev_del(&cc.cdev);
no_cdev:
	unregister_chrdev_region(cc.devt, 65);
no_region:
	free_irq(cc.irq, &cc);
no_irq:
	venc_clocks_put();
	mutex_destroy(&cc.lock);
	return ret;
}

static int venc_dev_remove(struct platform_device *pdev)
{
	codec_mem_count -= CODEC_SIDES;
	codec_sys_exit();
	device_destroy(msys_get_sysfs_class(), cc.devt);
	cdev_del(&cc.cdev);
	unregister_chrdev_region(cc.devt, 65);
	free_irq(cc.irq, &cc);
	codec_clocks_off();
	venc_clocks_put();
	mutex_destroy(&cc.lock);
	return 0;
}

/* the two devices this driver takes, each by its DT entry */
struct codec_pdev_ops {
	int (*probe)(struct platform_device *pdev);
	int (*remove)(struct platform_device *pdev);
};

static const struct codec_pdev_ops venc_dev_calls = { venc_dev_probe, venc_dev_remove };
static const struct codec_pdev_ops jpe_dev_calls = { jpe_probe, jpe_remove };

static const struct of_device_id codec_of[] = {
	{ .compatible = "sstar,venc", .data = &venc_dev_calls },
	{ .compatible = "sstar,cedric-jpe", .data = &jpe_dev_calls },
	{ }
};

static const struct codec_pdev_ops *pdev_ops(struct platform_device *pdev)
{
	const struct of_device_id *id = of_match_node(codec_of, pdev->dev.of_node);

	if (!id)
		pr_err("codec: no such device: %s\n", pdev->name);
	return id ? id->data : NULL;
}

static int codec_pdev_probe(struct platform_device *pdev)
{
	const struct codec_pdev_ops *ops = pdev_ops(pdev);

	return ops ? ops->probe(pdev) : -EINVAL;
}

static platform_remove_t codec_pdev_remove(struct platform_device *pdev)
{
	const struct codec_pdev_ops *ops = pdev_ops(pdev);

	if (ops)
		ops->remove(pdev);
	return PLATFORM_REMOVED;
}

static struct platform_driver codec_driver = {
	.probe = codec_pdev_probe,
	.remove = codec_pdev_remove,
	.driver = { .name = "venc", .of_match_table = codec_of },
};

int drv_venc_init(void)
{
	cc.rate_req[0] = cc.rate_req[1] = cc.rate_req[2] = 384 * MHZ;
	memcpy(cc.rate, cc.rate_req, sizeof(cc.rate));
	cc.rate_max = 480 * MHZ;
	cc.venpll_ok = true;
	cc.sram_base = 0x26800;
	cc.sram_size = 0x1d000;
	cc.side[CODEC_ENC].side = CODEC_ENC;
	cc.side[CODEC_DEC].side = CODEC_DEC;
	limits_default();
	return platform_driver_register(&codec_driver);
}
EXPORT_SYMBOL(drv_venc_init);

void drv_venc_exit(void)
{
	platform_driver_unregister(&codec_driver);
}
EXPORT_SYMBOL(drv_venc_exit);
