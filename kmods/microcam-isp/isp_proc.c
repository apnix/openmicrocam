// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_isp: `/proc/mi_modules/mi_isp/mi_isp0` — the views read from it and the commands written to it
 * (spec §4.12), and the thread that writes the task dumps into files.
 */
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/kthread.h>
#include <linux/delay.h>
#include "isp.h"

int MI_ISP_EnableOutputPort(u32 d, u32 chn, u32 port);
int MI_ISP_DisableOutputPort(u32 d, u32 chn, u32 port);

static const char *fmt_name(u32 fmt)
{
	static const char *const orders[BAYER_ORDERS] = { "RG", "GR", "BG", "GB", "R0", "G0", "B0", "G1", "G2",
							  "I0", "G3", "I1" };
	static char s[24];

	switch (fmt) {
	case F_YUYV: return "YUV422_YUYV";
	case F_SP422: return "YUV422SP";
	case F_NV12: return "NV12";
	case F_UYVY: return "YUV422_UYVY";
	case F_YVYU: return "YUV422_YVYU";
	case F_VYUY: return "YUV422_VYUY";
	}
	if (!is_bayer(fmt))
		return "UNKNOWN";
	snprintf(s, sizeof(s), "%s_%dBPP", orders[(fmt - F_BAYER) % BAYER_ORDERS], 8 + 2 * ((fmt - F_BAYER) / BAYER_ORDERS));
	return s;
}

static const char *bind_name(u32 t)
{
	switch (t) {
	case BIND_REALTIME: return "Real";
	case BIND_RING: return "Ring";
	case BIND_FRAME: return "Frame";
	case BIND_AUTOSYNC: return "HWASYNC";
	}
	return "ERROR";
}

/* ---- the views ---- */

static int dump_dev(struct dbg h, u32 d, void *usr)
{
	P("\r\n-------------------------- start dump ISP module info --------------------------------\n");
	P("%9s%6s%9s\n", "InitCnt", "chip", "version");
	P("%9d%6d%9d\n", inits, chip, chip_rev);
	P("\r\n-------------------------- end dump ISP module info --------------------------------\n");
	P("%7s%11s%9s%11s%4s%6s%5s%10s%14s%9s\n", "devId", "CreChnNum", "Devmask", "IrqEn", "Irq", "Start",
	  "Tags", "VsyncCnt", "FrameDoneCnt", "Realtime");
	if (dev.created)
		P("%7d%11d%9x%11d%4d%6d%5d%10d%14d%9d\n", d, dev.chns, dev.sensors, dev.irq_on, dev.irq, dev.starts,
		  dev.tags, dev.starts, dev.dones, dev.realtime);
	P("-------------------------- End dump ISP dev %d info --------------------------------\n", d);
	return 0;
}

static int dump_chn(struct dbg h, u32 d, void *usr)
{
	struct isp_chn *c;
	u32 n;

	P("\r\n-------------------------- start dump ISP CHN info --------------------------------\n");
	P("%7s%7s%7s%7s%8s%8s%21s%11s%14s%6s%7s\n", "devId", "chnId", "start", "SnrId", "sync3A", "chnNum", "Crop",
	  "InSize", "pixel", "Atom", "Atom0");
	for (n = 0; n < CHNS; n++) {
		c = dev.chn[n];
		if (!c)
			continue;
		P("%7d%7d%7d%7x%8d%8d(%4d,%4d,%4d,%4d)(%4d,%4d)%14s%6d%7d\n", d, n, c->started, c->attr.sensors,
		  c->attr.last, c->insts, c->crop.x, c->crop.y, c->crop.w, c->crop.h, c->in.w, c->in.h,
		  fmt_name(c->in_fmt), atomic_read(&c->in_flight), c->n_idle);
	}
	P("\r\n%7s%7s%5s%12s%11s%9s\n", "devId", "chnId", "Rot", "bMirr/flip", "3DNRLevel", "HdrMode");
	for (n = 0; n < CHNS; n++) {
		c = dev.chn[n];
		if (c)
			P("%7d%7d%5d(%4d,%5d)%11d%9d\n", d, n, c->now.rot, c->now.mirror, c->now.flip, c->now.nr3d,
			  c->now.hdr);
	}
	P("\r\n %7s%7s%8s%8s%8s%9s%10s%8s%9s%11s%9s\n", "devId", "chnId", "PreCnt", "EnqCnt", "BarCnt", "checkin",
	  "checkout", "DeqCnt", "DropCnt", "EnqOTNull", "Frames");
	for (n = 0; n < CHNS; n++) {
		c = dev.chn[n];
		if (c)
			P("%7d%7d%8llu%8llu%8llu%9llu%10llu%8llu%9llu%11d%9llu\n", d, n, c->n_pre, c->n_enq, c->n_barrier,
			  c->n_in_check, c->n_out_check, c->n_deq, c->n_drop, c->n_enq_no_out, c->frames);
	}
	P("-------------------------- End dump ISP CHN info -------------------------------\n");
	return 0;
}

static int dump_in(struct dbg h, u32 d, void *usr)
{
	return 0;
}

static int dump_out(struct dbg h, u32 d, void *usr)
{
	struct isp_chn *c;
	struct isp_port *p;
	u32 n, i;

	P("\r\n-------------------------- start dump ISP OUTPUT PORT info -----------------------\n");
	P("%7s%7s%8s%10s%8s%14s%21s%8s%8s%9s%11s%9s\n", "devId", "chnId", "portId", "bindtype", "Enable", "Pixel",
	  "PortCrop", "Stride", "GetCnt", "FailCnt", "FinishCnt", "fps");
	for (n = 0; n < CHNS; n++) {
		c = dev.chn[n];
		if (!c)
			continue;
		for (i = 0, p = c->ports; i < PORTS; i++, p++)
			P("%7d%7d%8d%10s%8d%14s(%4d,%4d,%4d,%4d)%8d%8llu%9llu%11llu%6d.%02d\n", d, n, i,
			  bind_name(p->bind.type), p->on, fmt_name(p->set.fmt), p->set.crop.x, p->set.crop.y,
			  p->set.crop.w, p->set.crop.h, p->stride, p->got, p->missed, p->frames, p->rate.whole,
			  p->rate.hundredths);
	}
	P("-------------------------- End dump ISP OUTPUT PORT info -------------------------\n");
	return 0;
}

static int on_help(struct dbg h, u32 d, void *usr)
{
	P("\r\n debugmutex       [/];\n");
	P("\r\n stopchnl         [chnid, ON/OFF];\n");
	P("\r\n dumptaskfile     [chnid, Cnt, /path/, bOnlyDumpResChange, bdumpport];\n");
	P("\r\n setatom          [AtomValue];\n");
	P("\r\n clearbuf         [chnid, portid bClearInput, bclearoutput, bcleardonebuff];\n");
	P("\r\n debuglv          [level](1:isp api,2:flow,4:check irq done) \n");
	P("                      [chnid][level] (1:check buffer,2:check loop,4:check frame pts,8:check fence done,"
	  "16:check func time,32:check sidebandmsg)\n");
	P("\r\n enableport       [chnid, portid, bEn];\n");
	P("\r\n skipframe        [chnid, skipnum];\n");
	P("\r\n protectport      [chnid portid clientid ben];\n");
	P("                      clientid:isp:0x23, LDC:0x0e, scl(0,1,2):0x19, 0x1c, 0x1d\n");
	P("\r\n clearbindq       [chnid bclear];\n");
	P("\r\n fpsth            [chnid portid fpsint fpsfloat];\n");
	return 0;
}

struct dumps isp_dumps = { dump_dev, dump_chn, dump_in, dump_out, on_help };

/* ---- the commands: «echo "<word> <args>" > /proc/mi_modules/mi_isp/mi_isp0» ---- */

static u32 num(const char *s)
{
	unsigned long v = 0;

	if (!s)
		return 0;
	if (kstrtoul(s, 10, &v))
		v = simple_strtoul(s, NULL, 10);
	return v;
}

/* a channel number in a command: its low byte, a created channel */
static struct isp_chn *cmd_chn(u32 v)
{
	return (v & 0xe0) ? NULL : dev.chn[v & 0x1f];
}

/* … and a port of it */
static struct isp_port *cmd_port(u32 chn, u32 port)
{
	struct isp_chn *c = chn < CHNS ? dev.chn[chn] : NULL;

	return c && port < PORTS ? &c->ports[port] : NULL;
}

#define USAGE(n, ...) do { if (argc < (n)) { P("Unsupport command count: %d.\n", argc); P(__VA_ARGS__); \
	return 0; } } while (0)
#define NOT_CREATED(chn) ({ P("channelID[%d] is not Supported or not Create.\n", chn); E_REFUSED; })

static int cmd_debugmutex(struct dbg h, u32 d, u32 argc, char **argv, void *usr)
{
	u32 n;

	for (n = 0; n < CHNS; n++)
		if (dev.chn[n])
			P("chnid %d: no lock trace is kept\n", n);
	return 0;
}

static int cmd_stopchnl(struct dbg h, u32 d, u32 argc, char **argv, void *usr)
{
	u32 chn;

	USAGE(3, "VPE stop chn ON/OFF \n");
	chn = num(argv[1]) & 0xff;
	if (!cmd_chn(chn)) {
		P("chn %d, not created \n", chn);
		return 0;
	}
	if (!strcmp(argv[2], "ON"))
		chn_stop(0, chn);
	else if (!strcmp(argv[2], "OFF"))
		chn_start(0, chn);
	P("Chn %d set stop %s \r\n", chn, argv[2]);
	return 0;
}

static int cmd_dumptaskfile(struct dbg h, u32 d, u32 argc, char **argv, void *usr)
{
	struct isp_chn *c;
	u32 chn;
	u16 n;

	USAGE(4, "VPE DumpTaskFile chnid  num filepath.\n");
	chn = num(argv[1]) & 0xff;
	c = cmd_chn(chn);
	if (!c)
		return NOT_CREATED(chn);
	n = num(argv[2]);
	if (n == 0 || n == 0xffff) {
		P("argv[2] is %d error[0~65535].\n", n);
		return E_REFUSED;
	}
	c->dump_left = n;
	if (strlen(argv[3]) <= 0x20)
		strcpy(c->dump_path, argv[3]);
	else
		P("filepath %s lenth > %d.\n", argv[3], 0x20);
	if (argc > 4) {
		c->dump_changed_only = num(argv[4]) != 0;
		P("bOnlyDumpResChange = %d\n", c->dump_changed_only);
		if (argc > 5) {
			c->dump_port = (u32)(s16)num(argv[5]);
			P("bDumpPort = %d\n", c->dump_port);
		}
	}
	P("ChanID %d u16DumpTaskFileNum %d filepath %s \r\n", chn, n, c->dump_path);
	return 0;
}

static int cmd_setatom(struct dbg h, u32 d, u32 argc, char **argv, void *usr)
{
	USAGE(2, "");
	dev.depth = num(argv[1]);
	return 0;
}

static int cmd_clearbuf(struct dbg h, u32 d, u32 argc, char **argv, void *usr)
{
	u32 chn = num(argv[1]), port;
	struct isp_chn *c;

	USAGE(6, "");
	port = num(argv[2]) & 0xff;
	if ((chn & 0xe0) || !cmd_port(chn & 0xff, port))
		return NOT_CREATED(chn & 0xff);
	c = dev.chn[chn & 0xff];
	c->clear_out = num(argv[5]) & 0xff;
	c->fill_in = num(argv[3]) & 0xff;
	mi_sys_SetOutputPortBufClearConf(dev.sys, chn & 0xff, 0, port, num(argv[4]));
	return 0;
}

static int cmd_debuglv(struct dbg h, u32 d, u32 argc, char **argv, void *usr)
{
	struct isp_chn *c;
	u32 chn, level;

	if (argc == 2) {
		dev.dbg = num(argv[1]);
		P("Set Dev Dbg level %u \r\n", dev.dbg);
		return 0;
	}
	USAGE(3, "isp set loglevel: chn, loglevel \n");
	chn = num(argv[1]);
	level = num(argv[2]);
	c = chn < CHNS ? dev.chn[chn] : NULL;
	if (!c)
		return NOT_CREATED(chn);
	c->dbg = level;
	P("ChanID %d set u32DbgLv %u \r\n", chn, level);
	return 0;
}

static int cmd_skipframe(struct dbg h, u32 d, u32 argc, char **argv, void *usr)
{
	u32 chn;
	u8 n;

	USAGE(3, "Isp set skipframe, channel skipcnt\n");
	chn = num(argv[1]) & 0xff;
	n = num(argv[2]);
	if (!cmd_chn(chn))
		return NOT_CREATED(chn);
	skip_frames(0, chn, n);
	P("ChanID %d skip Frame %d \r\n", chn, n);
	return 0;
}

/* the window each frame then puts over the port's buffer: isp_task.c's port_window() */
static int cmd_protectport(struct dbg h, u32 d, u32 argc, char **argv, void *usr)
{
	struct isp_port *p;
	u32 chn, port;

	USAGE(5, "ISP set ProtectPort, channel port clientid bEnable\n");
	chn = num(argv[1]) & 0xff;
	port = num(argv[2]) & 0xff;
	p = cmd_chn(chn) ? cmd_port(chn, port) : NULL;
	if (!p)
		return NOT_CREATED(chn);
	strscpy(p->clients, argv[3], sizeof(p->clients));
	p->protect = num(argv[4]) & 0xff;
	P("ProtectPort channel %d, port %d, client %s, ben %d  \r\n", chn, port, argv[3], p->protect);
	return 0;
}

static int cmd_clearbindq(struct dbg h, u32 d, u32 argc, char **argv, void *usr)
{
	struct isp_chn *c;
	u32 chn;

	if (argc < 3)
		return 0;
	chn = num(argv[1]);
	c = chn < CHNS ? dev.chn[chn] : NULL;
	if (!c)
		return NOT_CREATED(chn);
	c->clear_q = num(argv[2]) & 0xff;
	return 0;
}

static int cmd_fpsth(struct dbg h, u32 d, u32 argc, char **argv, void *usr)
{
	struct isp_port *p;
	u32 chn, port;

	if (argc < 5)
		return 0;
	chn = num(argv[1]);
	port = num(argv[2]);
	p = cmd_port(chn, port);
	if (!p) {
		P("channelID[%d] port[%d] is not Supported or not Create.\n", chn, port);
		return E_REFUSED;
	}
	p->fps_min = num(argv[3]);
	p->fps_min_hundredths = num(argv[4]);
	return 0;
}

static int cmd_ptsth(struct dbg h, u32 d, u32 argc, char **argv, void *usr)
{
	struct isp_port *p;
	u32 chn;

	if (argc < 5)
		return 0;
	chn = num(argv[1]);
	p = cmd_port(chn, num(argv[2]));
	if (!p)
		return NOT_CREATED(chn);
	p->pts_min = num(argv[3]);
	p->pts_max = num(argv[4]);
	return 0;
}

static int cmd_enableport(struct dbg h, u32 d, u32 argc, char **argv, void *usr)
{
	u32 chn, port;
	s16 on;

	USAGE(4, "VPE set portenable, channel port bEnable\n");
	chn = num(argv[1]) & 0xff;
	port = num(argv[2]) & 0xff;
	on = num(argv[3]);
	if ((chn & 0xe0) || !cmd_port(chn, port))
		return NOT_CREATED(chn);
	if (on == 1)
		MI_ISP_EnableOutputPort(0, chn, port);
	else
		MI_ISP_DisableOutputPort(0, chn, port);
	P("ChanID %d port %d, enable %d \r\n", chn, port, on);
	return 0;
}

static int cmd_sendoneframe(struct dbg h, u32 d, u32 argc, char **argv, void *usr)
{
	struct isp_chn *c;
	u32 chn;

	USAGE(3, "VPE set send oneframe, channel bsend\n");
	chn = num(argv[1]) & 0xff;
	c = cmd_chn(chn);
	if (!c)
		return NOT_CREATED(chn);
	c->send_one = num(argv[2]) & 0xff;
	P("ChanID %d, bSendOneFrame %d \r\n", chn, c->send_one);
	return 0;
}

/* the 3DNR level, through a stop and a start of the channel */
static int cmd_dnrlevel(struct dbg h, u32 d, u32 argc, char **argv, void *usr)
{
	struct u_param p = { 0 };
	u32 chn;

	if (argc < 3)
		return 0;
	chn = num(argv[1]);
	chn_get_param(0, chn, &p);
	p.nr3d = num(argv[2]) & 0xff;
	chn_stop(0, chn);
	chn_set_param(0, chn, &p);
	chn_start(0, chn);
	return 0;
}

static int cmd_resethw(struct dbg h, u32 d, u32 argc, char **argv, void *usr)
{
	struct isp_chn *c;
	u32 n;

	for (n = 0; n < CHNS; n++) {
		c = dev.chn[n];
		if (!c)
			continue;
		MHalVpeIspInputClose(c->inst[0]);
		c->in.w = c->in.h = 0;
	}
	return 0;
}

static int cmd_startzoom(struct dbg h, u32 d, u32 argc, char **argv, void *usr)
{
	struct u_zoom z = { 0 };
	u32 chn;
	u8 on;

	if (argc < 5) {
		P("Unsupport command count: %d.\n", argc);
		P("SCL set port zoom, channel port bEnable\n");
		return E_REFUSED;
	}
	chn = num(argv[1]);
	on = num(argv[2]);
	z.from = num(argv[3]);
	z.to = num(argv[4]);
	if (chn >= CHNS || !dev.chn[chn])
		return NOT_CREATED(chn);
	if (on == 1)
		zoom_start(0, chn, &z);
	else
		zoom_stop(0, chn);
	P("ChanID %d bZoomStart %d, fromindex %d, ToIndex %d \r\n", chn, on, z.from, z.to);
	return 0;
}

static const struct { const char *word; u32 most; cmd_fn fn; } cmds[] = {
	{ "debugmutex", 0, cmd_debugmutex },
	{ "stopchnl", 2, cmd_stopchnl },
	{ "dumptaskfile", 6, cmd_dumptaskfile },
	{ "setatom", 2, cmd_setatom },
	{ "clearbuf", 5, cmd_clearbuf },
	{ "debuglv", 3, cmd_debuglv },
	{ "skipframe", 2, cmd_skipframe },
	{ "protectport", 4, cmd_protectport },
	{ "clearbindq", 3, cmd_clearbindq },
	{ "fpsth", 4, cmd_fpsth },
	{ "ptsth", 4, cmd_ptsth },
	{ "enableport", 4, cmd_enableport },
	{ "sendoneframe", 3, cmd_sendoneframe },
	{ "dnrlevel", 2, cmd_dnrlevel },
	{ "resethw", 0, cmd_resethw },
	{ "startzoom", 4, cmd_startzoom },
};

void proc_register(void)
{
	u32 i;

	for (i = 0; i < ARRAY_SIZE(cmds); i++)
		mi_sys_RegistCommand(cmds[i].word, cmds[i].most, cmds[i].fn, dev.sys);
}

/* ---- the task dumps: copies of buffers, written into files by a thread ---- */

struct dump {
	struct list_head link;
	char name[0x80];
	u64 pa;
	u32 size;
};
static LIST_HEAD(dumps);
static DEFINE_SPINLOCK(dumps_lock);
static struct task_struct *dumper;

/* a copy of a task's buffer, to be written into `name` */
void dump_task_buf(u64 pa, u32 size, const char *name)
{
	struct dump *e = kzalloc(sizeof(*e), GFP_KERNEL);

	if (!e) {
		pr_err("isp: no memory for a dump\n");
		return;
	}
	strscpy(e->name, name, sizeof(e->name));
	e->size = size;
	if (!dev.created || mem_alloc(0, "mi_isp_dumptaskbuffer", size, &e->pa)) {
		pr_err("isp: no heap for a dump\n");
		kfree(e);
		return;
	}
	mi_sys_MemcpyPa(e->pa, pa, size);
	spin_lock(&dumps_lock);
	list_add_tail(&e->link, &dumps);
	spin_unlock(&dumps_lock);
}

static void dump_drop(struct dump *e)
{
	if (dev.created)
		mem_free(0, e->pa);
	kfree(e);
}

static void dump_write(struct dump *e)
{
	struct file *f;
	void *va = mi_sys_Vmap(e->pa, e->size, 0);
	int n;

	if (!va) {
		pr_err("isp: dump %s not mapped\n", e->name);
		return;
	}
	scoped_with_init_fs()
		f = filp_open(e->name, O_RDWR | O_CREAT, 0777);
	if (IS_ERR(f)) {
		pr_err("isp: open %s: %ld\n", e->name, PTR_ERR(f));
	} else {
		n = kernel_write(f, va, e->size, &(loff_t){ 0 });
		if (n != e->size)
			pr_err("isp: write %s: %d\n", e->name, n);
		filp_close(f, NULL);
	}
	mi_sys_UnVmap(va);
}

static int dump_loop(void *unused)
{
	struct dump *e;

	while (!kthread_should_stop()) {
		for (;;) {
			spin_lock(&dumps_lock);
			e = list_first_entry_or_null(&dumps, struct dump, link);
			if (e)
				list_del(&e->link);
			spin_unlock(&dumps_lock);
			if (!e)
				break;
			dump_write(e);
			dump_drop(e);
		}
		msleep(100);
	}
	return 0;
}

int dump_thread_start(void)
{
	dumper = kthread_run(dump_loop, NULL, "Isp_DumpTaskThread");
	if (IS_ERR(dumper)) {
		dumper = NULL;
		return -ENOMEM;
	}
	return 0;
}

void dump_thread_stop(void)
{
	struct dump *e, *n;

	if (dumper)
		kthread_stop(dumper);
	dumper = NULL;
	list_for_each_entry_safe(e, n, &dumps, link) {
		list_del(&e->link);
		dump_drop(e);
	}
}
