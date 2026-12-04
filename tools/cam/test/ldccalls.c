/* SPDX-License-Identifier: MIT-0 */
/*
 * ldccalls: the same LDC calls on whichever mi_ldc module is loaded, for ldccompare.py — the device and channel
 * calls over good and bad arguments, a JSON channel's table (dumped through the proc file) and its output frames from
 * a grid fed in by hand, a parameter change, a multi-view channel, a container of ready tables, the LUT task.
 * One line per call: its name, the answer, and a hash of what it gave back. Table hashes leave out the bytes the
 * vendor's writer leaves unwritten (ldc-2-eptz-lib.md §2).
 * usage: ldccalls (run from /tmp; it writes /tmp/ldccalls/)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <sys/stat.h>
#include "mi.h"

int MI_LDC_CreateDevice(unsigned dev, void *attr);
int MI_LDC_DestroyDevice(unsigned dev);
int MI_LDC_CreateChannel(unsigned dev, unsigned chn, void *attr);
int MI_LDC_DestroyChannel(unsigned dev, unsigned chn);
int MI_LDC_GetOutputPortAttr(unsigned dev, unsigned chn, void *port);
int MI_LDC_SetOutputPortAttr(unsigned dev, unsigned chn, void *port);
int MI_LDC_StartChannel(unsigned dev, unsigned chn);
int MI_LDC_StopChannel(unsigned dev, unsigned chn);
int MI_LDC_SetChnParam(unsigned dev, unsigned chn, void *param);
int MI_LDC_GetChnParam(unsigned dev, unsigned chn, void *param);
int MI_LDC_DoLutDirectTask(unsigned dev, unsigned chn, void *task);

#define LDC_MOD	0x17
#define NV12	11
#define DIR	"/tmp/ldccalls.d"	/* /tmp/ldccalls is the tester itself (ctester.sh) */

struct attr {
	uint32_t mode;
	uint8_t bypass, matrix_on, rsv[2];
	int32_t matrix[9];
	uint16_t slices, rsv1;
	uint32_t fx, fy;
	const void *config;
	uint32_t config_size, info;
	const void *map0;
	uint32_t map1, map2, map3;
};
struct param {
	uint8_t bypass, matrix_on, rsv[2];
	int32_t matrix[9];
	uint32_t fx, fy;
	const void *config;
	uint32_t config_size;
	uint32_t map[4];
};
struct port { uint16_t w, h; uint32_t fmt; };

/* a file's length, or -1 (the camera's glibc keeps stat() in a static part these testers do not link) */
static long file_len(const char *path)
{
	FILE *f = fopen(path, "rb");
	long n;

	if (!f)
		return -1;
	fseek(f, 0, SEEK_END);
	n = ftell(f);
	fclose(f);
	return n;
}

static uint32_t fnv(const uint8_t *p, size_t n, uint32_t h)
{
	while (n--)
		h = (h ^ *p++) * 16777619u;
	return h;
}

static void say(const char *name, int rc, const char *more)
{
	printf("%s: rc=%#x%s%s\n", name, (unsigned)rc, more ? " " : "", more ? more : "");
	fflush(stdout);
}

static const char *json(char *buf, int w, int h, int mode, int zoom, int pan, int extra)
{
	sprintf(buf, "[{\"ptconfig_para\":{\"ldc_mode\":%d,\"in_width\":%d,\"in_height\":%d,\"out_width\":%d,"
		"\"out_height\":%d,\"in_xc\":%d,\"in_yc\":%d,\"in_fisheye_radius\":%d,\"grid_size\":16,\"grid_size_h\":16,"
		"\"table_width\":256,\"hw_mode\":3,\"calib_type\":2,\"crop_en\":0,\"map_width\":%d,"
		"\"map_height\":%d,\"ldc_eis_split\":0,\"x_resize_ratio\":100,"
		"\"y_resize_ratio\":100,\"xBaseBits\":3,\"yBaseBits\":3,\"pan_min\":-90,\"pan_max\":90,\"tilt_min\":-90,"
		"\"tilt_max\":90,\"zoom_min\":50,\"zoom_max\":400,\"rotate_min\":0,\"rotate_max\":360,\"radius_min\":0,"
		"\"radius_max\":%d},\"view_index\":0,\"pan\":%d,\"tilt\":%d,\"rotate\":0,\"zoom\":%d,\"out_rot\":%d,"
		"\"rsc_region\":{\"x\":0,\"y\":0,\"w\":%d,\"h\":%d},\"m33\":[1,0,0,0,1,0,0,0,1]}]",
		mode, w, h, w, h, w / 2, h / 2, h / 2, w, h, h / 2, pan, extra, zoom, extra ? 30 : 0, w, h);
	return buf;
}

/* the device's proc view: its two value lines (the module's counters, then mhal's) */
static void proc_dev(const char *name)
{
	char out[200] = "", line[200];
	FILE *f;

	if (system("cat /proc/mi_modules/mi_ldc/mi_ldc0 | grep -A1 -e DevID -e HalInFrmCnt | grep -v -e DevID "
		   "-e HalInFrmCnt -e '^--' > " DIR "/dev.txt")) {
	}
	f = fopen(DIR "/dev.txt", "r");
	while (f && fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = 0;
		strncat(out, line, sizeof(out) - strlen(out) - 2);
		strcat(out, "|");
	}
	if (f)
		fclose(f);
	say(name, 0, out);
}

/* the table of a view, dumped by the module's own proc command, hashed without the unwritten bytes */
static void table_hash(const char *name, int chn, int view)
{
	char cmd[200], path[100], out[80];
	uint8_t *t;
	size_t i, n;
	long len;
	FILE *f;

	snprintf(path, sizeof(path), "%s/ldc_chn%d_view%d_table.bin", DIR, chn, view);
	/* the stock module opens the file without creating it: it is made empty first */
	f = fopen(path, "wb");
	if (f)
		fclose(f);
	snprintf(cmd, sizeof(cmd), "echo dumptablebin %d %d %s > /proc/mi_modules/mi_ldc/mi_ldc0", chn, view, DIR);
	if (system(cmd)) {
	}
	len = file_len(path);
	if (len <= 0) {
		unlink(path);
		say(name, -1, "no table");
		return;
	}
	t = malloc(len);
	f = fopen(path, "rb");
	n = fread(t, 1, len, f);
	fclose(f);
	for (i = 0; i < n; i++)
		if ((i >= 2 && i < 0x20) || (i >= 0x4c && i < 0x60) || (i >= 0x60 && (i - 0x60) % 0x16c0 >= 0x1d &&
									   (i - 0x60) % 0x16c0 < 0x20))
			t[i] = 0;
	snprintf(out, sizeof(out), "size=%zu hash=%08x", n, fnv(t, n, 2166136261u));
	say(name, 0, out);
	free(t);
	if (!strstr(path, "chn5") && !strstr(path, "chn7"))	/* kept: the container's and setbin's sources */
		unlink(path);
}

/* frames of a grid in, the corrected frames out and hashed */
static void frames(const char *name, int chn, int w, int h, int count)
{
	MI_SYS_ChnPort_t port = { LDC_MOD, 0, (unsigned)chn, 0 };
	MI_SYS_BufConf_t bc;
	MI_SYS_BufInfo_t bi, ob;
	MI_SYS_BUF_HANDLE bh, oh;
	int in = 0, got = 0, tries = 0, r, x, y;
	char out[120];
	uint8_t *va;
	void *m;

	MI_SYS_SetChnOutputPortDepth(0, &port, 2, 4);
	while (got < count && tries++ < 400) {
		if (in < count && in - got < 2) {
			memset(&bc, 0, sizeof(bc));
			bc.eBufType = 1;
			bc.stFrameCfg.u16Width = w;
			bc.stFrameCfg.u16Height = h;
			bc.stFrameCfg.eFormat = NV12;
			r = MI_SYS_ChnInputPortGetBufPa(&port, &bc, &bi, &bh, 200);
			if (r == 0) {
				MI_SYS_FrameData_t *f = &bi.stFrameData;

				MI_SYS_Mmap(f->phyAddr[0], f->u32BufSize, &m, 0);
				va = m;
				for (y = 0; y < h; y++)
					for (x = 0; x < w; x++)
						va[y * f->u32Stride[0] + x] = (((x / 64) ^ (y / 64)) & 1) ? 160 : 90 +
							(x % 64 < 2 || y % 64 < 2 ? 100 : 0) + in;
				memset(va + f->u32Stride[0] * h, 128, f->u32Stride[1] * h / 2);
				MI_SYS_Munmap(m, f->u32BufSize);
				bi.u64Pts = in + 1;
				if (MI_SYS_ChnInputPortPutBufPa(bh, &bi, 0) == 0)
					in++;
			}
		}
		if (MI_SYS_ChnOutputPortGetBufPa(&port, &ob, &oh) == 0) {
			MI_SYS_FrameData_t *f = &ob.stFrameData;
			uint32_t hash = 2166136261u;

			MI_SYS_Mmap(f->phyAddr[0], f->u32BufSize, &m, 0);
			va = m;
			for (y = 0; y < f->u16Height; y++)
				hash = fnv(va + y * f->u32Stride[0], f->u16Width, hash);
			for (y = 0; y < f->u16Height / 2; y++)
				hash = fnv(va + f->u32Stride[0] * f->u16Height + y * f->u32Stride[1], f->u16Width, hash);
			MI_SYS_Munmap(m, f->u32BufSize);
			snprintf(out, sizeof(out), "%ux%u stride %u pts %llu hash=%08x", f->u16Width, f->u16Height,
				 f->u32Stride[0], ob.u64Pts, hash);
			MI_SYS_ChnOutputPortPutBufPa(oh);
			got++;
			{
				char nm[64];

				snprintf(nm, sizeof(nm), "%s frame %d", name, got);
				say(nm, 0, out);
			}
		} else {
			usleep(5000);
		}
	}
	snprintf(out, sizeof(out), "in %d out %d", in, got);
	say(name, 0, out);
	MI_SYS_SetChnOutputPortDepth(0, &port, 0, 4);
}

int main(void)
{
	char cfg[2600], cfg2[2600], line[160], multi[6000];
	struct attr a;
	struct param p;
	struct port po;
	uint8_t lut[0xa0] = { 0 }, pr[0x48];
	int r;

	setvbuf(stdout, NULL, _IONBF, 0);
	mkdir(DIR, 0755);
	MI_SYS_Init(0);
	say("CreateDevice 1", MI_LDC_CreateDevice(1, NULL), NULL);
	say("CreateDevice 0", MI_LDC_CreateDevice(0, NULL), NULL);
	say("CreateDevice 0 again", MI_LDC_CreateDevice(0, NULL), NULL);

	/* channels refused */
	memset(&a, 0, sizeof(a));
	a.mode = 1;
	a.info = 1;
	a.config = json(cfg, 1920, 1080, 2, 100, 0, 0);
	a.config_size = strlen(cfg);
	say("CreateChannel chn 16", MI_LDC_CreateChannel(0, 16, &a), NULL);
	say("CreateChannel dev 1", MI_LDC_CreateChannel(1, 2, &a), NULL);
	/* the stock module's DBIN loader reads a missing configuration and oopses (2026-11-22): made on ours only */
	if (!getenv("STOCK")) {
		a.config_size = 0;
		say("CreateChannel no config", MI_LDC_CreateChannel(0, 2, &a), NULL);
	}
	a.config_size = strlen(cfg);
	a.info = 2;
	say("CreateChannel info 2", MI_LDC_CreateChannel(0, 2, &a), NULL);
	a.info = 1;
	a.mode = 4;
	a.slices = 0;
	say("CreateChannel DIS slices 0", MI_LDC_CreateChannel(0, 2, &a), NULL);
	a.mode = 2;
	say("CreateChannel LUT", MI_LDC_CreateChannel(0, 3, &a), NULL);
	memset(pr, 0x5a, sizeof(pr));
	say("GetChnParam LUT", MI_LDC_GetChnParam(0, 3, pr), NULL);
	say("DoLutDirectTask", MI_LDC_DoLutDirectTask(0, 3, lut), NULL);
	po = (struct port){ 640, 480, NV12 };
	say("SetOutputPortAttr LUT", MI_LDC_SetOutputPortAttr(0, 3, &po), NULL);
	say("DestroyChannel LUT", MI_LDC_DestroyChannel(0, 3), NULL);
	say("DestroyChannel gone", MI_LDC_DestroyChannel(0, 3), NULL);

	/* a JSON channel: its table, its frames, a parameter change */
	a.mode = 1;
	a.slices = 1;
	a.config = json(cfg, 1920, 1080, 2, 100, 0, 0);
	a.config_size = strlen(cfg);
	say("CreateChannel 1R 1080p", MI_LDC_CreateChannel(0, 0, &a), NULL);
	memset(&po, 0, sizeof(po));
	r = MI_LDC_GetOutputPortAttr(0, 0, &po);
	snprintf(line, sizeof(line), "%ux%u fmt %u", po.w, po.h, po.fmt);
	say("GetOutputPortAttr", r, line);
	po.fmt = 0;
	say("SetOutputPortAttr fmt 0", MI_LDC_SetOutputPortAttr(0, 0, &po), NULL);
	po = (struct port){ 1280, 720, NV12 };
	say("SetOutputPortAttr NV12", MI_LDC_SetOutputPortAttr(0, 0, &po), NULL);
	memset(pr, 0x5a, sizeof(pr));
	r = MI_LDC_GetChnParam(0, 0, pr);
	snprintf(line, sizeof(line), "hash=%08x", fnv(pr, sizeof(pr), 2166136261u));
	say("GetChnParam", r, line);
	table_hash("table 1R", 0, 0);
	say("StartChannel", MI_LDC_StartChannel(0, 0), NULL);
	say("StartChannel again", MI_LDC_StartChannel(0, 0), NULL);
	/* the stock module's loop buffer hands the engine a zero luma address: our mhal refuses the job, and the stock
	 * module's channel cannot be destroyed after it (2026-12-03): replayed on ours only, the stock one gets the frames */
	if (!getenv("STOCK") && system("echo loopbuf 0 2 > /proc/mi_modules/mi_ldc/mi_ldc0")) {
	}
	frames("frames 1R loopbuf", 0, 1920, 1080, 4);
	proc_dev("proc dev after frames");
	if (!getenv("STOCK") && system("echo loopbuf 0 0 > /proc/mi_modules/mi_ldc/mi_ldc0")) {
	}
	memset(&p, 0, sizeof(p));
	p.config = json(cfg2, 1920, 1080, 2, 150, 20, 10);
	p.config_size = strlen(cfg2);
	say("SetChnParam zoom pan", MI_LDC_SetChnParam(0, 0, &p), NULL);
	table_hash("table 1R after param", 0, 0);
	say("StopChannel", MI_LDC_StopChannel(0, 0), NULL);
	say("StopChannel again", MI_LDC_StopChannel(0, 0), NULL);
	say("DestroyChannel", MI_LDC_DestroyChannel(0, 0), NULL);

	/* other models: their tables */
	{
		static const int modes[] = { 0, 1, 3, 4, 5, 6, 7, 8, 10, 11, 9, 12, 13 };
		unsigned i;

		for (i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
			a.config = json(cfg, 1280, 720, modes[i], 130, 10, 5);
			a.config_size = strlen(cfg);
			snprintf(line, sizeof(line), "CreateChannel mode %d", modes[i]);
			r = MI_LDC_CreateChannel(0, 1, &a);
			say(line, r, NULL);
			if (r == 0) {
				snprintf(line, sizeof(line), "table mode %d", modes[i]);
				table_hash(line, 1, 0);
				MI_LDC_DestroyChannel(0, 1);
			}
		}
	}

	/* DIS: the static default matrix produces two RSC slice tables. */
	memset(&a, 0, sizeof(a));
	a.mode = 4;
	a.slices = 2;
	a.info = 1;
	a.config = json(cfg, 1280, 720, 2, 100, 0, 0);
	a.config_size = strlen(cfg);
	say("CreateChannel DIS", MI_LDC_CreateChannel(0, 2, &a), NULL);
	r = MI_LDC_StartChannel(0, 2);
	say("StartChannel DIS", r, NULL);
	if (r == 0 && !getenv("STOCK")) {
		frames("frames DIS", 2, 1280, 720, 3);
	}
	say("StopChannel DIS", MI_LDC_StopChannel(0, 2), NULL);
	MI_LDC_DestroyChannel(0, 2);

	/* DIS in 7 strips of 720 rows: strips of 102, the last one ending on the last row (ours only, as every DIS frame) */
	if (!getenv("STOCK")) {
		a.slices = 7;
		say("DIS 7 strips CreateChannel", MI_LDC_CreateChannel(0, 2, &a), NULL);
		r = MI_LDC_StartChannel(0, 2);
		say("DIS 7 strips StartChannel", r, NULL);
		if (r == 0)
			frames("DIS 7 strips frames", 2, 1280, 720, 3);
		say("DIS 7 strips StopChannel", MI_LDC_StopChannel(0, 2), NULL);
		MI_LDC_DestroyChannel(0, 2);
	}
	a.mode = 1;

	/* the text configuration, in the buffer and as a file: the stock module oopses on both (made on ours only) */
	if (!getenv("STOCK")) {
		static const char text[] = "-m 2 -s 1920 1080 1920 1080 -d 16 -c 960 540 540 -k 2 -y 256 -h 3 "
					   "-p -180 180 -t -90 90 -z 50 400 -r 0 360 -a 0 540 -ir 100 100 -j 4 4";
		FILE *f;

		memset(&a, 0, sizeof(a));
		a.mode = 1;
		a.info = 1;
		a.config = (void *)text;
		a.config_size = strlen(text);
		say("CreateChannel text", MI_LDC_CreateChannel(0, 2, &a), NULL);
		table_hash("table text", 2, 0);
		MI_LDC_DestroyChannel(0, 2);
		f = fopen(DIR "/ldc.txt", "w");
		if (f) {
			fputs(text, f);
			fclose(f);
		}
		a.config = DIR "/ldc.txt";
		a.config_size = strlen(DIR "/ldc.txt");
		say("CreateChannel text file", MI_LDC_CreateChannel(0, 2, &a), NULL);
		table_hash("table text file", 2, 0);
		MI_LDC_DestroyChannel(0, 2);
		a.config = "-m 2 -s 1900 1080 1920 1080 -d 16 -k 2";
		a.config_size = strlen((const char *)a.config);
		say("Refused text config", MI_LDC_CreateChannel(0, 2, &a), NULL);
	}

	/* multi-view: two views on one screen */
	snprintf(multi, sizeof(multi), "{\"update_screen\":1,\"screen_width\":1920,\"screen_height\":1080,"
		 "\"views_config\":[%.*s,\"update_view\":1},%.*s,\"update_view\":1}]}",
		 (int)strlen(json(cfg, 1280, 720, 2, 100, 0, 0)) - 3, cfg + 1,
		 (int)strlen(json(cfg2, 1280, 720, 6, 100, 0, 0)) - 3, cfg2 + 1);
	{
		char *v2 = strstr(multi + 200, "\"view_index\":0");

		if (v2)
			v2[13] = '1';
	}
	a.config = multi;
	a.config_size = strlen(multi);
	r = MI_LDC_CreateChannel(0, 4, &a);
	say("CreateChannel multi", r, NULL);
	if (r == 0) {
		table_hash("table multi view 0", 4, 0);
		table_hash("table multi view 1", 4, 1);
		MI_LDC_DestroyChannel(0, 4);
	}

	/* ready tables: the 1R table of the first channel in a container */
	{
		static uint8_t box[0x80000];
		long len;
		FILE *f;
		size_t n;

		/* setbin: a 1280x720 table installed on a 1920x1080 channel; the stock module refuses it (NOMEM) */
		a.config = json(cfg, 1280, 720, 2, 100, 0, 0);
		a.config_size = strlen(cfg);
		MI_LDC_CreateChannel(0, 7, &a);
		table_hash("table for setbin", 7, 0);
		MI_LDC_DestroyChannel(0, 7);
		a.config = json(cfg, 1920, 1080, 2, 100, 0, 0);
		a.config_size = strlen(cfg);
		MI_LDC_CreateChannel(0, 5, &a);
		table_hash("table for the container", 5, 0);
		if (system("echo setbin 5 " DIR "/ldc_chn7_view0_table.bin > /proc/mi_modules/mi_ldc/mi_ldc0")) {
		}
		memset(&po, 0, sizeof(po));
		r = MI_LDC_GetOutputPortAttr(0, 5, &po);
		snprintf(line, sizeof(line), "%ux%u fmt %u", po.w, po.h, po.fmt);
		say("GetOutputPortAttr after setbin", r, line);
		MI_LDC_DestroyChannel(0, 5);
		len = file_len(DIR "/ldc_chn5_view0_table.bin");
		if (len > 0 && len + 0x10 < (long)sizeof(box)) {
			f = fopen(DIR "/ldc_chn5_view0_table.bin", "rb");
			n = fread(box + 0x10, 1, len, f);
			fclose(f);
			*(uint32_t *)box = 0x66666666;
			*(uint32_t *)(box + 4) = 0;
			*(uint32_t *)(box + 8) = (uint32_t)n;
			*(uint16_t *)(box + 0xc) = 1;
			a.config = box;
			a.config_size = n + 0x10;
			say("CreateChannel container", MI_LDC_CreateChannel(0, 6, &a), NULL);
			memset(&po, 0, sizeof(po));
			r = MI_LDC_GetOutputPortAttr(0, 6, &po);
			snprintf(line, sizeof(line), "%ux%u fmt %u", po.w, po.h, po.fmt);
			say("GetOutputPortAttr container", r, line);
			table_hash("table container", 6, 0);
			say("StartChannel container", MI_LDC_StartChannel(0, 6), NULL);
			frames("frames container", 6, 1920, 1080, 2);
			MI_LDC_StopChannel(0, 6);
			MI_LDC_DestroyChannel(0, 6);
			box[0x10 + 0x24] = 0;
			*(uint32_t *)(box + 8) = (uint32_t)n - 1;
			say("CreateChannel container short", MI_LDC_CreateChannel(0, 6, &a), NULL);
			MI_LDC_DestroyChannel(0, 6);
		}
	}
	say("DestroyChannel chn 16", MI_LDC_DestroyChannel(0, 16), NULL);
	say("DestroyDevice", MI_LDC_DestroyDevice(0), NULL);
	say("DestroyDevice again", MI_LDC_DestroyDevice(0), NULL);
	return 0;
}
