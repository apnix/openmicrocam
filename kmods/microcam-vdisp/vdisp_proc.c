// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_vdisp: /proc/mi_modules/mi_vdisp/mi_vdisp<d> — the device and port views mi_sys asks for, the five
 * commands written to it, and the output dump (spec §5.3).
 */
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/slab.h>
#include <linux/string.h>
#include "vdisp.h"

static const char *const dev_states[] = { "UnInit", "Init", "Start", "Stop" };
static const char *const chn_states[] = { "UnInit", "Init", "Enabled", "Disabled" };

/* the device line has no line end: the vendor's view runs the next header on after it */
static int dump_dev(struct dbg h, u32 dev, void *usr)
{
	struct vdisp_dev *d = usr;

	P("======================================Private Vdisp%d Info ======================================\n", d->id);
	P("%11s%10s\n", "DevStatus", "AllocCnt");
	P("%11s%10d", d->state < 4 ? dev_states[d->state] : "Unkown", atomic_read(&d->allocators));
	return 0;
}

static int dump_none(struct dbg h, u32 dev, void *usr)
{
	return 0;
}

static int dump_in(struct dbg h, u32 dev, void *usr)
{
	struct vdisp_dev *d = usr;
	u32 c;

	P("------------------------------------------------------- Input Port Info "
	  "------------------------------------------------\n");
	P("%8s%12s%6s%6s%6s%6s%11s%15s\n", "PortID", "PortStatus", "ChnX", "ChnY", "ChnW", "ChnH", "IsFreeRun",
	  "RecvOk");
	for (c = 0; c < CHNS; c++) {
		struct vchn *ch = &d->chn[c];

		P("%8d%12s%6d%6d%6d%6d%11d%15llu\n", c, chn_states[ch->state & 3], ch->a.x, ch->a.y, ch->a.w, ch->a.h,
		  ch->a.free_run, ch->recv);
	}
	return 0;
}

static int dump_out(struct dbg h, u32 dev, void *usr)
{
	struct vdisp_dev *d = usr;
	struct vframe *f;
	unsigned long fl;
	int c;

	P("------------------------------------------------------ Output Port Info "
	  "-------------------------------------------------\n");
	P("%8s%13s%9s%10s%9s%7s%8s%15s\n", "Inited", "FrmInterval", "BgColor", "PixelFmt", "FrmRate", "Width",
	  "Height", "SendOk");
	P("%8d%13llu%9d%10d%9d%7d%8d%15llu\n", d->out_set, d->interval_us, d->out.bg, d->out.fmt, d->out.rate,
	  d->out.w, d->out.h, d->sent);
	P("------------------------------------------------------ bufQ Info "
	  "-------------------------------------------------\n");
	P("%5s %22s %25s\n", "bufId", "chn(31->0)tainted/unfinished", "   flag(SKIP/COMPLETE/FRESH)");
	spin_lock_irqsave(&d->q, fl);
	list_for_each_entry(f, &d->frames, node) {
		P("%5d   ", f->id);
		for (c = CHNS - 1; c >= 0; c--)
			P("%1X", (f->taken >> c & 1) << 1 | ((f->taken & ~f->filled) >> c & 1));
		P("            %3X/%3X/%3X\n", f->flags & F_SKIP ? 1 : 0, f->flags & F_COMPLETE ? 1 : 0,
		  f->flags & F_FRESH ? 1 : 0);
	}
	spin_unlock_irqrestore(&d->q, fl);
	return 0;
}

struct dumps vdisp_dumps = {
	.dev = dump_dev, .chn = dump_none, .in_port = dump_in, .out_port = dump_out, .help = dump_none,
};

/* ---- the output dump: each finished frame appended whole to a file ---- */

static struct file *dump_file(const char *dir, const char *what, u32 n, u32 w, u32 h)
{
	char *path = kasprintf(GFP_KERNEL, "%s/%s_%d_%lld_%dx%d.vdisp", dir, what, n, now_us(), w, h);
	struct file *f;

	if (!path)
		return NULL;
	f = filp_open(path, O_CREAT | O_TRUNC | O_WRONLY | O_LARGEFILE, 0644);
	if (IS_ERR(f)) {
		pr_err("vdisp: cannot create the dump file %s\n", path);
		f = NULL;
	}
	kfree(path);
	return f;
}

int dump_out_open(struct vdisp_dev *d)
{
	d->dump_file = dump_file(d->dump_dir, "dump_out", 0, d->out.w, d->out.h);
	d->dump_pos = 0;
	return d->dump_file ? 0 : E_FAILED;
}

void dump_out_close(struct vdisp_dev *d)
{
	if (d->dump_file)
		filp_close(d->dump_file, NULL);
	d->dump_file = NULL;
}

void dump_out_frame(struct vdisp_dev *d, struct vframe *f)
{
	void *va = mi_sys_Vmap(f->pa[0], f->size, 1);

	if (!va) {
		pr_err("vdisp: the frame to dump could not be mapped\n");
		return;
	}
	kernel_write(d->dump_file, va, f->size, &d->dump_pos);
	mi_sys_UnVmap(va);
}

/* the input dump: each picture a channel gave a finished frame, its rows appended plane by plane */
void dump_in_open(struct vdisp_dev *d, u32 chn)
{
	struct vchn *c = &d->chn[chn];

	if (c->dump_file)
		return;
	c->dump_file = dump_file(c->dump_dir, "dump_in", chn, c->a.w, c->a.h);
	c->dump_pos = 0;
}

void dump_in_close(struct vdisp_dev *d, u32 chn)
{
	struct vchn *c = &d->chn[chn];

	if (c->dump_file)
		filp_close(c->dump_file, NULL);
	c->dump_file = NULL;
}

void dump_in_frame(struct vdisp_dev *d, u32 chn, u32 fmt, const u64 *pa, const u32 *stride, struct rect *r)
{
	struct vchn *c = &d->chn[chn];
	u32 planes = fmt == F_YUYV ? 1 : 2, p, y, rows, bytes, first;
	u8 *va;

	if (fmt != F_YUYV && fmt != F_NV12)
		return;
	for (p = 0; p < planes; p++) {
		first = p ? r->y / 2 : r->y;
		rows = p ? r->h / 2 : r->h;
		bytes = fmt == F_YUYV ? 2 * r->w : r->w;
		if (!rows || !bytes)
			continue;
		va = mi_sys_Vmap(pa[p] + (u64)first * stride[p], (rows - 1) * stride[p] + r->x * (fmt == F_YUYV ? 2 : 1) + bytes, 1);
		if (!va) {
			pr_err("vdisp: the frame to dump could not be mapped\n");
			return;
		}
		for (y = 0; y < rows; y++) {
			kernel_write(c->dump_file, va + y * stride[p] + r->x * (fmt == F_YUYV ? 2 : 1), bytes, &c->dump_pos);
		}
		mi_sys_UnVmap(va);
	}
}

/* ---- the commands (spec §5.3); argv[0] is the command ---- */

static u32 num(const char *s)
{
	unsigned long v = 0;

	if (kstrtoul(s, 0, &v))
		return 0;
	return v;
}

static int cmd_chnstatus(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct vdisp_dev *d = usr;

	if (argc < 3) {
		pr_err("vdisp: setchnstatus <channel> <0|1>\n");
		return 0;
	}
	mutex_lock(&api);
	if (num(argv[2]))
		vd_enable(d->id, num(argv[1]));
	else
		vd_disable(d->id, num(argv[1]));
	mutex_unlock(&api);
	return 0;
}

static int cmd_freerun(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct vdisp_dev *d = usr;
	struct u_chn a;

	if (argc < 3) {
		pr_err("vdisp: setchnfreerun <channel> <0|1>\n");
		return 0;
	}
	mutex_lock(&api);
	if (!vd_get_chn(d->id, num(argv[1]), &a)) {
		a.free_run = num(argv[2]);
		vd_set_chn(d->id, num(argv[1]), &a);
	}
	mutex_unlock(&api);
	return 0;
}

/* 1 starts the device and 0 stops it, the other way round from its name: kept for the scripts that use it */
static int cmd_pause(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct vdisp_dev *d = usr;

	if (argc < 2) {
		pr_err("vdisp: setdevpause <1 start | 0 stop>\n");
		return 0;
	}
	mutex_lock(&api);
	if (num(argv[1]))
		vd_start(d->id);
	else
		vd_stop(d->id);
	mutex_unlock(&api);
	return 0;
}

/* both dump commands act on the device they name */
static int cmd_dump_in(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct vdisp_dev *d;
	u32 c;

	if (argc < 5) {
		pr_err("vdisp: dump_in <device> <channel> <directory> <1|0>\n");
		return 0;
	}
	c = num(argv[2]);
	if (num(argv[1]) >= DEVS || c >= CHNS)
		return 0;
	d = &devs[num(argv[1])];
	mutex_lock(&api);
	mutex_lock(&d->lock);
	strscpy(d->chn[c].dump_dir, argv[3], sizeof(d->chn[c].dump_dir));
	d->chn[c].dump_in = num(argv[4]) != 0;
	if (!d->chn[c].dump_in)
		dump_in_close(d, c);
	else if (d->chn[c].state != CHN_UNSET)
		dump_in_open(d, c);
	mutex_unlock(&d->lock);
	mutex_unlock(&api);
	return 0;
}

static int cmd_dump_out(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct vdisp_dev *d;

	if (argc < 5) {
		pr_err("vdisp: dump_out <device> <port> <directory> <1|0>\n");
		return 0;
	}
	if (num(argv[1]) >= DEVS)
		return 0;
	d = &devs[num(argv[1])];
	mutex_lock(&api);
	mutex_lock(&d->lock);
	strscpy(d->dump_dir, argv[3], sizeof(d->dump_dir));
	d->dump_out = num(argv[4]) != 0;
	if (!d->dump_out)
		dump_out_close(d);
	else if (!d->dump_file && d->out_set)
		dump_out_open(d);
	mutex_unlock(&d->lock);
	mutex_unlock(&api);
	return 0;
}

void proc_commands(struct vdisp_dev *d)
{
	mi_sys_RegistCommand("setchnstatus", 2, cmd_chnstatus, d->sys);
	mi_sys_RegistCommand("setchnfreerun", 2, cmd_freerun, d->sys);
	mi_sys_RegistCommand("setdevpause", 1, cmd_pause, d->sys);
	mi_sys_RegistCommand("dump_in", 4, cmd_dump_in, d->sys);
	mi_sys_RegistCommand("dump_out", 4, cmd_dump_out, d->sys);
}
