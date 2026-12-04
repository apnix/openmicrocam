// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * The SCL block's debug surface: the sysfs files of /sys/class/mstar/mscl (instances and their ports, interrupt
 * statistics, message levels, debug flags, the clock, the filter tables, the pattern generator, the colour
 * matrices) and the exported DrvSclDebug* functions behind them. The texts are the files' interface.
 * Specification: mhal-scl-jpe-cmdq.md §3.12, §3.14, §3.16.
 */
#include <linux/device.h>
#include <linux/export.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "scl_inst.h"

u32 DrvSclOsGetSystemTimeStamp(void);
struct file *DrvSclFsOpenFile(const char *path, int flags, umode_t mode);
void DrvSclFsCloseFile(struct file *f);
ssize_t DrvSclFsReadFile(struct file *f, char *buf, size_t n);
u32 DrvSclFsGetSize(struct file *f);

/* The message levels other modules may read: module, ctx, vpescl, -, -, irq, prio, util, halif, input, isrban. */
u8 gbDbgMessageLv[11];
EXPORT_SYMBOL(gbDbgMessageLv);

static u8 dbg_inst = 0xff;
static u8 dbg_irq;

/* ---- statistics (what the interrupts and frames of each interrupt type did) ---- */

#define HIST_BUCKETS	11

struct scl_stats {
	u32 mode;
	u32 vsync, done;
	u32 t_vsync, t_done, t_process;
	bool blanking;		/* a done came after the last vsync */
	bool frame_pending;
	u32 active_us, blank_us, diff_us, diff_done_us;
	u16 in_process;
	u32 late;
	u32 hist[HIST_BUCKETS], hist_done[HIST_BUCKETS];
};

static struct scl_stats stats[5];

struct inst_stats {
	u32 process, reset;
	u32 port_process[SCL_OUT_PORTS];
};

static struct inst_stats istats[SCL_MAX_INST];

/* the interrupt type a pipe raises: ISP, M2M (read DMA 0), VIF, DIP (read DMA 1), ROT */
static u8 irq_type_of(u8 pipe)
{
	switch (pipe) {
	case PIPE_RDMA0: return 1;
	case PIPE_VIF:   return 2;
	case PIPE_RDMA1: return 3;
	case PIPE_ROT:   return 4;
	}
	return 0;
}

void scl_stats_open(int type, u32 mode)
{
	stats[type].mode = mode;
}

/*
 * What an interrupt said, its line open or not. A done closes the frame its vsync opened: the active time runs from
 * that vsync, the blanking time from the done to the next vsync. A done that comes with a vsync is the earlier frame's.
 */
void scl_stats_irq(int type, bool vsync, bool done)
{
	struct scl_stats *s = &stats[type];
	u32 now = DrvSclOsGetSystemTimeStamp(), last_done = s->t_done;
	bool done_before = s->done;

	if (done) {
		WRITE_ONCE(s->frame_pending, false);
		s->done++;
		if (!s->blanking)
			s->active_us = now - s->t_vsync;
		s->blanking = true;
		s->t_done = now;
	}
	if (vsync) {
		s->vsync++;
		if (s->blanking && done_before)
			s->blank_us = now - last_done;
		s->blanking = false;
		s->t_vsync = now;
	}
}

/* a time between frames in its 10 ms bucket; the last bucket takes every longer one */
static void hist_add(u32 *hist, u32 us)
{
	if (mhal_param_scl_hist_ints)
		hist[min_t(u32, us / 10000, HIST_BUCKETS - 1)]++;
}

/* A frame the channel of a pipe counted: its count, and when timed, the time since the frame before. */
void scl_stats_frame(u8 pipe, u32 cnt, bool timed)
{
	struct scl_stats *s = &stats[irq_type_of(pipe)];
	u32 now = DrvSclOsGetSystemTimeStamp();

	s->in_process = cnt;
	if (!timed)
		return;
	s->diff_us = s->t_process ? now - s->t_process : 0;
	hist_add(s->hist, s->diff_us);
	if (s->done) {
		s->diff_done_us = now - s->t_done;
		hist_add(s->hist_done, s->diff_done_us);
	}
	s->t_process = now;
}

void scl_stats_frame_accepted(u8 pipe)
{
	struct scl_stats *s = &stats[irq_type_of(pipe)];

	if (xchg(&s->frame_pending, true))
		s->late++;
}

/* An instance's own counts: the ports its frame's descriptor gave a buffer, set up or not, and its frames. */
void scl_stats_inst(struct scl_inst *in, bool frames)
{
	struct inst_stats *is = &istats[in - scl_insts];
	u32 p;

	for (p = 0; p < SCL_OUT_PORTS; p++)
		if (in->port[p].buf.en)
			is->port_process[p]++;
	/* the rotate pipe counts its input and output buffers */
	if (frames)
		is->process += in->pipe == PIPE_ROT ?
			(in->port[SCL_PORT_IN].buf.en != 0) + (in->port[SCL_PORT_ROT].buf.en != 0) : 1;
}

void scl_stats_reset_count(struct scl_inst *in)
{
	istats[in - scl_insts].reset++;
}

void scl_stats_clear(void)
{
	memset(stats, 0, sizeof(stats));
	memset(istats, 0, sizeof(istats));
}

/* ---- names ---- */

static const char *const fmt_names[] = {
	"YUYV", "YVYU", "UYVY", "VYUY", "NV12", "NV21", "420TILE", "YV12", "422P", "420P",
	"ARGB", "ABGR", "RGBA", "BGRA",
};
static const char *const wmode_names[] = { "NORMAL", "DUAL", "RING", "IMI", "EMI", "REMI", "LOW" };
static const char *const irq_names[] = { "ISP", "M2M", "VIF", "DIP", "ROT" };
static const char *const port_names[] = { "PORT0", "PORT1", "PORT2", "PORT3", "PORT4", "PORT5" };

static const char *input_name(const struct scl_inst *in)
{
	switch (in->input) {
	case 0: return "ISP";
	case 1: return in->dev == 1 ? "DIP " : "RDMA ";
	case 2: return "VIF ";
	case 3: return "ROT ";
	case 4: return "MAP ";
	}
	return in->input == 5 && in->dev < 2 ? (in->dev ? "VIF " : "ISP") : in->input == 5 ? "UNKNOWN" : "ISP";
}

/* ---- proc: every instance (or the one chosen) and its ports ---- */

static int port_dma_text(char *b, int n, const struct scl_inst *in, u32 p)
{
	const struct scl_port *pt = &in->port[p];
	u64 y = 0, c = 0;

	if (pt->buf.addr[0] || pt->buf.addr[1])
		scl_port_addrs(in, p, &y, &c);
	n += scnprintf(b + n, PAGE_SIZE - n, "--- DMA ---\n");
	n += scnprintf(b + n, PAGE_SIZE - n, "En    [%hhd]\n", (s8)pt->en);
	n += scnprintf(b + n, PAGE_SIZE - n, "Fmt   [%s]\n", pt->fmt < ARRAY_SIZE(fmt_names) ? fmt_names[pt->fmt] : "UNKNOWN");
	n += scnprintf(b + n, PAGE_SIZE - n, "BufY Addr [%llx]\n", y);
	n += scnprintf(b + n, PAGE_SIZE - n, "BufC Addr [%llx]\n", c);
	/* the strides in pixels */
	n += scnprintf(b + n, PAGE_SIZE - n, "StrideY   [%u]\n", pt->buf.stride[0] / scl_port_bpp(in, p));
	n += scnprintf(b + n, PAGE_SIZE - n, "StrideC   [%u]\n", pt->buf.stride[1] / scl_port_bpp(in, p));
	n += scnprintf(b + n, PAGE_SIZE - n, "Mirror    [%hhu]\n", pt->mirror);
	n += scnprintf(b + n, PAGE_SIZE - n, "Flip      [%hhu]\n", pt->flip);
	n += scnprintf(b + n, PAGE_SIZE - n, "Type      [%s]\n", pt->wmode < ARRAY_SIZE(wmode_names) ? wmode_names[pt->wmode] : "UNKNOWN");
	return n;
}

static int inst_text(char *b, int n, u32 i)
{
	struct scl_inst *in = &scl_insts[i];
	u8 t = irq_type_of(in->pipe);
	u32 p;

	n += scnprintf(b + n, PAGE_SIZE - n, "=== SCL PROC ===\n");
	n += scnprintf(b + n, PAGE_SIZE - n, "Inst          [%hhu]\n", (u8)i);
	n += scnprintf(b + n, PAGE_SIZE - n, "Debug Inst    [%hhu]\n", dbg_inst);
	n += scnprintf(b + n, PAGE_SIZE - n, "IRQ Type      [%s]\n", irq_names[t]);
	n += scnprintf(b + n, PAGE_SIZE - n, "InputMode     [%s]\n", input_name(in));
	/* input 5 takes its device into the pipe */
	n += scnprintf(b + n, PAGE_SIZE - n, "InputDevNum   [%d]\n", in->input == 5 ? 0 : in->dev);
	n += scnprintf(b + n, PAGE_SIZE - n, "OutMode       [0x%x]\n", in->out_mask);
	for (p = 0; p < SCL_OUT_PORTS; p++) {
		struct scl_size_view v;

		if (!in->port[p].en)
			continue;
		scl_port_sizes(in, p, &v);
		n += scnprintf(b + n, PAGE_SIZE - n, "--- [%s] ---\n", port_names[p]);
		n += scnprintf(b + n, PAGE_SIZE - n, "InW   [%hd]\n", in->src_w);
		n += scnprintf(b + n, PAGE_SIZE - n, "InH   [%hd]\n", in->src_h);
		n += scnprintf(b + n, PAGE_SIZE - n, "--- Crop ---\n");
		n += scnprintf(b + n, PAGE_SIZE - n, "En    [%hhd]\n", (s8)in->port[p].crop.en);
		n += scnprintf(b + n, PAGE_SIZE - n, "X     [%hd]\n", v.crop_x);
		n += scnprintf(b + n, PAGE_SIZE - n, "Y     [%hd]\n", v.crop_y);
		n += scnprintf(b + n, PAGE_SIZE - n, "OutW  [%hd]\n", v.crop_w);
		n += scnprintf(b + n, PAGE_SIZE - n, "OutH  [%hd]\n", v.crop_h);
		n += scnprintf(b + n, PAGE_SIZE - n, "--- DDA ---\n");
		n += scnprintf(b + n, PAGE_SIZE - n, "OutW   [%hd]\n", v.dda_w);
		n += scnprintf(b + n, PAGE_SIZE - n, "OutH   [%hd]\n", v.dda_h);
		n += scnprintf(b + n, PAGE_SIZE - n, "--- HVSP ---\n");
		n += scnprintf(b + n, PAGE_SIZE - n, "OutW   [%hd]\n", in->port[p].w);
		n += scnprintf(b + n, PAGE_SIZE - n, "OutH   [%hd]\n", in->port[p].h);
		n += scnprintf(b + n, PAGE_SIZE - n, "H Tbl   [%hhx]\n", v.htbl);
		n += scnprintf(b + n, PAGE_SIZE - n, "V Tbl   [%hhx]\n", v.vtbl);
		n = port_dma_text(b, n, in, p);
	}
	if (in->port[SCL_PORT_IN].en) {
		n += scnprintf(b + n, PAGE_SIZE - n, "--- [%s] ---\n", "INPUTPORT");
		n += scnprintf(b + n, PAGE_SIZE - n, "InW   [%hd]\n", in->src_w);
		n += scnprintf(b + n, PAGE_SIZE - n, "InH   [%hd]\n", in->src_h);
		n = port_dma_text(b, n, in, SCL_PORT_IN);
	}
	if (in->port[SCL_PORT_ROT].en) {
		n += scnprintf(b + n, PAGE_SIZE - n, "--- [%s] ---\n", "ROTOUT");
		n += scnprintf(b + n, PAGE_SIZE - n, "InW   [%hd]\n", in->src_w);
		n += scnprintf(b + n, PAGE_SIZE - n, "InH   [%hd]\n", in->src_h);
		n = port_dma_text(b, n, in, SCL_PORT_ROT);
		if (in->rot)
			n += scnprintf(b + n, PAGE_SIZE - n, "Rot       [%u]\n", in->rot * 90);
		else
			n += scnprintf(b + n, PAGE_SIZE - n, "Rot       [OFF]\n");
	}
	n += scnprintf(b + n, PAGE_SIZE - n, "=== SCL PROC END ===\n");
	return n;
}

/* One instance per read: the debug instance, or the next used slot. */
int DrvSclDebugProcShow(char *b)
{
	static u32 next;
	u32 k, i;

	if (dbg_inst != 0xff)
		return dbg_inst < SCL_MAX_INST && scl_insts[dbg_inst].used ? inst_text(b, 0, dbg_inst) : 0;
	for (k = 0; k < SCL_MAX_INST; k++) {
		i = (next + k) % SCL_MAX_INST;
		if (scl_insts[i].used) {
			next = (i + 1) % SCL_MAX_INST;
			return inst_text(b, 0, i);
		}
	}
	/* an empty read leaves the next one at slot 1, not 0: which instance a read shows is the file's text */
	next = 1;
	return 0;
}
EXPORT_SYMBOL(DrvSclDebugProcShow);

/* ---- inst: the frames and resets of every instance ---- */

/* The port sections belong to one interrupt type: the open one first in the order ISP, M2M, VIF, DIP, ROT. */
static bool ports_shown(void)
{
	u8 t;

	for (t = 0; t < ARRAY_SIZE(irq_names) && !scl_irq_type_open(t); t++)
		;
	return t == dbg_irq;
}

static int total_insts(void)
{
	u32 i, t = 0;

	for (i = 0; i < SCL_MAX_INST; i++)
		t += scl_insts[i].used;
	return t;
}

#define INST_RULE "---------------- Inst Statistic -------------------\n"

/*
 * The instances from where the last read stopped, as many as fit in the page with the closing rule; the port
 * sections of each when they belong to the debug surface's interrupt type. A read that reaches the last instance sends the
 * next one back to the first.
 */
static int inst_stats_text(char *b)
{
	static u32 from;
	bool ports = ports_shown();
	int n = 0, start;
	u32 i, p;

	n += scnprintf(b + n, PAGE_SIZE - n, INST_RULE);
	for (i = from, from = 0; i < SCL_MAX_INST; i++) {
		const struct inst_stats *is = &istats[i];

		if (!scl_insts[i].used || (dbg_inst != 0xff && dbg_inst != i))
			continue;
		start = n;
		n += scnprintf(b + n, PAGE_SIZE - n, "Inst/Total            [%hhu]/[%hu]\n", (u8)i, (u16)total_insts());
		n += scnprintf(b + n, PAGE_SIZE - n, "Process Count         [%u]\n", is->process);
		n += scnprintf(b + n, PAGE_SIZE - n, "Process Fence         [%u]\n", is->process);
		n += scnprintf(b + n, PAGE_SIZE - n, "Reset Count           [%u]\n", is->reset);
		for (p = 0; ports && p < SCL_OUT_PORTS; p++) {
			n += scnprintf(b + n, PAGE_SIZE - n, "Port Type             [%s]\n", port_names[p]);
			n += scnprintf(b + n, PAGE_SIZE - n, "Port Process Count    [%u]\n", is->port_process[p]);
			n += scnprintf(b + n, PAGE_SIZE - n, "Port Process TotalCnt [%u]\n", is->port_process[p]);
			n += scnprintf(b + n, PAGE_SIZE - n, "Port Process Fps      [%u.%u]\n", 0, 0);
		}
		if (n + sizeof(INST_RULE) > PAGE_SIZE) {
			n = start;
			from = i;
			break;
		}
	}
	n += scnprintf(b + n, PAGE_SIZE - n, INST_RULE);
	return n;
}

/* ---- ints: the statistics of the interrupt type chosen ---- */

int DrvSclDebugStatisticShow(char *b)
{
	const struct scl_stats *s = &stats[dbg_irq < 5 ? dbg_irq : 0];
	int n = 0;
	u32 i;

	n += scnprintf(b + n, PAGE_SIZE - n, "======================== [%s] ========================\n", "DrvSclDebugStatisticShow");
	n += scnprintf(b + n, PAGE_SIZE - n, "---------------- ISR Statistic ----------------\n");
	n += scnprintf(b + n, PAGE_SIZE - n, "Isr Type           [%u]\n", dbg_irq);
	n += scnprintf(b + n, PAGE_SIZE - n, "Isr Mode           [0x%x]\n", s->mode);
	n += scnprintf(b + n, PAGE_SIZE - n, "Vsync Count       [%u]\n", s->vsync);
	n += scnprintf(b + n, PAGE_SIZE - n, "Scl Done Count    [%u]\n", s->done);
	n += scnprintf(b + n, PAGE_SIZE - n, "SCL Active Time   [%u] (us)\n", s->active_us);
	n += scnprintf(b + n, PAGE_SIZE - n, "Blanking Time     [%u] (us)\n", s->blank_us);
	n += scnprintf(b + n, PAGE_SIZE - n, "Process Diff Time [%u] (us)\n", s->diff_us);
	n += scnprintf(b + n, PAGE_SIZE - n, "Process Diff Done Time [%u] (us)\n", s->diff_done_us);
	n += scnprintf(b + n, PAGE_SIZE - n, "DMA Err Count     [%hu]\n", 0);
	n += scnprintf(b + n, PAGE_SIZE - n, "Fake Err Count    [%hu]\n", 0);
	n += scnprintf(b + n, PAGE_SIZE - n, "In Process Count  [%hu]\n", s->in_process);
	n += scnprintf(b + n, PAGE_SIZE - n, "Process Fence     [%hu]\n", 0);
	n += scnprintf(b + n, PAGE_SIZE - n, "Process Late not Drop Count [%u]\n", s->late);
	n += scnprintf(b + n, PAGE_SIZE - n, "Process Late and Drop Count [%hhu]\n", 0);
	n += scnprintf(b + n, PAGE_SIZE - n, "---------------- Port Statistic -------------------\n");
	if (ports_shown()) {
		for (i = 0; i < SCL_OUT_PORTS; i++) {
			n += scnprintf(b + n, PAGE_SIZE - n, "Port Name     [%s]\n", port_names[i]);
			n += scnprintf(b + n, PAGE_SIZE - n, "DmaVCnt       [%hd]\n", 0);
			n += scnprintf(b + n, PAGE_SIZE - n, "Port Done Cnt [%u]\n", 0);
			n += scnprintf(b + n, PAGE_SIZE - n, "Line Done Cnt [%u]\n", 0);
			n += scnprintf(b + n, PAGE_SIZE - n, "PreCropW      [%hd]\n", 0);
			n += scnprintf(b + n, PAGE_SIZE - n, "PreCropH      [%hd]\n", 0);
			n += scnprintf(b + n, PAGE_SIZE - n, "Active Addr   [%x]\n", 0);
			n += scnprintf(b + n, PAGE_SIZE - n, "Active Status [%hhu]\n", 0);
			n += scnprintf(b + n, PAGE_SIZE - n, "Hw Fps        [%u.%u]\n", 0, 0);
			n += scnprintf(b + n, PAGE_SIZE - n, "Process Fps   [%u.%u]\n", 0, 0);
		}
	}
	n += scnprintf(b + n, PAGE_SIZE - n, "---------------- Process Diff Time ----------------\n");
	for (i = 0; i < HIST_BUCKETS; i++)
		n += scnprintf(b + n, PAGE_SIZE - n, "%03ld ~ %03ld ms Count [%u]\n", (long)i * 10, (long)i * 10 + 10, s->hist[i]);
	n += scnprintf(b + n, PAGE_SIZE - n, "---------------- Process Diff Done Time -----------\n");
	for (i = 0; i < HIST_BUCKETS; i++)
		n += scnprintf(b + n, PAGE_SIZE - n, "%03ld ~ %03ld ms Count [%u]\n", (long)i * 10, (long)i * 10 + 10, s->hist_done[i]);
	n += scnprintf(b + n, PAGE_SIZE - n, "======================== SCL INTS ========================\n");
	return n;
}
EXPORT_SYMBOL(DrvSclDebugStatisticShow);

void DrvSclDebugSetDbgInst(u8 inst)
{
	dbg_inst = inst;
}
EXPORT_SYMBOL(DrvSclDebugSetDbgInst);

/* ---- dbgmg: message levels ---- */

static const struct {
	const char *name;
	int byte;		/* -1: shown, kept nowhere */
} levels[] = {
	{ "module", 0 }, { "ctx", 1 }, { "vpescl", 2 }, { "vpeiq", -1 }, { "vpeisp", -1 }, { "irq", 5 },
	{ "prio", 6 }, { "util", 7 }, { "halif", 8 }, { "input", 9 }, { "isrban", 10 },
};

static int levels_text(char *b)
{
	int n = 0;

	n += scnprintf(b + n, PAGE_SIZE - n, "======================== SCL Debug Message Level ========================\n");
	n += scnprintf(b + n, PAGE_SIZE - n, "CONFIG            ECHO        STATUS\n");
	n += scnprintf(b + n, PAGE_SIZE - n, "MODULE_CONFIG     (module)    [0x%x]\n", gbDbgMessageLv[0]);
	n += scnprintf(b + n, PAGE_SIZE - n, "CTX_CONFIG        (ctx)       [0x%x]\n", gbDbgMessageLv[1]);
	n += scnprintf(b + n, PAGE_SIZE - n, "VPESCL_CONFIG     (vpescl)    [0x%x]\n", gbDbgMessageLv[2]);
	n += scnprintf(b + n, PAGE_SIZE - n, "VPEIQ_CONFIG      (vpeiq)     [0x%x]\n", gbDbgMessageLv[3]);
	n += scnprintf(b + n, PAGE_SIZE - n, "VPEISP_CONFIG     (vpeisp)    [0x%x]\n", gbDbgMessageLv[4]);
	n += scnprintf(b + n, PAGE_SIZE - n, "DRVSCLIRQ_CONFIG  (irq)       [0x%x]\n", gbDbgMessageLv[5]);
	n += scnprintf(b + n, PAGE_SIZE - n, "PRIORITY_CONFIG   (prio)      [0x%x]\n", gbDbgMessageLv[6]);
	n += scnprintf(b + n, PAGE_SIZE - n, "UTILITY_CONFIG    (util)      [0x%x]\n", gbDbgMessageLv[7]);
	n += scnprintf(b + n, PAGE_SIZE - n, "HAL_IF_CONFIG     (halif)     [0x%x]\n", gbDbgMessageLv[8]);
	n += scnprintf(b + n, PAGE_SIZE - n, "INPUTPORT_BAN     (input)     [0x%x]\n", gbDbgMessageLv[9]);
	n += scnprintf(b + n, PAGE_SIZE - n, "ISR_BAN             (isrban)  [0x%x]\n", gbDbgMessageLv[10]);
	n += scnprintf(b + n, PAGE_SIZE - n, "DUMP_INQUIRE      (info)      ByInst\n");
	n += scnprintf(b + n, PAGE_SIZE - n, "ALL Reset         (reset)           \n");
	n += scnprintf(b + n, PAGE_SIZE - n, "======================== SCL Debug Message Level ========================\n");
	return n;
}

/* A message level by its name: the byte it keeps; "reset" clears them all, "info" chooses the debug instance. */
int DrvSclDebugSetMsgDbgLevel(const char *name, u32 value)
{
	u32 i;

	if (!strcmp(name, "reset")) {
		memset(gbDbgMessageLv, 0, sizeof(gbDbgMessageLv));
		return 0;
	}
	if (!strcmp(name, "info")) {
		DrvSclDebugSetDbgInst((u8)value);
		return 0;
	}
	for (i = 0; i < ARRAY_SIZE(levels); i++) {
		if (!strcmp(name, levels[i].name)) {
			if (levels[i].byte >= 0)
				gbDbgMessageLv[levels[i].byte] = (u8)value;
			return 0;
		}
	}
	return -1;
}
EXPORT_SYMBOL(DrvSclDebugSetMsgDbgLevel);

/* ---- func: debug flags ---- */

static const char *const func_names[F_COUNT] = {
	"reset", "jpe2sc", "ven2sc", "ispack", "vifack", "cropframesync", "ddaen", "ddahthmult", "ddahthdiv",
	"ddavthmult", "ddavthdiv", "dmareq", "dmath", "hvspscden",
};

static void func_apply(int f, u8 v)
{
	u32 p;

	switch (f) {
	case F_JPE2SC:
		if (!v)
			riu_w16(R(HK, 0x10), 0, 0x0800);
		break;
	case F_VEN2SC:
		if (!v)
			riu_w16(R(HK, 0x10), 0, 0x0008);
		break;
	case F_ISPACK:
		riu_w16(R(TOP, 0x07), v ? 0x0080 : 0, 0x0080);
		break;
	case F_VIFACK:
		riu_w16(R(TOP, 0x07), v ? 0x0040 : 0, 0x0040);
		break;
	case F_CROPSYNC:
		for (p = 0; p < SCL_OUT_PORTS; p++)
			riu_w16(R(CROP(p), 0x10), v ? 0 : 0x0030, 0x0030);
		break;
	}
}

static ssize_t func_store_text(const char *text, size_t len)
{
	char buf[64], *tok[16];
	struct scl_words w = { 0, tok };
	u32 i;

	strscpy(buf, text, min_t(size_t, len + 1, sizeof(buf)));
	DrvSclOsSplitString(buf, &w);
	for (i = 0; w.n && i < F_COUNT; i++) {
		if (!strcmp(tok[0], func_names[i])) {
			if (w.n > 1) {
				scl_func[i] = (u8)simple_strtol(tok[1], NULL, 10);
				func_apply(i, scl_func[i]);
			}
			return len;
		}
	}
	pr_info("scl: no debug flag %s\n", w.n ? tok[0] : "");
	return len;
}

/* ---- the sysfs files ---- */

static ssize_t proc_show(struct device *d, struct device_attribute *a, char *b)
{
	return DrvSclDebugProcShow(b);
}

static ssize_t proc_store(struct device *d, struct device_attribute *a, const char *b, size_t n)
{
	DrvSclDebugSetDbgInst((u8)simple_strtol(b, NULL, 10));
	return n;
}

static ssize_t inst_show(struct device *d, struct device_attribute *a, char *b)
{
	return inst_stats_text(b);
}

#define INTS_FILE(name, type)								\
static ssize_t name##_show(struct device *d, struct device_attribute *a, char *b)	\
{											\
	dbg_irq = type;									\
	return DrvSclDebugStatisticShow(b);						\
}											\
static ssize_t name##_store(struct device *d, struct device_attribute *a, const char *b, size_t n) \
{											\
	dbg_irq = 0;									\
	return n;									\
}

INTS_FILE(ints, 0)
INTS_FILE(m2m_ints, 1)
INTS_FILE(vif_ints, 2)
INTS_FILE(dip_ints, 3)
INTS_FILE(rot_ints, 4)

static ssize_t dbgmg_show(struct device *d, struct device_attribute *a, char *b)
{
	return levels_text(b);
}

/* "name value", the value in hex */
static ssize_t dbgmg_store(struct device *d, struct device_attribute *a, const char *b, size_t n)
{
	char buf[64], *tok[16];
	struct scl_words w = { 0, tok };

	strscpy(buf, b, min_t(size_t, n + 1, sizeof(buf)));
	DrvSclOsSplitString(buf, &w);
	if (w.n)
		DrvSclDebugSetMsgDbgLevel(tok[0], w.n > 1 ? (u32)simple_strtol(tok[1], NULL, 16) : 0);
	return n;
}

static ssize_t func_show(struct device *d, struct device_attribute *a, char *b)
{
	int n = 0, i;

	n += scnprintf(b + n, PAGE_SIZE - n, "== SCL FUNC SHOW ==\n");
	n += scnprintf(b + n, PAGE_SIZE - n, "ECHO        EN/DIS\n");
	for (i = 0; i < F_COUNT; i++)
		n += scnprintf(b + n, PAGE_SIZE - n, "(%13s)    [%hhd]\n", func_names[i], (s8)scl_func[i]);
	return n;
}

static ssize_t func_store(struct device *d, struct device_attribute *a, const char *b, size_t n)
{
	return func_store_text(b, n);
}

/* the clock the sysfs file sets: one of the clock's parents, in 1038:64 the hardware's own index */
static const u32 fclk1_hw_rates[] = {
	480000000, 432000000, 384000000, 320000000, 288000000, 240000000, 172800000, 123400000,
};

/* fclk1's field in 1038:64, its source and its stop; where the generator is the clock framework's, the scaler's
 * hold of the clock */
static void fclk1_write(u32 sel, bool on)
{
	if (mhal_clks_by_block())
		riu_w16(R(CLKGEN, 0x64), sel << 2 | !on, 0x001f);
	else
		scl_clk_hold(sel, on);
}

static ssize_t clk_show(struct device *d, struct device_attribute *a, char *b)
{
	return sprintf(b, "%u\n", scl_clk.rate);
}

static ssize_t clk_store(struct device *d, struct device_attribute *a, const char *b, size_t n)
{
	u32 rate = (u32)simple_strtol(b, NULL, 10), i;

	for (i = 0; i < ARRAY_SIZE(fclk1_hw_rates); i++)
		pr_info("scl: fclk1 %u: %u Hz\n", i, fclk1_hw_rates[i]);
	/* before the scaler starts, the rate is the preset its start takes */
	if (!scl_clk.clk) {
		mhal_param_scl_clk_rate = rate;
		scl_clk.rate = rate;
		return n;
	}
	if (!rate) {
		fclk1_write(0, false);
		return n;
	}
	/* the rate asked for is the preset of the next start, also one no parent has */
	mhal_param_scl_clk_rate = rate;
	for (i = 0; i < scl_clk.nr_rates && scl_clk.rates[i] != rate; i++)
		;
	if (i == scl_clk.nr_rates) {
		pr_err("scl: fclk1 has no parent at %u Hz\n", rate);
		return n;
	}
	scl_clk.idx = i;
	for (i = 0; i < ARRAY_SIZE(fclk1_hw_rates) && fclk1_hw_rates[i] != rate; i++)
		;
	fclk1_write(i < ARRAY_SIZE(fclk1_hw_rates) ? i : 0, true);
	scl_clk.rate = rate;
	return n;
}

static ssize_t hvsp_show(struct device *d, struct device_attribute *a, char *b)
{
	return sprintf(b, "echo [hvspId] [up/down] [file_path_v] [file_path_h]\n");
}

static ssize_t hvsp_store(struct device *d, struct device_attribute *a, const char *b, size_t n)
{
	return scl_hvsp_store(b, n);
}

/* "hvspN up|down <vertical table file> <horizontal table file>": a user's filter tables for a port */
ssize_t scl_hvsp_store(const char *b, size_t n)
{
	return n;
}

static ssize_t ptgen_show(struct device *d, struct device_attribute *a, char *b)
{
	return sprintf(b, "0:close\n1:all static\n2:all dynamic\n3:inst static\n4:inst dynamic\n"
		       "5:all dynamic by sclself\n6:inst dynamic by sclself\n");
}

/* A pattern generator command, its first character: it reaches the instances there are now, every one or the
 * debug instance (every one when none is chosen). */
void DrvSclDebugSetPatgenEx(const char *cmd)
{
	static const u8 modes[] = {
		['0'] = PTG_SET,
		['1'] = PTG_SET | PTG_ON, ['2'] = PTG_SET | PTG_ON | PTG_DYNAMIC,
		['3'] = PTG_SET | PTG_ON, ['4'] = PTG_SET | PTG_ON | PTG_DYNAMIC,
		['5'] = PTG_SET | PTG_ON | PTG_DYNAMIC | PTG_SELF, ['6'] = PTG_SET | PTG_ON | PTG_DYNAMIC | PTG_SELF,
	};
	u8 c = cmd[0];
	bool one = c == '3' || c == '4' || c == '6';
	u32 i;

	if (c >= ARRAY_SIZE(modes) || !modes[c])
		return;
	for (i = 0; i < SCL_MAX_INST; i++)
		if (scl_insts[i].used && (!one || dbg_inst == 0xff || dbg_inst == i))
			scl_insts[i].ptgen = modes[c] | (scl_insts[i].ptgen & PTG_USED) |
					     (modes[c] & PTG_ON ? PTG_USED : 0);
}
EXPORT_SYMBOL(DrvSclDebugSetPatgenEx);

static ssize_t ptgen_store(struct device *d, struct device_attribute *a, const char *b, size_t n)
{
	DrvSclDebugSetPatgenEx(b);
	return n;
}

static ssize_t csc_show(struct device *d, struct device_attribute *a, char *b)
{
	return 0;
}

/* "<matrix> <side> [file]", the two first words the other way round from the help text's: the side's colour
 * matrix becomes a preset or the file's nine 16-bit words; the scaler's next start writes it (§3.16) */
static ssize_t csc_store(struct device *d, struct device_attribute *a, const char *b, size_t n)
{
	char buf[256], *tok[16];
	struct scl_words w = { 0, tok };
	u8 *user = NULL;
	int side;
	u32 i;

	strscpy(buf, b, min_t(size_t, n + 1, sizeof(buf)));
	DrvSclOsSplitString(buf, &w);
	if (w.n < 2) {
		pr_info("scl: csc takes a side (wdma|rdma), a matrix (601|709|user) and for user its file\n");
		return n;
	}
	if (w.n >= 3) {
		struct file *f = DrvSclFsOpenFile(tok[2], O_RDONLY, 0);

		if (f) {
			u32 size = DrvSclFsGetSize(f);

			user = kmalloc(size + 1, GFP_KERNEL);
			if (user) {
				DrvSclFsReadFile(f, (char *)user, size);
				user[size] = '\0';
			}
			DrvSclFsCloseFile(f);
		}
	}
	side = !strcmp(tok[1], "wdma") ? 0 : !strcmp(tok[1], "rdma") ? 1 : -1;
	if (side >= 0) {
		if (!strcmp(tok[0], "601") || !strcmp(tok[0], "709"))
			memcpy(scl_csc_now[side], scl_csc_presets[side][tok[0][0] == '7'], sizeof(scl_csc_now[side]));
		else if (user && !strcmp(tok[0], "user"))
			for (i = 0; i < 9; i++)
				scl_csc_now[side][i] = user[2 * i] | user[2 * i + 1] << 8;
	}
	kfree(user);
	return n;
}

/* the files in the order of their names; the sysfs directory lists them by its own order */
static struct device_attribute scl_attrs[] = {
	__ATTR(clk, 0644, clk_show, clk_store),
	__ATTR(csc, 0644, csc_show, csc_store),
	__ATTR(dbgmg, 0644, dbgmg_show, dbgmg_store),
	__ATTR(dip_ints, 0644, dip_ints_show, dip_ints_store),
	__ATTR(func, 0644, func_show, func_store),
	__ATTR(hvsp, 0644, hvsp_show, hvsp_store),
	__ATTR(inst, 0644, inst_show, proc_store),
	__ATTR(ints, 0644, ints_show, ints_store),
	__ATTR(m2m_ints, 0644, m2m_ints_show, m2m_ints_store),
	__ATTR(proc, 0644, proc_show, proc_store),
	__ATTR(ptgen, 0644, ptgen_show, ptgen_store),
	__ATTR(rot_ints, 0644, rot_ints_show, rot_ints_store),
	__ATTR(vif_ints, 0644, vif_ints_show, vif_ints_store),
};

void scl_sysfs_create(struct device *dev)
{
	u32 i;

	for (i = 0; i < ARRAY_SIZE(scl_attrs); i++)
		device_create_file(dev, &scl_attrs[i]);
}
