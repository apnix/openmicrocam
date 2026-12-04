/* SPDX-License-Identifier: MIT-0 */
/*
 * vdispcalls: the calls of /dev/mi_vdisp through the vendor's libmi_vdisp, for vdispcompare.py — the control calls
 * over their checks and error codes, the procfs view and commands, then three output frames composed from two
 * normal channels and an overlay (the pictures written through mi_sys's input-port buffers, the frames read from
 * the output port), each frame's planes summed region by region; after a third channel is enabled and disabled, a
 * frame chn 1 misses, with the input dump of chn 0 and the output dump named for device 1; with OURS=1 also a frame
 * after StopDev / StartDev that a channel misses (the stock module's tick does not come back: its output waits). One line a call:
 * «<name>: rc=<answer> …».
 * usage (through ctester.sh): [OURS=1] vdispcalls [fmt]     fmt 11 NV12 (the default) or 0 YUYV
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include "mi.h"

typedef struct { uint32_t bg, fmt; uint64_t pts; uint32_t rate, w, h, rsv; } out_attr;
typedef struct { uint32_t x, y, w, h, free_run; } chn_attr;

int MI_VDISP_Init(void);
int MI_VDISP_Exit(void);
int MI_VDISP_OpenDevice(uint32_t dev);
int MI_VDISP_CloseDevice(uint32_t dev);
int MI_VDISP_SetOutputPortAttr(uint32_t dev, uint32_t port, out_attr *a);
int MI_VDISP_GetOutputPortAttr(uint32_t dev, uint32_t port, out_attr *a);
int MI_VDISP_SetInputChannelAttr(uint32_t dev, uint32_t chn, chn_attr *a);
int MI_VDISP_GetInputChannelAttr(uint32_t dev, uint32_t chn, chn_attr *a);
int MI_VDISP_EnableInputChannel(uint32_t dev, uint32_t chn);
int MI_VDISP_DisableInputChannel(uint32_t dev, uint32_t chn);
int MI_VDISP_StartDev(uint32_t dev);
int MI_VDISP_StopDev(uint32_t dev);

#define MOD_VDISP 14
#define W 640
#define H 480
#define BG 0x00ff8040u
static uint32_t fmt = 11;

static void line(const char *name, int rc)
{
	printf("%s: rc=%08x\n", name, (unsigned)rc);
}

static void out_line(const char *name, int rc, out_attr *a)
{
	printf("%s: rc=%08x bg=%08x fmt=%u pts=%llu rate=%u %ux%u\n", name, (unsigned)rc, a->bg, a->fmt,
	       (unsigned long long)a->pts, a->rate, a->w, a->h);
}

static void chn_line(const char *name, int rc, chn_attr *a)
{
	printf("%s: rc=%08x %u,%u %ux%u free=%u\n", name, (unsigned)rc, a->x, a->y, a->w, a->h, a->free_run);
}

/* the device's own tables in its procfs file (mi_sys's around them are mi_sys's): each header and the rows after it */
static void proc_view(const char *tag)
{
	static const struct { const char *head; int rows; } part[] = {
		{ "DevStatus", 1 }, { "PortID", 20 }, { "Inited", 1 },
	};
	char buf[512];
	FILE *f = fopen("/proc/mi_modules/mi_vdisp/mi_vdisp0", "r");
	int n = 0, left = 0;

	if (!f) {
		printf("%s proc: rc=ffffffff no file\n", tag);
		return;
	}
	while (fgets(buf, sizeof buf, f)) {
		buf[strcspn(buf, "\n")] = 0;
		int head = 0;

		for (unsigned i = 0; i < sizeof part / sizeof part[0]; i++)
			if (strstr(buf, part[i].head)) {
				left = part[i].rows;
				head = 1;
			}
		if (head || left-- > 0)
			printf("%s proc line %02d: rc=00000000 %s\n", tag, n++, buf);
	}
	fclose(f);
}

static void proc_cmd(const char *cmd)
{
	FILE *f = fopen("/proc/mi_modules/mi_vdisp/mi_vdisp0", "w");

	if (!f) {
		printf("proc cmd «%s»: rc=ffffffff\n", cmd);
		return;
	}
	fprintf(f, "%s\n", cmd);
	fclose(f);
	printf("proc cmd «%s»: rc=00000000\n", cmd);
}

static void controls(void)
{
	out_attr o = { BG, fmt, 1000, 30, W, H, 0 }, g;
	chn_attr c, cg;

	line("open before init", MI_VDISP_OpenDevice(0));
	line("init", MI_VDISP_Init());
	line("init again", MI_VDISP_Init());
	line("open dev 4", MI_VDISP_OpenDevice(4));
	line("close dev 1 never opened", MI_VDISP_CloseDevice(1));
	line("stop dev 1 never opened", MI_VDISP_StopDev(1));
	line("start dev 1 never opened", MI_VDISP_StartDev(1));
	line("enable dev 1 never opened", MI_VDISP_EnableInputChannel(1, 0));
	line("disable dev 1 never opened", MI_VDISP_DisableInputChannel(1, 0));
	c = (chn_attr){ 0, 0, 64, 64, 0 };
	line("set chn dev 1 never opened", MI_VDISP_SetInputChannelAttr(1, 0, &c));
	line("set out dev 1 never opened", MI_VDISP_SetOutputPortAttr(1, 0, &o));
	line("open dev 0", MI_VDISP_OpenDevice(0));
	line("open dev 0 again", MI_VDISP_OpenDevice(0));
	memset(&g, 0, sizeof g);
	out_line("get out unset", MI_VDISP_GetOutputPortAttr(0, 0, &g), &g);
	line("start without out", MI_VDISP_StartDev(0));
	memset(&cg, 0, sizeof cg);
	chn_line("get chn unset", MI_VDISP_GetInputChannelAttr(0, 3, &cg), &cg);
	line("enable chn unset", MI_VDISP_EnableInputChannel(0, 3));
	line("set out port 1", MI_VDISP_SetOutputPortAttr(0, 1, &o));
	o.fmt = 5;
	line("set out format 5", MI_VDISP_SetOutputPortAttr(0, 0, &o));
	o.fmt = fmt;
	o.w = W + 1;
	line("set out odd width", MI_VDISP_SetOutputPortAttr(0, 0, &o));
	o.w = W;
	o.h = H + 1;
	line("set out odd height", MI_VDISP_SetOutputPortAttr(0, 0, &o));
	o.h = H;
	/* channels before the output exists: only the parity is checked */
	c = (chn_attr){ 2000, 2000, 64, 64, 0 };
	line("set chn 5 outside, no output yet", MI_VDISP_SetInputChannelAttr(0, 5, &c));
	line("set out", MI_VDISP_SetOutputPortAttr(0, 0, &o));
	memset(&g, 0, sizeof g);
	out_line("get out", MI_VDISP_GetOutputPortAttr(0, 0, &g), &g);
	out_line("get out port 1", MI_VDISP_GetOutputPortAttr(0, 1, &g), &g);
	c = (chn_attr){ 0, 0, 64, 64, 0 };
	line("set chn 20", MI_VDISP_SetInputChannelAttr(0, 20, &c));
	chn_line("get chn 20", MI_VDISP_GetInputChannelAttr(0, 20, &cg), &cg);
	line("enable chn 20", MI_VDISP_EnableInputChannel(0, 20));
	c = (chn_attr){ W - 32, 0, 64, 64, 0 };
	line("set chn outside", MI_VDISP_SetInputChannelAttr(0, 0, &c));
	c = (chn_attr){ 0, 0, 0, 64, 0 };
	line("set chn zero width", MI_VDISP_SetInputChannelAttr(0, 0, &c));
	c = (chn_attr){ 1, 0, 64, 64, 0 };
	line("set chn odd x", MI_VDISP_SetInputChannelAttr(0, 0, &c));
	c = (chn_attr){ 0, 1, 64, 64, 0 };
	line("set chn odd y", MI_VDISP_SetInputChannelAttr(0, 0, &c));
	c = (chn_attr){ 0, 0, 64, 63, 0 };
	line("set chn odd height", MI_VDISP_SetInputChannelAttr(0, 0, &c));
	c = (chn_attr){ 2000, 0, 64, 64, 0 };
	line("set overlay outside", MI_VDISP_SetInputChannelAttr(0, 17, &c));
	c = (chn_attr){ 0, 0, 320, 240, 0 };
	line("set chn 0", MI_VDISP_SetInputChannelAttr(0, 0, &c));
	chn_line("get chn 0", MI_VDISP_GetInputChannelAttr(0, 0, &cg), &cg);
	c = (chn_attr){ 160, 120, 320, 240, 1 };
	line("set chn 2 over chn 0, chn 0 off", MI_VDISP_SetInputChannelAttr(0, 2, &c));
	line("enable chn 0", MI_VDISP_EnableInputChannel(0, 0));
	line("enable chn 0 again", MI_VDISP_EnableInputChannel(0, 0));
	line("enable chn 2 over chn 0", MI_VDISP_EnableInputChannel(0, 2));
	line("set chn 2 over chn 0, chn 0 on", MI_VDISP_SetInputChannelAttr(0, 2, &c));
	o.w = 256;
	line("set out smaller than chn 0", MI_VDISP_SetOutputPortAttr(0, 0, &o));
	o.w = W;
	line("close with chn 0 on", MI_VDISP_CloseDevice(0));
	line("enable chn 0 after the close", MI_VDISP_EnableInputChannel(0, 0));
	line("start after the close", MI_VDISP_StartDev(0));
	line("stop", MI_VDISP_StopDev(0));
	line("stop again", MI_VDISP_StopDev(0));
	line("disable chn 0", MI_VDISP_DisableInputChannel(0, 0));
	line("disable chn 0 again", MI_VDISP_DisableInputChannel(0, 0));
	line("disable chn 9 never set", MI_VDISP_DisableInputChannel(0, 9));
	chn_line("get chn 0 off", MI_VDISP_GetInputChannelAttr(0, 0, &cg), &cg);
	proc_view("controls");
	line("close", MI_VDISP_CloseDevice(0));
	line("close again", MI_VDISP_CloseDevice(0));
	chn_line("get chn 0 after the close", MI_VDISP_GetInputChannelAttr(0, 0, &cg), &cg);
	out_line("get out after the close", MI_VDISP_GetOutputPortAttr(0, 0, &g), &g);
	line("exit", MI_VDISP_Exit());
	line("exit again", MI_VDISP_Exit());
	line("open after exit", MI_VDISP_OpenDevice(0));
}

/* ---- frames ---- */

static uint32_t crc(const uint8_t *p, uint32_t n, uint32_t c)
{
	while (n--) {
		c ^= *p++;
		for (int k = 0; k < 8; k++)
			c = c >> 1 ^ (0xedb88320u & -(c & 1));
	}
	return c;
}

static void *map(MI_PHY pa, uint32_t len, uint32_t *off)
{
	void *va = NULL;

	*off = pa & 0xfff;
	if (MI_SYS_Mmap(pa - *off, (len + *off + 0xfff) & ~0xfffu, &va, 0))
		return NULL;
	return (uint8_t *)va + *off;
}

static void unmap(void *va, uint32_t len, uint32_t off)
{
	MI_SYS_Munmap((uint8_t *)va - off, (len + off + 0xfff) & ~0xfffu);
}

/* a w × h picture of value v (luma) and v ^ 0x55 (chroma) in the buffer */
static void paint(MI_SYS_BufInfo_t *b, uint8_t v)
{
	MI_SYS_FrameData_t *f = &b->stFrameData;
	uint32_t rows = f->u16Height, w = f->u16Width, off, p;

	if (!f->phyAddr[0])
		return;

	for (p = 0; p < (fmt == 11 ? 2u : 1u); p++) {
		uint32_t n = (p ? rows / 2 : rows), bytes = fmt == 11 ? w : 2 * w, len = f->u32Stride[p] * n;
		uint8_t *va = map(f->phyAddr[p], len, &off);

		if (!va) {
			printf("paint: map failed\n");
			return;
		}
		for (uint32_t y = 0; y < n; y++)
			memset(va + y * f->u32Stride[p], p ? v ^ 0x55 : v, bytes);
		MI_SYS_FlushInvCache(va, len);
		unmap(va, len, off);
	}
}

static int get_in(uint32_t chn, uint32_t w, uint32_t h, uint64_t pts, MI_SYS_BufInfo_t *b, MI_SYS_BUF_HANDLE *hd)
{
	MI_SYS_ChnPort_t cp = { MOD_VDISP, 0, chn, 0 };
	MI_SYS_BufConf_t conf;

	memset(&conf, 0, sizeof conf);
	conf.eBufType = E_MI_SYS_BUFDATA_FRAME;
	conf.u64TargetPts = pts;
	conf.stFrameCfg.u16Width = w;
	conf.stFrameCfg.u16Height = h;
	conf.stFrameCfg.eFormat = fmt;
	memset(b, 0, sizeof *b);
	int rc = MI_SYS_ChnInputPortGetBufPa(&cp, &conf, b, hd, 1000);

	/* a refused get can leave the stock module's bytes in *b: no place to paint then */
	if (rc)
		memset(b, 0, sizeof *b);
	return rc;
}

/*
 * The frames the output holds now: called once a new frame's first place is taken, so what is held are the frames
 * ours finished at their deadlines while the scenario wrote nothing; the stock module
 * holds none.
 */
static void drain(void)
{
	MI_SYS_ChnPort_t cp = { MOD_VDISP, 0, 0, 0 };
	MI_SYS_BufInfo_t b;
	MI_SYS_BUF_HANDLE hd;

	while (!MI_SYS_ChnOutputPortGetBufPa(&cp, &b, &hd))
		MI_SYS_ChnOutputPortPutBufPa(hd);
}

static char last_sums[128];

/* the frame's planes summed: the whole, and the four rectangles the scenario writes */
static void read_frame(const char *name)
{
	static const struct { const char *what; uint32_t x, y, w, h; } part[] = {
		{ "chn0", 0, 0, 320, 240 }, { "chn1", 320, 240, 320, 240 }, { "overlay", 400, 40, 64, 64 },
		{ "rest", 0, 240, 320, 240 },
	};
	MI_SYS_ChnPort_t cp = { MOD_VDISP, 0, 0, 0 };
	MI_SYS_BufInfo_t b;
	MI_SYS_BUF_HANDLE hd;
	int rc = -1, i;

	for (i = 0; i < 100 && rc; i++) {
		rc = MI_SYS_ChnOutputPortGetBufPa(&cp, &b, &hd);
		if (rc)
			usleep(10000);
	}
	if (rc) {
		line(name, rc);
		return;
	}
	MI_SYS_FrameData_t *f = &b.stFrameData;
	char sums[128] = "";
	for (i = 0; i < 4; i++) {
		uint32_t c = 0;

		for (uint32_t p = 0; p < (fmt == 11 ? 2u : 1u); p++) {
			uint32_t n = p ? f->u16Height / 2 : f->u16Height, len = f->u32Stride[p] * n, off;
			uint8_t *va = map(f->phyAddr[p], len, &off);
			uint32_t bpp = fmt == 11 ? 1 : 2, y0 = p ? part[i].y / 2 : part[i].y, ny = p ? part[i].h / 2 : part[i].h;

			if (!va)
				continue;
			for (uint32_t y = y0; y < y0 + ny; y++)
				c = crc(va + y * f->u32Stride[p] + part[i].x * bpp, part[i].w * bpp, c);
			unmap(va, len, off);
		}
		snprintf(sums + strlen(sums), sizeof sums - strlen(sums), " %s=%08x", part[i].what, c);
	}
	printf("%s: rc=00000000 %ux%u%s\n", name, f->u16Width, f->u16Height, sums);
	strcpy(last_sums, sums);
	MI_SYS_ChnOutputPortPutBufPa(hd);
}

/* the dump files: each kind's size, and whether the input dump holds chn 0's 320 × 240 picture of value v */
static void dump_files(const char *name, const char *dir, uint8_t v)
{
	char in[64] = "-", out[64] = "-", path[512];
	struct dirent *e;
	DIR *d = opendir(dir);

	if (!d) {
		line(name, -1);
		return;
	}
	while ((e = readdir(d))) {
		uint32_t luma = fmt == 11 ? 320 * 240 : 2 * 320 * 240, n = 0, good = 1;
		int is_in = !strncmp(e->d_name, "dump_in", 7), c;
		FILE *f;

		if (!is_in && strncmp(e->d_name, "dump_out", 8))
			continue;
		snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
		f = fopen(path, "r");
		while (f && (c = fgetc(f)) != EOF)
			good &= c == (n++ < luma ? v : (uint8_t)(v ^ 0x55));
		if (f)
			fclose(f);
		if (is_in)
			snprintf(in, sizeof in, "%u/%s", n, n && good ? "picture" : "other");
		else
			snprintf(out, sizeof out, "%u", n);
	}
	closedir(d);
	printf("%s: rc=00000000 in=%s out=%s\n", name, in, out);
}

static void frames(void)
{
	out_attr o = { BG, fmt, 0, 30, W, H, 0 };
	chn_attr c0 = { 0, 0, 320, 240, 1 }, c1 = { 320, 240, 320, 240, 1 }, ov = { 400, 40, 64, 64, 0 };
	MI_SYS_ChnPort_t out = { MOD_VDISP, 0, 0, 0 };
	MI_SYS_BufInfo_t b0, b1, bo;
	MI_SYS_BUF_HANDLE h0, h1, ho;

	line("frames init", MI_VDISP_Init());
	line("frames open", MI_VDISP_OpenDevice(0));
	line("frames set out", MI_VDISP_SetOutputPortAttr(0, 0, &o));
	line("frames set chn 0", MI_VDISP_SetInputChannelAttr(0, 0, &c0));
	line("frames set chn 1", MI_VDISP_SetInputChannelAttr(0, 1, &c1));
	line("frames set overlay 16", MI_VDISP_SetInputChannelAttr(0, 16, &ov));
	line("frames enable chn 0", MI_VDISP_EnableInputChannel(0, 0));
	line("frames enable chn 1", MI_VDISP_EnableInputChannel(0, 1));
	line("frames enable overlay 16", MI_VDISP_EnableInputChannel(0, 16));
	line("frames output depth", MI_SYS_SetChnOutputPortDepth(0, &out, 2, 4));
	line("frames start", MI_VDISP_StartDev(0));
	usleep(100000);

	/* frame 1: chn 0 and the overlay; chn 1 gives nothing (no earlier frame: background) */
	line("frame 1 get chn 0", get_in(0, 320, 240, 0, &b0, &h0));
	drain();
	printf("frame 1 chn 0 place: rc=00000000 %ux%u stride %u\n", b0.stFrameData.u16Width, b0.stFrameData.u16Height,
	       b0.stFrameData.u32Stride[0]);
	line("frame 1 get overlay", get_in(16, 64, 64, 0, &bo, &ho));
	paint(&b0, 0x30);
	paint(&bo, 0xc0);
	line("frame 1 put overlay", MI_SYS_ChnInputPortPutBufPa(ho, &bo, 0));
	line("frame 1 put chn 0", MI_SYS_ChnInputPortPutBufPa(h0, &b0, 0));
	read_frame("frame 1");

	/* frame 2: both channels, no new overlay (copied from frame 1) */
	line("frame 2 get chn 0", get_in(0, 320, 240, 33333, &b0, &h0));
	drain();
	line("frame 2 get chn 1", get_in(1, 320, 240, 33333, &b1, &h1));
	paint(&b0, 0x50);
	paint(&b1, 0x70);
	line("frame 2 put chn 1", MI_SYS_ChnInputPortPutBufPa(h1, &b1, 0));
	line("frame 2 put chn 0", MI_SYS_ChnInputPortPutBufPa(h0, &b0, 0));
	read_frame("frame 2");

	/* frame 3: chn 1 only; chn 0 comes from frame 2; a dropped buffer on chn 0 is not drawn */
	line("frame 3 get chn 1", get_in(1, 320, 240, 66666, &b1, &h1));
	drain();
	paint(&b1, 0x90);
	line("frame 3 put chn 1", MI_SYS_ChnInputPortPutBufPa(h1, &b1, 0));
	read_frame("frame 3");

	line("frame 4 get chn 0", get_in(0, 320, 240, 99999, &b0, &h0));
	drain();
	paint(&b0, 0xb0);
	line("frame 4 put chn 0 dropped", MI_SYS_ChnInputPortPutBufPa(h0, &b0, 1));
	line("frame 4 get chn 1", get_in(1, 320, 240, 99999, &b1, &h1));
	paint(&b1, 0xd0);
	line("frame 4 put chn 1", MI_SYS_ChnInputPortPutBufPa(h1, &b1, 0));
	read_frame("frame 4");

	/* a picture larger than the channel: the place is the channel's rectangle */
	line("big get chn 1", get_in(1, 640, 480, 133332, &b1, &h1));
	drain();
	printf("big chn 1 place: rc=00000000 %ux%u\n", b1.stFrameData.u16Width, b1.stFrameData.u16Height);
	line("big put chn 1", MI_SYS_ChnInputPortPutBufPa(h1, &b1, 1));
	read_frame("frame 5");

	proc_view("frames");
	proc_cmd("setchnfreerun 0 0");
	chn_attr g;
	chn_line("frames get chn 0 after setchnfreerun", MI_VDISP_GetInputChannelAttr(0, 0, &g), &g);
	/* a third normal channel enabled and disabled (the stock module's disable clears every normal channel from what a
	 * frame waits for, ours its own only). Frame 6: chn 0 only, chn 1 missed — both copy chn 1 from frame 5 (camera
	 * 2026-11-28); chn 0's input dump on, and the output dump named for device 1, never opened */
	chn_attr c2 = { 320, 0, 320, 240, 1 };
	line("frames set chn 2", MI_VDISP_SetInputChannelAttr(0, 2, &c2));
	line("frames enable chn 2", MI_VDISP_EnableInputChannel(0, 2));
	line("frames disable chn 2", MI_VDISP_DisableInputChannel(0, 2));
	if (system("rm -rf /tmp/vdispdump; mkdir -p /tmp/vdispdump"))
		printf("dump dir: rc=ffffffff\n");
	proc_cmd("dump_in 0 0 /tmp/vdispdump 1");
	proc_cmd("dump_out 1 0 /tmp/vdispdump 1");
	line("frame 6 get chn 0", get_in(0, 320, 240, 166665, &b0, &h0));
	drain();
	paint(&b0, 0xe0);
	line("frame 6 put chn 0", MI_SYS_ChnInputPortPutBufPa(h0, &b0, 0));
	read_frame("frame 6");
	proc_cmd("dump_in 0 0 /tmp/vdispdump 0");
	proc_cmd("dump_out 1 0 /tmp/vdispdump 0");
	dump_files("dumps", "/tmp/vdispdump", 0xe0);
	if (system("rm -rf /tmp/vdispdump"))
		printf("dump dir removed: rc=ffffffff\n");
	proc_cmd("setchnstatus 1 0");

	proc_cmd("setdevpause 0");
	proc_view("paused");
	proc_cmd("setdevpause 1");
	if (getenv("OURS")) {
		/* after StopDev / StartDev the tick is there: a frame chn 1 misses is finished at its deadline */
		proc_cmd("setchnstatus 1 1");
		line("restart get chn 0", get_in(0, 320, 240, 199998, &b0, &h0));
		drain();
		paint(&b0, 0xf0);
		line("restart put chn 0", MI_SYS_ChnInputPortPutBufPa(h0, &b0, 0));
		read_frame("restart frame");
	}
	line("frames stop", MI_VDISP_StopDev(0));
	line("frames disable chn 0", MI_VDISP_DisableInputChannel(0, 0));
	line("frames disable chn 1", MI_VDISP_DisableInputChannel(0, 1));
	line("frames disable overlay 16", MI_VDISP_DisableInputChannel(0, 16));
	line("frames close", MI_VDISP_CloseDevice(0));
	line("frames exit", MI_VDISP_Exit());
}

/*
 * Frames nothing was allocated into: a device with only an overlay channel, and one whose
 * normal channel's producer stopped after one frame. The stock module finishes neither; ours at its deadline.
 */
static void deadline_frames(void)
{
	out_attr o = { BG, fmt, 0, 30, W, H, 0 };
	chn_attr c0 = { 0, 0, 320, 240, 1 }, ov = { 400, 40, 64, 64, 0 };
	MI_SYS_ChnPort_t out = { MOD_VDISP, 0, 0, 0 };
	MI_SYS_BufInfo_t b0, bo;
	MI_SYS_BUF_HANDLE h0, ho;
	char before[128];

	line("overlay only open", MI_VDISP_Init() | MI_VDISP_OpenDevice(0));
	line("overlay only set", MI_VDISP_SetOutputPortAttr(0, 0, &o) | MI_VDISP_SetInputChannelAttr(0, 16, &ov));
	line("overlay only enable", MI_VDISP_EnableInputChannel(0, 16));
	line("overlay only depth", MI_SYS_SetChnOutputPortDepth(0, &out, 2, 4));
	line("overlay only start", MI_VDISP_StartDev(0));
	line("overlay only get", get_in(16, 64, 64, 0, &bo, &ho));
	paint(&bo, 0xc0);
	line("overlay only put", MI_SYS_ChnInputPortPutBufPa(ho, &bo, 0));
	usleep(100000);
	drain();
	read_frame("overlay only frame");
	line("overlay only stop", MI_VDISP_StopDev(0) | MI_VDISP_DisableInputChannel(0, 16));
	line("overlay only close", MI_VDISP_CloseDevice(0) | MI_VDISP_Exit());

	line("stopped open", MI_VDISP_Init() | MI_VDISP_OpenDevice(0));
	line("stopped set", MI_VDISP_SetOutputPortAttr(0, 0, &o) | MI_VDISP_SetInputChannelAttr(0, 0, &c0));
	line("stopped enable", MI_VDISP_EnableInputChannel(0, 0));
	line("stopped depth", MI_SYS_SetChnOutputPortDepth(0, &out, 2, 4));
	line("stopped start", MI_VDISP_StartDev(0));
	/* the first output frame comes with the module's first tick */
	usleep(100000);
	line("stopped get chn 0", get_in(0, 320, 240, 0, &b0, &h0));
	drain();
	paint(&b0, 0x30);
	line("stopped put chn 0", MI_SYS_ChnInputPortPutBufPa(h0, &b0, 0));
	read_frame("stopped last frame");
	strcpy(before, last_sums);
	usleep(100000);
	last_sums[0] = 0;
	read_frame("stopped next frame");
	printf("stopped next frame repeats the last: rc=00000000 %d\n", !strcmp(before, last_sums));
	line("stopped stop", MI_VDISP_StopDev(0) | MI_VDISP_DisableInputChannel(0, 0));
	line("stopped close", MI_VDISP_CloseDevice(0) | MI_VDISP_Exit());
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc > 1)
		fmt = atoi(argv[1]);
	line("sys init", MI_SYS_Init(0));
	controls();
	frames();
	deadline_frames();
	return 0;
}
