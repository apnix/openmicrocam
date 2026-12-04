/* /dev/mi_mipitx ioctl and procfs interface, one call a line, for panelcompare.py.
 * Exercises every ioctl (0x00..0x06), refcounted open/close, default and custom lane-swap maps,
 * timing config, procfs read view and clearbuf command, and one frame sent through mi_sys's input
 * buffer. Calls marked UNSAFE break or leak on the stock module (missing payload crashes; closing
 * with an unstarted channel leaks mhal's only instance; a frame makes mhal divide by zero); with
 * STOCK=1 they print «skipped».
 * usage: [STOCK=1] mipitxcalls */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include "mi.h"

#define DEV  "/dev/mi_mipitx"
#define PROC "/proc/mi_modules/mi_mipitx/mi_mipitx0"
#define MOD_MIPITX 0x1e

static int fd, stock;

#define UNSAFE(what) (stock ? (line(what, 0, "skipped"), 0) : 1)

struct chn_attr {
	uint32_t w, h, fmt, lanes;
	uint8_t dclk_delay, pad[3];
	uint32_t dclk, lane_swap_ptr;
};

struct attr_msg {
	uint32_t chn;
	struct chn_attr a;
};

struct timing_msg {
	uint32_t chn;
	uint8_t cfg[9], pad[3];
};

static int call_raw(unsigned long cmd, void *p, unsigned len)
{
	struct { uint32_t len, pad; uint64_t ptr; } w = { len, 0, (uint64_t)(int64_t)(intptr_t)p };
	int r = ioctl(fd, cmd, p ? &w : 0);

	return r == -1 ? -errno : r;
}

static int call_w(unsigned nr, void *p, unsigned len)
{
	return call_raw(_IOC(_IOC_WRITE, 'i', nr, len), p, len);
}

static int call_wr(unsigned nr, void *p, unsigned len)
{
	return call_raw(_IOC(_IOC_READ | _IOC_WRITE, 'i', nr, len), p, len);
}

static void line(const char *what, int rc, const char *more)
{
	printf("%s: rc=%08x%s%s\n", what, (uint32_t)rc, *more ? " " : "", more);
}

static void get_attr(const char *what, uint32_t chn, int with_swap)
{
	struct attr_msg m;
	uint32_t swap[5] = { 9, 9, 9, 9, 9 };
	char s[160] = "";
	int rc;

	memset(&m, 0, sizeof(m));
	m.chn = chn;
	if (with_swap)
		m.a.lane_swap_ptr = (uint32_t)(uintptr_t)swap;
	rc = call_wr(2, &m, sizeof(m));
	if (rc == 0) {
		snprintf(s, sizeof(s), "w=%u h=%u fmt=%u lanes=%u dl=%u dclk=%u swap=%u,%u,%u,%u,%u",
			 m.a.w, m.a.h, m.a.fmt, m.a.lanes, m.a.dclk_delay, m.a.dclk,
			 swap[0], swap[1], swap[2], swap[3], swap[4]);
	}
	line(what, rc, s);
}

static void view(const char *what)
{
	FILE *f = fopen(PROC, "r");
	char l[512], out[4096] = "";
	int on = 0;

	if (!f) {
		line(what, -1, "no file");
		return;
	}
	while (fgets(l, sizeof(l), f)) {
		l[strcspn(l, "\r\n")] = 0;
		if (strstr(l, "start dump MipiTx DEV info"))
			on = 1;
		if (on && *l && strlen(out) + strlen(l) + 3 < sizeof(out)) {
			strcat(out, l);
			strcat(out, " | ");
		}
	}
	fclose(f);
	line(what, on ? 0 : -1, out);
}

/* the interrupt count of the device view: the frames the transmitter finished */
static int isr_count(void)
{
	FILE *f = fopen(PROC, "r");
	char l[512];
	int n = -1, next = 0;

	if (!f)
		return -1;
	while (fgets(l, sizeof(l), f)) {
		if (next) {
			n = atoi(l);
			break;
		}
		next = strstr(l, "IsrCnt") != NULL;
	}
	fclose(f);
	return n;
}

/* one YUYV frame put into the channel's input port; the transmitter answers it with TX_DONE */
static void frame_out(void)
{
	MI_SYS_ChnPort_t cp = { MOD_MIPITX, 0, 0, 0 };
	MI_SYS_BufConf_t conf;
	MI_SYS_BufInfo_t b;
	MI_SYS_BUF_HANDLE hd;
	struct attr_msg m;
	uint32_t chn = 0;
	char s[64];
	int rc, before, i;

	memset(&m, 0, sizeof(m));
	m.a.w = 640; m.a.h = 480; m.a.fmt = 0; m.a.lanes = 2; m.a.dclk = 200000000;
	rc = call_w(0, &m, sizeof(m));
	if (rc == 0)
		rc = call_w(3, &chn, 4);
	if (rc) {
		line("frame out", rc, "create/start");
		return;
	}
	before = isr_count();
	memset(&conf, 0, sizeof(conf));
	conf.eBufType = E_MI_SYS_BUFDATA_FRAME;
	conf.stFrameCfg.u16Width = 640;
	conf.stFrameCfg.u16Height = 480;
	conf.stFrameCfg.eFormat = 0;
	memset(&b, 0, sizeof(b));
	rc = MI_SYS_ChnInputPortGetBufPa(&cp, &conf, &b, &hd, 1000);
	if (rc == 0)
		rc = MI_SYS_ChnInputPortPutBufPa(hd, &b, 0);
	for (i = 0; i < 50 && rc == 0 && isr_count() == before; i++)
		usleep(10000);
	snprintf(s, sizeof(s), "isr=%d", isr_count() - before);
	call_w(4, &chn, 4);
	call_w(1, &chn, 4);
	line("frame out", rc, s);
}

static void command(const char *what, const char *cmd)
{
	int f = open(PROC, O_WRONLY), r;
	char s[32];

	if (f < 0) {
		line(what, -1, "no file");
		return;
	}
	r = (int)write(f, cmd, strlen(cmd));
	close(f);
	snprintf(s, sizeof(s), "wrote=%d", r < 0 ? -errno : r);
	line(what, 0, s);
}

int main(void)
{
	uint32_t chn;
	struct attr_msg am;
	struct timing_msg tm;

	stock = getenv("STOCK") && atoi(getenv("STOCK"));
	MI_SYS_Init(0);
	{
		int ro = open(DEV, O_RDONLY);
		line("open read-only", ro < 0 ? -errno : 0, "");
		if (ro >= 0)
			close(ro);
	}
	fd = open(DEV, O_RDWR);
	if (fd < 0) {
		perror(DEV);
		return 1;
	}

	/* Second open and close keeps device alive (open refcount) */
	{
		int fd2 = open(DEV, O_RDWR);
		line("second open", fd2 < 0 ? -errno : 0, "");
		if (fd2 >= 0)
			close(fd2);
	}

	/* Calls before channel creation */
	chn = 0;
	line("Destroy before create", call_w(1, &chn, 4), "");
	get_attr("GetAttr before create", 0, 0);
	line("Start before create", call_w(3, &chn, 4), "");
	line("Stop before create", call_w(4, &chn, 4), "");
	memset(&tm, 0, sizeof(tm));
	line("SetTiming before create", call_w(6, &tm, sizeof(tm)), "");
	line("GetTiming before create", call_wr(5, &tm, sizeof(tm)), "");

	/* Invalid channel id 1 */
	memset(&am, 0, sizeof(am));
	am.chn = 1;
	line("Create chn 1", call_w(0, &am, sizeof(am)), "");
	chn = 1;
	line("Destroy chn 1", call_w(1, &chn, 4), "");
	line("Start chn 1", call_w(3, &chn, 4), "");
	line("Stop chn 1", call_w(4, &chn, 4), "");

	/* Invalid ioctl and missing payload */
	line("ioctl nr 7", call_w(7, &chn, 4), "");
	if (UNSAFE("Create without payload"))
		line("Create without payload", call_raw(_IOW('i', 0, struct attr_msg), NULL, 0), "");

	view("view empty");
	command("clearbuf bad argc", "clearbuf 0");
	command("clearbuf no chn", "clearbuf 0 1");

	/* Create channel 0 with YUYV (fmt=0), default lane map */
	memset(&am, 0, sizeof(am));
	am.chn = 0;
	am.a.w = 1920; am.a.h = 1080; am.a.fmt = 0; am.a.lanes = 4;
	am.a.dclk_delay = 2; am.a.dclk = 400000000;
	line("Create YUYV", call_w(0, &am, sizeof(am)), "");
	line("Create duplicate", call_w(0, &am, sizeof(am)), "");
	get_attr("GetAttr YUYV noswap", 0, 0);
	get_attr("GetAttr YUYV swap", 0, 1);

	/* State checks: cannot destroy or stop before start */
	chn = 0;
	{
		int rc = call_w(1, &chn, 4);

		line("Destroy unstarted", rc, "");
		if (rc == 0)	/* ours destroys it: made again, so the calls below meet the same channel */
			call_w(0, &am, sizeof(am));
	}
	line("Stop unstarted", call_w(4, &chn, 4), "");

	/* Timing config */
	memset(&tm, 0, sizeof(tm));
	tm.chn = 0;
	for (int i = 0; i < 9; i++)
		tm.cfg[i] = (uint8_t)(i + 1);
	line("SetTiming", call_w(6, &tm, sizeof(tm)), "");
	memset(&tm, 0xaa, sizeof(tm));
	tm.chn = 0;
	{
		char s[64] = "";
		int rc = call_wr(5, &tm, sizeof(tm));
		if (rc == 0)
			snprintf(s, sizeof(s), "%u,%u,%u,%u,%u,%u,%u,%u,%u",
				 tm.cfg[0], tm.cfg[1], tm.cfg[2], tm.cfg[3], tm.cfg[4],
				 tm.cfg[5], tm.cfg[6], tm.cfg[7], tm.cfg[8]);
		line("GetTiming", rc, s);
	}

	/* Start -> double Start -> Destroy while started -> procfs -> Stop -> double Stop -> Destroy */
	line("Start", call_w(3, &chn, 4), "");
	line("Start again", call_w(3, &chn, 4), "");
	line("Destroy while started", call_w(1, &chn, 4), "");
	view("view started");
	command("clearbuf ok", "clearbuf 0 1");
	line("Stop", call_w(4, &chn, 4), "");
	line("Stop again", call_w(4, &chn, 4), "");
	view("view stopped");
	line("Destroy", call_w(1, &chn, 4), "");
	get_attr("GetAttr after destroy", 0, 0);

	/* Create channel 0 with Bayer RAW8 (fmt=0x14) and custom lane swap */
	{
		uint32_t custom[5] = { 1, 2, 3, 4, 0 };
		memset(&am, 0, sizeof(am));
		am.chn = 0;
		am.a.w = 640; am.a.h = 480; am.a.fmt = 0x14; am.a.lanes = 2;
		am.a.dclk_delay = 0; am.a.dclk = 200000000;
		am.a.lane_swap_ptr = (uint32_t)(uintptr_t)custom;
		line("Create RAW8 swap", call_w(0, &am, sizeof(am)), "");
		get_attr("GetAttr RAW8 swap", 0, 1);
		view("view RAW8");
		line("Start RAW8", call_w(3, &chn, 4), "");
		line("Stop RAW8", call_w(4, &chn, 4), "");
		line("Destroy RAW8", call_w(1, &chn, 4), "");
	}

	if (UNSAFE("frame out"))
		frame_out();

	/* Close with unstarted channel leaks mhal's only instance on stock; verify ours recovers */
	if (UNSAFE("close unstarted then recreate")) {
		memset(&am, 0, sizeof(am));
		am.chn = 0;
		am.a.w = 640; am.a.h = 480; am.a.fmt = 0; am.a.lanes = 2; am.a.dclk = 200000000;
		call_w(0, &am, sizeof(am));
		close(fd);
		fd = open(DEV, O_RDWR);
		int rc = fd >= 0 ? call_w(0, &am, sizeof(am)) : -errno;
		if (rc == 0) {
			call_w(3, &chn, 4);
			call_w(4, &chn, 4);
			call_w(1, &chn, 4);
		}
		line("close unstarted then recreate", rc, "");
	}

	if (fd >= 0)
		close(fd);
	return 0;
}
