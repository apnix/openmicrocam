// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_disp: /proc/mi_modules/mi_disp/mi_disp0 and mi_disp1 (spec §4.13). Reading one prints mi_sys's part, then the
 * device and its layers; writing runs a command, each on the ids in its arguments, whichever file it went to. The
 * commands are diagnostics; they run beside the ioctls, as the vendor's.
 */
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include "disp.h"

static const char *const intf_names[INTFS] = {
	"CVBS", "YPBPR", "VGA", "BT656", "BT1120", "HDMI", "LCD", "BT656_H", "BT656_L", "TTL", "MIPI_DSI", "TTL_SPI",
	"SRGB", "MCU", "MCU_NOFLM",
};

static const char *const timing_names[T_USER + 1] = {
	"PAL", "NTSC", "960H_PAL", "960H_NTSC", "480i60", "576i50", "480P60", "576P50", "720P50", "720P60",
	"1080P24", "1080P25", "1080P30", "1080I50", "1080I60", "1080P50", "1080P60", "640x480P60", "800x600P60",
	"1024x768P60", "1280x1024P60", "1366x768P60", "1440x900P60", "1280x800P60", "1680x1050P60", "1920x2160P30",
	"1600x1200P60", "1920x1200P60", "2560x1440P30", "2560x1440P50", "2560x1440P60", "2560x1600P60",
	"3840x2160P25", "3840x2160P30", "3840x2160P60", "1920x1080P59.94", "1920x1080P29.97", "1280x720P59.94",
	"1280x720P29.97", "3840x2160P2997", "user",
};

static const char *pixel_name(u32 f)
{
	static const char *const names[] = {
		"yuv422_yuyv", "argb888", "abgr888", NULL, "rgb565", "argb1555", NULL, "i2", "i4", "i8",
		"semiplanar_422", "semiplanar_420",
	};

	return f < ARRAY_SIZE(names) && names[f] ? names[f] : "UNKNOWN";
}

static const char *pick(const char *const *t, u32 n, u32 i)
{
	return i < n ? t[i] : "UNKNOWN";
}

/* ---- reading ---- */

static int show_dev(struct dbg h, u32 dd, void *usr)
{
	static const char *const csc_cols[] = {
		"Interface", "DevTiming", "CscMatrix", "Luma", "Contrast", "Hue", "Saturation", "Sharpness", "Gain",
	};
	struct disp_dev *d;
	u32 i, k;

	if (dd >= DEVS)
		return BAD;
	d = &devs[dd];
	h.print(h, "============================== disp dev%d info ================================\n", dd);
	h.print(h, "%10s%15s%15s%15s\n", "DevStatus", "IrqNum", "IrqCnt", "BgColor");
	h.print(h, "%10d", d->enabled);
	h.print(h, "%15d", d->irq);
	h.print(h, "%15d", d->vsyncs);
	h.print(h, "%15x\n", d->bg);
	for (i = 0; i < INTFS; i++) {
		if (!(d->intfs & BIT(i)))
			continue;
		h.print(h, "%10s%15s%15s%15s%15s%15s%15s%15s%15s\n", csc_cols[0], csc_cols[1], csc_cols[2], csc_cols[3],
			csc_cols[4], csc_cols[5], csc_cols[6], csc_cols[7], csc_cols[8]);
		h.print(h, "%10s", intf_names[i]);
		h.print(h, "%15s", pick(timing_names, T_USER + 1, d->timing));
		for (k = 0; k < 5; k++)
			h.print(h, "%15d", d->csc[i][k]);
		h.print(h, "%15d", d->sharp[i]);
		h.print(h, "%15d\n", d->gain[i]);
	}
	return 0;
}

static const char *const rotate_names[] = { "NONE", "rotate_90", "rotate_180", "rotate_270" };
static const char *const sync_names[] = { "Invalid", "CheckPts", "FreeRun" };

/* the ports shown: those with an instance and enabled; some columns as signed 16-bit values, as the vendor's */
static void show_layer(struct dbg h, struct layer *y)
{
	struct port *q;
	u32 p;

	h.print(h, "========================================== disp layer[%d] Info =======================================\n",
		y->id);
	h.print(h, "%10s%15s%15s%15s\n", "LayerId", "BindedDevID", "LayerWidth", "LayerHeight");
	if (y->enabled) {
		h.print(h, "%10d", y->id);
		h.print(h, "%15d", y->dev_id);
		h.print(h, "%15d", y->w);
		h.print(h, "%15d\n", y->h);
	}
	h.print(h, "%10s%15s%15s%15s%15s\n", "LayerId", "LayDispWidth", "LayDispHeight", "Toleration", "rotatemode");
	if (y->enabled) {
		h.print(h, "%10d", y->id);
		h.print(h, "%15d", y->win.w);
		h.print(h, "%15d", y->win.h);
		h.print(h, "%15d", y->tolerance);
		h.print(h, "%15s\n", pick(rotate_names, 4, y->rotate));
	}
	h.print(h, "%10s%10s%10s%10s%10s%10s%10s%10s%10s%10s%10s%10s%10s\n", "PortId", "enable", "CurStatus", "src_w",
		"src_h", "crop_x", "crop_y", "crop_w", "crop_h", "show_x", "show_y", "show_w", "show_h");
	for (p = 0; p < PORTS; p++) {
		q = &y->ports[p];
		if (!q->inst || !q->enabled)
			continue;
		h.print(h, "%10d", p);
		h.print(h, "%10d", q->enabled);
		h.print(h, "%10d", q->status);
		h.print(h, "%10d", (s16)q->src_w);
		h.print(h, "%10d", q->src_h);
		h.print(h, "%10d", (s16)q->crop.x);
		h.print(h, "%10d", q->crop.y);
		h.print(h, "%10d", (s16)q->crop.w);
		h.print(h, "%10d", q->crop.h);
		h.print(h, "%10d", (s16)q->win.x);
		h.print(h, "%10d", q->win.y);
		h.print(h, "%10d", (s16)q->win.w);
		h.print(h, "%10d\n", q->win.h);
	}
	h.print(h, "%10s%15s%15s%15s%15s%15s%15s%15s%15s\n", "PortId", "RecvBufCnt", "RecvBuf_W", "RecvBuf_H",
		"Content_W", "Content_H", "RecvBufStride", "PixFmt", "syncmode");
	for (p = 0; p < PORTS; p++) {
		q = &y->ports[p];
		if (!q->inst || !q->enabled)
			continue;
		h.print(h, "%10d", p);
		h.print(h, "%15d", q->recv_n);
		h.print(h, "%15d", q->recv_w);
		h.print(h, "%15d", q->recv_h);
		h.print(h, "%15d", q->content_w);
		h.print(h, "%15d", q->content_h);
		h.print(h, "%15d", q->recv_stride);
		h.print(h, "%15s", pixel_name(q->recv_fmt));
		h.print(h, "%15s\n", pick(sync_names, 3, q->sync));
	}
	h.print(h, "%10s%15s%15s%15s%15s%15s\n", "PortId", "OnScreenTask", "FiredTask", "StepTaskCnt", "bClearAllTask",
		"fps");
	for (p = 0; p < PORTS; p++) {
		q = &y->ports[p];
		if (!q->inst || !q->enabled)
			continue;
		h.print(h, "%10d", p);
		h.print(h, "%15p", q->shown);
		h.print(h, "%15p", q->pending);
		h.print(h, "%15d", q->steps);
		h.print(h, "%15d", q->clearing);
		h.print(h, "%15d\n", q->fps);
	}
}

static int show_ports(struct dbg h, u32 dd, void *usr)
{
	struct layer *y;

	if (dd >= DEVS)
		return BAD;
	list_for_each_entry(y, &devs[dd].layers, node)
		show_layer(h, y);
	return 0;
}

static int show_nothing(struct dbg h, u32 dd, void *usr)
{
	return 0;
}

static int help(struct dbg h, u32 dd, void *usr)
{
	static const char *const lines[] = {
		"CatModuleInfo: cat /proc/mi_modules/mi_disp/mi_disp%d\n",
		"GetCapFrame: echo getcapframe [devid] [layerid] [path] > /proc/mi_modules/mi_disp/mi_disp%d\n",
		"CheckFramePts: echo checkframepts [layeid] [portid] [ON/OFF] > /proc/mi_modules/mi_disp/mi_disp%d\n",
		"Dumpframe: echo dumpframe [layerid] [portid] [path] > /proc/mi_modules/mi_disp/mi_disp%d\n",
		"StopGetBuff: echo stopgetbuff [layerid] [portid] [ON/OFF] > /proc/mi_modules/mi_disp/mi_disp%d\n",
		"SetBgcolor: echo bgcolor [devid] [value] > /proc/mi_modules/mi_disp/mi_disp%d\n",
		"SetCsc: echo csc [devid] [CscMatrix] [Contrast] [Hue] [Luma] [Saturation] [Sharpness] [Gain] > /proc/mi_modules/mi_disp/mi_disp%d\n",
		"setcolortemp: echo colortemp [devid] [BlueOffset] [GreenOffset] [RedOffset] [BlueColor] [GreenColor] [RedColor] > /proc/mi_modules/mi_disp/mi_disp%d\n",
		"setrotatemode: echo rotate [layerid] [0/1/2] > /proc/mi_modules/mi_disp/mi_disp%d\n",
		"setcrop: echo crop [layerid] [portid] [x] [y] [width] [height] > /proc/mi_modules/mi_disp/mi_disp%d\n",
		"hideport: echo hide [layerid] [portid] > /proc/mi_modules/mi_disp/mi_disp%d\n",
		"showport: echo show [layerid] [portid] > /proc/mi_modules/mi_disp/mi_disp%d\n",
		"pauseport: echo pause [layerid] [portid] > /proc/mi_modules/mi_disp/mi_disp%d\n",
		"resumeport: echo resume [layerid] [portid] > /proc/mi_modules/mi_disp/mi_disp%d\n",
		"stepport: echo step [layerid] [portid] > /proc/mi_modules/mi_disp/mi_disp%d\n",
		"clearport: echo clear [layerid] [portid] > /proc/mi_modules/mi_disp/mi_disp%d\n",
	};
	u32 i;

	for (i = 0; i < ARRAY_SIZE(lines); i++)
		h.print(h, lines[i], dd);
	return 0;
}

struct dumps disp_dumps = { show_dev, show_nothing, show_ports, show_nothing, help };

/* ---- the commands ---- */

static u32 num(const char *s)
{
	return simple_strtoul(s, NULL, 10);
}

static int too_few(struct dbg h, u32 argc)
{
	h.print(h, "Unsupport command count: %d.\n", argc);
	return BAD;
}

/* a layer and a port from the first two arguments */
static bool layer_port(char **argv, u32 *l, u32 *p)
{
	*l = num(argv[1]) & 0xff;
	*p = num(argv[2]) & 0xff;
	return *l < LAYERS && *p < PORTS;
}

/* the layer's size of memory written to a file, never filled: no capture is made, as the vendor's. Differs: a layer
 * of no size is refused, where the vendor's asks mi_sys for 0 bytes, which oopses it; the buffer and its mapping are
 * freed afterwards, which the vendor's does not */
static int cmd_capture(struct dbg h, u32 dd, u32 argc, char **argv, void *usr)
{
	struct layer *y;
	struct file *f;
	loff_t pos = 0;
	void *va;
	u64 pa;
	u32 l, size;

	if (argc < 4)
		return BAD;
	l = num(argv[2]) & 0xff;
	if (l >= LAYERS)
		return BAD;
	h.print(h, "DeviceID(%d), LayerID(%d), FilePath(%s)\r\n", num(argv[1]) & 0xff, l, argv[3]);
	y = &layers[l];
	size = y->w * y->h * 2;
	if (!size || mi_sys_MMA_Alloc(NULL, "disp-screenLayer", size, &pa))
		return BAD;
	va = mi_sys_Vmap(pa, size, 0);
	if (!va) {
		mi_sys_MMA_Free(pa);
		return BAD;
	}
	f = filp_open(argv[3], O_RDWR | O_CREAT, 0644);
	if (!IS_ERR(f)) {
		kernel_write(f, va, size, &pos);
		filp_close(f, NULL);
	}
	mi_sys_UnVmap(va);
	mi_sys_MMA_Free(pa);
	return IS_ERR(f) ? BAD : 0;
}

static int cmd_check_pts(struct dbg h, u32 dd, u32 argc, char **argv, void *usr)
{
	struct port *q;
	u32 l, p;

	if (argc < 4)
		return too_few(h, argc);
	if (!layer_port(argv, &l, &p))
		return BAD;
	q = &layers[l].ports[p];
	if (!q->enabled)
		return BAD;
	if (!strcmp(argv[3], "ON") && !q->check_pts) {
		q->check_pts = true;
		q->pts_n = 0;
		h.print(h, "LayerID %d PortID %d bCheckFramePts %d \r\n", l, p, 1);
	} else if (!strcmp(argv[3], "OFF") && q->check_pts) {
		q->check_pts = false;
		h.print(h, "LayerID %d PortID %d bCheckFramePts %d \r\n", l, p, 0);
	}
	return 0;
}

/* differs: a directory whose file name would not fit the name's buffer is refused, the dump not armed; the vendor's
 * copies it whole over the port's fields after it */
static int cmd_dump(struct dbg h, u32 dd, u32 argc, char **argv, void *usr)
{
	struct port *q;
	u32 l, p;

	if (argc < 4)
		return too_few(h, argc);
	if (!layer_port(argv, &l, &p))
		return BAD;
	if (snprintf(NULL, 0, DUMP_NAME, argv[3], l, p, UINT_MAX, UINT_MAX) >= DUMP_PATH) {
		h.print(h, "dumpframe: directory too long: %s\n", argv[3]);
		return BAD;
	}
	q = &layers[l].ports[p];
	strcpy(q->dump_dir, argv[3]);
	q->dump_next = true;
	h.print(h, "dumpframe layerid:%d portid:%d\n", l, p);
	return 0;
}

/* stop letting the frame on screen go, or let it go again */
static int cmd_hold(struct dbg h, u32 dd, u32 argc, char **argv, void *usr)
{
	struct port *q;
	u32 l, p;
	char *w;

	if (argc < 4)
		return too_few(h, argc);
	if (!layer_port(argv, &l, &p))
		return BAD;
	q = &layers[l].ports[p];
	w = argv[3];
	if ((!strcmp(w, "ON") || !strcmp(w, "on") || !strcmp(w, "1")) && !q->hold) {
		q->hold = true;
		h.print(h, "layerid:%d portid:%d bStopGetInBuf:%d\n", l, p, 1);
	}
	if ((!strcmp(w, "OFF") || !strcmp(w, "off") || !strcmp(w, "0")) && q->hold) {
		q->hold = false;
		h.print(h, "layerid:%d portid:%d bStopGetInBuf:%d\n", l, p, 0);
	}
	return 0;
}

static int cmd_bg(struct dbg h, u32 dd, u32 argc, char **argv, void *usr)
{
	u32 d, v;

	if (argc < 3)
		return BAD;
	d = num(argv[1]);
	v = num(argv[2]);
	if (d >= DEVS || !devs[d].ctx || MHAL_DISP_DeviceSetBackGroundColor(devs[d].ctx, v) != MHAL_OK)
		return BAD;
	devs[d].bg = v;
	return 0;
}

/* the same values to each of HDMI, LCD (bit 6 only) and VGA the device has: Contrast, Hue, Luma, Saturation and
 * Sharpness, and VGA's Gain */
static int cmd_csc(struct dbg h, u32 dd, u32 argc, char **argv, void *usr)
{
#define CSC_SET "set csc eCscMatrix:%d u32Contrast:%d u32Hue:%d u32Luma:%d u32Saturation:%d u32Sharpness:%d"
	u32 d, p[7] = { };

	if (argc < 9)
		return BAD;
	d = num(argv[1]);
	if (d >= DEVS)
		return BAD;
	/* p: matrix, luma, contrast, hue, saturation, then gain and sharpness (VGA, HDMI) or sharpness (LCD) */
	if (devs[d].intfs & BIT(5)) {
		if (disp_get_hdmi(d, p))
			return BAD;
		p[0] = num(argv[2]);
		p[2] = num(argv[3]);
		p[3] = num(argv[4]);
		p[1] = num(argv[5]);
		p[4] = num(argv[6]);
		p[6] = num(argv[7]);
		if (disp_set_hdmi(d, p))
			return BAD;
		h.print(h, CSC_SET "\n", p[0], p[2], p[3], p[1], p[4], p[6]);
	}
	if (devs[d].intfs & BIT(6)) {
		if (disp_get_lcd(d, p))
			return BAD;
		p[0] = num(argv[2]);
		p[2] = num(argv[3]);
		p[3] = num(argv[4]);
		p[1] = num(argv[5]);
		p[4] = num(argv[6]);
		p[5] = num(argv[7]);
		if (disp_set_lcd(d, p))
			return BAD;
		h.print(h, CSC_SET "\n", p[0], p[2], p[3], p[1], p[4], p[5]);
	}
	if (!(devs[d].intfs & BIT(2)))
		return 0;
	if (disp_get_vga(d, p))
		return BAD;
	p[0] = num(argv[2]);
	p[2] = num(argv[3]);
	p[3] = num(argv[4]);
	p[1] = num(argv[5]);
	p[4] = num(argv[6]);
	p[6] = num(argv[7]);
	p[5] = num(argv[8]);
	if (disp_set_vga(d, p))
		return BAD;
	h.print(h, CSC_SET " u32Gain:%d\n", p[0], p[2], p[3], p[1], p[4], p[6], p[5]);
	return 0;
}

/* the arguments blue, green, red offset, then blue, green, red colour, into the red-first record */
static int cmd_temp(struct dbg h, u32 dd, u32 argc, char **argv, void *usr)
{
	u16 t[6];
	u32 d;

	if (argc < 8) {
		too_few(h, argc);
		h.print(h, "please set dev[0], BGR-offset[1,2,3], BGR-Color[4,5,6]\n");
		return BAD;
	}
	d = num(argv[1]) & 0xff;
	if (d >= DEVS)
		return BAD;
	t[2] = num(argv[2]);
	t[1] = num(argv[3]);
	t[0] = num(argv[4]);
	t[5] = num(argv[5]);
	t[4] = num(argv[6]);
	t[3] = num(argv[7]);
	h.print(h, "Dev %d, BGR offset(%d,%d,%d), BGR Color(%d,%d,%d)!!!\n", d, t[2], t[1], t[0], t[5], t[4], t[3]);
	disp_set_temp(d, t);
	return 0;
}

/* 1 is 90°, 2 is 270°, anything else none: 180° cannot be set here */
static int cmd_rotate(struct dbg h, u32 dd, u32 argc, char **argv, void *usr)
{
	u32 l, mode;

	if (argc < 3)
		return too_few(h, argc);
	l = num(argv[1]) & 0xff;
	if (l >= LAYERS)
		return BAD;
	mode = num(argv[2]);
	mode = mode == 1 ? 1 : mode == 2 ? 3 : 0;
	if (disp_rotate_mode(l, mode)) {
		h.print(h, "layer:%d setrotatemode failed\n", l);
		return BAD;
	}
	h.print(h, "layer:%d setrotatemode:%d\n", l, mode);
	return 0;
}

static int cmd_crop(struct dbg h, u32 dd, u32 argc, char **argv, void *usr)
{
	struct win16 c;
	u32 l, p;

	if (argc < 7)
		return too_few(h, argc);
	if (!layer_port(argv, &l, &p))
		return BAD;
	c = (struct win16){ num(argv[3]), num(argv[4]), num(argv[5]), num(argv[6]) };
	if (disp_zoom(l, p, &c)) {
		h.print(h, "layer:%d port:%d setcropwin failed\n", l, p);
		return BAD;
	}
	h.print(h, "layer:%d port:%d setcropwin:(%d,%d,%d,%d)\n", l, p, c.x, c.y, c.w, c.h);
	return 0;
}

/* hide, show, pause, resume, step: the port's answer is not passed on */
static int port_cmd(struct dbg h, u32 argc, char **argv, u32 status)
{
	u32 l, p;

	if (argc < 3)
		return too_few(h, argc);
	if (!layer_port(argv, &l, &p))
		return BAD;
	disp_port_status(l, p, status);
	return 0;
}

static int cmd_hide(struct dbg h, u32 dd, u32 argc, char **argv, void *usr)
{
	return port_cmd(h, argc, argv, 6);
}

static int cmd_show(struct dbg h, u32 dd, u32 argc, char **argv, void *usr)
{
	return port_cmd(h, argc, argv, 5);
}

static int cmd_pause(struct dbg h, u32 dd, u32 argc, char **argv, void *usr)
{
	return port_cmd(h, argc, argv, 1);
}

static int cmd_resume(struct dbg h, u32 dd, u32 argc, char **argv, void *usr)
{
	return port_cmd(h, argc, argv, 2);
}

static int cmd_step(struct dbg h, u32 dd, u32 argc, char **argv, void *usr)
{
	return port_cmd(h, argc, argv, 3);
}

/* `clear all 1` disables, `clear all <other>` enables every port of every layer; `clear l p` only flags the port */
static int cmd_clear(struct dbg h, u32 dd, u32 argc, char **argv, void *usr)
{
	u32 l, p;

	if (argc < 3)
		return too_few(h, argc);
	if (!strcmp(argv[1], "all") || !strcmp(argv[1], "ALL")) {
		bool off = !strcmp(argv[2], "1");

		h.print(h, off ? "disable all layer port\n" : "enable all layer port\n");
		for (l = 0; l < LAYERS; l++)
			for (p = 0; p < PORTS; p++)
				if (off)
					disp_disable_port(l, p);
				else
					disp_enable_port(l, p);
		return 0;
	}
	if (!layer_port(argv, &l, &p))
		return BAD;
	h.print(h, "clear buff layerid:%d portid:%d\n", l, p);
	disp_clear_port(l, p, 0);
	return 0;
}

/* written as it is, without the ioctl's «port enabled» check */
static int cmd_sync(struct dbg h, u32 dd, u32 argc, char **argv, void *usr)
{
	static const char *const names[] = { "Invalid", "CheckPts", "FreeRun" };
	u32 l, p, mode;

	if (argc < 4)
		return too_few(h, argc);
	if (!layer_port(argv, &l, &p))
		return BAD;
	mode = !strcmp(argv[3], "0") ? 2 : !strcmp(argv[3], "1") ? 1 : 0;
	layers[l].ports[p].sync = mode;
	h.print(h, "layer[%d] port[%d] sync mode[%s]\n", l, p, names[mode]);
	return 0;
}

/* on: the per-port counters printed, then each flip, release, drop and CMDQ kick logged */
static int cmd_trace(struct dbg h, u32 dd, u32 argc, char **argv, void *usr)
{
	struct port *q;
	u32 l, p;

	if (!tracing) {
		h.print(h, "------------------------trace disp task start---------------------\n");
		h.print(h, "%15s%15s%15s%15s%15s%15s\n", "layer", "port", "enqueuetask", "finishtask", "droptask",
			"rewindtask");
		for (l = 0; l < LAYERS; l++)
			for (p = 0; p < PORTS; p++) {
				q = &layers[l].ports[p];
				h.print(h, "%15d%15d%15d%15d%15d%15d\n", l, p, q->enqueued, q->released, q->dropped,
					q->refreshed);
			}
		h.print(h, "------------------------trace disp task end-----------------------\n");
	}
	tracing = !tracing;
	h.print(h, "disp trace:%s\n", tracing ? "on" : "off");
	return 0;
}

void proc_commands(void *sys)
{
	static const struct { const char *word; u32 most; cmd_fn fn; } cmds[] = {
		{ "getcapframe", 3, cmd_capture }, { "checkframepts", 3, cmd_check_pts }, { "dumpframe", 3, cmd_dump },
		{ "stopgetbuff", 3, cmd_hold }, { "bgcolor", 2, cmd_bg }, { "csc", 8, cmd_csc },
		{ "colortemp", 7, cmd_temp }, { "rotate", 2, cmd_rotate }, { "crop", 6, cmd_crop },
		{ "hide", 2, cmd_hide }, { "show", 2, cmd_show }, { "pause", 2, cmd_pause }, { "resume", 2, cmd_resume },
		{ "step", 2, cmd_step }, { "clear", 2, cmd_clear }, { "syncmode", 3, cmd_sync }, { "trace", 1, cmd_trace },
	};
	u32 i;

	for (i = 0; i < ARRAY_SIZE(cmds); i++)
		mi_sys_RegistCommand(cmds[i].word, cmds[i].most, cmds[i].fn, sys);
}
