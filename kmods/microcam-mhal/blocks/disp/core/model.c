// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * DISP core: the model the parts read, the objects behind the handles, the panel timing table, the module's own
 * life (the "mdisp" device and its four sysfs files, the DT node, the IRQ slots, the module clock) and the OS helpers
 * DISP exports.
 *
 * Specification: docs/firmware/components/mhal-disp.md §3, §7.1, §10.3.
 */
#include <linux/ktime.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/kthread.h>
#include <linux/export.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/printk.h>
#include <linux/delay.h>
#include <linux/mm.h>
#include <microcam_linux.h>
#include <mhal/core.h>
#include "core.h"

struct disp_dev disp_devs[DISP_DEVS] = { { .id = 0 }, { .id = 1 } };
MHAL_DISP_DeviceConfig_t disp_cfg[DISP_DEVS] = { { .color_id = 1 }, { .color_id = 1 } };
struct disp_dma disp_dma0 = { .src_dev = -1, .dst_dev = -1 };
u32 disp_dbgmg;
static u32 dbgmg_sysfs;		/* what sysfs dbgmg shows and stores; DbgLevel's mask is disp_dbgmg */

struct core_layer core_layer[DISP_LAYERS];

/* ---- handles → objects ---- */

struct disp_dev *core_dev_of(void *ctx)
{
	unsigned i;

	for (i = 0; i < DISP_DEVS; i++)
		if (ctx == &disp_devs[i] && disp_devs[i].open)
			return &disp_devs[i];
	return NULL;
}

struct core_layer *core_layer_of(void *ctx)
{
	unsigned i;

	for (i = 0; i < DISP_LAYERS; i++)
		if (ctx == &core_layer[i] && core_layer[i].used)
			return &core_layer[i];
	return NULL;
}

bool core_port_of(void *ctx, struct disp_port_ref *ref)
{
	unsigned l, p;

	for (l = 0; l < DISP_LAYERS; l++)
		for (p = 0; p < DISP_PORTS; p++) {
			struct core_layer *ly = &core_layer[l];

			if (ctx != &ly->port[p] || !ly->port[p].used)
				continue;
			ref->layer = l;
			ref->port = p;
			ref->dev = ly->dev < 0 ? 0 : ly->dev;
			ref->ch = ly->dev < 0 ? NULL : disp_ch(ly->dev);
			return true;
		}
	return false;
}

bool core_is_dma(void *ctx)
{
	return ctx == &disp_dma0 && disp_dma0.open;
}

struct disp_ch *core_ch_of(void *ctx)
{
	struct disp_dev *d = core_dev_of(ctx);
	struct core_layer *ly = core_layer_of(ctx);
	struct disp_port_ref ref;

	if (d)
		return disp_ch(d->id);
	if (ly)
		return ly->dev < 0 ? NULL : disp_ch(ly->dev);
	if (core_port_of(ctx, &ref))
		return ref.ch;
	return NULL;
}

/* ---- the panel timing table (§7.1) ---- */

struct core_timing_slot {
	bool valid;
	struct disp_timing t;
};
static struct core_timing_slot *timings;
static u8 ntimings;

/* the four vertical zones in µs: one frame's time shared out by line count */
static void timing_zones(struct disp_timing *t)
{
	u32 frame_us;
	u16 front;

	if (!t->fps || !t->vtot)
		return;
	frame_us = 1000000 / t->fps;
	front = t->vtot - t->vsw - t->vbp - t->vact;
	t->us_sync = frame_us * t->vsw / t->vtot;
	t->us_bporch = frame_us * t->vbp / t->vtot;
	t->us_active = frame_us * t->vact / t->vtot;
	t->us_fporch = frame_us * front / t->vtot;
}

static u32 timing_id(u32 mi)
{
	return mi <= DISP_TIMING_USER ? mi : DISP_TIMINGS;
}

static u16 rd_u16(const u8 *p, unsigned off)
{
	return p[off] | p[off + 1] << 8;
}

u8 MHAL_DISP_InitPanelConfig(MHAL_DISP_PanelConfig_t *cfg, u8 n)
{
	unsigned i;

	if (!cfg || !n) {
		core_err(__func__, "no timings");	/* the table in use stays */
		return 0;
	}
	if (n > DISP_TIMINGS) {
		core_err(__func__, "%u timings, at most %u", n, DISP_TIMINGS);
		return 0;
	}
	kfree(timings);
	ntimings = 0;
	timings = kcalloc(n, sizeof(*timings), GFP_KERNEL);
	if (!timings)
		return 0;
	for (i = 0; i < n; i++) {
		const u8 *pn = cfg[i].panel;
		struct disp_timing *t = &timings[i].t;
		u32 dclk = pn[0x38] | pn[0x39] << 8 | pn[0x3a] << 16 | (u32)pn[0x3b] << 24;
		u32 per_frame, fps;

		timings[i].valid = cfg[i].valid;
		t->id = timing_id(cfg[i].timing);
		t->hsw = rd_u16(pn, 0x18);
		t->hbp = rd_u16(pn, 0x1a);
		t->hst = rd_u16(pn, 0x20);
		t->hact = rd_u16(pn, 0x24);
		t->htot = rd_u16(pn, 0x2a);
		t->vsw = rd_u16(pn, 0x1c);
		t->vbp = rd_u16(pn, 0x1e);
		t->vst = rd_u16(pn, 0x22);
		t->vact = rd_u16(pn, 0x26);
		t->vtot = rd_u16(pn, 0x30);
		t->ssc_step = rd_u16(pn, 0x42);
		t->ssc_span = rd_u16(pn, 0x44);
		per_frame = t->vtot * t->htot;
		if (per_frame) {		/* rounded in 32 bits, then kept in 16 */
			fps = dclk / per_frame;
			if (dclk - fps * per_frame > per_frame / 2)
				fps++;
			t->fps = fps;
		}
		timing_zones(t);
	}
	ntimings = n;
	return 1;
}
EXPORT_SYMBOL(MHAL_DISP_InitPanelConfig);

int core_timing_from_table(u32 id, struct disp_timing *t)
{
	unsigned i;

	for (i = 0; i < ntimings; i++)
		if (timings[i].valid && timings[i].t.id == timing_id(id)) {
			*t = timings[i].t;
			return DISP_OK;
		}
	return DISP_CFGERR;
}

int core_timing_user(const MHAL_DISP_SyncInfo_t *s, struct disp_timing *t)
{
	if (!s)
		return DISP_CFGERR;
	memset(t, 0, sizeof(*t));
	t->id = DISP_TIMING_USER;
	t->hsw = s->hpw;
	t->hbp = s->hbb;
	t->hst = s->hstart;
	t->hact = s->hact;
	t->htot = s->hpw + s->hbb + s->hfb + s->hact;
	t->vsw = s->vpw;
	t->vbp = s->vbb;
	t->vst = s->vstart;
	t->vact = s->vact;
	t->vtot = s->vpw + s->vbb + s->vfb + s->vact;
	t->fps = s->rate;
	timing_zones(t);
	return DISP_OK;
}

/* ---- sysfs of "mdisp": dbgmg is core's, the other three are routed ---- */

static ssize_t dbgmg_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	int n = sprintf(buf, "dbglevle: %08x \n", dbgmg_sysfs);
	unsigned id;

	for (id = 0; id < DISP_DEVS; id++) {		/* the devices' channels; the DMA's is not shown */
		struct disp_ch_counts c;

		if (!disp_ch(id))
			continue;
		disp_ch_counts(id, &c);
		n += sprintf(buf + n, "Cmdq_%u:: SynCnt:%d, WaitCnt:%d, FlipCnt:%d\n", id, c.sync, c.waitdone, c.flip);
	}
	return n;
}

/* what a write of more than one word prints: the bits of the level */
static const char *const dbgmg_help[] = {
	"dbgg [level]", "DRV:       0x00000001", "HAL:       0x00000002", "IO:        0x00000004",
	"CTX:       0x00000008", "COLOR:     0x00000010", "IRQ:       0x00000020", "IRQ:       0x00000040",
	"Inter IRQ: 0x00000080", "CLK:       0x00000100",
};

/*
 * One word sets the level: the word less its last character (the newline a shell writes) read as hex goes to the
 * file and to the mask. Any other count of words prints the bit list.
 */
static ssize_t dbgmg_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t n)
{
	size_t len = strlen(buf);
	char word[32];
	unsigned i;
	u32 v;

	if (strchr(buf, ' ')) {
		for (i = 0; i < ARRAY_SIZE(dbgmg_help); i++)
			printk("\033[1;32m%s \n\033[m", dbgmg_help[i]);
		return n;
	}
	if (!len || len > sizeof(word))
		return n;
	memcpy(word, buf, len - 1);
	word[len - 1] = '\0';
	if (!kstrtou32(word, 16, &v)) {
		dbgmg_sysfs = disp_dbgmg = v;
		printk("DbgLevel:%08x\n", v);
	}
	return n;
}

/* the count of space-separated words in a sysfs text, the last character (the newline a shell adds) dropped; the
 * first DISP_WORDS in w */
unsigned disp_cut_words(const char *buf, char **w)
{
	char *rest = (char *)buf, *word, *last = NULL;
	unsigned n = 0;

	while ((word = strsep(&rest, " "))) {
		if (n < DISP_WORDS)
			w[n] = word;
		last = word;
		n++;
	}
	if (last && *last)
		last[strlen(last) - 1] = '\0';
	return n;
}

static ssize_t pq_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return disp_pic_pq_show(buf);
}

static ssize_t pq_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t n)
{
	return disp_pic_pq_store(buf, n);
}

static ssize_t clk_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return disp_out_clk_show(buf);
}

static ssize_t clk_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t n)
{
	return disp_out_clk_store(buf, n);
}

static ssize_t turndrv_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return disp_out_turndrv_show(buf);
}

static ssize_t turndrv_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t n)
{
	return disp_out_turndrv_store(buf, n);
}

static struct device_attribute mdisp_attrs[] = {
	__ATTR(dbgmg, 0644, dbgmg_show, dbgmg_store),
	__ATTR(pq, 0644, pq_show, pq_store),
	__ATTR(clk, 0644, clk_show, clk_store),
	__ATTR(turndrv, 0644, turndrv_show, turndrv_store),
};

/* ---- the module, started and stopped by its load and unload ---- */

extern struct class *msys_get_sysfs_class(void);
static struct device *mdisp;

int _DrvDispModuleInit(void)
{
	struct device_node *np;
	unsigned i;

	mdisp = device_create(msys_get_sysfs_class(), NULL, 0, NULL, "mdisp");	/* sysfs only, no cdev */
	if (IS_ERR(mdisp))
		mdisp = NULL;
	for (i = 0; mdisp && i < ARRAY_SIZE(mdisp_attrs); i++)
		device_create_file(mdisp, &mdisp_attrs[i]);
	np = of_find_compatible_node(NULL, NULL, "sstar,disp");
	if (np) {
		disp_irq_probe(np);
		of_node_put(np);
	}
	disp_out_module_clk_on();
	return 1;
}

void _DrvDispModuleDeInit(void)
{
	unsigned i;

	if (mdisp) {
		for (i = 0; i < ARRAY_SIZE(mdisp_attrs); i++)
			device_remove_file(mdisp, &mdisp_attrs[i]);
		/* by the pointer: dev_t 0 is csi0's too, and by number the class's first such device would go */
		device_unregister(mdisp);
		mdisp = NULL;
	}
	disp_out_module_clk_off();
	kfree(timings);
	timings = NULL;
	ntimings = 0;
}

/* ---- the OS helpers: thin CamOs wrappers that no module imports ---- */

struct disp_task {
	s32 state;
	struct task_struct *thread;
};

/* the task's state: 1 once started here, -1 after a failure or a stop; a task created asleep keeps the caller's */
u8 DrvDispOsCreateTask(void *task, void *entry, void *arg, void *name, u8 start)
{
	struct disp_task *t = task;

	/* the thread runs at once, also when the caller asks for none; its priority (50) is the normal one, nice 0 */
	t->thread = kthread_run((int (*)(void *))entry, arg, "%s", name ? (char *)name : "CAMOS");
	if (IS_ERR(t->thread)) {
		t->thread = NULL;
		t->state = -1;
		return 0;
	}
	if (!start)
		return 1;
	t->state = 1;
	return start;
}
EXPORT_SYMBOL(DrvDispOsCreateTask);

u8 DrvDispOsDestroyTask(void *task)
{
	struct disp_task *t = task;

	if (!t->thread || kthread_stop(t->thread))
		return 0;
	t->state = -1;
	return 1;
}
EXPORT_SYMBOL(DrvDispOsDestroyTask);

u32 DrvDispOsGetSystemTime(void)
{
	struct timespec64 ts;

	ktime_get_real_ts64(&ts);
	return (u32)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
EXPORT_SYMBOL(DrvDispOsGetSystemTime);

u64 DrvDispOsGetSystemTimeStamp(void)
{
	return div_u64(ktime_get_raw_ns(), NSEC_PER_USEC);
}
EXPORT_SYMBOL(DrvDispOsGetSystemTimeStamp);

void *DrvDispOsMemAlloc(u32 size)
{
	return kvzalloc(size, GFP_KERNEL);
}
EXPORT_SYMBOL(DrvDispOsMemAlloc);

void DrvDispOsMemRelease(void *p)
{
	kvfree(p);
}
EXPORT_SYMBOL(DrvDispOsMemRelease);

void DrvDispOsMsSleep(u32 ms)
{
	msleep(ms);
}
EXPORT_SYMBOL(DrvDispOsMsSleep);
