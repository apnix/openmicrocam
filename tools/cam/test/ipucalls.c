/* SPDX-License-Identifier: MIT-0 */
/*
 * ipucalls: the IPU kernel module's interface called on the camera, one line a call: /dev/mi_ipu's ioctls raw (the
 * device counts, the lock, the firmware record, the ids, the refusals that need no firmware), then through the
 * vendor's libmi_ipu the firmware's start, a channel on a compiled model, its tensors and invokes (the outputs' sums),
 * a second process attached to the same firmware and dying with a channel open, the stop; /sys/dla/ and the proc
 * commands of /proc/mi_modules/mi_ipu/mi_ipu0 between. ipucompare.py runs it on the stock mi_ipu.ko and on ours and
 * compares the lines; numbers that change from run to run (pids, times, addresses, the clock) are printed as such.
 *
 * Never sent: the calls that reach the firmware while it is not running (a mailbox write to a powered-off NPU), and
 * the table slots 0, 1, 4 and 5 the stock module has no handler for.
 *
 * usage: ipucalls <model file>     (ctester.sh, LDLIBS="-lmi_ipu -lcam_fs_wrapper")
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

struct dev_attr { uint32_t max_var, yuv_w, yuv_h, xrgb_w; };
struct chn_attr { uint32_t subnet, out_depth, in_depth; };
struct tensor { void *va[2]; uint64_t pa[2]; };
struct vec { uint32_t count; struct tensor t[61]; };
struct tdesc {
	uint32_t dims, format, shape[8];
	char name[256];
	uint32_t inner;
	float scale;
	int64_t zero;
	int32_t aligned;
};
struct io_desc { uint32_t n_in, n_out; struct tdesc in[61], out[61]; };
struct static_info { uint32_t var, size; };

int MI_SYS_Init(uint16_t soc);
int MI_SYS_FlushInvCache(void *va, uint32_t size);
int MI_IPU_CreateDevice(struct dev_attr *, void *, char *, uint32_t);
int MI_IPU_DestroyDevice(void);
int MI_IPU_CreateCHN(uint32_t *, struct chn_attr *, void *, char *);
int MI_IPU_DestroyCHN(uint32_t);
int MI_IPU_GetInOutTensorDesc(uint32_t, struct io_desc *);
int MI_IPU_GetInputTensors(uint32_t, struct vec *);
int MI_IPU_PutInputTensors(uint32_t, struct vec *);
int MI_IPU_GetOutputTensors(uint32_t, struct vec *);
int MI_IPU_PutOutputTensors(uint32_t, struct vec *);
int MI_IPU_Invoke(uint32_t, struct vec *, struct vec *);
int MI_IPU_GetOfflineModeStaticInfo(void *, char *, struct static_info *);

static int fd;
static char *model;

static int io(unsigned nr, unsigned dir, uint32_t size, void *p, uint32_t len)
{
	struct { uint32_t len, pad; uint64_t ptr; } w = { len, 0, (uint64_t)(uintptr_t)p };
	int rc = ioctl(fd, _IOC(dir, 'i', nr, size), p || len ? &w : NULL);

	return rc == -1 ? -errno : rc;
}

#define RW (_IOC_READ | _IOC_WRITE)

static uint32_t sum(const void *p, uint32_t n)
{
	const uint8_t *b = p;
	uint32_t s = 0x811c9dc5;

	while (n--)
		s = (s ^ *b++) * 0x01000193;
	return s;
}

static void line(const char *name, int rc, const char *fmt, ...)
{
	char out[4096] = "";
	va_list ap;

	if (fmt) {
		va_start(ap, fmt);
		vsnprintf(out, sizeof(out), fmt, ap);
		va_end(ap);
	}
	printf("%s: rc=%08x%s%s\n", name, (uint32_t)rc, *out ? " " : "", out);
	fflush(stdout);
}

/* a sysfs or proc file, its lines joined */
static void file(const char *name, const char *path)
{
	char buf[4096], *p;
	FILE *f = fopen(path, "r");
	size_t n = f ? fread(buf, 1, sizeof(buf) - 1, f) : 0;

	if (f)
		fclose(f);
	buf[n] = 0;
	for (p = buf; *p; p++)
		if (*p == '\n')
			*p = '|';
	line(name, f ? 0 : -1, "'%s'", buf);
}

static void store(const char *name, const char *path, const char *v)
{
	int f = open(path, O_WRONLY), rc;

	rc = f < 0 ? -errno : (write(f, v, strlen(v)) < 0 ? -errno : 0);
	if (f >= 0)
		close(f);
	line(name, rc, "'%s'", v);
}

/* a proc command: what it printed to the kernel log (mi_sys's own part of the file is its heap's layout, not the
 * module's); `count` gives only the number of lines (the timing records of a statistic differ from run to run) */
static void proc_cmd(const char *name, const char *cmd, int count)
{
	char sh[512];

	snprintf(sh, sizeof(sh), "dmesg -c >/dev/null; echo %s > /proc/mi_modules/mi_ipu/mi_ipu0; "
		 "dmesg | sed 's/^\\[[ 0-9.]*\\] //' | grep -v 'client \\[' %s | tr '\\n' '|' > /tmp/ipucmd.txt", cmd,
		 count ? "| wc -l" : "");
	if (system(sh))
		fprintf(stderr, "%s: the shell failed\n", name);
	file(name, "/tmp/ipucmd.txt");
}

static void raw_calls(void)
{
	uint8_t rec[0x148], back[0x148], ver[0x50] = "hash-of-test", name[0x40];
	uint32_t w[9], id, info[3];
	int i, rc;

	line("alive", io(15, 0, 0, NULL, 0), NULL);
	rc = io(16, 0, 0, NULL, 0);
	line("record up", rc, NULL);
	line("record down", io(17, 0, 0, NULL, 0), NULL);
	line("lock", io(13, 0, 0, NULL, 0), NULL);
	line("unlock", io(14, 0, 0, NULL, 0), NULL);
	memset(info, 0x5a, sizeof(info));
	rc = io(22, RW, 12, info, 12);
	line("firmware info", rc, "%x %x %x", info[0], info[1], info[2]);
	memset(name, 0, sizeof(name));
	rc = io(21, RW, 0x40, name, 0x40);
	line("mma name", rc, "'%s'", name);
	for (i = 0; i < (int)sizeof(rec); i++)
		rec[i] = (uint8_t)(i * 3);
	line("set fwmem", io(18, RW, 0x148, rec, 0x148), NULL);
	memset(back, 0, sizeof(back));
	rc = io(19, RW, 0x148, back, 0x148);
	line("get fwmem", rc, "%s", memcmp(rec, back, sizeof(rec)) ? "differs" : "same");
	strcpy((char *)ver + 0x30, "v-test");
	line("set lib version", io(23, RW, 0x50, ver, 0x50), NULL);
	file("sysfs version, test lib", "/sys/dla/version");
	memset(ver, 0, sizeof(ver));
	line("set lib version empty", io(23, RW, 0x50, ver, 0x50), NULL);

	/* ids */
	id = 0xdead;
	rc = io(7, RW, 4, &id, 4);
	line("get id", rc, "%x", id);
	file("task_channel with an id", "/sys/dla/task_channel");
	rc = io(8, RW, 4, &id, 4);
	line("put id", rc, NULL);
	line("put id again", io(8, RW, 4, &id, 4), NULL);
	id = 48;
	line("put id 48", io(8, RW, 4, &id, 4), NULL);
	id = 0xffffffff;
	line("put id -1", io(8, RW, 4, &id, 4), NULL);
	for (i = 0; i < 49; i++) {
		id = 0;
		rc = io(7, RW, 4, &id, 4);
		if (i >= 46)
			line("get id, filling", rc, "%x", id);
	}
	for (i = 0; i < 48; i++) {
		id = i;
		io(8, RW, 4, &id, 4);
	}

	/* refusals that reach no firmware */
	memset(w, 0, sizeof(w));
	w[0] = 5;
	w[1] = 48;
	line("create chn 48", io(9, RW, 0x24, w, 0x24), NULL);
	w[0] = 1;
	line("destroy chn 48", io(10, RW, 0x24, w, 0x24), NULL);
	w[1] = 7;
	line("destroy chn 7 absent", io(10, RW, 0x24, w, 0x24), NULL);
	{
		static uint8_t r[0x7c0];

		*(uint32_t *)r = 48;
		line("invoke chn 48", io(6, RW, 0x7c0, r, 0x7c0), NULL);
		*(uint32_t *)r = 7;
		line("invoke chn 7 absent", io(6, RW, 0x7c0, r, 0x7c0), NULL);
	}
	line("nr 24", io(24, RW, 4, w, 4), NULL);
	line("len over size", io(22, RW, 12, info, 16), NULL);
	line("write with len 0", io(18, RW, 0x148, rec, 0), NULL);
	line("none with a wrapper", io(15, 0, 0, w, 4), NULL);
	line("alive after", io(15, 0, 0, NULL, 0), NULL);
}

static void sysfs_all(const char *when)
{
	static const char *const files[] = { "version", "auto_power_on_off", "power", "task_channel",
					     "force_online_mode", "clk_rate" };
	char name[96], path[64];

	for (unsigned i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
		snprintf(name, sizeof(name), "sysfs %s, %s", files[i], when);
		snprintf(path, sizeof(path), "/sys/dla/%s", files[i]);
		file(name, path);
	}
}

static void sysfs_writes(void)
{
	store("auto_power 2", "/sys/dla/auto_power_on_off", "2");
	store("auto_power x", "/sys/dla/auto_power_on_off", "x");
	store("auto_power 1", "/sys/dla/auto_power_on_off", "1");
	store("force_online 2", "/sys/dla/force_online_mode", "2");
	store("force_online 0", "/sys/dla/force_online_mode", "0");
	store("ipu_log 3", "/sys/dla/ipu_log", "3");
	store("ipu_log 0", "/sys/dla/ipu_log", "0");
	store("clk_rate 1234", "/sys/dla/clk_rate", "1234");
	store("clk_rate 1100", "/sys/dla/clk_rate", "1100");
	store("clk_rate 900", "/sys/dla/clk_rate", "900");
	store("power 1 (auto)", "/sys/dla/power", "1");
	file("power after 1", "/sys/dla/power");
	store("power 0 (auto)", "/sys/dla/power", "0");
	file("power after 0", "/sys/dla/power");
}

/* the input written through the cached mapping and flushed, as a caller does: the library flushes only the inputs it
 * converts itself */
static void fill(struct vec *v, const struct io_desc *d, uint32_t seed)
{
	for (uint32_t i = 0; i < v->count; i++) {
		uint8_t *p = v->t[i].va[0];

		for (int32_t j = 0; j < d->in[i].aligned; j++)
			p[j] = (uint8_t)((j * 2654435761u + seed) >> 13);
		MI_SYS_FlushInvCache(p, d->in[i].aligned);
	}
}

/* the outputs zeroed first: the firmware leaves each row's padding as it was, and a fresh buffer holds what its memory
 * held before */
static void clear(struct vec *v, const struct io_desc *d)
{
	for (uint32_t i = 0; i < v->count; i++)
		memset(v->t[i].va[0], 0, d->out[i].aligned);
}

static char *outs(const struct vec *v, const struct io_desc *d)
{
	static char s[512];
	size_t n = 0;

	s[0] = 0;
	for (uint32_t i = 0; i < v->count; i++)
		n += snprintf(s + n, sizeof(s) - n, "%s%08x", i ? "," : "", sum(v->t[i].va[0], d->out[i].aligned));
	return s;
}

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

/* a second process on the same firmware: it attaches, opens a channel, invokes, and dies with it open */
static void child(void)
{
	struct dev_attr a = { 2304000, 16, 2, 16 };
	struct chn_attr c = { 0, 1, 1 };
	static struct io_desc d;
	static struct vec in, out;
	uint32_t chn = 0;
	int rc;

	rc = MI_IPU_CreateDevice(&a, NULL, NULL, 0);
	line("child create device", rc, NULL);
	rc = MI_IPU_CreateCHN(&chn, &c, NULL, model);
	line("child create chn", rc, "chn%u", chn);
	MI_IPU_GetInOutTensorDesc(chn, &d);
	MI_IPU_GetInputTensors(chn, &in);
	MI_IPU_GetOutputTensors(chn, &out);
	fill(&in, &d, 7);
	clear(&out, &d);
	rc = MI_IPU_Invoke(chn, &in, &out);
	line("child invoke", rc, "%s", outs(&out, &d));
	clear(&out, &d);
	rc = MI_IPU_Invoke(chn, &in, &out);
	line("child invoke again", rc, "%s", outs(&out, &d));
	file("child task_channel", "/sys/dla/task_channel");
	_exit(0);
}

static void lib_calls(void)
{
	struct dev_attr a = { 2304000, 16, 2, 16 }, bad = { 2304000, 16, 3, 16 };
	struct chn_attr c = { 0, 2, 2 };
	static struct io_desc d;
	static struct vec in, out, in2, out2;
	struct static_info si;
	uint32_t chn = 0, w[9];
	double t0, t;
	int rc, status;
	pid_t pid;

	rc = MI_IPU_GetOfflineModeStaticInfo(NULL, model, &si);
	line("static info", rc, "%u %u", si.var, si.size);
	line("create device, bad pitch", MI_IPU_CreateDevice(&bad, NULL, NULL, 0), NULL);
	line("alive before", io(15, 0, 0, NULL, 0), NULL);
	t0 = now();
	rc = MI_IPU_CreateDevice(&a, NULL, NULL, 0);
	t = now() - t0;
	line("create device", rc, NULL);
	fprintf(stderr, "firmware start %.0f ms\n", t * 1000);
	if (rc)
		return;
	line("alive", io(15, 0, 0, NULL, 0), NULL);
	file("ipu_log after start", "/sys/dla/ipu_log");
	sysfs_all("running");
	proc_cmd("proc version", "version", 0);
	proc_cmd("proc heap_stat", "heap_stat", 0);
	line("create device 2", MI_IPU_CreateDevice(&a, NULL, NULL, 0), NULL);
	line("destroy device 2", MI_IPU_DestroyDevice(), NULL);

	rc = MI_IPU_CreateCHN(&chn, &c, NULL, model);
	line("create chn", rc, "chn%u", chn);
	if (rc)
		goto out;
	memset(w, 0, sizeof(w));
	w[0] = 5;
	w[1] = chn;
	line("raw create, chn exists", io(9, RW, 0x24, w, 0x24), NULL);
	rc = MI_IPU_GetInOutTensorDesc(chn, &d);
	line("desc", rc, "in%u out%u", d.n_in, d.n_out);
	for (uint32_t i = 0; i < d.n_in + d.n_out; i++) {
		const struct tdesc *e = i < d.n_in ? &d.in[i] : &d.out[i - d.n_in];

		uint32_t sc;

		memcpy(&sc, &e->scale, 4);
		line(i < d.n_in ? "desc in" : "desc out", 0, "'%s' dims%u f%u %u/%u/%u/%u/%u inner%u sc%08x z%lld al%d",
		     e->name, e->dims, e->format, e->shape[0], e->shape[1], e->shape[2], e->shape[3], e->shape[4], e->inner,
		     sc, (long long)e->zero, e->aligned);
	}
	line("get in", MI_IPU_GetInputTensors(chn, &in), "n%u", in.count);
	line("get out", MI_IPU_GetOutputTensors(chn, &out), "n%u", out.count);
	line("get in 2", MI_IPU_GetInputTensors(chn, &in2), "n%u", in2.count);
	line("get out 2", MI_IPU_GetOutputTensors(chn, &out2), "n%u", out2.count);
	file("task_channel with a channel", "/sys/dla/task_channel");
	fill(&in, &d, 1);
	clear(&out, &d);
	t0 = now();
	rc = MI_IPU_Invoke(chn, &in, &out);
	t = now() - t0;
	line("invoke seed 1", rc, "%s", outs(&out, &d));
	fprintf(stderr, "invoke %.1f ms\n", t * 1000);
	rc = MI_IPU_Invoke(chn, &in, &out);
	line("invoke seed 1 again", rc, "%s", outs(&out, &d));
	fill(&in2, &d, 2);
	clear(&out2, &d);
	rc = MI_IPU_Invoke(chn, &in2, &out2);
	line("invoke seed 2, depth 2", rc, "%s", outs(&out2, &d));
	clear(&out2, &d);
	rc = MI_IPU_Invoke(chn, &in2, &out2);
	line("invoke seed 2 again", rc, "%s", outs(&out2, &d));
	proc_cmd("proc ipu_statistic (lines)", "ipu_statistic", 1);
	proc_cmd("proc dma_statistic", "dma_statistic", 0);
	line("put in", MI_IPU_PutInputTensors(chn, &in), NULL);
	line("put out", MI_IPU_PutOutputTensors(chn, &out), NULL);

	/* a second process: attach, a channel, death with it open */
	pid = fork();
	if (pid == 0)
		child();
	waitpid(pid, &status, 0);
	line("child exit", WEXITSTATUS(status), NULL);
	file("task_channel after the child", "/sys/dla/task_channel");
	line("alive after the child", io(15, 0, 0, NULL, 0), NULL);
	fill(&in, &d, 1);
	rc = MI_IPU_Invoke(chn, &in, &out);
	line("invoke seed 1 after the child", rc, "%s", outs(&out, &d));

	line("destroy chn", MI_IPU_DestroyCHN(chn), NULL);
	w[0] = 1;
	w[1] = chn;
	line("raw destroy, chn gone", io(10, RW, 0x24, w, 0x24), NULL);
out:
	line("destroy device", MI_IPU_DestroyDevice(), NULL);
	line("alive after stop", io(15, 0, 0, NULL, 0), NULL);
	line("destroy device again", MI_IPU_DestroyDevice(), NULL);
	sysfs_all("stopped");
	file("ipu_log stopped", "/sys/dla/ipu_log");
	proc_cmd("proc heap_stat stopped", "heap_stat", 0);
	proc_cmd("proc ipu_statistic stopped", "ipu_statistic", 0);
}

int main(int argc, char **argv)
{
	if (argc != 2 && argc != 3) {
		fprintf(stderr, "usage: ipucalls <model file> [ours]\n");
		return 2;
	}
	model = argv[1];
	MI_SYS_Init(0);
	fd = open("/dev/mi_ipu", O_RDWR);
	if (fd < 0) {
		perror("/dev/mi_ipu");
		return 1;
	}
	line("open read-only", open("/dev/mi_ipu", O_RDONLY) < 0 ? -errno : 0, NULL);
	if (argc == 3 && !strcmp(argv[2], "ours"))
		line("destroy firmware before start", io(3, 0, 0, NULL, 0), NULL);
	raw_calls();
	sysfs_all("idle");
	sysfs_writes();
	lib_calls();
	close(fd);
	file("task_channel at the end", "/sys/dla/task_channel");
	return 0;
}
