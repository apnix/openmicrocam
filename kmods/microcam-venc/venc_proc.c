// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_venc: `/proc/mi_modules/mi_venc/mi_venc<dev>` — the commands written to it and the view read from it
 * (spec §12), the dump files, and the figures the view shows.
 */
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/slab.h>
#include <linux/string.h>
#include "venc.h"

/* ---- files ---- */

int write_file(const char *name, void *va, u32 len)
{
	struct file *f;
	int n;

	scoped_with_init_fs()
		f = filp_open(name, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (IS_ERR(f)) {
		pr_err("venc: open %s: %ld\n", name, PTR_ERR(f));
		return PTR_ERR(f);
	}
	n = kernel_write(f, va, len, &(loff_t){ 0 });
	vfs_fsync(f, 0);
	filp_close(f, NULL);
	return n == len ? 0 : -EIO;
}

/* the input frame into `path`/input_res<W>x<H>_dev<d>chn<cc>_seq<nnn>_pixelFormat<f>_pts<pts>.yuv */
void dump_input(struct venc_chn *c, struct buf_info *b, const char *path)
{
	char name[0x80];
	u64 pts = 0;
	void *va;

	mi_sys_GetCurPts(&pts);
	snprintf(name, sizeof(name), "%s/input_res%dx%d_dev%dchn%02d_seq%03llu_pixelFormat%u_pts%llu.yuv", path,
		 b->w, b->h, c->dev->id, c->id, c->seq, b->fmt, pts);
	va = mi_sys_Vmap(b->phy[0], b->size, 1);
	if (!va)
		return;
	write_file(name, va, b->size);
	mi_sys_VFlushInvCache(va, b->size);
	mi_sys_UnVmap(va);
}

/* the pieces the events saw, kept until the frame's end, then written with its last piece; or dropped */
void dump_out_pieces(struct venc_chn *c, bool write, void *va, u32 len)
{
	struct out_piece *p, *n;
	char name[0x80];
	struct file *f = NULL;
	loff_t pos = 0;

	if (!write && va) {
		p = kmalloc(sizeof(*p), GFP_ATOMIC);
		if (p) {
			p->va = va;
			p->len = len;
			list_add_tail(&p->link, &c->out_pieces);
		}
		return;
	}
	if (write) {
		snprintf(name, sizeof(name), "%s/dev%u_chn%u_%llu.es", c->dump_out_path, c->dev->id, c->id, c->seq);
		scoped_with_init_fs()
			f = filp_open(name, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (IS_ERR(f))
			f = NULL;
	}
	list_for_each_entry_safe(p, n, &c->out_pieces, link) {
		if (f) {
			kernel_write(f, p->va, p->len, &pos);
		}
		list_del(&p->link);
		kfree(p);
	}
	if (f) {
		if (len)
			kernel_write(f, va, len, &pos);
		filp_close(f, NULL);
	}
}

/* ---- the figures of the view: rates over 1 s and 10 s, the device's load ---- */

static void rate(ktime_t now, struct rate_win *w, s64 span, u32 *kbps, u16 *fps)
{
	s64 ms = ktime_ms_delta(now, w->at);

	if (ms < span)
		return;
	*kbps = (u32)div_s64((s64)w->bytes * 8, ms);
	fps[0] = (u32)div_s64((s64)w->frames * 1000, ms);
	fps[1] = (u32)div_s64((s64)w->frames * 100000, ms) % 100;
	w->at = now;
	w->frames = w->bytes = 0;
}

void meter_frame(struct venc_chn *c, u32 bytes)
{
	ktime_t now = ktime_get();

	c->w1.frames++;
	c->w1.bytes += bytes;
	c->w10.frames++;
	c->w10.bytes += bytes;
	rate(now, &c->w1, 1000, &c->kbps1, c->fps1);
	rate(now, &c->w10, 10000, &c->kbps10, c->fps10);
}

/* the device's fps over 30 frames, and its engine's load over them */
void meter_dev(struct venc_dev *d, ktime_t hw, ktime_t mi)
{
	ktime_t now = ktime_get();
	s64 ns;

	d->meter.frames++;
	d->meter.hw_ns += ktime_to_ns(hw);
	d->meter.mi_ns += ktime_to_ns(mi);
	if (d->meter.frames < 30)
		return;
	ns = ktime_to_ns(ktime_sub(now, d->meter.at));
	if (ns <= 0)
		return;
	d->fps[0] = (u32)div64_s64((s64)d->meter.frames * NSEC_PER_SEC, ns);
	d->fps[1] = (u32)div64_s64((s64)d->meter.frames * 100 * NSEC_PER_SEC, ns) % 100;
	d->util_hw = (u32)div64_s64(d->meter.hw_ns * 100, ns);
	d->util_mi = (u32)div64_s64(d->meter.mi_ns * 100, ns);
	d->peak_hw = max(d->peak_hw, d->util_hw);
	d->peak_mi = max(d->peak_mi, d->util_mi);
	d->meter.at = now;
	d->meter.frames = 0;
	d->meter.hw_ns = d->meter.mi_ns = 0;
}

/* ---- the view (spec §12.2) ---- */

static const char *const codec_name[] = { "H264", "H265", "JPGE" };

/* the devices shown: the one asked for, or with show_all every one with a channel */
static bool shown(struct venc_dev *d, u32 dev)
{
	int i;

	if (!d->inited)
		return false;
	if (!show_all)
		return d->id == dev;
	for (i = 0; i < CHNS; i++)
		if (d->chns[i] && d->chns[i]->created)
			return true;
	return false;
}

#define EACH_CHN(dev, d, c) \
	for (d = devs; d < devs + DEVS; d++) \
		if (shown(d, dev)) \
			for (c = d->chns; c < d->chns + CHNS; c++) \
				if (*c && (*c)->created)

static int dump_dev(struct dbg h, u32 dev, void *usr)
{
	struct venc_dev *d;

	mutex_lock(&api);
	if (show_all)
		P("\n------------------------------ All VENC Dev info ------------------------------");
	P("\n------------------------------- VENC%2d Dev info -------------------------------\n", dev);
	P("%7s%8s%12s%15s%15s%16s%15s%12s%15s%12s\n", "DevId", "IrqNum", "IsrTotalCnt", "IsrFrmDoneCnt",
	  "IsrBufFullCnt", "IsrSliceDoneCnt", "IsrRingFullCnt", "IsrReEncCnt", "IsrTimeoutCnt", "IsrOtherCnt");
	for (d = devs; d < devs + DEVS; d++)
		if (shown(d, dev)) {
			P("%7d", d->id);
			if (d->id == 0)
				P("%4d/%3d", 0, 0);
			else
				P("%8d", 0);
			P("%12d%15d%9d,%4d%16d%15d%12d%15d%12d\n", d->isr[0], d->isr[1], d->isr[2], d->isr[4], d->isr[3],
			  d->isr[5], d->isr[6], d->isr[7], d->isr[8]);
		}
	P("%7s%12s%18s%8s%8s%8s%8s%8s%12s%4s\n", "DevId", "MaxTaskCnt", "WorkingTaskCnt", "UtilHw", "UtilMi", "PeakHw",
	  "PeakMi", "FPS", "MbRate", " %");
	for (d = devs; d < devs + DEVS; d++)
		if (shown(d, dev))
			P("%7d%12d%18d%8d%8d%8d%8d%5d.%02d%12d%4d\n", d->id, d->tasks_max, atomic_read(&d->in_flight),
			  d->util_hw, d->util_mi, d->peak_hw, d->peak_mi, d->fps[0], d->fps[1], d->mb_rate,
			  d->mb_rate * 100 / (d->id < 8 ? 664062 : 489600));
	P("%7s%12s%12s%12s%12s%12s%11s%5s%5s%10s%10s\n", "DevId", "SupportRing", "SupportImi", "NeedPadding",
	  "CmdqHandle", "CmdqBufSize", "ResetTime", "MaxW", "MaxH", "AlignMaxW", "AlignMaxH");
	for (d = devs; d < devs + DEVS; d++)
		if (shown(d, dev)) {
			u8 *cp = d->caps[d->id < 2 ? 0 : 2];

			P("%7d%12d%12d%12d%12p%12x%11d%5d%5d%10d%10d\n", d->id, cp[8], cp[0xa], cp[9], d->cmdq,
			  d->cmdq_size, 0, d->max_w, d->max_h, d->max_w, d->max_h);
		}
	if (mock_in && mock_in[0])
		P("mock_in: %s\n", mock_in);
	mutex_unlock(&api);
	return 0;
}

static int dump_chn(struct dbg h, u32 dev, void *usr)
{
	struct venc_dev *d;
	struct venc_chn **pc, *c;
	bool head = false;
	int i;

	mutex_lock(&api);
	P("\n------------------------------- VENC%2d CHN info -------------------------------\n", dev);
	P("%5s%15s%15s%15s\n", "ChnId", "IsrBufFullCnt", "IsrRingFullCnt", "IsrReEncCnt");
	EACH_CHN(dev, d, pc) {
		c = *pc;
		P("%5d%9d,%4d%15d%15d\n", c->id, c->isr_full[0], c->isr_full[1], c->isr_ring, c->isr_reenc);
	}
	P("%5s%7s%8s%10s%12s%9s%9s%11s\n", "ChnId", "DevId", "bStart", "RefMemPA", "RefMemSize", "AlMemPA", "AlMemVA",
	  "AlMemSize");
	EACH_CHN(dev, d, pc) {
		c = *pc;
		P("%5d%7d%8d%10llX%12d%9llX%9p%11d\n", c->id, d->id, c->started, c->ref_mem.pa, c->ref_mem.size,
		  c->al_mem.pa, c->al_mem.va, c->al_mem.size);
	}
	P("%5s%7s%8s%6s%9s%13s%8s%10s%8s%11s\n", "ChnId", "State", "EnPred", "base", "enhance", "MaxStreamCnt",
	  "Fps_1s", "kbps1s", "Fps10s", "kbps10s");
	EACH_CHN(dev, d, pc) {
		c = *pc;
		P("%5d%7d%8d%6d%9d%13d%5d.%02d%10d%5d.%02d%11d\n", c->id, 0, c->ref.pred, c->ref.base, c->ref.enhance,
		  c->max_streams, c->fps1[0], c->fps1[1], c->kbps1, c->fps10[0], c->fps10[1], c->kbps10);
	}
	P("%5s%9s%15s%15s%15s%15s\n", "ChnId", "QueryCnt", "GetStreamCnt", "RlsStreamCnt", "PollReadyCnt",
	  "PollFailCnt");
	EACH_CHN(dev, d, pc) {
		c = *pc;
		P("%5d%9d%15d%15d%15d%15d\n", c->id, c->n_query, c->n_get, c->n_release, c->n_poll_ready,
		  c->n_poll_fail);
	}
	P("%5s%7s%7s%7s%7s%10s%10s%15s%20s%10s%10s%10s\n", "ChnId", "FrmIdx", "BufW", "BufH", "Stride", "ContentW",
	  "ContentH", "RingStartLine", "RingRealTotalHeight", "YBufSize", "BufSize", "Gradient");
	EACH_CHN(dev, d, pc) {
		c = *pc;
		P("%5d%7d%7d%7d%7d%10d%10d%15d%20d%10d%10d%10d\n", c->id, c->g_slot, c->g_w, c->g_h, c->g_stride, c->g_cw,
		  c->g_ch, c->g_start, c->g_total, c->g_ysize, c->g_bufsize, c->g_gradient);
	}
	P("%5s%17s%18s%18s%18s\n", "ChnId", "SuperFrmCfgMode", "SuperIFrmBitsThr", "SuperPFrmBitsThr",
	  "SuperBFrmBitsThr");
	EACH_CHN(dev, d, pc) {
		c = *pc;
		P("%5d%17d%18d%18d%18d\n", c->id, c->sf.mode, c->sf.i, c->sf.p, c->sf.b);
	}
	EACH_CHN(dev, d, pc) {
		c = *pc;
		for (i = 0; i < ROIS; i++)
			if ((u8)c->roi[i][4] == 1 && c->roi[i][8]) {
				if (!head)
					P("%5s%10s%10s%10s%10s%10s\n", "ChnId", "RoiIdx", "RoiX", "RoiY", "RoiW", "RoiH");
				head = true;
				P("%5d%10d%10d%10d%10d%10d\n", c->id, i, c->roi[i][6], c->roi[i][7], c->roi[i][8],
				  c->roi[i][9]);
			}
	}
	EACH_CHN(dev, d, pc) {
		c = *pc;
		P("----------------------------chn%u pipeline delay in us----------------------------\n", c->id);
		P("%20s%15s%15s%15s%15s\n", "Flow", "Min", "Max", "Avg", "Diff");
		P("%20s%15lld%15lld%15lld%15lld\n", "GetStream", c->getstream.min == U64_MAX ? -1LL : c->getstream.min,
		  c->getstream.max, c->getstream.avg, c->getstream.last);
	}
	mutex_unlock(&api);
	return 0;
}

static int dump_in(struct dbg h, u32 dev, void *usr)
{
	struct venc_dev *d;
	struct venc_chn **pc, *c;
	bool head = false;

	mutex_lock(&api);
	P("----------------------------- InputPort of dev:%2d -----------------------------\n", dev);
	EACH_CHN(dev, d, pc) {
		c = *pc;
		if (!head)
			P("%5s%7s%8s%12s%6s%6s%10s%9s%10s\n", "ChnId", "Width", "Height", "SrcFrmRate", "MaxW", "MaxH",
			  "FrameCnt", "DropCnt", "BlockCnt");
		head = true;
		P("%5d%7d%8d%6d/%-5d%6d%6d%10d%9d%10d\n", c->id, *c->pic_w, *c->pic_h, c->fps_num, c->fps_den, *c->max_w,
		  *c->max_h, c->n_in, c->n_in_drop, c->n_in_block);
	}
	mutex_unlock(&api);
	return 0;
}

static int dump_out(struct dbg h, u32 dev, void *usr)
{
	struct venc_dev *d;
	struct venc_chn **pc, *c;
	bool head = false;

	mutex_lock(&api);
	P("---------------------------- OutputPort of dev:%2d -----------------------------\n", dev);
	EACH_CHN(dev, d, pc) {
		bool h26x;

		c = *pc;
		h26x = c->attr.w[A_TYPE] != JPEG;
		if (c->pool) {
			mi_sys_Ringpool_GetRecordUnreadNum(c->pool, c->id, 0, &c->unread);
			mi_sys_Ringpool_GetRecordTotalNum(c->pool, c->id, 0, &c->closed);
		}
		if (!head)
			P("%5s%7s%9s %9s%13s%8s%10s%10s%9s%10s%15s%14s%15s\n", "ChnId", "CODEC", "Profile", "BufSize",
			  "MinAllocSize", "RefNum", "bByFrame", "FrameCnt", "DropCnt", "ReEncCnt", "RingUnreadCnt",
			  "RingTotalCnt", "UsrLockedCnt");
		head = true;
		P("%5d%7s%9d %9d%13d%8d%10d%10d%9d%10d%15d%14d%15d\n", c->id, c->type < 3 ? codec_name[c->type] : "????",
		  h26x ? c->attr.w[4] : 0, c->ring_size, c->min_rec_now, h26x ? c->attr.w[9] : 0, c->by_frame, c->n_out,
		  c->n_out_drop, c->n_reenc, c->unread, c->closed, atomic_read(&c->held));
	}
	mutex_unlock(&api);
	return 0;
}

/* ---- the commands (spec §12.1) ---- */

struct cmd { const char *name; u32 argc; cmd_fn fn; const char *help; };
static const struct cmd cmds[];

static int help(struct dbg h, const char *name)
{
	const struct cmd *c;

	for (c = cmds; c->name; c++)
		if (!strcmp(c->name, name))
			P("\n%s %s", c->name, c->help);
	return E_FAILED;
}

/* fewer words than the command needs, or -h / help: its help */
static bool asks_help(u32 argc, char **argv, u32 need)
{
	return argc <= need || !strcmp(argv[1], "-h") || !strcmp(argv[1], "help");
}

static struct venc_chn *cmd_chn(struct dbg h, u32 dev, const char *s)
{
	u32 id;

	if (kstrtou32(s, 0, &id) || id >= CHNS || dev >= DEVS || !devs[dev].chns[id] || !devs[dev].chns[id]->created) {
		P("[ERROR] chn:%s not created error\n", s);
		return NULL;
	}
	return devs[dev].chns[id];
}

#define DUMP_CMD(fn, cnt, path, need) \
static int fn(struct dbg h, u32 dev, u32 argc, char **argv, void *usr) \
{ \
	struct venc_chn *c; \
	int k; \
	if (asks_help(argc, argv, need)) \
		return help(h, argv[0]); \
	c = cmd_chn(h, dev, argv[1]); \
	if (!c || kstrtoint(argv[2], 0, &k)) \
		return E_UNEXIST; \
	mutex_lock(&c->dev->lock); \
	strscpy(c->path, argv[3], sizeof(c->path)); \
	c->cnt = k; \
	mutex_unlock(&c->dev->lock); \
	return 0; \
}
DUMP_CMD(cmd_dump_in, dump_in_n, dump_in_path, 3)
DUMP_CMD(cmd_dump_out, dump_out_n, dump_out_path, 3)
DUMP_CMD(cmd_dump_map, dump_map_n, dump_map_path, 3)

static int cmd_dump_in_big(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct venc_chn *c;
	u32 bytes = 0;
	int k;

	if (asks_help(argc, argv, 3))
		return help(h, argv[0]);
	c = cmd_chn(h, dev, argv[1]);
	if (!c || kstrtoint(argv[2], 0, &k))
		return E_UNEXIST;
	if (argc > 4 && kstrtou32(argv[4], 0, &bytes))
		return E_PARAM;
	mutex_lock(&c->dev->lock);
	strscpy(c->dump_big_path, argv[3], sizeof(c->dump_big_path));
	c->dump_big_n = k;
	c->dump_big_bytes = bytes;
	mutex_unlock(&c->dev->lock);
	return 0;
}

static int cmd_show_all(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	int v;

	if (asks_help(argc, argv, 1))
		return help(h, argv[0]);
	if (!strcmp(argv[1], "-g") || !strcmp(argv[1], "get")) {
		P("dev:%d %s=%d\n", dev, argv[0], show_all);
		return 0;
	}
	if (kstrtoint(argv[1], 0, &v)) {
		P("[ERROR] dev:%d argc:%d, argument error\n", dev, argc);
		return E_PARAM;
	}
	show_all = clamp(v, 0, 1);
	P("dev:%d set %s to %d\n", dev, argv[0], show_all);
	return 0;
}

static int cmd_frame_cnt(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct venc_chn *c;
	int v;

	if (asks_help(argc, argv, 1) || kstrtoint(argv[1], 0, &v)) {
		c = devs[dev].chns[0];
		if (c && c->created)
			pr_info("%d\n", c->n_out);
		return help(h, argv[0]);
	}
	v = clamp(v, 0, CHNS - 1);
	P("dev:%d set %s to %d\n", dev, argv[0], v);
	c = devs[dev].chns[v];
	if (!c || !c->created) {
		P("[ERROR] chn:%d not created error\n", v);
		return E_UNEXIST;
	}
	pr_info("%d\n", c->n_out);
	return 0;
}

/* drop_out / drop_in <chn|a> <d|r>: drop or let through one or all channels' output / input */
static int drop_cmd(struct dbg h, u32 dev, u32 argc, char **argv, bool out)
{
	struct venc_chn *c;
	bool on;
	int i;

	if (asks_help(argc, argv, 2))
		return help(h, argv[0]);
	on = argv[2][0] == 'd';
	if (argv[1][0] == 'a') {
		for (i = 0; i < CHNS; i++) {
			c = devs[dev].chns[i];
			if (c && c->created) {
				if (out)
					c->drop_records = on;
				else
					c->drop_in = on;
			}
		}
		return 0;
	}
	c = cmd_chn(h, dev, argv[1]);
	if (!c)
		return E_UNEXIST;
	if (out)
		c->drop_records = on;
	else
		c->drop_in = on;
	return 0;
}

static int cmd_drop_out(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	return drop_cmd(h, dev, argc, argv, true);
}

static int cmd_drop_in(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	return drop_cmd(h, dev, argc, argv, false);
}

/* dump_dram <chn> <path>: the channel's private buffer into a file */
static int cmd_dump_dram(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct venc_chn *c;
	char name[0x100];

	if (asks_help(argc, argv, 2))
		return help(h, argv[0]);
	c = cmd_chn(h, dev, argv[1]);
	if (!c)
		return E_UNEXIST;
	mutex_lock(&c->dev->lock);
	if (c->al_mem.va) {
		snprintf(name, sizeof(name), "%s/venc_dev%u_chn%u_algo.bin", argv[2], dev, c->id);
		write_file(name, c->al_mem.va, c->al_mem.size);
	}
	mutex_unlock(&c->dev->lock);
	return 0;
}

static int cmd_run_sh(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	int v;

	if (asks_help(argc, argv, 2) || kstrtoint(argv[1], 0, &v))
		return help(h, argv[0]);
	devs[dev].run_sh = !!v;
	strscpy(devs[dev].sh_path, argv[2], sizeof(devs[dev].sh_path));
	return 0;
}

static int cmd_en_recover(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	int v;

	if (asks_help(argc, argv, 1) || kstrtoint(argv[1], 0, &v))
		return help(h, argv[0]);
	devs[dev].en_recover = !!v;
	return 0;
}

static int cmd_show_out(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct venc_chn *c;
	u32 id;

	if (asks_help(argc, argv, 1)) {
		help(h, argv[0]);
		return 0;
	}
	if (kstrtou32(argv[1], 0, &id)) {
		P("[ERROR] dev:%d chn:%s argc:%d, argument error\n", dev, argv[1], argc);
		return E_PARAM;
	}
	if (id >= CHNS) {
		P("[ERROR] chn:%d error\n", id);
		return E_PARAM;
	}
	c = devs[dev].chns[id];
	if (!c || !c->created) {
		P("[ERROR] chn:%d not created error\n", id);
		return E_UNEXIST;
	}
	if (c->pool)
		mi_sys_RingPool_DumpRecordInfo(c->pool);
	return 0;
}

/* search_window <chn> <hw> <vw>: the inter-prediction search window of an H.26x channel */
static int cmd_search_window(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct venc_chn *c;
	u32 p[10], hw, vw, id;

	if (asks_help(argc, argv, 3) || kstrtou32(argv[2], 0, &hw) || kstrtou32(argv[3], 0, &vw))
		return help(h, argv[0]);
	c = cmd_chn(h, dev, argv[1]);
	if (!c)
		return E_UNEXIST;
	if (c->attr.w[A_TYPE] != H264 && c->attr.w[A_TYPE] != H265)
		return E_SUPPORT;
	id = c->attr.w[A_TYPE] == H264 ? 0x80000008 : 0x80010007;
	memset(p, 0, sizeof(p));
	p[0] = c->attr.w[A_TYPE] == H264 ? 0x18 : 0x28;
	p[1] = 1;
	mutex_lock(&c->dev->lock);
	if (!mhal_get(c, id, p)) {
		p[2] = hw;
		p[3] = vw;
		mhal_set(c, id, p);
	}
	mutex_unlock(&c->dev->lock);
	return 0;
}

static int cmd_force_reset(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct venc_chn *c;
	int on, period = 30;

	if (asks_help(argc, argv, 2) || kstrtoint(argv[2], 0, &on))
		return help(h, argv[0]);
	c = cmd_chn(h, dev, argv[1]);
	if (!c)
		return E_UNEXIST;
	if (argc > 3 && kstrtoint(argv[3], 0, &period))
		return E_PARAM;
	c->force_reset = !!on;
	c->force_period = period < 1 ? 30 : period;
	c->force_count = 0;
	return 0;
}

static int cmd_use_ring_ref(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	if (asks_help(argc, argv, 1))
		return help(h, argv[0]);
	if (!strcmp(argv[1], "on"))
		use_ring_ref = 1;
	else if (!strcmp(argv[1], "off"))
		use_ring_ref = 0;
	else
		return help(h, argv[0]);
	return 0;
}

static const struct cmd cmds[] = {
	{ "dump_in", 3, cmd_dump_in, "$chn $frames $path: the next input frames into files" },
	{ "dump_in_big", 4, cmd_dump_in_big, "$chn $frames $path [$bytes]: the input of frames that came out big" },
	{ "dump_out", 3, cmd_dump_out, "$chn $frames $path: the next encoded frames into files" },
	{ "show_all", 1, cmd_show_all, "[0-1]: 0 the device asked for, 1 every device with a channel" },
	{ "frame_cnt", 1, cmd_frame_cnt, "$chn: the channel's encoded frames into the kernel log" },
	{ "drop_out", 2, cmd_drop_out, "$chn|a d|r: drop or keep the encoded frames" },
	{ "drop_in", 2, cmd_drop_in, "$chn|a d|r: drop or keep the input frames" },
	{ "dump_dram", 2, cmd_dump_dram, "$chn $path: the channel's private buffer into a file" },
	{ "dump_map", 3, cmd_dump_map, "$chn $times $path: the applied custom map into files" },
	{ "run_sh", 2, cmd_run_sh, "$on $script: a script run when the encoder hangs" },
	{ "en_recover", 1, cmd_en_recover, "$on: recover the encoder when it hangs" },
	{ "show_out", 1, cmd_show_out, "$chn: the channel's ring records into the kernel log" },
	{ "search_window", 3, cmd_search_window, "$chn $hw $vw: the inter-prediction search window" },
	{ "force_reset", 3, cmd_force_reset, "$chn $on [$frames]: a codec reset every so many frames" },
	{ "use_ring_ref", 1, cmd_use_ring_ref, "on|off: the reconstructed picture over its reference" },
	{ NULL },
};

static int on_help(struct dbg h, u32 dev, void *usr)
{
	const struct cmd *c;

	P("\n====================== MI_VENC Help =====================\n");
	for (c = cmds; c->name; c++)
		P("\n\e[1;33m%s\e[0m usage: %s\n", c->name, c->help);
	return 0;
}

struct dumps venc_dumps = { dump_dev, dump_chn, dump_in, dump_out, on_help };

void proc_register(struct venc_dev *d)
{
	const struct cmd *c;

	for (c = cmds; c->name; c++)
		mi_sys_RegistCommand(c->name, c->argc, c->fn, d->sys);
}
