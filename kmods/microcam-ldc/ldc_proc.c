// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_ldc: /proc/mi_modules/mi_ldc/mi_ldc0 — the device, channel and port views mi_sys asks for, and the eight
 * commands written to it (spec §7).
 */
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/delay.h>
#include "ldc.h"

static const char *const ldc_modes[] = {
	"4R_CM", "4R_WM", "1R", "2P_CM", "1P_CM", "1P_WM", "1O", "1R_WM", "2P_DM", "RSC", "1P_DM", "cylinder",
	"stitch", "map2bin", "st_stitch", "perspective",
};

static const char *workmode(u32 m)
{
	return m == MODE_DIS ? "dis-gyro" : m == MODE_LDC ? "ldc" : m == MODE_LUT ? "lut" : "Unknown";
}

static int dump_dev(struct dbg h, u32 dev, void *usr)
{
	static const u32 hal[] = { 2, 3, 4, 6, 7 };	/* mhal's frames in, frames done, blocks done, ISRs, ISR errors */
	struct ldc_dev *d = &dev0;
	struct mhal_cfg q;
	u32 i;

	P("\r\n-------------------------- start dump LDC DEV info --------------------------------\n");
	P("%7s%12s%8s%8s%11s%12s%10s\n", "DevID", "IRQ_Enable", "IsrCnt", "IsrNum", "TotBlkNum", "FramDonCnt", "cmdqif");
	P("%7d%12d%8d%8d%11d%12d%10p", dev, d->irq_on, d->isr, d->irq, d->frame_blocks, d->wakeups, d->cmdq);
	P("\n%14s%14s%14s%14s%14s\n", "HalInFrmCnt", "HalDoneFrmCnt", "HalDoneBlkCnt", "HalIsrDoneCnt", "HalIsrErrCnt");
	for (i = 0; i < ARRAY_SIZE(hal); i++) {
		q = (struct mhal_cfg){ .size = sizeof(q), .ver = 1 };
		MHAL_LDC_GetDevConfig(d->hal, hal[i], &q);
		P("%14d", q.out);
	}
	P("\r\n-------------------------- End dump LDC dev %d info --------------------------------\n", dev);
	return 0;
}

static void dump_tables(struct dbg h, struct ldc_chn *c)
{
	struct slot *s = slot_newest(c);
	const u8 *t, *b;
	u32 v, k, n;

	if (!s)
		return;
	P("LDC Table Info:\n");
	for (v = 0; v < VIEWS; v++) {
		t = s->view[v].va;
		if (!t)
			continue;
		n = *(u32 *)(t + 0x24);
		P("viewId %u mode %s NumRuns %u ImgFmt %u OpMode %u flip %u InSize (%u,%u,%u,%u) OutSize (%u,%u,%u,%u) "
		  "ViewSize (%u,%u,%u,%u)\n", *(u32 *)(t + 0x20),
		  *(s16 *)t >= 0 && *(s16 *)t < 16 ? ldc_modes[*(s16 *)t] : "?", n, *(u32 *)(t + 0x28),
		  *(u32 *)(t + 0x2c), *(u32 *)(t + 0x30), *(u16 *)(t + 0x34), *(u16 *)(t + 0x36), *(u16 *)(t + 0x38),
		  *(u16 *)(t + 0x3a), *(u16 *)(t + 0x3c), *(u16 *)(t + 0x3e), *(u16 *)(t + 0x40), *(u16 *)(t + 0x42),
		  *(u16 *)(t + 0x44), *(u16 *)(t + 0x46), *(u16 *)(t + 0x48), *(u16 *)(t + 0x4a));
		for (k = 0; k < n; k++) {
			b = t + TABLE_HEAD + k * TABLE_BLOCK;
			P("  blk %3u InBlk (%u,%u,%u,%u) OutBlk (%u,%u,%u,%u) SclBlk (%u,%u,%u,%u) XYScale (%u,%u) "
			  "DeltaXY (%u,%u) Crop-En %u\n", k, *(u16 *)b, *(u16 *)(b + 2), *(u16 *)(b + 4), *(u16 *)(b + 6),
			  *(u16 *)(b + 8), *(u16 *)(b + 0xa), *(u16 *)(b + 0xc), *(u16 *)(b + 0xe), *(u16 *)(b + 0x10),
			  *(u16 *)(b + 0x12), *(u16 *)(b + 0x14), *(u16 *)(b + 0x16), b[0x18], b[0x19], b[0x1a], b[0x1b],
			  b[0x1c]);
		}
	}
}

static int dump_chn(struct dbg h, u32 dev, void *usr)
{
	struct ldc_chn *c;
	u32 i;

	P("\n-------------------------------- chn info --------------------------------\n");
	P("%6s%10s%8s%12s%7s%8s%10s%11s%6s%11s%9s\n", "ChnId", "workmode", "status", "InputWH", "pixel", "stride",
	  "InBufCnt", "InTodoCnt", "atom", "EisBypass", "EptzInit");
	for (i = 0; i < CHNS; i++) {
		c = dev0.chns[i];
		if (!c)
			continue;
		P("%6u%10s%8u%5u x %4u%7u%8u%10llu%11llu%6d%11s%9llu\n", i, workmode(c->attr.mode), c->status, c->in_w,
		  c->in_h, F_NV12, c->in_stride, c->got, c->tasks, atomic_read(&c->in_flight),
		  c->eis_hard ? "hard" : "soft", c->t_init);
		mutex_lock(&c->slot_lock);
		dump_tables(h, c);
		mutex_unlock(&c->slot_lock);
	}
	return 0;
}

static int dump_in(struct dbg h, u32 dev, void *usr)
{
	return 0;
}

static int dump_out(struct dbg h, u32 dev, void *usr)
{
	struct ldc_chn *c;
	u32 i;

	P("\n------------------------------ output port info ---------------------------\n");
	P("%6s%8s%7s%9s%9s%15s%17s%12s\n", "ChnId", "PortId", "Pixel", "OutputW", "OutputH", "GetOputBufCnt",
	  "FinishOputBufCnt", "FailOBufCnt");
	for (i = 0; i < CHNS; i++) {
		c = dev0.chns[i];
		if (c)
			P("%6u%8u%7u%9u%9u%15llu%17llu%12llu\n", i, 0, c->out_fmt, c->out_w, c->out_h, c->got, c->done,
			  c->failed);
	}
	return 0;
}

static int on_help(struct dbg h, u32 dev, void *usr)
{
	P("writeoutfile [chnid] [count] [path]   dump output frames\n");
	P("dumptablebin [chnid] [viewid|all] [path]   dump the view tables\n");
	P("setout [chnid] [width] [height] [pixel]   set the output port\n");
	P("loopbuf [chnid] [count]   loop the first input frames (0 off)\n");
	P("debug [chnid] [bit|off|ViewRes|Viewlock|ChnRdLock|ChnWrLock|DisGyro|Eptz]   toggle a trace bit\n");
	P("eisswitch [chnid]   hard / soft EIS\n");
	P("SetBin [chnid] [path (file/folder)]   set a view table from a file\n");
	P("ignore [chnid] [view|blk] [mask] [enable]   skip views\n");
	return 0;
}

struct dumps ldc_dumps = { dump_dev, dump_chn, dump_in, dump_out, on_help };

/* ---- files ---- */

static int file_write(const char *path, const void *va, u32 size)
{
	struct file *f;
	int n;

	scoped_with_init_fs()
		f = filp_open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (IS_ERR(f))
		return PTR_ERR(f);
	n = kernel_write(f, va, size, &(loff_t){ 0 });
	filp_close(f, NULL);
	return n == size ? 0 : -EIO;
}

/* writeoutfile: an output frame into <path>/ldc_chn<c>_<w>x<h>_pixel_<f>_<us>.yuv */
void dump_output(struct ldc_chn *c, struct buf_info *b)
{
	char name[0x100];
	void *va;

	snprintf(name, sizeof(name), "%s/ldc_chn%d_%dx%d_pixel_%d_%llu.yuv", c->dump_path, c->id, b->w, b->h, b->fmt,
		 now_us());
	va = mi_sys_Vmap(b->pa[0], b->size, 0);
	if (va) {
		file_write(name, va, b->size);
		mi_sys_UnVmap(va);
	}
	c->dump_left--;
}

/* ---- commands (spec §7.2) ---- */

static struct ldc_chn *cmd_chn(struct dbg h, const char *arg, int *err)
{
	unsigned long v = 0;
	struct ldc_chn *c;

	if (kstrtoul(arg, 10, &v))
		v = 0;
	c = (u8)v < CHNS ? dev0.chns[(u8)v] : NULL;
	if (!c) {
		P("Chn %d not created.\n", (u8)v);
		*err = E_CHN;
	}
	return c;
}

static unsigned long num(const char *s)
{
	unsigned long v = 0;

	if (kstrtoul(s, 10, &v))
		v = 0;
	return v;
}

static int cmd_writeoutfile(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct ldc_chn *c;
	u16 n;
	int r;

	if (argc != 4) {
		P("Invalid Param, argc:%d.\n", argc);
		return E_PARAM;
	}
	c = cmd_chn(h, argv[1], &r);
	if (!c)
		return r;
	n = (u16)num(argv[2]);
	if (n == 0xffff) {
		P("argv[2] is %d error[0~65535].\n", n);
		return E_PARAM;
	}
	c->dump_left = n;
	if (strlen(argv[3]) + 30 > 0x80) {
		P("filepath %s lenth > %d.\n", argv[3] + 30, 0x80);
		return E_PARAM;
	}
	strcpy(c->dump_path, argv[3]);
	P("ChanID %d DumpTaskFileNum %d filepath %s\n", c->id, n, argv[3]);
	return 0;
}

static int cmd_dumptablebin(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct ldc_chn *c;
	char name[0x100];
	struct slot *s;
	u32 v, want;
	int r;

	if (argc != 4) {
		P("Invalid Param, argc:%d.\n", argc);
		return E_PARAM;
	}
	c = cmd_chn(h, argv[1], &r);
	if (!c)
		return r;
	want = !strcasecmp(argv[2], "all") ? 0xff : (u32)num(argv[2]);
	if (strlen(argv[3]) + 27 > 0x80) {
		P("File Name Invalid: len (%d %d %d).\n", (int)strlen(argv[3]), 27, 0x80);
		return E_PARAM;
	}
	mutex_lock(&c->slot_lock);
	s = slot_newest(c);
	if (!s) {
		mutex_unlock(&c->slot_lock);
		P("Ldc Chn%d Cannot Find ViewCfg.\n", c->id);
		return E_FAILED;
	}
	for (v = 0; v < VIEWS; v++) {
		if (want != 0xff && want != v)
			continue;
		if (!s->view[v].va) {
			if (want != 0xff)
				P("Ldc Chn%d Cannot find view %d\n", c->id, v);
			continue;
		}
		snprintf(name, sizeof(name), "%s/ldc_chn%d_view%d_table.bin", argv[3], c->id, v);
		file_write(name, s->view[v].va, s->view[v].size);
	}
	mutex_unlock(&c->slot_lock);
	return 0;
}

static int cmd_setout(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct u_port p;

	if (argc < 5)
		return 0;
	p.w = (u16)num(argv[2]);
	p.h = (u16)num(argv[3]);
	p.fmt = (u32)num(argv[4]);
	port_set(0, (u8)num(argv[1]), &p);
	return 0;
}

static int cmd_loopbuf(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct ldc_chn *c;
	u16 n;
	int r;

	if (argc != 3) {
		P("Invalid Param, argc:%d.\n", argc);
		return E_PARAM;
	}
	c = cmd_chn(h, argv[1], &r);
	if (!c)
		return r;
	n = (u16)num(argv[2]);
	if (n == 0xffff) {
		P("argv[2] is %d error[0~65535].\n", n);
		return E_PARAM;
	}
	c->loop = n;
	P("ChanID %d loopbuf Cnt: %d\n", c->id, n);
	return 0;
}

static int cmd_debug(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	static const char *const words[] = { "off", "ViewRes", "ViewLock", "ChnRdLock", "ChnWrLock", "DisGyro", "Eptz" };
	unsigned long long v = 0;
	struct ldc_chn *c;
	u32 bit = 32, i;
	int r;

	if (argc != 3) {
		P("Invalid Param, argc:%d.\n", argc);
		return E_PARAM;
	}
	c = cmd_chn(h, argv[1], &r);
	if (!c)
		return r;
	if (kstrtoull(argv[2], 10, &v))
		v = 0;
	P("chn%d value:%llu str:%s\n", c->id, v, argv[2]);
	if (v >= 1 && v <= 0xfffffffe) {
		bit = v & 0xff;
	} else {
		for (i = 0; i < ARRAY_SIZE(words) && bit == 32; i++)
			if (!strcasecmp(argv[2], words[i]))
				bit = i + 1;
		if (bit == 32) {
			P("argv[2] is %s match %d error.\n", argv[2], (int)i);
			return E_PARAM;
		}
	}
	if (bit < 32)
		c->trace ^= 1u << bit;
	P("ChanID %d tracelevel: 0x%x Mask:%lld\n", c->id, c->trace, v);
	return 0;
}

static int cmd_eisswitch(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct ldc_chn *c;
	int r;

	c = cmd_chn(h, argv[1], &r);
	if (!c)
		return r;
	c->eis_hard = !c->eis_hard;
	P("chn%d use:%s eis\n", c->id, c->eis_hard ? "hard" : "soft");
	return 0;
}

/* setbin: a table file installed as the channel's next set, as the vendor's code path intends; the vendor's module
 * tests its allocation the wrong way round, so it always answers NOMEM and leaks the buffer (spec §7.2) */
static int cmd_setbin(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct ldc_chn *c;
	struct mem m = { };
	u32 n = 0;
	u8 *file;
	int r, i;

	if (argc != 3) {
		P("Invalid Param, argc:%d.\n", argc);
		return E_PARAM;
	}
	c = cmd_chn(h, argv[1], &r);
	if (!c)
		return r;
	file = gen_read_file(argv[2], &n);
	if (!file || !n) {
		gen_free(file);
		P("Chn %d illegal param path:%s size:%d .\n", c->id, argv[2], (int)n);
		return E_PARAM;
	}
	r = mem_alloc(c, "ldc-bin-proc", n, &m);
	if (r) {
		gen_free(file);
		P("Chn %d no mem.\n", c->id);
		return r;
	}
	memcpy(m.va, file, n);
	gen_free(file);
	down_write(&c->lock);
	for (i = 0; i < 100; i++) {
		r = views_install(c, &m, 1, false);
		if (r != E_BUSY)
			break;
		msleep(2);
	}
	up_write(&c->lock);
	P("chn%d setBin: %s\n", c->id, argv[2]);
	if (m.va)
		mem_free(c, &m);
	return r;
}

static int cmd_ignore(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	unsigned long long mask = 0;
	struct ldc_chn *c;
	int r;

	if (argc != 5) {
		P("Invalid Param, argc:%d.\n", argc);
		return E_PARAM;
	}
	c = cmd_chn(h, argv[1], &r);
	if (!c)
		return r;
	if (kstrtoull(argv[3], 10, &mask))
		mask = 0;
	if (num(argv[4]))
		mask |= 1ull << 63;
	else
		mask &= ~(1ull << 63);
	if (!strcmp(argv[2], "view"))
		c->ignore_view = mask;
	else
		c->ignore_blk = mask;
	return 0;
}

void proc_register(void)
{
	mi_sys_RegistCommand("writeoutfile", 3, cmd_writeoutfile, dev0.sys);
	mi_sys_RegistCommand("dumptablebin", 3, cmd_dumptablebin, dev0.sys);
	mi_sys_RegistCommand("setout", 4, cmd_setout, dev0.sys);
	mi_sys_RegistCommand("loopbuf", 2, cmd_loopbuf, dev0.sys);
	mi_sys_RegistCommand("debug", 2, cmd_debug, dev0.sys);
	mi_sys_RegistCommand("eisswitch", 1, cmd_eisswitch, dev0.sys);
	mi_sys_RegistCommand("setbin", 2, cmd_setbin, dev0.sys);
	mi_sys_RegistCommand("ignore", 4, cmd_ignore, dev0.sys);
}
