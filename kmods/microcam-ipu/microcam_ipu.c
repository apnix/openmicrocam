// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_ipu: our host driver of the NPU ("IPU", "DLA") in place of the vendor's mi_ipu.ko on the YIZHAN 4K camera
 * (SigmaStar SSC8836 / Mercury6). The vendor's module: docs/firmware/components/ipu-host.md («spec»); the program on
 * the NPU's RISC-V core and its side of the mailbox: ipu-firmware-1-runtime-model.md.
 *
 * Interface: the vendor one. `/dev/mi_ipu` takes the same 20 ioctls in the MI wrapper with the same payloads and
 * answers (spec §4.4), so libmi_ipu and any program written for it work unchanged; `/sys/dla/` holds the same seven
 * files (§4.10), `/proc/mi_modules/mi_ipu/mi_ipu0` the same five commands (§4.2), and MI_IPU_Scaling_Freq is exported.
 * The NPU stays off until a process boots its firmware (InitFirmware, §4.6); requests reach the firmware through the
 * CCIF mailbox (§3): the interrupt copies replies for the device and for each channel.
 * Buffers come from mi_sys's private heap of module 0x1D.
 *
 * It stands on the vendor's mhal (its IPU block, §2) and mi_sys alone. Not carried over: the debug_level /
 * debug_file / debug_func files and parameters (as the other modules of ours).
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/semaphore.h>
#include <linux/completion.h>
#include <linux/spinlock.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_opp.h>
#include <linux/kobject.h>
#include <linux/sysfs.h>
#include <linux/proc_fs.h>
#include <linux/delay.h>
#include <linux/kmod.h>
#include <linux/sched.h>
#include <linux/wait.h>
#include <linux/math64.h>
#include <linux/rwsem.h>
#include <microcam_linux.h>

MICROCAM_MEMZERO

/* ---- mhal IPU (mhal.ko; spec §2) ---- */
struct opp_mhz { u32 mhz, mv; };
void MDRV_IPU_MappingIO(void);
u32 MDRV_IPU_Get_CCIF_Base(void);
u32 MDRV_IPU_Get_CCIF_Ctrl(void);
u32 MDRV_IPU_Get_CCIF_TxPkg(void);
u32 MDRV_IPU_Get_FirmwareDataStart(void);
u32 MDRV_IPU_Get_FirmwareDataEnd(void);
u32 MDRV_IPU_Get_MappingOffset(void);
void MDRV_IPU_Get_Firmware_Info(u32 out[3]);
void MDRV_IPU_Get_Full_Fw_Info(u32 blk[12], u32 *pc_va, u32 *branch_va);
int MDRV_IPU_Init(u32 blk[12]);
void MDRV_IPU_Set_OPP_TB(struct opp_mhz *tb, int n);
int MDRV_IPU_ClkInit(void);
void MDRV_IPU_ClkDeinit(void);
int MDRV_IPU_Get_Clk_Rate(void);
int MDRV_IPU_Scaling_Freq(u32 mhz);
int MDRV_IPU_Show_Freq(char *buf);
void MDRV_IPU_Get_Hal_Ver(char *buf, u32 len);
int MDRV_IPU_GET_DLAPowerSts(void);
void MDRV_IPU_DLA_PowerOn(void);
void MDRV_IPU_DLA_PowerOff(void);
void MDRV_IPU_clr_irq(void);

/* ---- mi_sys (mi_sys-1-engine.md §2; mi_sys-2-interfaces.md §6, §7.5, §7.7, §10.3) ---- */
struct dbg;
typedef int (*dbg_print)(struct dbg h, const char *fmt, ...);
struct dbg {			/* MI_SYS_DEBUG_HANDLE_t, passed by value */
	dbg_print print;
	void *file;
};
typedef int (*dump_fn)(struct dbg h, u32 dev, void *usr);
struct dumps { dump_fn dev, chn, in_port, out_port, help; };
typedef int (*cmd_fn)(struct dbg h, u32 dev, u32 argc, char **argv, void *usr);
struct dev_info {		/* the registration record, 0x298 bytes (mi_sys-1-engine.md §2.2) */
	u32 mod, dev, in_ports, out_ports, chns, passes;
	u8 rest[0x298 - 24];
};

void *mi_sys_RegisterDev(struct dev_info *info, void *usr, struct dumps *dumps, struct proc_dir_entry *dir);
int mi_sys_UnRegisterDev(void *h);
int mi_sys_RegistCommand(const char *cmd, u32 argc, cmd_fn fn, void *h);
int mi_sys_EnableChannel(void *h, u32 chn);
int mi_sys_DisableChannel(void *h, u32 chn);
int mi_sys_PrivateDevChnHeapAlloc(void *h, u32 chn, const char *heap, const char *owner, u32 size, u64 *pa, u8 top);
int mi_sys_PrivateDevChnHeapFree(void *h, u32 chn, u64 pa);
void *mi_sys_Vmap(u64 pa, u32 size, u8 cached);
void mi_sys_UnVmap(void *va);
int mi_sys_VFlushInvCache(void *va, u32 size);
int mi_sys_GetModuleMMaHeapName(void *h, char *name, u32 len, u32 size);
int mi_sys_setMiuProtectMMa(const char *heap, u32 *ids, u32 n, u8 on);

/* ---- the user interface (spec §4.4) ---- */
enum {
	E_INVALID_CHNID = 0x01, E_CHNID_EXIST = 0x02, E_CHNID_UNEXIST = 0x03, E_NOMEM = 0x04, E_SYS_TIMEOUT = 0x07,
	E_MAP = 0x0d, E_INIT_FIRMWARE = 0x0e, E_CREATE_CHANNEL = 0x0f, E_DESTROY_CHANNEL = 0x10, E_INVOKE = 0x11,
	E_SET_MALLOC_REGION = 0x12, E_SET_IPU_PARAMETER = 0x13, E_NO_CREATED_IPU_DEVICE = 0x15,
	E_GET_IPU_VERSION = 0x16, E_SEND_REQUEST = 0x1a, E_NO_AVAILABLE_CHNID = 0x100,
};
#define MOD_IPU		0x1d
#define CHNS		48
#define CALLS		24
#define RECORD_SIZE	0x7c0	/* the invoke record (spec §5.5) */
#define ONLINE_AT	0x7b8	/* its force-online byte */
#define FWMEM_SIZE	0x148	/* the library's firmware record (§4.4, nr 18 / 19) */
#define LIBVER_SIZE	0x50
#define STAT_SIZE	0x3898	/* the statistics buffer (§4.9) */
#define LOG_SIZE	0x2000	/* the log ring's buffer (§4.8) */
#define LOG_RING	0xffc
#define DRIVER_VER	"T_0.0.1_210525"

/* ---- CCIF, the mailbox (spec §3) ---- */
#define CC_DOORBELL	0x00	/* CPU → RISC-V: bit 0 a package, bit 1 a stack dump */
#define CC_BUSY		0x08	/* bit 0: the last doorbell not taken yet */
#define CC_CLEAR	0x10	/* RISC-V → CPU: write 1 << n */
#define CC_STATUS	0x14
#define CC_TX		0x18
#define CC_RX		0x40
#define PKG_WORDS	10
#define PAYLOAD_WORDS	8
#define SEND_TRIES	10000
#define ANSWER_MS	20000
#define BOOT_MS		5000
#define TIMED_OUT	0x400
#define IPU_CCIF_OFFSET	0x410000
#define IPU_CORE_IRQ	0x420008
#define IPU_BUS_PORT0	0x611020
#define IPU_BUS_PORT1	0x611120
#define RIU_REG(bank, reg) ((void __iomem *)(0xfd000000u + (bank) * 0x200u + (reg) * 4u))
#define DRAIN_US	100000

enum { CMD_CREATE, CMD_DESTROY, CMD_INVOKE, CMD_MALLOC_REGION, CMD_PARAMETER, CMD_STATISTIC, CMD_VERSION,
       CMD_LOG_MODE, CMD_HEAP };

/* what one request carries: a channel's or the device's, the command and up to eight words */
struct request {
	u8 chn, cmd;
	u32 n, w[PAYLOAD_WORDS];
};
struct answer {
	u32 len, w[PAYLOAD_WORDS];	/* len in bytes; w[0] the firmware's status */
};

struct ipu_chn {
	u32 id;
	u64 rec_pa;
	void *rec_va;
	struct mutex run;		/* one invoke at a time; the waiting ones in turn */
	struct completion answered;	/* the interrupt's sign that pkg holds the answer */
	u32 pkg[PKG_WORDS];
	bool dying;			/* being destroyed: no new invoke enters */
	atomic_t users;			/* invokes inside; a destroy waits for them */
	wait_queue_head_t idle;
};

/* a process with the device open: the channel ids it took (GetChannelId) */
struct opener {
	struct list_head node;
	pid_t tgid;
	struct mutex lock;
	DECLARE_BITMAP(ids, CHNS);
};

/* what the firmware told at its start about its service task, for the hang dump (spec §3.4, §4.7) */
struct fw_info {
	u32 blk[12];			/* the start block as mhal filled it: fw, heap start / end, bases, sizes */
	u32 pc_va, branch_va;		/* the core's debug registers */
	u32 tcb, stack_end, stack_base;
	bool dumped;
};

static struct {
	void __iomem *cc;
	int irq;
	spinlock_t cc_lock;		/* mailbox state and the interrupt's view of the channel table */
	struct completion dev_answered;	/* device requests and the boot message */
	struct mutex dev_request;	/* one device request in flight */
	u32 dev_pkg[PKG_WORDS];
	bool receiving, boot_pending, dev_pending;
	DECLARE_BITMAP(chn_pending, CHNS); /* stays set after timeout, even when a channel is removed */
	struct rw_semaphore fw_state;	/* start and stop exclude requests to the firmware */
	struct ipu_chn *chn[CHNS];
	struct mutex chn_lock;		/* channel creation and removal */
	struct mutex id_lock;
	DECLARE_BITMAP(ids, CHNS);
	struct list_head openers;
	struct mutex open_lock;
	int opens;
	void *sys;
	struct semaphore dev_lock;	/* ioctl 13 / 14, across processes */
	pid_t dev_lock_holder;
	int records;			/* ioctl 16 / 17 */
	bool alive;			/* the firmware runs */
	u8 fwmem[FWMEM_SIZE];
	u8 libver[LIBVER_SIZE];
	u32 fw_sizes[3];		/* the last firmware-info answer */
	struct fw_info info;
	/* the log ring (spec §4.8) */
	u64 log_pa;
	u32 *log_va;
	u32 log_mode;
	/* sysfs */
	u32 auto_power;
	u32 power;
	u8 force_online;
	bool dma_stat;
	struct kobject *kobj;
	struct device *opp_dev;
	struct platform_device *dla_pdev;
	struct proc_dir_entry *dir;
} ipu = { .auto_power = 1 };

static unsigned int fw_heap_size;
module_param(fw_heap_size, uint, 0644);
MODULE_PARM_DESC(fw_heap_size, "the firmware heap's size in bytes; 0: mhal's default");

static void cc_write_pkg(const u32 *p)
{
	int i;

	for (i = 0; i < PKG_WORDS; i++)
		writel(p[i], ipu.cc + CC_TX + 4 * i);
	writel(1, ipu.cc + CC_DOORBELL);
}

static void cc_read_pkg(u32 *p)
{
	int i;

	for (i = 0; i < PKG_WORDS; i++)
		p[i] = readl(ipu.cc + CC_RX + 4 * i);
}

static bool is_device_cmd(u32 cmd)
{
	return cmd >= CMD_MALLOC_REGION && cmd <= CMD_HEAP;
}

/* The package into the mailbox when the firmware has taken the last one; spins a bounded number of tries (§3.3). */
static int cc_send(const struct request *rq)
{
	bool device = is_device_cmd(rq->cmd);
	u32 p[PKG_WORDS] = { 0 };
	unsigned long flags;
	u32 n = min_t(u32, rq->n, PAYLOAD_WORDS);
	int tries;

	p[0] = rq->chn | 1 << 8;
	p[1] = rq->cmd | 0x0b << 8 | (n * 4) << 16;
	memcpy(p + 2, rq->w, n * 4);
	for (tries = 0; tries < SEND_TRIES; tries++) {
		spin_lock_irqsave(&ipu.cc_lock, flags);
		if (device ? ipu.dev_pending : test_bit(rq->chn, ipu.chn_pending)) {
			spin_unlock_irqrestore(&ipu.cc_lock, flags);
			return TIMED_OUT;
		}
		if (!(readl(ipu.cc + CC_BUSY) & 1)) {
			/* A reply can have arrived just after the previous wait expired. */
			if (device) {
				reinit_completion(&ipu.dev_answered);
				ipu.dev_pending = true;
			} else {
				reinit_completion(&ipu.chn[rq->chn]->answered);
				set_bit(rq->chn, ipu.chn_pending);
			}
			cc_write_pkg(p);
			spin_unlock_irqrestore(&ipu.cc_lock, flags);
			return 0;
		}
		spin_unlock_irqrestore(&ipu.cc_lock, flags);
	}
	pr_err("microcam_ipu: mailbox busy, NPU not responding\n");
	return -EBUSY;
}

/* The answer to the request just sent: 0, TIMED_OUT, or the firmware's package in *a (§3.4). */
static int cc_wait(const struct request *rq, struct answer *a)
{
	u32 p[PKG_WORDS];

	if (is_device_cmd(rq->cmd)) {
		if (!wait_for_completion_timeout(&ipu.dev_answered, msecs_to_jiffies(ANSWER_MS)))
			goto late;
		memcpy(p, ipu.dev_pkg, sizeof(p));
	} else {
		struct ipu_chn *c = ipu.chn[rq->chn];

		if (!c || !wait_for_completion_timeout(&c->answered, msecs_to_jiffies(ANSWER_MS)))
			goto late;
		memcpy(p, c->pkg, sizeof(p));
	}
	a->len = min_t(u32, p[1] >> 16, sizeof(a->w));
	memset(a->w, 0, sizeof(a->w));
	memcpy(a->w, p + 2, a->len);
	return 0;
late:
	pr_err("microcam_ipu: mailbox reply timed out (cmd %u chn %u)\n", rq->cmd, rq->chn);
	return TIMED_OUT;
}

/* One request and its answer. Returns `failed` when the package could not be sent, the wait's TIMED_OUT, or the
 * firmware's status word. */
static int request_running(struct request *rq, struct answer *a, int failed)
{
	struct answer local;
	bool device = is_device_cmd(rq->cmd);
	int r;

	if (!a)
		a = &local;
	if (device)
		mutex_lock(&ipu.dev_request);
	r = cc_send(rq);
	if (r)
		r = r == TIMED_OUT ? r : failed;
	else
		r = cc_wait(rq, a) ?: a->w[0];
	if (device)
		mutex_unlock(&ipu.dev_request);
	return r;
}

static int fw_request(struct request *rq, struct answer *a, int failed)
{
	int r;

	down_read(&ipu.fw_state);
	r = ipu.alive ? request_running(rq, a, failed) : failed;
	up_read(&ipu.fw_state);
	return r;
}

/* the caller's request words, {n, words…} as the ioctls carry them */
static void take_words(struct request *rq, const u32 *k)
{
	rq->n = min_t(u32, k[0], PAYLOAD_WORDS);
	memcpy(rq->w, k + 1, rq->n * 4);
}

static irqreturn_t cc_interrupt(int irq, void *cookie)
{
	u32 st, p[PKG_WORDS];
	unsigned int bit;
	struct ipu_chn *c;

	spin_lock(&ipu.cc_lock);
	if (!ipu.receiving) {
		spin_unlock(&ipu.cc_lock);
		return IRQ_NONE;
	}
	st = readl(ipu.cc + CC_STATUS);
	if (!st) {
		pr_warn("microcam_ipu: spurious IRQ with empty mailbox status, clearing\n");
		MDRV_IPU_clr_irq();
		spin_unlock(&ipu.cc_lock);
		return IRQ_HANDLED;
	}
	bit = __ffs(st);
	cc_read_pkg(p);
	writel(1u << bit, ipu.cc + CC_CLEAR);
	switch (bit) {
	case 0:
		if (!(p[0] & 0xff00)) {
			if (ipu.boot_pending) {
				ipu.boot_pending = false;
				complete(&ipu.dev_answered);
			}
			break;
		}
		if (is_device_cmd(p[1] & 0xff)) {
			if (ipu.dev_pending) {
				ipu.dev_pending = false;
				memcpy(ipu.dev_pkg, p, sizeof(p));
				complete(&ipu.dev_answered);
			}
			break;
		}
		if ((p[0] & 0xff) < CHNS && test_and_clear_bit(p[0] & 0xff, ipu.chn_pending)) {
			c = ipu.chn[p[0] & 0xff];
			if (c) {
				memcpy(c->pkg, p, sizeof(p));
				complete(&c->answered);
			}
		}
		break;
	case 1:
		/* sent once at the firmware's start: its service task's TCB, stack end and stack base */
		ipu.info.tcb = p[2];
		ipu.info.stack_end = p[3];
		ipu.info.stack_base = p[4];
		break;
	case 2:
		pr_err("microcam_ipu: firmware stack overflow (sp 0x%x)\n", p[2]);
		break;
	default:
		pr_err("microcam_ipu: unexpected mailbox IRQ bit %u\n", bit);
	}
	spin_unlock(&ipu.cc_lock);
	return IRQ_HANDLED;
}

/* ---- memory ---- */

static int heap_alloc(u32 chn, const char *owner, u32 size, u64 *pa, void **va)
{
	if (mi_sys_PrivateDevChnHeapAlloc(ipu.sys, chn, NULL, owner, size, pa, 0))
		return E_NOMEM;
	*va = mi_sys_Vmap(*pa, size, 1);
	if (!*va) {
		mi_sys_PrivateDevChnHeapFree(ipu.sys, chn, *pa);
		return E_MAP;
	}
	return 0;
}

static void heap_free(u32 chn, u64 pa, void *va)
{
	mi_sys_UnVmap(va);
	mi_sys_PrivateDevChnHeapFree(ipu.sys, chn, pa);
}

/* The NPU's two bus clients may write only inside the IPU's MMA heap while the firmware runs (§4.2). */
static void miu_protect(u8 on)
{
	static u32 clients[2] = { 0x71, 0x72 };	/* DLA_HIWAY_R, DLA_HIWAY_W */
	char heap[0x80];

	if (mi_sys_GetModuleMMaHeapName(ipu.sys, heap, sizeof(heap), ipu.fw_sizes[0] + ipu.fw_sizes[1])) {
		pr_err("microcam_ipu: no MMA heap name for MIU protect (%s)\n", on ? "on" : "off");
		return;
	}
	if (mi_sys_setMiuProtectMMa(heap, clients, 2, on))
		pr_err("microcam_ipu: MIU protect %s failed\n", on ? "on" : "off");
}

static void power_auto(bool on)
{
	if (!ipu.auto_power)
		return;
	ipu.power = on;
	if (on)
		MDRV_IPU_DLA_PowerOn();
	else
		MDRV_IPU_DLA_PowerOff();
}

/* ---- the firmware: start, stop, log ring (spec §4.6, §4.8) ---- */

static void log_ring_free(void)
{
	if (!ipu.log_pa)
		return;
	heap_free(-1, ipu.log_pa, ipu.log_va);
	ipu.log_pa = 0;
	ipu.log_va = NULL;
}

static int send_log_mode(u32 mode)
{
	struct request rq = { .cmd = CMD_LOG_MODE, .n = 1, .w = { mode } };

	return fw_request(&rq, NULL, E_SEND_REQUEST);
}

/* Stop the core before any buffer it can access is returned. See ipu-host.md §2.5. */
static void stop_core(void)
{
	void __iomem *base = ipu.cc - IPU_CCIF_OFFSET;
	u32 status;
	int r0, r1;

	writel(2, base + IPU_BUS_PORT0);
	r0 = readl_poll_timeout(base + IPU_BUS_PORT0, status, status & 1, 100, DRAIN_US);
	writel(2, base + IPU_BUS_PORT1);
	r1 = readl_poll_timeout(base + IPU_BUS_PORT1, status, status & 1, 100, DRAIN_US);
	if (r0 || r1)
		pr_warn("microcam_ipu: bus drain timed out, resetting the core\n");
	spin_lock_irq(&ipu.cc_lock);
	ipu.receiving = false;
	writel(0, base + IPU_CORE_IRQ);
	writel(readl(ipu.cc + CC_STATUS), ipu.cc + CC_CLEAR);
	writeb(0xff, RIU_REG(0x1530, 0));
	writeb(1, RIU_REG(0x1038, 0x50));
	ipu.boot_pending = false;
	ipu.dev_pending = false;
	bitmap_zero(ipu.chn_pending, CHNS);
	spin_unlock_irq(&ipu.cc_lock);
	power_auto(false);
	miu_protect(0);
}

static int fw_start(const u64 *k)
{
	u32 *blk = ipu.info.blk;
	struct request log = { .cmd = CMD_LOG_MODE, .n = 1 };
	int r = 0;

	down_write(&ipu.fw_state);
	if (ipu.alive) {
		up_write(&ipu.fw_state);
		return E_INIT_FIRMWARE;
	}
	memset(&ipu.info, 0, sizeof(ipu.info));
	miu_protect(1);
	power_auto(true);
	blk[0] = k[0];
	blk[1] = k[0] >> 32;
	blk[2] = k[1];
	blk[3] = k[1] >> 32;
	blk[4] = k[2];
	blk[5] = k[2] >> 32;
	spin_lock_irq(&ipu.cc_lock);
	reinit_completion(&ipu.dev_answered);
	ipu.boot_pending = true;
	ipu.receiving = true;
	spin_unlock_irq(&ipu.cc_lock);
	MDRV_IPU_Init(blk);
	MDRV_IPU_Get_Full_Fw_Info(blk, &ipu.info.pc_va, &ipu.info.branch_va);
	/* the firmware's one package once it is ready to serve */
	if (!wait_for_completion_timeout(&ipu.dev_answered, msecs_to_jiffies(BOOT_MS))) {
		stop_core();
		r = E_INIT_FIRMWARE;
		goto out;
	}
	log_ring_free();
	WRITE_ONCE(ipu.alive, true);
	log.w[0] = ipu.log_mode;
	if (request_running(&log, NULL, E_SEND_REQUEST))
		pr_err("microcam_ipu: failed to set log mode %u\n", log.w[0]);
out:
	up_write(&ipu.fw_state);
	return r;
}

static int fw_stop(void)
{
	down_write(&ipu.fw_state);
	if (ipu.alive) {
		stop_core();
		WRITE_ONCE(ipu.alive, false);
		pr_info("microcam_ipu: firmware stopped\n");
		log_ring_free();
	}
	up_write(&ipu.fw_state);
	return 0;
}

/* ---- channel ids and the processes that hold them (spec §4.3) ---- */

static struct opener *opener_of(pid_t tgid)
{
	struct opener *o;

	list_for_each_entry(o, &ipu.openers, node)
		if (o->tgid == tgid)
			return o;
	return NULL;
}

static int get_chn_id(u32 *out)
{
	struct opener *o;
	u32 id;

	*out = E_NO_AVAILABLE_CHNID;
	mutex_lock(&ipu.id_lock);
	id = find_first_zero_bit(ipu.ids, CHNS);
	if (id < CHNS) {
		set_bit(id, ipu.ids);
		*out = id;
		mutex_lock(&ipu.open_lock);
		o = opener_of(current->tgid);
		mutex_unlock(&ipu.open_lock);
		if (o) {
			mutex_lock(&o->lock);
			set_bit(id, o->ids);
			mutex_unlock(&o->lock);
		} else {
			pr_err("microcam_ipu: no opener record for pid %d on get_chn_id\n", current->tgid);
		}
	}
	mutex_unlock(&ipu.id_lock);
	return 0;
}

static int put_chn_id(u32 id)
{
	struct opener *o;

	if (id >= CHNS)
		return E_INVALID_CHNID;
	mutex_lock(&ipu.id_lock);
	if (!test_and_clear_bit(id, ipu.ids)) {
		mutex_unlock(&ipu.id_lock);
		pr_err("microcam_ipu: channel %u not allocated\n", id);
		return E_CHNID_UNEXIST;
	}
	mutex_lock(&ipu.open_lock);
	o = opener_of(current->tgid);
	mutex_unlock(&ipu.open_lock);
	if (o) {
		mutex_lock(&o->lock);
		if (!test_and_clear_bit(id, o->ids))
			pr_err("microcam_ipu: channel %u not owned by pid %d\n", id, current->tgid);
		mutex_unlock(&o->lock);
	} else {
		pr_err("microcam_ipu: no opener record for pid %d on put_chn_id\n", current->tgid);
	}
	mutex_unlock(&ipu.id_lock);
	return 0;
}

/* ---- channels (spec §4.5) ---- */

/* The channel out of the table, so the interrupt no longer finds it, and its memory freed. */
static void chn_remove(u32 id)
{
	struct ipu_chn *c = ipu.chn[id];
	unsigned long flags;

	spin_lock_irqsave(&ipu.cc_lock, flags);
	ipu.chn[id] = NULL;
	spin_unlock_irqrestore(&ipu.cc_lock, flags);
	heap_free(id, c->rec_pa, c->rec_va);
	kfree(c);
}

static int chn_create(u32 *k)
{
	u32 id = k[1];
	struct request rq = { .cmd = CMD_CREATE };
	struct ipu_chn *c;
	char owner[24];
	unsigned long flags;
	int r;

	if (id >= CHNS) {
		pr_err("microcam_ipu: channel %u out of range (max %d)\n", id, CHNS);
		return E_INVALID_CHNID;
	}
	mutex_lock(&ipu.chn_lock);
	if (ipu.chn[id]) {
		mutex_unlock(&ipu.chn_lock);
		pr_err("microcam_ipu: channel %u already exists\n", id);
		return E_CHNID_EXIST;
	}
	c = kzalloc(sizeof(*c), GFP_KERNEL);
	if (!c) {
		mutex_unlock(&ipu.chn_lock);
		return E_NOMEM;
	}
	c->id = id;
	mutex_init(&c->run);
	init_completion(&c->answered);
	init_waitqueue_head(&c->idle);
	snprintf(owner, sizeof(owner), "IPU_Buffer_chn%u", id);
	r = heap_alloc(id, owner, RECORD_SIZE, &c->rec_pa, &c->rec_va);
	if (r) {
		kfree(c);
		mutex_unlock(&ipu.chn_lock);
		return r;
	}
	spin_lock_irqsave(&ipu.cc_lock, flags);
	ipu.chn[id] = c;
	spin_unlock_irqrestore(&ipu.cc_lock, flags);
	rq.chn = id;
	take_words(&rq, k);
	r = fw_request(&rq, NULL, E_SEND_REQUEST) ? E_CREATE_CHANNEL : 0;
	if (r)
		chn_remove(id);
	else
		mi_sys_EnableChannel(ipu.sys, id);
	mutex_unlock(&ipu.chn_lock);
	return r;
}

/* The firmware's half of the channel, then ours; the caller's words go to the firmware as given. An invoke in
 * flight ends first. */
static int chn_destroy(u32 id, struct request *rq)
{
	struct ipu_chn *c;
	int r;

	mutex_lock(&ipu.chn_lock);
	c = ipu.chn[id];
	if (!c) {
		mutex_unlock(&ipu.chn_lock);
		pr_err("microcam_ipu: channel %u does not exist\n", id);
		return E_CHNID_UNEXIST;
	}
	spin_lock_irq(&ipu.cc_lock);
	c->dying = true;
	spin_unlock_irq(&ipu.cc_lock);
	wait_event(c->idle, !atomic_read(&c->users));
	rq->chn = id;
	rq->cmd = CMD_DESTROY;
	r = fw_request(rq, NULL, E_SEND_REQUEST) ? E_DESTROY_CHANNEL : 0;
	chn_remove(id);
	mi_sys_DisableChannel(ipu.sys, id);
	mutex_unlock(&ipu.chn_lock);
	return r;
}

/* The firmware's hang dump of its service task: where the core is and the return addresses on that task's stack
 * (§4.7); made at the first invoke that timed out after the firmware started. */
static void hang_dump(void)
{
	struct fw_info *f = &ipu.info;
	u32 code = f->blk[10], data = f->blk[11], base = f->blk[6];	/* image sizes; the RISC-V's address of offset 0 */
	u32 pc, branch, top, *p, *end;
	u8 *img;

	writel(2, ipu.cc + CC_DOORBELL);
	msleep(50);
	pc = readl((void __iomem *)f->pc_va);
	branch = readl((void __iomem *)f->branch_va);
	pr_err("microcam_ipu: hang pc=0x%x branch=0x%x\n", pc, branch);
	miu_protect(0);
	img = mi_sys_Vmap((u64)f->blk[1] << 32 | f->blk[0], code + data, 1);
	if (!img) {
		pr_err("microcam_ipu: vmap firmware failed during hang dump\n");
		miu_protect(1);
		return;
	}
	if (f->tcb < code || f->tcb > code + data) {
		pr_err("microcam_ipu: bad TCB offset 0x%x\n", f->tcb);
		goto out;
	}
	top = *(u32 *)(img + f->tcb);
	if (top < f->blk[8] + code || top > f->blk[8] + code + data) {
		pr_err("microcam_ipu: bad stack pointer 0x%x\n", top);
		goto out;
	}
	if (f->stack_end < code || f->stack_end > code + data) {
		pr_err("microcam_ipu: bad stack end 0x%x\n", f->stack_end);
		goto out;
	}
	p = (u32 *)(img + (top - f->blk[8]));
	end = (u32 *)(img + f->stack_end);
	pr_err("microcam_ipu: img=%p tcb=%p sp=0x%x stack=%p..%p base=0x%x\n",
	       img, img + f->tcb, top, p, end, f->stack_base);
	pr_err("microcam_ipu: stack trace:\n");
	for (; p <= end; p++)
		if (*p >= base && *p <= base + code)
			pr_err("microcam_ipu:   0x%x\n", *p);
out:
	miu_protect(1);
	mi_sys_UnVmap(img);
}

static void log_to_console(void)
{
	static char *argv[] = { "/bin/sh", "-c", "cat /sys/dla/ipu_log >> /dev/console", NULL };
	static char *envp[] = { "HOME=/", "TERM=linux", "PATH=/sbin:/usr/sbin:/bin:/usr/bin", "LD_LIBRARY_PATH=/lib",
				NULL };

	pr_info("ipu log:\n");
	call_usermodehelper(argv[0], argv, envp, UMH_WAIT_PROC);
}

/* An unanswered invoke still owns the record read by the firmware. */
static int run_invoke(struct ipu_chn *c, u8 *k)
{
	struct request rq = { .chn = c->id, .cmd = CMD_INVOKE, .n = 1, .w = { (u32)c->rec_pa } };
	int r = E_SEND_REQUEST;

	down_read(&ipu.fw_state);
	if (!ipu.alive)
		goto out;
	r = TIMED_OUT;
	if (test_bit(c->id, ipu.chn_pending))
		goto out;
	k[ONLINE_AT] = ipu.force_online;
	memcpy(c->rec_va, k, RECORD_SIZE);
	mi_sys_VFlushInvCache(c->rec_va, RECORD_SIZE);
	r = request_running(&rq, NULL, E_SEND_REQUEST);
	if (r == TIMED_OUT) {
		if (!ipu.info.dumped) {
			ipu.info.dumped = true;
			hang_dump();
		}
		if (ipu.log_mode)
			log_to_console();
	}
out:
	up_read(&ipu.fw_state);
	return r;
}

static int chn_invoke(u8 *k)
{
	u32 id = *(u32 *)k;
	struct ipu_chn *c;
	int r;

	if (id >= CHNS) {
		pr_err("microcam_ipu: channel %u out of range (max %d)\n", id, CHNS);
		return E_INVALID_CHNID;
	}
	spin_lock_irq(&ipu.cc_lock);
	c = ipu.chn[id];
	if (c && !c->dying)
		atomic_inc(&c->users);
	else
		c = NULL;
	spin_unlock_irq(&ipu.cc_lock);
	if (!c) {
		pr_err("microcam_ipu: channel %u does not exist\n", id);
		return E_CHNID_UNEXIST;
	}
	mutex_lock(&c->run);
	r = run_invoke(c, k);
	mutex_unlock(&c->run);
	if (atomic_dec_and_test(&c->users))
		wake_up(&c->idle);
	return r == 0 ? 0 : r == TIMED_OUT ? E_SYS_TIMEOUT : E_INVOKE;
}

/* ---- the device requests ---- */

static int set_malloc_region(u32 *k)
{
	struct request rq = { .cmd = CMD_MALLOC_REGION };

	take_words(&rq, k);
	if (rq.n < PAYLOAD_WORDS)
		rq.w[rq.n++] = MDRV_IPU_Get_MappingOffset();
	return fw_request(&rq, NULL, E_SEND_REQUEST) ? E_SET_MALLOC_REGION : 0;
}

/* The caller's pitch alignments, then where the firmware's data lies, the mapping offset and the log ring. */
static int set_ipu_parameter(u32 *k)
{
	struct request rq = { .cmd = CMD_PARAMETER };
	void *va;

	take_words(&rq, k);
	rq.n = min_t(u32, rq.n, PAYLOAD_WORDS - 5);
	rq.w[rq.n++] = MDRV_IPU_Get_FirmwareDataStart();
	rq.w[rq.n++] = MDRV_IPU_Get_FirmwareDataEnd();
	rq.w[rq.n++] = MDRV_IPU_Get_MappingOffset();
	log_ring_free();
	if (!heap_alloc(-1, "IPU_log", LOG_SIZE, &ipu.log_pa, &va)) {
		ipu.log_va = va;
		ipu.log_va[0] = ipu.log_va[1] = 0;
		mi_sys_VFlushInvCache(va, 8);
		rq.w[rq.n++] = ipu.log_pa;
		rq.w[rq.n++] = LOG_RING;
	} else {
		ipu.log_pa = 0;
		pr_err("microcam_ipu: log ring allocation failed\n");
		rq.w[rq.n++] = 0;
	}
	return fw_request(&rq, NULL, E_SEND_REQUEST) ? E_SET_IPU_PARAMETER : 0;
}

static int get_ipu_version(u32 *k)
{
	/* {u64 the caller's address of the buffer, u64 its MIU address, u32 its length} */
	struct request rq = { .cmd = CMD_VERSION, .n = 2, .w = { k[2], k[4] } };

	return fw_request(&rq, NULL, E_SEND_REQUEST) ? E_GET_IPU_VERSION : 0;
}

static int get_fw_info(u32 *k)
{
	MDRV_IPU_Get_Firmware_Info(k);
	if (fw_heap_size)
		k[2] = fw_heap_size;
	memcpy(ipu.fw_sizes, k, sizeof(ipu.fw_sizes));
	return 0;
}

/* ---- the processes (spec §4.3) ---- */

static void register_sys(void);
static void unregister_sys(void);

static int dev_lock(void)
{
	if (down_killable(&ipu.dev_lock))
		return -EINTR;
	ipu.dev_lock_holder = current->tgid;
	return 0;
}

static int dev_unlock(void)
{
	ipu.dev_lock_holder = 0;
	up(&ipu.dev_lock);
	return 0;
}

/* The ids a process still held: their channels go, on the firmware too, and the ids are free again. */
static void collect(struct opener *o)
{
	unsigned int id;

	for_each_set_bit(id, o->ids, CHNS) {
		struct request rq = { .n = 1, .w = { id } };

		pr_info("microcam_ipu: reclaiming channel %u\n", id);
		if (ipu.chn[id])
			chn_destroy(id, &rq);
		else
			pr_err("microcam_ipu: channel %u already gone\n", id);
		mutex_lock(&ipu.id_lock);
		if (!test_and_clear_bit(id, ipu.ids))
			pr_err("microcam_ipu: channel %u id not set\n", id);
		mutex_unlock(&ipu.id_lock);
	}
}

static int ipu_open(struct inode *i, struct file *f)
{
	struct opener *o;

	if ((f->f_flags & O_ACCMODE) != O_RDWR)
		return -EACCES;
	o = kzalloc(sizeof(*o), GFP_KERNEL);
	if (!o)
		return -ENOMEM;
	o->tgid = current->tgid;
	mutex_init(&o->lock);
	mutex_lock(&ipu.open_lock);
	if (!ipu.opens++)
		register_sys();
	list_add_tail(&o->node, &ipu.openers);
	mutex_unlock(&ipu.open_lock);
	pr_info("microcam_ipu: client %d connected\n", current->tgid);
	return 0;
}

static int ipu_release(struct inode *i, struct file *f)
{
	pid_t tgid = current->tgid;
	struct opener *o;

	mutex_lock(&ipu.open_lock);
	o = opener_of(tgid);
	if (o)
		list_del(&o->node);
	mutex_unlock(&ipu.open_lock);
	if (o) {
		collect(o);
		kfree(o);
	}
	mutex_lock(&ipu.open_lock);
	if (!--ipu.opens) {
		if (ipu.alive) {
			ipu.records = 0;
			fw_stop();
		}
		unregister_sys();
	}
	mutex_unlock(&ipu.open_lock);
	if (ipu.dev_lock_holder == tgid)
		dev_unlock();
	pr_info("microcam_ipu: client %d disconnected\n", tgid);
	return 0;
}

/* ---- the ioctls (spec §4.4) ---- */

/* the largest payload: the invoke record */
#define PAYLOAD_MAX	RECORD_SIZE

static int dispatch(unsigned int nr, u8 *p)
{
	u32 *k = (u32 *)p;
	struct request rq = { 0 };

	switch (nr) {
	case 3: return fw_stop();
	case 13: return dev_lock();
	case 14: return dev_unlock();
	case 15: return READ_ONCE(ipu.alive);
	case 16: return ++ipu.records;
	case 17: return --ipu.records;
	}
	if (!p)
		return -EFAULT;
	switch (nr) {
	case 2: return fw_start((u64 *)p);
	case 6: return chn_invoke(p);
	case 7: return get_chn_id(k);
	case 8: return put_chn_id(k[0]);
	case 9: return chn_create(k);
	case 10:
		if (k[1] >= CHNS) {
			pr_err("microcam_ipu: channel %u out of range (max %d)\n", k[1], CHNS);
			return E_INVALID_CHNID;
		}
		take_words(&rq, k);
		return chn_destroy(k[1], &rq);
	case 11: return set_malloc_region(k);
	case 12: return set_ipu_parameter(k);
	case 18: memcpy(ipu.fwmem, p, FWMEM_SIZE); return 0;
	case 19: memcpy(p, ipu.fwmem, FWMEM_SIZE); return 0;
	case 20: return get_ipu_version(k);
	case 21: return mi_sys_GetModuleMMaHeapName(ipu.sys, p, 0x40, ipu.fw_sizes[0] + ipu.fw_sizes[1]);
	case 22: return get_fw_info(k);
	case 23: memcpy(ipu.libver, p, LIBVER_SIZE); return 0;
	}
	return -EIO;
}

struct wrap { u32 len, pad; u64 ptr; };

static long ipu_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	unsigned int nr = _IOC_NR(cmd), dir = _IOC_DIR(cmd);
	struct wrap w;
	u8 *p;
	long r;

	if (_IOC_TYPE(cmd) != 'i' || nr >= CALLS || nr < 2 || nr == 4 || nr == 5)
		return -EIO;
	if (!arg)
		return dispatch(nr, NULL);
	if (copy_from_user(&w, (void __user *)arg, sizeof(w)))
		return -EFAULT;
	if (w.len > _IOC_SIZE(cmd) || !(dir & (_IOC_READ | _IOC_WRITE)) || ((dir & _IOC_WRITE) && !w.len))
		return -EINVAL;
	/* a whole record's room whatever came: the requests append words after the caller's */
	p = kzalloc(PAYLOAD_MAX, GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	if ((dir & _IOC_WRITE) && copy_from_user(p, (void __user *)(uintptr_t)w.ptr, w.len)) {
		kfree(p);
		return -EFAULT;
	}
	r = dispatch(nr, p);
	if ((dir & _IOC_READ) && copy_to_user((void __user *)(uintptr_t)w.ptr, p, w.len))
		r = -EFAULT;
	kfree(p);
	return r;
}

static const struct file_operations ipu_fops = {
	.owner = THIS_MODULE,
	.open = ipu_open,
	.unlocked_ioctl = ipu_ioctl,
	.release = ipu_release,
};

static struct miscdevice ipu_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "mi_ipu",
	.fops = &ipu_fops,
	.mode = 0660,
};

/* ---- the proc commands (spec §4.9) ---- */

static int cmd_dma_statistic(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	if (!ipu.alive) {
		h.print(h, "IPU is not alive\n");
		return E_NO_CREATED_IPU_DEVICE;
	}
	ipu.dma_stat = true;
	h.print(h, "Enable dma statistics show!\n");
	return 0;
}

static u64 percent(u64 part, u64 total)
{
	return total ? div64_u64(part * 100, total) : 0;
}

/* The firmware's timing of the last invoke, record by record: its own operators and those it left to the CPU. */
static int cmd_statistic(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct request rq = { .cmd = CMD_STATISTIC, .n = 1 };
	u64 pa, ipu_t = 0, cpu_t = 0, total, rest;
	u32 *s;
	int i, r;

	if (!ipu.alive) {
		h.print(h, "IPU is not alive\n");
		return E_NO_CREATED_IPU_DEVICE;
	}
	if (mi_sys_PrivateDevChnHeapAlloc(ipu.sys, -1, NULL, "IPU_Statistic", STAT_SIZE, &pa, 0)) {
		pr_err("microcam_ipu: statistics buffer alloc failed\n");
		return E_NOMEM;
	}
	s = mi_sys_Vmap(pa, STAT_SIZE, 1);
	if (!s) {
		mi_sys_PrivateDevChnHeapFree(ipu.sys, -1, pa);
		pr_err("microcam_ipu: statistics buffer vmap failed\n");
		return E_MAP;
	}
	memset(s, 0, STAT_SIZE);
	mi_sys_VFlushInvCache(s, STAT_SIZE);
	rq.w[0] = pa;
	r = fw_request(&rq, NULL, E_SEND_REQUEST) ? E_SET_IPU_PARAMETER : 0;
	if (!r && (u8)s[0xe23] != 1) {
		for (i = 0; i < (int)s[0xe22]; i++) {
			u32 *e = s + 0x12 + 0x12 * i;
			u64 t0 = (u64)e[1] << 32 | e[0], t1 = (u64)e[3] << 32 | e[2];
			bool offline = (u8)e[5] == 1;

			h.print(h, offline ? "[%d] Decoder%d Offline mode : start: %lld - %lld duration: %lld opName:%s\n" :
				"[%d] Decoder%d invoke by cpu: start: %lld - %lld duration: %lld opName:%s\n",
				i, e[4], t0, t1, t1 - t0, (char *)e + 0x15);
			if (offline)
				ipu_t += t1 - t0;
			else
				cpu_t += t1 - t0;
		}
		{
			u64 t0 = (u64)s[1] << 32 | s[0], t1 = (u64)s[3] << 32 | s[2];

			total = t1 - t0;
			rest = total - ipu_t - cpu_t;
			h.print(h, "Total execute time : %lld - %lld duration: %lld\n", t0, t1, total);
			h.print(h, "IPU_execute_time : %lld(%lld%%), CPU_execute_time: %lld(%lld%%), IPU<=>CPU: %lld(%lld%%).\n",
				ipu_t, percent(ipu_t, total), cpu_t, percent(cpu_t, total), rest, percent(rest, total));
		}
		if (ipu.dma_stat)
			h.print(h, "IPU DMA Statistic : load access = %d bytes, store access = %d bytes, totol access = %d bytes\n",
				s[0xe24], s[0xe25], s[0xe24] + s[0xe25]);
	}
	mi_sys_UnVmap(s);
	mi_sys_PrivateDevChnHeapFree(ipu.sys, -1, pa);
	return r;
}

static int cmd_heap_stat(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct request rq = { .cmd = CMD_HEAP };
	struct answer a = { 0 };
	int r;

	if (!ipu.alive) {
		h.print(h, "IPU is not alive\n");
		return E_NO_CREATED_IPU_DEVICE;
	}
	r = fw_request(&rq, &a, E_SEND_REQUEST);
	if (r || a.len < 12) {
		h.print(h, "fail to get heap statistic, error: 0x%x\n", r);
		return r;
	}
	h.print(h, "[IPU heap] Current Usage: 0x%x  Peak Usage: 0x%x\n", a.w[1], a.w[2]);
	return 0;
}

static int cmd_version(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	char hal[32] = "";

	MDRV_IPU_Get_Hal_Ver(hal, sizeof(hal));
	h.print(h, "lib version: %s-%s\n", ipu.libver + 0x30, ipu.libver);
	h.print(h, "driver version: %s\n", DRIVER_VER);
	h.print(h, "hal version: %s\n", hal);
	return 0;
}

static void register_sys(void)
{
	static const struct { const char *name; cmd_fn fn; } cmds[] = {
		{ "ipu_statistic", cmd_statistic }, { "time_statistic", cmd_statistic },
		{ "dma_statistic", cmd_dma_statistic }, { "heap_stat", cmd_heap_stat }, { "version", cmd_version },
	};
	static struct dumps none;
	struct dev_info *info;
	unsigned int i;

	info = kzalloc(sizeof(*info), GFP_KERNEL);
	if (!info)
		return;
	info->mod = MOD_IPU;
	info->in_ports = 1;
	info->out_ports = 1;
	info->chns = CHNS;
	info->passes = 1;
	ipu.sys = mi_sys_RegisterDev(info, NULL, &none, ipu.dir);
	kfree(info);
	if (!ipu.sys) {
		pr_err("microcam_ipu: device registration failed\n");
		return;
	}
	for (i = 0; i < ARRAY_SIZE(cmds); i++)
		mi_sys_RegistCommand(cmds[i].name, 0, cmds[i].fn, ipu.sys);
}

static void unregister_sys(void)
{
	if (ipu.sys)
		mi_sys_UnRegisterDev(ipu.sys);
	ipu.sys = NULL;
}

/* ---- /sys/dla (spec §4.10) ---- */

static int store_bool(const char *buf, u32 limit, unsigned long *v)
{
	return kstrtoul(buf, 10, v) || *v >= limit ? -EINVAL : 0;
}

static ssize_t version_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	char hal[32] = "";

	MDRV_IPU_Get_Hal_Ver(hal, sizeof(hal));
	return sprintf(buf, "lib version: %s-%s\ndriver version: %s\nhal version: %s\n", ipu.libver + 0x30, ipu.libver,
		       DRIVER_VER, hal);
}

static ssize_t auto_power_on_off_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	return sprintf(buf, "current dla auto power on/off status: %s\n0 - close\n1 - open\n",
		       ipu.auto_power ? "open" : "close");
}

static ssize_t auto_power_on_off_store(struct kobject *k, struct kobj_attribute *a, const char *buf, size_t n)
{
	unsigned long v;

	if (store_bool(buf, 2, &v))
		return -EINVAL;
	ipu.auto_power = v;
	return n;
}

static ssize_t power_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	return sprintf(buf, "current dla power status: %s\n0 - power off\n1 - power on\n", ipu.power ? "on" : "off");
}

/* switches the power only while the driver switches it itself (auto power on) */
static ssize_t power_store(struct kobject *k, struct kobj_attribute *a, const char *buf, size_t n)
{
	unsigned long v;

	if (store_bool(buf, 2, &v))
		return -EINVAL;
	if (v != ipu.power) {
		ipu.power = v;
		if (ipu.auto_power) {
			if (v)
				MDRV_IPU_DLA_PowerOn();
			else
				MDRV_IPU_DLA_PowerOff();
		}
	}
	return n;
}

/* what the firmware wrote to its log ring since the last read */
static ssize_t ipu_log_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	u32 *ring = ipu.log_va, rd, wr;
	const u8 *data;
	ssize_t n = 0;

	if (!ipu.log_pa)
		return sprintf(buf, "IPU log is not inited\n");
	data = (const u8 *)(ring + 2);
	mi_sys_VFlushInvCache(ring, LOG_RING + 8);
	rd = ring[0];
	wr = ring[1];
	if (rd == wr)
		return 0;
	if (rd > wr) {
		while (rd < LOG_RING)
			buf[n++] = data[rd++];
		rd = 0;
	}
	while (rd < wr)
		buf[n++] = data[rd++];
	ring[0] = rd;
	mi_sys_VFlushInvCache(ring, 8);
	return n;
}

static ssize_t ipu_log_store(struct kobject *k, struct kobj_attribute *a, const char *buf, size_t n)
{
	unsigned long v;

	if (store_bool(buf, 3, &v))
		return -EINVAL;
	if (v != ipu.log_mode) {
		ipu.log_mode = v;
		if (ipu.alive && send_log_mode(v))
			pr_err("microcam_ipu: failed to set log mode %lu\n", v);
	}
	return n;
}

static ssize_t clk_rate_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	return MDRV_IPU_Show_Freq(buf);
}

static ssize_t clk_rate_store(struct kobject *k, struct kobj_attribute *a, const char *buf, size_t n)
{
	unsigned long v;

	if (kstrtoul(buf, 10, &v) || MDRV_IPU_Scaling_Freq(v))
		return -EINVAL;
	return n;
}

static ssize_t task_channel_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	struct opener *o;
	unsigned int id;
	ssize_t n = 0;

	mutex_lock(&ipu.open_lock);
	list_for_each_entry(o, &ipu.openers, node) {
		n += sprintf(buf + n, "process %d channels:\n", o->tgid);
		mutex_lock(&o->lock);
		for_each_set_bit(id, o->ids, CHNS)
			n += sprintf(buf + n, "channel%u\n", id);
		mutex_unlock(&o->lock);
		n += sprintf(buf + n, "\n");
	}
	mutex_unlock(&ipu.open_lock);
	return n;
}

static ssize_t force_online_mode_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	return sprintf(buf, "%d\n", ipu.force_online);
}

static ssize_t force_online_mode_store(struct kobject *k, struct kobj_attribute *a, const char *buf, size_t n)
{
	unsigned long v;

	if (store_bool(buf, 2, &v))
		return -EINVAL;
	ipu.force_online = v;
	return n;
}

static struct kobj_attribute attr_version = __ATTR_RO(version);
static struct kobj_attribute attr_auto_power = __ATTR_RW(auto_power_on_off);
static struct kobj_attribute attr_power = __ATTR_RW(power);
static struct kobj_attribute attr_ipu_log = __ATTR_RW(ipu_log);
static struct kobj_attribute attr_clk_rate = __ATTR_RW(clk_rate);
static struct kobj_attribute attr_task_channel = __ATTR_RO(task_channel);
static struct kobj_attribute attr_force_online = __ATTR_RW(force_online_mode);
static struct attribute *dla_attrs[] = {
	&attr_version.attr, &attr_auto_power.attr, &attr_power.attr, &attr_ipu_log.attr, &attr_clk_rate.attr,
	&attr_task_channel.attr, &attr_force_online.attr, NULL,
};
static const struct attribute_group dla_group = { .attrs = dla_attrs };

/* ---- the module ---- */

/* the exported interface, the vendor's */
int MI_IPU_Scaling_Freq(u32 mhz);

int MI_IPU_Scaling_Freq(u32 mhz)
{
	return MDRV_IPU_Scaling_Freq(mhz);
}
EXPORT_SYMBOL(MI_IPU_Scaling_Freq);

/* The device tree's operating points of node `ipu`, handed to mhal for its clock steps (§4.1). */
static void opp_init(void)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, "sstar,ipu");
	struct platform_device *pd;
	struct opp_mhz *tb;
	unsigned long hz = 0;
	int n, i, r;

	if (!np)
		return;
	pd = of_find_device_by_node(np);
	of_node_put(np);
	if (!pd) {
		pr_err("microcam_ipu: missing DT device for sstar,ipu\n");
		return;
	}
	r = dev_pm_opp_of_add_table(&pd->dev);
	if (r) {
		pr_err("microcam_ipu: opp table load failed (%d)\n", r);
		put_device(&pd->dev);
		return;
	}
	ipu.opp_dev = &pd->dev;
	n = dev_pm_opp_get_opp_count(&pd->dev);
	if (n <= 0) {
		pr_err("microcam_ipu: empty opp table\n");
		return;
	}
	tb = devm_kcalloc(&pd->dev, n, sizeof(*tb), GFP_KERNEL);
	if (!tb)
		return;
	for (i = 0; i < n; i++, hz++) {
		struct dev_pm_opp *opp;

		rcu_read_lock();
		opp = dev_pm_opp_find_freq_ceil(&pd->dev, &hz);
		if (IS_ERR(opp)) {
			rcu_read_unlock();
			break;
		}
		tb[i].mhz = hz / 1000000;
		tb[i].mv = dev_pm_opp_get_voltage(opp) / 1000;
		rcu_read_unlock();
	}
	MDRV_IPU_Set_OPP_TB(tb, i);
}

/* The mailbox's interrupt, from the device tree's node `dla` (§3.1). */
static int irq_init(void)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, "sstar,dla");
	int r;

	if (!np)
		return -ENODEV;
	ipu.dla_pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!ipu.dla_pdev) {
		pr_err("microcam_ipu: missing DT device for sstar,dla\n");
		return -ENODEV;
	}
	ipu.irq = irq_of_parse_and_map(ipu.dla_pdev->dev.of_node, 0);
	r = request_irq(ipu.irq, cc_interrupt, IRQF_SHARED, "CCIF_RISC2CPU_IRQ", &ipu);
	if (r) {
		pr_err("microcam_ipu: IRQ %d request failed (%d)\n", ipu.irq, r);
		ipu.irq = 0;
	}
	return r;
}

static int __init microcam_ipu_init(void)
{
	int r;

	spin_lock_init(&ipu.cc_lock);
	init_completion(&ipu.dev_answered);
	sema_init(&ipu.dev_lock, 1);
	init_rwsem(&ipu.fw_state);
	mutex_init(&ipu.dev_request);
	mutex_init(&ipu.chn_lock);
	mutex_init(&ipu.id_lock);
	mutex_init(&ipu.open_lock);
	INIT_LIST_HEAD(&ipu.openers);

	/* mi_sys puts the device's file in it */
	ipu.dir = proc_mkdir("mi_modules/mi_ipu", NULL);
	if (!ipu.dir)
		return -ENOENT;
	MDRV_IPU_MappingIO();
	ipu.cc = (void __iomem *)MDRV_IPU_Get_CCIF_Base();
	irq_init();
	opp_init();
	if (MDRV_IPU_ClkInit())
		MDRV_IPU_Get_Clk_Rate();
	ipu.power = MDRV_IPU_GET_DLAPowerSts();
	ipu.kobj = kobject_create_and_add("dla", NULL);
	if (ipu.kobj && sysfs_create_group(ipu.kobj, &dla_group)) {
		kobject_put(ipu.kobj);
		ipu.kobj = NULL;
	}
	r = misc_register(&ipu_misc);
	if (r) {
		if (ipu.kobj)
			kobject_put(ipu.kobj);
		if (ipu.irq)
			free_irq(ipu.irq, &ipu);
		proc_remove(ipu.dir);
	}
	return r;
}

static void __exit microcam_ipu_exit(void)
{
	misc_deregister(&ipu_misc);
	if (ipu.kobj)
		kobject_put(ipu.kobj);
	if (ipu.irq)
		free_irq(ipu.irq, &ipu);
	if (ipu.dla_pdev)
		put_device(&ipu.dla_pdev->dev);
	if (ipu.opp_dev) {
		dev_pm_opp_of_remove_table(ipu.opp_dev);
		put_device(ipu.opp_dev);
	}
	MDRV_IPU_ClkDeinit();
	proc_remove(ipu.dir);
}

module_init(microcam_ipu_init);
module_exit(microcam_ipu_exit);
MODULE_LICENSE("Dual MIT/GPL");
MODULE_DESCRIPTION("microcam: NPU (IPU) host driver in place of mi_ipu");
