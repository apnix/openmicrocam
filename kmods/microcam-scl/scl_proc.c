// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_scl: `/proc/mi_modules/mi_scl/mi_scl<dev>` — the views read from it and the commands written to it
 * (spec §6.11), and the thread that writes the task dumps into files.
 */
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/kthread.h>
#include <linux/delay.h>
#include "scl.h"

int MI_SCL_StartChannel(u32 dev, u32 chn);
int MI_SCL_StopChannel(u32 dev, u32 chn);
int MI_SCL_SetOutputPortParam(u32 dev, u32 chn, u32 port, struct u_out *o);
int MI_SCL_GetOutputPortParam(u32 dev, u32 chn, u32 port, struct u_out *o);
int MI_SCL_EnableOutputPort(u32 dev, u32 chn, u32 port);
int MI_SCL_DisableOutputPort(u32 dev, u32 chn, u32 port);

const char *fmt_name(u32 fmt)
{
	switch (fmt) {
	case F_YUYV: return "YUV422_YUYV";
	case F_ARGB: return "ARGB8888";
	case F_ABGR: return "ABGR8888";
	case F_BGRA: return "BGRA8888";
	case 4: return "RGB565";
	case 5: return "ARGB1555";
	case 6: return "ARGB4444";
	case 7: return "I2";
	case 8: return "I4";
	case 9: return "I8";
	case F_SP422: return "YUV422SP";
	case F_NV12: return "NV12";
	case F_NV21: return "NV21";
	case 0xd: return "TILE420";
	case F_UYVY: return "YUV422_UYVY";
	case F_YVYU: return "YUV422_YVYU";
	case F_VYUY: return "YUV422_VYUY";
	case F_P422: return "YUV422P";
	case F_P420: return "YUV420P";
	case 0x13: return "FBC420";
	case 0x54: return "MAX";
	}
	return "UNKNOWN";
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

/* ---- the views: every device's, whichever file is read ---- */

static int dump_dev(struct dbg h, u32 dev, void *usr)
{
	struct scl_irq *q;
	u32 s;

	P("\r\n-------------------------- start dump SCL module info --------------------------------\n");
	P("%9s%6s%9s%12s\n", "InitCnt", "chip", "version", "UseSclMask");
	P("%9d%6d%9d", inits, chip, chip_rev);
	P("0x%10x", hw_used);
	P("\r\n-------------------------- end dump SCL module info --------------------------------\n");
	P("%7s%8s%8s%10s%11s%7s%9s%8s%10s%14s%9s%19s\n", "DevID", "refcnt", "source", "sclmask", "cmdq", "IrqEn",
	  "IrqMode", "Irqnum", "VsyncCnt", "FrameDoneCnt", "DropCnt", "LowLatencyIsrCnt");
	for (s = 0; s < SOURCES; s++) {
		q = &irqs[s];
		if (q->dev >= DEVS || !devs[q->dev].created)
			continue;
		P("%7d%8d%8d 0x%7x%11p%7d%9d%8d%10d%14d%9d%7d,%5d,%5d\n", q->dev, devs[q->dev].users, s,
		  devs[q->dev].ports, devs[q->dev].cmdq_now, q->q.on, q->q.mode, q->irq, q->vsync, q->done, q->tags,
		  q->port_ev[0], q->port_ev[1], q->port_ev[2]);
	}
	P("-------------------------- End dump SCL dev %d info --------------------------------\n", dev);
	return 0;
}

static int dump_chn(struct dbg h, u32 dev, void *usr)
{
	struct scl_chn *c;
	u32 d, n;

	P("\r\n-------------------------- start dump SCL CHN info --------------------------------\n");
	P("%7s%7s%7s%21s%5s%11s%10s%8s%6s%7s\n", "devId", "chnId", "start", "Crop", "Rot", "Size", "pixel", "Stride",
	  "Atom", "Atom0");
	for (d = 0; d < DEVS; d++) {
		if (!devs[d].created)
			continue;
		for (n = 0; n < CHNS; n++) {
			c = devs[d].chns[n];
			if (!c)
				continue;
			P("%7d%7d%7d(%4d,%4d,%4d,%4d)%5d(%4d,%4d)%10s%8d%6d%7d\n", d, n, c->started, c->crop.x, c->crop.y,
			  c->crop.w, c->crop.h, c->rot, c->in_size.w, c->in_size.h, fmt_name(c->in_fmt), c->in_stride,
			  atomic_read(&c->in_flight), c->n_idle);
		}
	}
	P("\r\n %7s%7s%8s%8s%8s%9s%10s%8s%9s%11s\n", "devId", "chnId", "PreCnt", "EnqCnt", "BarCnt", "checkin",
	  "checkout", "DeqCnt", "DropCnt", "EnqOTNull");
	for (d = 0; d < DEVS; d++) {
		if (!devs[d].created)
			continue;
		for (n = 0; n < CHNS; n++) {
			c = devs[d].chns[n];
			if (!c)
				continue;
			P("%7d%7d%8llu%8llu%8llu%9llu%10llu%8llu%9llu%11d\n", d, n, c->n_pre, c->n_enq, c->n_barrier,
			  c->n_in_check, c->n_out_check, c->n_deq, c->n_drop, c->n_enq_no_out);
		}
	}
	P("-------------------------- End dump SCL CHN info -------------------------------\n");
	return 0;
}

static int dump_in(struct dbg h, u32 dev, void *usr)
{
	return 0;
}

static int dump_out(struct dbg h, u32 dev, void *usr)
{
	struct scl_chn *c;
	struct scl_port *p;
	u32 d, n, i;

	P("\r\n-------------------------- start dump scl OUTPUT PORT info -----------------------\n");
	P("%7s%7s%8s%7s%9s%8s%11s%12s%19s%9s%9s%11s%11s%8s%8s%9s%11s%5s\n", "devId", "chnId", "portId", "sclid",
	  "bindtype", "Enable", "Pixel", "bMirr/flip", "PortCrop", "OutputW", "OutputH", "Histogram", "MatchLine",
	  "Stride", "GetCnt", "FailCnt", "FinishCnt", "fps");
	for (d = 0; d < DEVS; d++) {
		if (!devs[d].created)
			continue;
		for (n = 0; n < CHNS; n++) {
			c = devs[d].chns[n];
			if (!c)
				continue;
			for (i = 0, p = c->ports; i < PORTS; i++, p++)
				P("%7d%7d%8d%7d%9s%8d%11s(%4d,%5d)%4d,%4d,%4d,%4d%9d%9d%11d%11d%8d%8llu%9llu%11llu%6d.%02d\n",
				  d, n, i, p->mport, bind_name(p->bind.type), p->on, fmt_name(p->now.fmt), p->flip.mirror,
				  p->flip.flip, p->crop.x, p->crop.y, p->crop.w, p->crop.h, p->size.w, p->size.h, p->hist,
				  p->dma.match_line, p->stride[0], p->got, p->missed, p->done, p->rate.whole,
				  p->rate.hundredths);
		}
	}
	P("-------------------------- End dump SCL OUTPUT PORT info -------------------------\n");
	return 0;
}

static int on_help(struct dbg h, u32 dev, void *usr)
{
	P("\r\n debugmutex       [/];\n");
	P("\r\n setprecrop       [chnid, portid, X, Y, Width, Height];\n");
	P("\r\n stopchnl         [chnid, ON/OFF];\n");
	P("\r\n dumptaskfile     [chnid, Cnt, /path/, bOnlyDumpResChange, bdumpport];\n");
	P("\r\n setatom          [AtomValue];\n");
	P("\r\n setmirrorflip    [chnid, portid, bmirror, bflip];\n");
	P("\r\n clearbuf         [chnid, portid, bClearInput, bclearoutput, bcleardonebuff];\n");
	P("\r\n debuglv          [level](2:flow,4:check irq done) \n");
	P("                      [chnid][level] (1:check buffer,2:check loop,4:check frame pts,8:check fence done,"
	  "16:check func time,32:check sidebandmsg)\n");
	P("\r\n enableport       [chnid, portid, bEn];\n");
	P("\r\n protectport      [chnid portid ben clientid];\n");
	P("                      clientid:scl(0,1,2):0x19, 0x1c, 0x1d\n");
	P("\r\n clearbindq       [chnid bclear];\n");
	P("\r\n fpsth            [chnid portid fpsint fpsfloat];\n");
	P("\r\n irqmode          [source IrqMode];\n");
	P("                      source:0:isp realtime, 1:rdma0, 2:yuv realtime, 3:rdma1, 4:rdma rot\n");
	P("                      Irqmode: 0x1:realtime, 0x2:framemode, 0x10:onlydoneint, 0x20:multiint\n");
	return 0;
}

struct dumps scl_dumps = { dump_dev, dump_chn, dump_in, dump_out, on_help };

/* ---- the commands ---- */

static u32 num(const char *s)
{
	unsigned long v = 0;

	if (kstrtoul(s, 10, &v))
		v = simple_strtoul(s, NULL, 10);
	return v;
}

/* the channel a command names, created */
static struct scl_chn *cmd_chn(struct scl_dev *d, u32 chn)
{
	return chn < CHNS ? d->chns[chn] : NULL;
}

/* … and a port of it */
static struct scl_port *cmd_port(struct scl_dev *d, u32 chn, u32 port)
{
	struct scl_chn *c = cmd_chn(d, chn);

	return c && port < PORTS ? &c->ports[port] : NULL;
}

#define COUNT(n, usage) do { if (argc < (n)) { P("Unsupport command count: %d.\n", argc); P(usage); \
	return E_REFUSED; } } while (0)

static int cmd_debugmutex(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct scl_dev *d = usr;
	u32 n;

	for (n = 0; n < CHNS; n++)
		if (d->chns[n])
			P("chnid %d lock %s\n", n, rwsem_is_locked(&d->chns[n]->lock) ? "held" : "free");
	return 0;
}

static int cmd_setprecrop(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct scl_dev *d = usr;
	struct scl_chn *c;
	struct scl_port *p;
	struct mhal_crop crop = { };
	u32 chn, port;

	COUNT(7, "scl set precrop, channel port pre-crop(x,y.width,heighys)\n");
	chn = num(argv[1]) & 0xff;
	port = num(argv[2]) & 0xff;
	c = cmd_chn(d, chn);
	p = cmd_port(d, chn, port);
	if (!p) {
		P("channelID%d port%d is not Supported or not Create.\n", chn, port);
		return E_REFUSED;
	}
	if (c->type == T_ROTATE) {
		P("Dev%d, source %d, no support crop.\n", d->id, T_ROTATE);
		return E_REFUSED;
	}
	crop.x = num(argv[3]);
	crop.y = num(argv[4]);
	crop.w = num(argv[5]);
	crop.h = num(argv[6]);
	if (p->on) {
		crop.port = p->mport;
		crop.on = crop.w && crop.h;
		MHalVpeSclPreCropConfig(c->inst, &crop);
	} else {
		P("ChanID %d port %d not enable\r\n", c->id, p->id);
	}
	P("ChanID %d port %d, precrop(%d,%d,%d,%d) \r\n", chn, port, crop.x, crop.y, crop.w, crop.h);
	return 0;
}

/* "ON" stops the channel, "OFF" starts it again */
static int cmd_stopchnl(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct scl_dev *d = usr;
	u32 chn;

	COUNT(3, "scl stop chn ON/OFF \n");
	chn = num(argv[1]) & 0xff;
	if (!cmd_chn(d, chn)) {
		P("chn %d, not created \n", chn);
		return E_REFUSED;
	}
	if (!strcmp(argv[2], "ON"))
		MI_SCL_StopChannel(d->id, chn);
	else if (!strcmp(argv[2], "OFF"))
		MI_SCL_StartChannel(d->id, chn);
	P("chnId %d set stop %s \r\n", chn, argv[2]);
	return 0;
}

static int cmd_dumptaskfile(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct scl_dev *d = usr;
	struct scl_chn *c;
	u32 chn;
	u16 n;

	COUNT(4, "SCL DumpTaskFile chnid  num filepath.\n");
	chn = num(argv[1]) & 0xff;
	c = cmd_chn(d, chn);
	if (!c) {
		P("channelID[%d] is not Supported or not Create.\n", chn);
		return E_REFUSED;
	}
	n = num(argv[2]);
	if (!n) {
		P("argv[2] is %d error[0~65535].\n", n);
		return E_REFUSED;
	}
	c->dump_left = n;
	if (strlen(argv[3]) <= 0x20)
		strcpy(c->dump_path, argv[3]);
	else
		P("filepath %s lenth > %d.\n", argv[3], 0x20);
	c->dump_port = 0x7fffffff;
	if (argc > 4) {
		c->dump_changed_only = (s16)num(argv[4]) != 0;
		P("bOnlyDumpResChange = %d\n", c->dump_changed_only);
		if (argc > 5) {
			c->dump_port = (s16)num(argv[5]);
			P("bDumpPort = %d\n", c->dump_port);
		}
	}
	P("ChanID %d u16DumpTaskFileNum %d filepath %s \r\n", chn, n, c->dump_path);
	return 0;
}

static int cmd_setatom(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct scl_dev *d = usr;

	if (argc < 2) {
		P("Unsupport command count: %d.\n", argc);
		return E_REFUSED;
	}
	if (!d->created) {
		P("Dev%d not create.\n", d->id);
		return E_REFUSED;
	}
	d->depth = num(argv[1]);
	return 0;
}

static int cmd_setmirrorflip(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct scl_dev *d = usr;
	struct scl_port *p;
	struct u_out o = { };
	u32 chn, port;
	u8 mirror, flip;

	COUNT(5, "VPE set PortMirror flip, channel port bMirror bFlip\n");
	chn = num(argv[1]) & 0xff;
	port = num(argv[2]) & 0xff;
	mirror = num(argv[3]);
	flip = num(argv[4]);
	p = cmd_port(d, chn, port);
	if (!p) {
		P("channelID[%d] is not Supported or not Create.\n", chn);
		return E_REFUSED;
	}
	if (p->on) {
		MI_SCL_GetOutputPortParam(d->id, chn, port, &o);
		o.mirror = mirror;
		o.flip = flip;
		MI_SCL_SetOutputPortParam(d->id, chn, port, &o);
	} else {
		P("ChanID %d port %d not enable\r\n", chn, port);
	}
	P("ChanID %d port %d, set Mirror %d, flip %d \r\n", chn, port, mirror, flip);
	return 0;
}

static int cmd_clearbuf(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct scl_dev *d = usr;
	struct scl_chn *c;

	if (argc < 5) {
		P("Unsupport command count: %d.\n", argc);
		return E_REFUSED;
	}
	c = cmd_chn(d, num(argv[1]));
	if (!c) {
		P("channelID[%d] is not Supported or not Create.\n", num(argv[1]));
		return E_REFUSED;
	}
	c->clear_in = num(argv[3]);
	mi_sys_SetOutputPortBufClearConf(d->sys, num(argv[1]) & 0xff, 0, num(argv[2]) & 0xff, num(argv[4]));
	return 0;
}

static int cmd_debuglv(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct scl_dev *d = usr;
	struct scl_chn *c;
	u32 chn, lv;

	if (argc < 3) {
		if (argc == 2) {
			d->dbg = num(argv[1]);
			P("Set Dev Dbg level %u \r\n", d->dbg);
			return 0;
		}
		P("Unsupport command count: %d.\n", argc);
		P("SCL set loglevel: chn, loglevel \n");
		return E_REFUSED;
	}
	chn = num(argv[1]);
	lv = num(argv[2]);
	c = cmd_chn(d, chn);
	if (!c) {
		P("channelID[%d] is not Supported or not Create.\n", chn);
		return E_REFUSED;
	}
	c->dbg = lv;
	P("ChanID %d set u32DbgLv %d \r\n", chn, lv);
	return 0;
}

static int cmd_enableport(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct scl_dev *d = usr;
	struct scl_port *p;
	u32 chn, port;

	COUNT(4, "scl set portenable, channel port bEnable\n");
	chn = num(argv[1]) & 0xff;
	port = num(argv[2]) & 0xff;
	p = cmd_port(d, chn, port);
	if (!p) {
		P("channelID[%d] is not Supported or not Create.\n", chn);
		return E_REFUSED;
	}
	if ((s16)num(argv[3]) == 1)
		MI_SCL_EnableOutputPort(d->id, chn, port);
	else
		MI_SCL_DisableOutputPort(d->id, chn, port);
	P("ChanID %d port %d, enable %d \r\n", chn, port, p->on);
	return 0;
}

static int cmd_protectport(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct scl_dev *d = usr;
	struct scl_port *p;
	u32 chn, port;
	u8 on;

	COUNT(5, "Scl set ProtectPort, channel port clientid bEnable\n");
	chn = num(argv[1]) & 0xff;
	port = num(argv[2]) & 0xff;
	on = num(argv[3]);
	p = cmd_port(d, chn, port);
	if (!p) {
		P("channelID[%d] port %d is not Supported or not Create.\n", chn, port);
		return E_REFUSED;
	}
	strscpy(p->clients, argv[4], sizeof(p->clients));
	p->protect_next = on;
	P("ProtectPort channel %d, port %d, client %s, ben %d  \r\n", chn, port, argv[4], on);
	return 0;
}

static int cmd_clearbindq(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct scl_dev *d = usr;
	struct scl_chn *c;
	u32 chn;

	COUNT(3, "scl set clear bindQ, channel port clientid bEnable\n");
	chn = num(argv[1]);
	c = cmd_chn(d, chn);
	if (!c) {
		P("channelID[%d] is not Supported or not Create.\n", chn);
		return E_REFUSED;
	}
	c->clear_q = (u8)num(argv[2]);
	return 0;
}

static int cmd_fpsth(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct scl_dev *d = usr;
	struct scl_port *p;
	u32 chn;

	COUNT(5, "scl set FpsThres, channel port fpsth FpsFloatTh\n");
	chn = num(argv[1]);
	p = cmd_port(d, chn, num(argv[2]) & 0xff);
	if (!p) {
		P("channelID[%d] is not Supported or not Create.\n", chn);
		return E_REFUSED;
	}
	p->fps_min = num(argv[3]);
	p->fps_min_hundredths = (u8)num(argv[4]);
	return 0;
}

static int cmd_ptsth(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct scl_dev *d = usr;
	struct scl_port *p;
	u32 chn;

	COUNT(5, "scl set PtsThres, channel port ptsmin ptsmax\n");
	chn = num(argv[1]);
	p = cmd_port(d, chn, num(argv[2]) & 0xff);
	if (!p) {
		P("channelID[%d] is not Supported or not Create.\n", chn);
		return E_REFUSED;
	}
	p->pts_min = num(argv[3]) & 0xff;
	p->pts_max = (u8)num(argv[4]);
	return 0;
}

static int cmd_irqmode(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	unsigned long mode = 0;
	u32 s;

	if (argc < 3) {
		P("param err, not support The number of arguments is less than 3 \n");
		return E_PARAM;
	}
	s = num(argv[1]);
	if (kstrtoul(argv[2], 16, &mode))
		mode = simple_strtoul(argv[2], NULL, 16);
	mode &= 0xffff;
	if (!mode || s >= SOURCES) {
		P("param err, not support IrqMode[0x%lx] \n", mode);
		return E_PARAM;
	}
	P("IrqMode[0x%lx] \n", mode);
	irqs[s].q.on = 1;
	irqs[s].q.mode = mode;
	P("MHalVpeSclEnableIrq irqmode 0x%lx, portmode 0x%x, bEn %d \n", mode, irqs[s].q.ports, 1);
	return MHalVpeSclEnableIrq(&irqs[s].q) ? 0 : 3;
}

/* pattern: colour bars in a buffer every frame of the port is overwritten with */
static const u8 bars[8][3] = {
	{ 0xb4, 0x80, 0x80 }, { 0xa2, 0x2c, 0x8e }, { 0x83, 0x9c, 0x2c }, { 0x70, 0x48, 0x3a },
	{ 0x4c, 0xd6, 0xed }, { 0x41, 0x64, 0xd4 }, { 0x23, 0xd4, 0x72 }, { 0x10, 0x80, 0x80 },
};

static void bars_draw(struct scl_port *p, u8 *va)
{
	u32 w = p->pattern_w, h = p->pattern_h, x, y, band, col;
	u32 bw = w >> 3, bh = h >> 3;
	bool nv12 = p->now.fmt == F_NV12;

	for (y = 0; y < h; y++) {
		band = bh && y < bh * 8 ? y / bh : 7;
		for (x = 0, col = 1; x < w; x++) {
			if (x > bw * col) {
				band = (band + 1) % 8;
				col++;
			}
			if (nv12) {
				va[y * w + x] = bars[band][0];
				if (!((x | y) & 1)) {
					va[w * h + w * (y >> 1) + x] = bars[band][1];
					va[w * h + w * (y >> 1) + x + 1] = bars[band][2];
				}
			} else if (p->now.fmt == F_YUYV) {
				va[(y * w + x) * 2] = bars[band][0];
				va[(y * w + x) * 2 + 1] = bars[band][(y * w + x) & 1 ? 2 : 1];
			}
		}
	}
}

static int cmd_pattern(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct scl_dev *d = usr;
	struct scl_port *p;
	u32 chn, port;
	u8 *va;

	if (argc < 6) {
		P("argc %d not enough.\n", argc);
		return E_REFUSED;
	}
	chn = num(argv[1]) & 0xff;
	port = num(argv[2]) & 0xff;
	p = cmd_port(d, chn, port);
	if (!p) {
		P("channelID[%d] PORT[%d] is not Supported or not Create.\n", chn, port);
		return E_REFUSED;
	}
	p->pattern_on = num(argv[3]);
	p->pattern_w = (num(argv[4]) + 1) & ~1;
	p->pattern_h = (num(argv[5]) + 1) & ~1;
	if (p->now.fmt == F_NV12 || p->now.fmt == F_NV21) {
		p->pattern_stride = p->pattern_w;
		p->pattern_size = p->pattern_h * p->pattern_w * 3 >> 1;
	} else {
		p->pattern_stride = (p->pattern_w & 0x7fff) << 1;
		p->pattern_size = p->pattern_h * p->pattern_w * 2;
	}
	if (p->pattern_pa) {
		mi_sys_MMA_Free(p->pattern_pa);
		p->pattern_pa = 0;
	}
	P("channelID[%d] PORT[%d] bClear %d, width %d, height %d\n", chn, port, p->pattern_on, p->pattern_w,
	  p->pattern_h);
	if (p->pattern_on != 1)
		return 0;
	mi_sys_MMA_Alloc("mma_heap_name0", "scl-mhal", p->pattern_size, &p->pattern_pa);
	va = mi_sys_Vmap(p->pattern_pa, p->pattern_size, 0);
	P("pattern addr %llx \n", p->pattern_pa);
	if (va) {
		P("y/uv addr %p, %p \n", va, NULL);
		bars_draw(p, va);
		mi_sys_UnVmap(va);
	}
	return 0;
}

static int cmd_resethw(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct scl_dev *d = usr;
	struct scl_chn *c = argc > 1 ? cmd_chn(d, num(argv[1])) : NULL;

	if (!c) {
		P("channelID[%d] is not Supported or not Create.\n", argc > 1 ? num(argv[1]) : 0);
		return E_REFUSED;
	}
	MHalVpeSclReset(c->inst);
	return 0;
}

static const struct { const char *word; u32 most; cmd_fn fn; } cmds[] = {
	{ "debugmutex", 0, cmd_debugmutex },
	{ "setprecrop", 6, cmd_setprecrop },
	{ "stopchnl", 2, cmd_stopchnl },
	{ "dumptaskfile", 5, cmd_dumptaskfile },
	{ "setatom", 1, cmd_setatom },
	{ "setmirrorflip", 4, cmd_setmirrorflip },
	{ "clearbuf", 4, cmd_clearbuf },
	{ "debuglv", 2, cmd_debuglv },
	{ "enableport", 3, cmd_enableport },
	{ "protectport", 4, cmd_protectport },
	{ "clearbindq", 2, cmd_clearbindq },
	{ "fpsth", 4, cmd_fpsth },
	{ "ptsth", 4, cmd_ptsth },
	{ "irqmode", 2, cmd_irqmode },
	{ "pattern", 5, cmd_pattern },
	{ "resethw", 1, cmd_resethw },
};

void proc_register(struct scl_dev *d)
{
	u32 i;

	for (i = 0; i < ARRAY_SIZE(cmds); i++)
		mi_sys_RegistCommand(cmds[i].word, cmds[i].most, cmds[i].fn, d->sys);
}

/* ---- task dumps: copied into the device's heap at the task, written into files by a thread ---- */

struct dump {
	struct list_head link;
	char name[0x80];
	u64 pa;
	u32 size, dev;
};

static LIST_HEAD(dumps);
static DEFINE_SPINLOCK(dumps_lock);
static struct task_struct *dumper;

/* a copy of a task's buffer, to be written into `name` */
void dump_task_buf(struct scl_chn *c, u64 pa, u32 size, const char *name)
{
	struct scl_dev *d = &devs[c->dev];
	struct dump *e = kzalloc(sizeof(*e), GFP_KERNEL);

	if (!e) {
		pr_err("scl: no memory for a dump\n");
		return;
	}
	strscpy(e->name, name, sizeof(e->name));
	e->size = size;
	e->dev = c->dev;
	if (!d->created || mi_sys_PrivateDevChnHeapAlloc(d->sys, 0, NULL, "mi_scl_dumptaskbuffer", size, &e->pa, 0)) {
		pr_err("scl: no heap for a dump\n");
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
	if (devs[e->dev].created)
		mi_sys_PrivateDevChnHeapFree(devs[e->dev].sys, 0, e->pa);
	kfree(e);
}

static void dump_write(struct dump *e)
{
	struct file *f;
	void *va = mi_sys_Vmap(e->pa, e->size, 0);
	int n;

	if (!va) {
		pr_err("scl: dump %s not mapped\n", e->name);
		return;
	}
	scoped_with_init_fs()
		f = filp_open(e->name, O_RDWR | O_CREAT, 0777);
	if (IS_ERR(f)) {
		pr_err("scl: open %s: %ld\n", e->name, PTR_ERR(f));
	} else {
		n = kernel_write(f, va, e->size, &(loff_t){ 0 });
		if (n != e->size)
			pr_err("scl: write %s: %d\n", e->name, n);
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
	dumper = kthread_run(dump_loop, NULL, "SCL_DumpTaskThread");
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
