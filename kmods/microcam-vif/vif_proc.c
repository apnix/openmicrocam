// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_vif: `/proc/mi_modules/mi_vif/mi_vif<dev>` — the views read from it and the commands written to it (spec
 * §3.13), usetimer's pulse, and the frame dump the dump command arms.
 */
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/string.h>
#include <linux/jiffies.h>
#include "vif.h"

/* ---- the views: every device's, whichever file is read ---- */

static const char *intf_name(u32 i)
{
	static const char *const names[] = { "BT656", "DIG_CAM", "BT1120_ST", "BT1120_INTE", "MIPI", "MAX" };

	return i < ARRAY_SIZE(names) ? names[i] : "ERROR";
}

static const char *work_name(u32 w)
{
	static const char *const names[] = { "1MULTIPLEX", "2MULTIPLEX", "4MULTIPLEX", "MAX" };

	return w < ARRAY_SIZE(names) ? names[w] : "ERROR";
}

/* the groups made, then each device that is on with its counters */
static int dump_dev(struct dbg h, u32 dev, void *usr)
{
	char name[0x80];
	u32 g, k;

	BUG_ON(!h.print);
	P("\n----------------------------------dump Group Attr--------------------------------------------------\n");
	P("%9s%6s%11s%9s%5s\n", "groupId", "Intf", "Work", "Clkedge", "Hdr");
	for (g = 0; g < GROUPS; g++) {
		struct u_group *a = &groups[g].attr;

		if (!groups[g].created)
			continue;
		P("%9d%6s%11s%9d%5d\n", g, intf_name(a->intf), work_name(a->work), a->clk_edge, a->hdr);
	}
	P("\n----------------------------------dump Dev Attr--------------------------------------------------\n");
	P("%5s%8s%15s%12s%8s%10s%8s%8s%10s%9s%9s\n", "Dev", "IsrCnt", "incrop", "infmt", "capsel", "AsyncCnt", "EnqCnt",
	  "BarCnt", "CheckCnt", "DequCnt", "DropCnt");
	for (k = 0; k < DEVS; k++) {
		struct vif_dev *d = dev_of(k);
		struct u_rect *r = &d->attr.rect;

		if (!d->on)
			continue;
		P("%5d%8d(%d,%d,%4d,%4d)", k, d->starts, r->x, r->y, r->w, r->h);
		P("%12s%8d%10d%8d%8d%10d%9d%9d\n", pixel_name(d->attr.pixel, name), d->attr.field, d->n_poll, d->n_enq,
		  d->n_barrier, d->n_check, d->n_deq, d->n_drop);
	}
	return 0;
}

/* the pipes claimed and set up, each port of them set up */
static int dump_chn(struct dbg h, u32 dev, void *usr)
{
	u32 p, port;

	P("\n-------------------------------------dump pipe attr-----------------------------------------------\n");
	P("%6s%8s%7s%5s%15s%11s%7s%8s%5s\n", "PipeId", "PortId", "DevId", "Hdn", "crop", "Dest", "Pixel", "wkmode",
	  "Fbc");
	for (p = 0; p < PIPES; p++) {
		struct vif_pipe *c = &pipes[p];

		if (!c->claimed || c->cfg.on != 1)
			continue;
		for (port = 0; port < PORTS; port++) {
			struct mhal_port *q = &c->ports[port];

			if (q->on != 1)
				continue;
			P("%6d%8d%7d%5d(%d,%d,%4d,%4d)", p, port, c->owner, c->cfg.halve, q->x, q->y, q->w, q->h);
			P("(%4dx%4d)%7d%8d%5d\n", q->out_w, q->out_h, q->fmt, q->frames, q->fbc);
		}
	}
	return 0;
}

static int dump_in(struct dbg h, u32 dev, void *usr)
{
	return 0;
}

/* each port that is on, then each one's ring of DRAM frames as mhal has it */
static int dump_out(struct dbg h, u32 dev, void *usr)
{
	char name[0x80];
	struct port_stat st;
	u32 k, p;

	BUG_ON(!h.print);
	P("\n-------------------------------------dump outport attr-----------------------------------------------\n");
	P("%5s%6s%15s%11s%10s%6s%6s%15s%10s%10s%11s%5s\n", "Dev", "Port", "Cap_size", "Dest_size", "Fmt", "Rate", "Atom",
	  "MetaInfo", "OutCount", "Addr0Cnt", "FailCount", "Fps");
	for (k = 0; k < DEVS; k++) {
		struct vif_dev *d = dev_of(k);

		for (p = 0; p < PORTS; p++) {
			struct vif_port *q = &d->ports[p];
			struct u_port *a = &q->now;

			if (!q->on)
				continue;
			P("%5d%6d(%u,%u,%4u,%4u)(%4u,%4u)", d->id, p, a->cap.x, a->cap.y, a->cap.w, a->cap.h, a->dest.w,
			  a->dest.h);
			P("%10s%6d%6d%15llx ", pixel_name(a->pixel, name), a->rate, atomic_read(&q->in_flight),
			  q->frame_id);
			P("%10x%10llx%11x%6d.%02d\n", q->delivered, q->addr0, q->no_buf, q->fps, q->fps_hundredths);
		}
	}
	P("\n%5s%6s%12s%12s%12s%9s%10s%10s%15s%14s%8s%14s%18s\n", "Dev", "Port", "Recv_size", "Out_size", "SubOut_size",
	  "ReadIdx", "WriteIdx", "DequeIdx", "FrameStartCnt", "FrameDoneCnt", "VbFail", "DropFrameCnt", "RingBufStatus");
	for (k = 0; k < DEVS; k++) {
		struct vif_dev *d = dev_of(k);

		for (p = 0; p < PORTS; p++) {
			if (!d->ports[p].on)
				continue;
			memset(&st, 0, sizeof(st));
			MHal_VIF_PortStatQuery(d->pipe, p, &st);
			P("%5d%6d (%4u,%4u) (%4u,%4u) (%4u,%4u) ", d->id, p, st.in_w, st.in_h, st.out_w, st.out_h, st.sub_w,
			  st.sub_h);
			P("%8u%10u%10u%15x%14x%8x%14x ", st.fill, st.queue, st.dequeue, st.starts, st.done, st.vb_fail,
			  st.dropped);
			P("(%u,%u,%u,%u,%u,%u,%u,%u)\n", st.slots[0], st.slots[1], st.slots[2], st.slots[3], st.slots[4],
			  st.slots[5], st.slots[6], st.slots[7]);
		}
	}
	return 0;
}

static int on_help(struct dbg h, u32 dev, void *usr)
{
	BUG_ON(!h.print);
	P("\r\n dump        \t[devid portid /path];\n");
	P("\r\n initatom    \t[devid InitAtom];\n");
	P("\r\n usetimer    \t[devid bUseTimer];\n");
	P("\r\n erasebuffer \t[devid portid bEraseBuffer];\n");
	P("\r\n devmask     \t[devid bMask];\n");
	P("\r\n enport      \t[devid portid bEn];\n");
	P("\r\n cfgport     \t[devid portid crop(x,y,width,height) dest(width,height) pixel];\n");
	P("\r\n resethw     \t[devid eResetType(0:FIFO 1:wdma 2:AFIFO_WDMA_GROUP 3:FIFO_WDMA_DEV)];\n");
	P("\r\n fpsth     \t[devid portid FpsTh FpsFloatTh];\n");
	P("\r\n ptsth     \t[devid portid ptsmax ptsmin];\n");
	P("\r\n fifofull  \t[devid cnt];\n");
	return 0;
}

struct dumps vif_dumps = { dump_dev, dump_chn, dump_in, dump_out, on_help };

/* ---- the commands ---- */

/* the n-th argument as a decimal number; 0 past the last */
static u32 arg(u32 argc, char **argv, u32 n)
{
	unsigned long v = 0;

	if (n >= argc || !argv[n])
		return 0;
	if (kstrtoul(argv[n], 10, &v))
		v = simple_strtoul(argv[n], NULL, 10);
	return v;
}

/* the port a command names; a device or port past the last is refused with a line */
static struct vif_port *cmd_port(struct dbg h, u32 dev, u32 port)
{
	if (dev >= DEVS || port >= PORTS) {
		P("no dev %d port %d\n", dev, port);
		return NULL;
	}
	return &dev_of(dev)->ports[port];
}

/* dump <dev> <port> <dir> [count]: the next frames of the port into files in the directory */
static int cmd_dump(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct vif_port *q;
	u32 n;

	BUG_ON(!h.print);
	if (argc < 4)
		return 0;
	q = cmd_port(h, arg(argc, argv, 1), arg(argc, argv, 2));
	if (!q)
		return 0;
	strscpy(q->dump_path, argv[3], sizeof(q->dump_path));
	n = argc == 4 ? 1 : arg(argc, argv, 4);
	q->dump_left = n;
	P("dump dev%d port%d %s cnt %d\n", arg(argc, argv, 1), arg(argc, argv, 2), q->dump_path, n);
	return 0;
}

/* initatom <dev> <port> <n>: tasks a port may have in flight before the poll stops asking */
static int cmd_initatom(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct vif_port *q;
	u16 n = arg(argc, argv, 3);

	BUG_ON(!h.print);
	q = cmd_port(h, arg(argc, argv, 1), arg(argc, argv, 2));
	if (!q)
		return 0;
	q->depth = n;
	P("Dev %d,port%d initatom %d \n", arg(argc, argv, 1), arg(argc, argv, 2), n);
	return 0;
}

/* a frame pulse every 10 ms in place of the sensor's: six, or for good with keep_timer */
void tick(struct timer_list *t)
{
	struct vif_dev *d = timer_container_of(d, t, timer);

	if (!d->on)
		return;
	d->starts++;
	mi_sys_NotifyWakeupISREvent(d->sys, 0);
	if (d->starts > 5 && !d->keep_timer)
		return;
	mod_timer(&d->timer, jiffies + msecs_to_jiffies(10));
}

/* usetimer <dev> <on>: the pulse started (and kept going), or stopped */
static int cmd_usetimer(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	u32 k = arg(argc, argv, 1);
	struct vif_dev *d;

	BUG_ON(!h.print);
	if (k >= DEVS) {
		P("no dev %d\n", k);
		return 0;
	}
	d = dev_of(k);
	d->keep_timer = (u8)arg(argc, argv, 2);
	if (!d->keep_timer)
		timer_delete_sync(&d->timer);
	else
		mod_timer(&d->timer, jiffies + msecs_to_jiffies(10));
	P("Dev %d, bUseTimer %d \n", k, d->keep_timer);
	return 0;
}

/* erasebuffer <dev> <port> <on>: each DRAM buffer zeroed before it is queued */
static int cmd_erase(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct vif_port *q;
	u8 on = arg(argc, argv, 3);

	BUG_ON(!h.print);
	q = cmd_port(h, arg(argc, argv, 1), arg(argc, argv, 2));
	if (!q)
		return 0;
	q->erase = on;
	P("Dev %d,port%d EraseBuffer %d \n", arg(argc, argv, 1), arg(argc, argv, 2), on);
	return 0;
}

/* devmask <dev> <mask>: the input masked or let through in mhal at once */
static int cmd_devmask(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	u32 k = arg(argc, argv, 1);
	u8 m = arg(argc, argv, 2);

	BUG_ON(!h.print);
	if (argc < 3) {
		P("debug mask vif, argc %d < 3\n", argc);
		return 0;
	}
	P("Dev %d, set mask %d \n", k, m);
	if (MHal_VIF_InputMask(k, m))
		pr_err("vif: dev %d mask %d refused\n", k, m);
	return 0;
}

/* enport <dev> <port> <on>: the port enabled, or disabled */
static int cmd_enport(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	u32 k = arg(argc, argv, 1), p = arg(argc, argv, 2);
	u8 on = arg(argc, argv, 3);

	BUG_ON(!h.print);
	if (argc < 3) {
		P("debug enable vif port, argc %d < 3\n", argc);
		return 0;
	}
	P("Dev %d,port %d set ben %d \n", k, p, on);
	mutex_lock(&api);
	if (on != 1)
		port_disable(k, p);
	else
		port_enable(k, p);
	mutex_unlock(&api);
	return 0;
}

/* cfgport <dev> <port> <x> <y> <w> <h> <dest w> <dest h> <pixel>: the port set again, off and on */
static int cmd_cfgport(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	u32 k = arg(argc, argv, 1), p = arg(argc, argv, 2);
	struct u_port a = { 0 };

	BUG_ON(!h.print);
	if (argc < 9) {
		P("debug cfg vif port, argc %d < %d\n", argc, 9);
		return 0;
	}
	a.cap.x = arg(argc, argv, 3);
	a.cap.y = arg(argc, argv, 4);
	a.cap.w = arg(argc, argv, 5);
	a.cap.h = arg(argc, argv, 6);
	a.dest.w = arg(argc, argv, 7);
	a.dest.h = arg(argc, argv, 8);
	a.pixel = arg(argc, argv, 9);
	P("Dev %d,port %d crop(%d,%d,%d,%d),dest(%d,%d) pixel %d\n", k, p, a.cap.x, a.cap.y, a.cap.w, a.cap.h,
	  a.dest.w, a.dest.h, a.pixel);
	mutex_lock(&api);
	port_disable(k, p);
	port_set(k, p, &a);
	port_enable(k, p);
	mutex_unlock(&api);
	return 0;
}

/* resethw <dev> <type>: mhal's reset of the device; type 3 is 1 then 0 */
static int cmd_resethw(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	u32 k = arg(argc, argv, 1);
	u8 t = arg(argc, argv, 2);

	BUG_ON(!h.print);
	if (argc < 3) {
		P("debug vif Hw reset, argc %d < 3\n", argc);
		return 0;
	}
	P("Dev %d, set reset pos %u \n", k, t);
	if (t <= 2) {
		MHal_VIF_DevReset(k, t);
	} else if (t == 3) {
		MHal_VIF_DevReset(k, 1);
		MHal_VIF_DevReset(k, 0);
	}
	return 0;
}

/* fpsth <dev> <port> <fps> <hundredths>: a rate under it is logged */
static int cmd_fpsth(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct vif_port *q;
	u8 th = arg(argc, argv, 3), frac = arg(argc, argv, 4);

	BUG_ON(!h.print);
	if (argc < 5) {
		P("debug setfpsth, argc %d < 5\n", argc);
		return 0;
	}
	q = cmd_port(h, arg(argc, argv, 1), arg(argc, argv, 2));
	if (!q)
		return 0;
	q->fps_min = th;
	q->fps_min_frac = frac;
	P("Dev %d, port %d set FpsTh %u FpsFloatTh %u\n", arg(argc, argv, 1), arg(argc, argv, 2), th, frac);
	return 0;
}

/*
 * ptsth <dev> <port> <max> <min>: the PTS step a DRAM frame is logged outside of (max 0: no upper
 * end)
 */
static int cmd_ptsth(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct vif_port *q;
	u32 max = arg(argc, argv, 3), min = arg(argc, argv, 4);

	BUG_ON(!h.print);
	if (argc < 5) {
		P("debug set pts th, argc %d < 5\n", argc);
		return 0;
	}
	q = cmd_port(h, arg(argc, argv, 1), arg(argc, argv, 2));
	if (!q)
		return 0;
	q->pts_max = max;
	q->pts_min = min;
	P("Dev %d, port %d set pts max %llu, min %llu \n", arg(argc, argv, 1), arg(argc, argv, 2), (u64)max, (u64)min);
	return 0;
}

/* fifofull <dev> <n>: n FIFO-full recoveries of the device, as if its FIFO had run over */
static int cmd_fifofull(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	BUG_ON(!h.print);
	if (argc < 2) {
		P("debug set force fifofull devid %d, cnt %d \n", fifo_full_dev, fifo_full);
		return 0;
	}
	fifo_full_dev = arg(argc, argv, 1);
	fifo_full = arg(argc, argv, 2);
	P("Dev %d, cnt %d \n", fifo_full_dev, fifo_full);
	return 0;
}

void proc_register(void *sys)
{
	mi_sys_RegistCommand("dump", 4, cmd_dump, sys);
	mi_sys_RegistCommand("initatom", 3, cmd_initatom, sys);
	mi_sys_RegistCommand("usetimer", 2, cmd_usetimer, sys);
	mi_sys_RegistCommand("erasebuffer", 3, cmd_erase, sys);
	mi_sys_RegistCommand("devmask", 2, cmd_devmask, sys);
	mi_sys_RegistCommand("enport", 3, cmd_enport, sys);
	mi_sys_RegistCommand("cfgport", 9, cmd_cfgport, sys);
	mi_sys_RegistCommand("resethw", 2, cmd_resethw, sys);
	mi_sys_RegistCommand("fpsth", 4, cmd_fpsth, sys);
	mi_sys_RegistCommand("ptsth", 4, cmd_ptsth, sys);
	mi_sys_RegistCommand("fifofull", 2, cmd_fifofull, sys);
}

/* ---- the frame dump (spec §3.13) ---- */

static void dump_write(const char *name, u64 pa, u32 map, u32 len)
{
	struct file *f;
	void *va = mi_sys_Vmap(pa, map, 0);
	int n;

	if (!va) {
		pr_err("vif: dump %s not mapped\n", name);
		return;
	}
	scoped_with_init_fs()
		f = filp_open(name, O_RDWR | O_CREAT, 0777);
	if (IS_ERR(f)) {
		pr_err("vif: open %s: %ld\n", name, PTR_ERR(f));
	} else {
		n = kernel_write(f, va, len, &(loff_t){ 0 });
		if (n != len)
			pr_err("vif: write %s: %d\n", name, n);
		filp_close(f, NULL);
	}
	mi_sys_UnVmap(va);
}

/*
 * The armed ports' buffers of a finished task into files: one a plane, or with HDR the two exposures each; the last of
 * a count named with the time in µs. What the last buffer read gave is kept for a port whose buffer is of no known kind.
 */
void frame_dump(struct vif_dev *d, u32 *task)
{
	char name[0x80];
	u32 p, k, n = 0, stride = 0, w = 0, h = 0, size = 0, fmt = 0x54;
	bool hdr = groups[d->id >> 2].attr.hdr != 0;
	u64 pa = 0;

	for (p = 0; p < PORTS; p++) {
		struct vif_port *q = &d->ports[p];
		struct buf_info *b = (struct buf_info *)task[T_OUT_BUF(p)];
		const char *end;

		if (!b || !q->dump_left)
			continue;
		q->dump_left--;
		if (b->kind == BUF_FRAME) {
			stride = b->f.stride[0];
			h = b->f.h;
			size = b->f.size;
			w = b->f.w;
			fmt = b->f.fmt;
			pa = b->f.pa[0];
			n = 1;
		} else if (b->kind == BUF_PLANES) {
			stride = b->m.p[0].stride[0];
			h = b->m.p[0].h;
			size = b->m.p[0].size;
			w = b->m.p[0].w;
			fmt = b->m.p[0].fmt;
			pa = b->m.p[0].pa[0];
			n = b->m.planes;
		}
		end = q->dump_left ? "" : "_";
		for (k = 0; k < n; k++) {
			u64 t = now_us();

			if (hdr) {
				u32 half;

				h >>= 1;
				half = stride * q->now.cap.h;
				snprintf(name, sizeof(name), "%s/mi_vifDev%dPort%d_%dx%d_Pixel%d_stride%d_Hdr1%s", q->dump_path,
					 d->id, p, w, h, fmt, stride, end);
				if (*end)
					snprintf(name + strlen(name), sizeof(name) - strlen(name), "%llu", t);
				strlcat(name, ".raw", sizeof(name));
				dump_write(name, pa, size, half);
				snprintf(name, sizeof(name), "%s/mi_vifDev%dPort%d_%dx%d_Pixel%d_stride%d_Hdr2%s", q->dump_path,
					 d->id, p, w, h, fmt, stride, end);
				if (*end)
					snprintf(name + strlen(name), sizeof(name) - strlen(name), "%llu", t);
				strlcat(name, ".raw", sizeof(name));
				dump_write(name, pa + half, half, half);
			} else {
				snprintf(name, sizeof(name), "%s/mi_vifDev%dPort%d_%dx%d_Pixel%d_stride%d%s", q->dump_path,
					 d->id, p, w, h, fmt, stride, end);
				if (*end)
					snprintf(name + strlen(name), sizeof(name) - strlen(name), "%llu", t);
				strlcat(name, ".raw", sizeof(name));
				dump_write(name, pa, size, size);
			}
		}
	}
}
