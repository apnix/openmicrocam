/* SPDX-License-Identifier: MIT-0 */
/*
 * audiolibcalls: libmi_ai.so and libmi_ao.so called function by function against a kernel and an mi_sys this process
 * plays itself — no device opened, nothing on the camera touched. Every call prints one line: its answer, each ioctl
 * it sent (command, wrapper length, the payload as the kernel got it), what it gave back to the caller, the mi_sys
 * calls it made and the waits it slept. audiolibcompare.py runs it on the vendor's libraries and on ours and compares
 * the lines; payload bytes the vendor's leaves unset read 0xaa (the stack is painted before each call).
 *
 * usage: audiolibcalls <libmi_ai.so> <libmi_ao.so> <empty directory for the dump files>
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

/* ---- what the libraries import from libmi_sys and libcam_os_wrapper, played here ---- */

int g_mi_fd_table[36];
int g_last_fd_index = -1;
uint32_t g_mi_fd_semalock[5];
void CamOsTsemDown(void *s) { (void)s; }
void CamOsTsemUp(void *s) { (void)s; }
int CamOsRwsemInit(void *s) { (void)s; return 0; }
void CamOsRwsemDownRead(void *s) { (void)s; }
void CamOsRwsemDownWrite(void *s) { (void)s; }
void CamOsRwsemUpRead(void *s) { (void)s; }
void CamOsRwsemUpWrite(void *s) { (void)s; }
void *CamOsMemAlloc(uint32_t n) { return malloc(n); }
void CamOsMemRelease(void *p) { free(p); }
int _MI_PRINT_GetDebugLevel(void) { return 0; }

static int sleeps;
void CamOsUsSleep(uint32_t us) { (void)us; sleeps++; }
struct cam_time { uint32_t sec, nsec; };
void CamOsGetTimeOfDay(struct cam_time *t) { t->sec = 1000; t->nsec = 0; }

/* the mi_sys log of a call: what it asked */
static char syslog_[512];
static void syslog_add(const char *fmt, ...)
{
	size_t n = strlen(syslog_);
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(syslog_ + n, sizeof(syslog_) - n, fmt, ap);
	va_end(ap);
}

struct chn_port { uint32_t mod, dev, chn, port; };
struct buf_info {
	uint64_t pts;
	uint32_t rsv0[6];
	uint8_t *va;
	uint32_t rsv1;
	uint64_t pa;
	uint32_t size, content;
	uint8_t eof, rsv2[7];
	uint64_t seq;
	uint8_t rest[0xc0];
};

static int port_pipe[2] = { -1, -1 };
static int probe_timeout;
static int getfd_rc, getbuf_rc;
static uint32_t buf_size = 0x600;
static uint64_t buf_seq = 7, buf_pts = 123456;
static uint8_t bufmem[0x4000];

int select(int nfds, fd_set *readfds, fd_set *writefds, fd_set *exceptfds, struct timeval *timeout)
{
	if (probe_timeout && timeout) {
		syslog_add(" select(%ld,%ld)", (long)timeout->tv_sec, (long)timeout->tv_usec);
		if (timeout->tv_usec >= 1000000) {
			errno = EINVAL;
			return -1;
		}
	}
	return ((__typeof__(&select))dlsym(RTLD_NEXT, "select"))(nfds, readfds, writefds, exceptfds, timeout);
}

int MI_SYS_GetFd(struct chn_port *p, int32_t *fd)
{
	syslog_add(" GetFd(%u,%u,%u,%u)", p->mod, p->dev, p->chn, p->port);
	if (getfd_rc)
		return getfd_rc;
	*fd = port_pipe[0];
	return 0;
}

int MI_SYS_CloseFd(int32_t fd)
{
	syslog_add(" CloseFd(%s)", fd == port_pipe[0] ? "port" : "other");
	return 0;
}

int MI_SYS_ChnOutputPortGetBuf(struct chn_port *p, struct buf_info *b, int32_t *h)
{
	syslog_add(" GetBuf(%u,%u,%u,%u)", p->mod, p->dev, p->chn, p->port);
	if (getbuf_rc)
		return getbuf_rc;
	b->pts = buf_pts;
	b->va = bufmem;
	b->size = b->content = buf_size;
	b->seq = buf_seq;
	*h = 0x55;
	return 0;
}

int MI_SYS_ChnOutputPortPutBuf(int32_t h)
{
	syslog_add(" PutBuf(%x)", h);
	return 0;
}

/* ---- the kernel: /dev/mi_ai and /dev/mi_ao ---- */

#define AI_FD 120
#define AO_FD 121

struct io { unsigned long cmd; uint32_t len; uint8_t in[0x140]; uint32_t data_sum, data_len; };
static struct io ios[24];
static int nio, opens, closes, fail_open;
static int next_rc, next_errno, rc_nr = -1;	/* rc_nr: only that nr answers next_rc; -1 every one */
static uint8_t k_mute;
static uint32_t k_data = 1, k_ref = 1;
static uint32_t k_states[8][3], k_nstates, k_state_at;

static uint32_t sum(const uint8_t *p, uint32_t n)
{
	uint32_t s = 0x811c9dc5;

	while (n--)
		s = (s ^ *p++) * 0x01000193;
	return s;
}

int open(const char *path, int flags, ...)
{
	va_list ap;
	mode_t mode = 0;

	va_start(ap, flags);
	if (flags & O_CREAT)
		mode = va_arg(ap, int);
	va_end(ap);
	if (!strcmp(path, "/dev/mi_ai") || !strcmp(path, "/dev/mi_ao")) {
		if (fail_open) {
			errno = ENOENT;
			return -1;
		}
		opens++;
		return path[9] == 'i' ? AI_FD : AO_FD;
	}
	return syscall(SYS_openat, AT_FDCWD, path, flags, mode);
}

int close(int fd)
{
	if (fd == AI_FD || fd == AO_FD) {
		closes++;
		return 0;
	}
	return syscall(SYS_close, fd);
}

int fcntl(int fd, int cmd, ...)
{
	va_list ap;
	long arg;

	va_start(ap, cmd);
	arg = va_arg(ap, long);
	va_end(ap);
	if (fd == AI_FD || fd == AO_FD)
		return cmd == F_DUPFD ? fd : 0;
	return syscall(SYS_fcntl64, fd, cmd, arg);
}

static void answer(int ai, unsigned nr, uint8_t *p, uint32_t len)
{
	uint32_t *w = (uint32_t *)p;

	(void)len;
	if (!p)
		return;
	if (ai) {
		switch (nr) {
		case 0x0e: p[0] = 9; break;
		case 0x01: w[1] = 8000; w[2] = 0; w[3] = 1; w[4] = 0; w[5] = 3; w[6] = 0x50; w[7] = 0; w[8] = 2; break;
		case 0x07: w[2] = 0x00140001; w[3] = 0x00000005; w[4] = 0; break;
		case 0x0a: w[2] = 7; break;
		case 0x10: p[8] = k_mute; break;
		case 0x11: w[2] = k_data; w[3] = k_ref; break;
		}
		return;
	}
	switch (nr) {
	case 0x1b: p[0] = 6; break;
	case 0x01: w[1] = 32000; w[2] = 0; w[3] = 0; w[4] = 0; w[5] = 2; w[6] = 0x140; w[7] = 0; w[8] = 1; break;
	case 0x0a:
		if (k_nstates) {
			uint32_t at = k_state_at < k_nstates ? k_state_at++ : k_nstates - 1;
			memcpy(p + 8, k_states[at], 12);
		}
		break;
	case 0x0c: w[2] = (uint32_t)-5; break;
	case 0x0e: w[2] = (uint32_t)-3; w[3] = 4; break;
	case 0x10: p[8] = k_mute; break;
	case 0x19: w[2] = 0x00f60001; w[3] = 3; w[4] = 0; break;
	}
}

int ioctl(int fd, unsigned long cmd, ...)
{
	struct { uint32_t len, pad; uint64_t ptr; } *wr;
	va_list ap;
	uint8_t *p;
	struct io *io;
	unsigned nr = _IOC_NR(cmd);

	va_start(ap, cmd);
	wr = va_arg(ap, void *);
	va_end(ap);
	if (fd != AI_FD && fd != AO_FD)
		return syscall(SYS_ioctl, fd, cmd, wr);
	p = wr ? (uint8_t *)(uintptr_t)wr->ptr : NULL;
	if (nio < (int)(sizeof(ios) / sizeof(ios[0]))) {
		io = &ios[nio++];
		memset(io, 0, sizeof(*io));
		io->cmd = cmd;
		io->len = wr ? wr->len : 0xffffffff;
		if (p && io->len <= sizeof(io->in))
			memcpy(io->in, p, io->len);
		if (fd == AO_FD && nr == 0x06 && p) {
			/* SendFrame: the samples the frame names, not where they are */
			uint8_t *va = (uint8_t *)(uintptr_t)*(uint32_t *)(p + 0x10);
			uint32_t n = *(uint32_t *)(p + 0x5c);

			io->data_len = n;
			io->data_sum = va && n <= 0x20000 ? sum(va, n) : 0;
			memset(io->in + 0x10, 0, 4);
		}
	}
	if (next_rc && (rc_nr < 0 || rc_nr == (int)nr)) {
		if (next_rc == -1) {
			errno = next_errno ? next_errno : EIO;
			return -1;
		}
		return next_rc;
	}
	answer(fd == AI_FD, nr, p, wr ? wr->len : 0);
	return 0;
}

/* ---- the report ---- */

static void hex(char *dst, const uint8_t *p, uint32_t n)
{
	static const char d[] = "0123456789abcdef";

	while (n--) {
		*dst++ = d[*p >> 4];
		*dst++ = d[*p++ & 15];
	}
	*dst = 0;
}

static void __attribute__((noinline)) paint(void)
{
	uint8_t below[16384];

	memset(below, 0xaa, sizeof below);
	__asm__ volatile("" : : "r"(below) : "memory");
}

static void begin(void)
{
	nio = 0;
	sleeps = 0;
	syslog_[0] = 0;
	paint();
}

static void report(const char *name, int rc, const char *out)
{
	static char line[16384];
	size_t n;
	int i;

	n = snprintf(line, sizeof(line), "%s: rc=%08x", name, (uint32_t)rc);
	for (i = 0; i < nio && n < sizeof(line) - 1024; i++) {
		n += snprintf(line + n, sizeof(line) - n, " io%d=%08lx/%x", i, ios[i].cmd, ios[i].len);
		if (ios[i].len && ios[i].len <= sizeof(ios[i].in)) {
			n += snprintf(line + n, sizeof(line) - n, " in=");
			hex(line + n, ios[i].in, ios[i].len);
			n += strlen(line + n);
		}
		if (ios[i].data_len)
			n += snprintf(line + n, sizeof(line) - n, " data=%x/%08x", ios[i].data_len, ios[i].data_sum);
	}
	snprintf(line + n, sizeof(line) - n, "%s%s%s sleeps=%d opens=%d closes=%d", syslog_, out ? " out=" : "",
		 out ? out : "", sleeps, opens, closes);
	puts(line);
	fflush(stdout);
}

#define CALL(name, call, out) do { begin(); int rc_ = (call); report(name, rc_, out); } while (0)

/* ---- the frames the libraries describe ---- */

struct frame {
	uint32_t width, sound;
	void *va[16];
	uint64_t pts;
	uint32_t seq;
	uint32_t len[16];
	uint32_t pool[2];
	void *src_va[16];
	uint32_t src_len[16];
};
struct aec { struct frame ref; uint8_t valid, rsv[3]; } __attribute__((packed, aligned(4)));

static void where(char *dst, void *p)
{
	if (!p)
		strcpy(dst, "0");
	else if ((uint8_t *)p >= bufmem && (uint8_t *)p < bufmem + sizeof(bufmem))
		sprintf(dst, "b+%x", (unsigned)((uint8_t *)p - bufmem));
	else
		sprintf(dst, "%08x", (unsigned)(uintptr_t)p);
}

static char *frame_text(const struct frame *f)
{
	static char s[2048];
	char a[16], b[16];
	size_t n;
	int i;

	n = sprintf(s, "w%u,s%u,pts%llu,seq%u,pool%x/%x", f->width, f->sound, (unsigned long long)f->pts, f->seq,
		    f->pool[0], f->pool[1]);
	for (i = 0; i < 16; i++) {
		where(a, f->va[i]);
		where(b, f->src_va[i]);
		n += sprintf(s + n, ",%d:%s/%x/%s/%x", i, a, f->len[i], b, f->src_len[i]);
	}
	return s;
}

static uint32_t buf_sum(void)
{
	return sum(bufmem, buf_size);
}

static void buf_fill(void)
{
	for (uint32_t i = 0; i < sizeof(bufmem); i++)
		bufmem[i] = (uint8_t)(i * 7 + 3);
}

/* the dump files the libraries wrote, by name, size and content */
static void dumps_list(const char *dir, const char *tag)
{
	char path[512], line[256];
	struct dirent *e;
	struct stat st;
	DIR *d = opendir(dir);
	uint8_t *data;
	FILE *f;

	if (!d)
		return;
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.')
			continue;
		snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
		if (stat(path, &st))
			continue;
		data = malloc(st.st_size + 1);
		f = fopen(path, "r");
		if (f && data && fread(data, 1, st.st_size, f) == (size_t)st.st_size) {
			snprintf(line, sizeof(line), "%s dump %s: rc=0 size=%ld sum=%08x", tag, e->d_name, (long)st.st_size,
				 sum(data, st.st_size));
			puts(line);
		}
		if (f)
			fclose(f);
		free(data);
		unlink(path);
	}
	closedir(d);
}

#define SYM(h, name) ((__typeof__(&name))must(h, #name))
static void *must(void *h, const char *name)
{
	void *f = dlsym(h, name);

	if (!f) {
		printf("%s: not in the library\n", name);
		exit(2);
	}
	return f;
}

/* ---- libmi_ai ---- */

struct attr {
	uint32_t rate, width, mode, sound, frm_num, pt_num, codec_chn, chn_cnt;
	uint32_t i2s_fmt, mclk;
	uint8_t sync, rsv[3];
	uint32_t tdm_slots, i2s_width;
};

int MI_AI_InitDev(void *);
int MI_AI_DeInitDev(void);
int MI_AI_Init(void);
int MI_AI_DeInit(void);
int MI_AI_SetPubAttr(int, struct attr *);
int MI_AI_GetPubAttr(int, struct attr *);
int MI_AI_ClrPubAttr(int);
int MI_AI_Enable(int);
int MI_AI_Disable(int);
int MI_AI_EnableChn(int, int);
int MI_AI_DisableChn(int, int);
int MI_AI_DupChn(int, int);
int MI_AI_GetFrame(int, int, struct frame *, struct aec *, int);
int MI_AI_ReleaseFrame(int, int);
int MI_AI_SetChnParam(int, int, uint32_t *);
int MI_AI_GetChnParam(int, int, uint32_t *);
int MI_AI_SetVqeVolume(int, int, int);
int MI_AI_GetVqeVolume(int, int, int *);
int MI_AI_SetExtAecChn(int, int, int);
int MI_AI_SetMute(int, int, uint8_t);
int MI_AI_GetMute(int, int, uint8_t *);
void _MI_AI_InitModule(void);

static const char *const ai_gone[] = {
	"MI_AI_EnableReSmp", "MI_AI_DisableReSmp", "MI_AI_SetVqeAttr", "MI_AI_GetVqeAttr", "MI_AI_EnableVqe",
	"MI_AI_DisableVqe", "MI_AI_SetAencAttr", "MI_AI_GetAencAttr", "MI_AI_EnableAenc", "MI_AI_DisableAenc",
	"MI_AI_SaveFile", "MI_AI_SetAedAttr", "MI_AI_GetAedAttr", "MI_AI_EnableAed", "MI_AI_DisableAed",
	"MI_AI_GetAedResult", "MI_AI_SetSslInitAttr", "MI_AI_GetSslInitAttr", "MI_AI_SetSslConfigAttr",
	"MI_AI_GetSslConfigAttr", "MI_AI_EnableSsl", "MI_AI_DisableSsl", "MI_AI_GetSslDoa", "MI_AI_SetBfInitAttr",
	"MI_AI_GetBfInitAttr", "MI_AI_SetBfConfigAttr", "MI_AI_GetBfConfigAttr", "MI_AI_EnableBf", "MI_AI_DisableBf",
	"MI_AI_SetBfAngle",
};

static void frame_case(void *h, const char *name, int dev, int chn, int with_aec, int ms)
{
	struct frame f;
	struct aec a;
	char out[4096];
	int rc;

	memset(&f, 0x5a, sizeof(f));
	memset(&a, 0x5a, sizeof(a));
	buf_fill();
	begin();
	rc = SYM(h, MI_AI_GetFrame)(dev, chn, &f, with_aec ? &a : NULL, ms);
	snprintf(out, sizeof(out), "frame{%s}", frame_text(&f));
	if (with_aec)
		snprintf(out + strlen(out), sizeof(out) - strlen(out), " aec{%s,valid%u}", frame_text(&a.ref), a.valid);
	snprintf(out + strlen(out), sizeof(out) - strlen(out), " buf=%08x", buf_sum());
	report(name, rc, out);
}

static struct frame scratch;

static void ai_tests(void *h, const char *dumps)
{
	struct attr at = { 16000, 0, 0, 0, 0, 160, 0, 1 }, got;
	uint32_t param[3] = { 0x00140001, 0x0000fff6, 0 }, pv[3];
	int vol;
	uint8_t mute;
	char out[256];
	int (*gone)(void);
	size_t i;

	fail_open = 1;
	CALL("ai InitDev no device", SYM(h, MI_AI_InitDev)(NULL), NULL);
	fail_open = 0;
	CALL("ai InitDev", SYM(h, MI_AI_InitDev)(NULL), NULL);
	CALL("ai Init", SYM(h, MI_AI_Init)(), NULL);
	CALL("ai SetPubAttr dev -1", SYM(h, MI_AI_SetPubAttr)(-1, &at), NULL);
	CALL("ai SetPubAttr dev 9", SYM(h, MI_AI_SetPubAttr)(9, &at), NULL);
	CALL("ai SetPubAttr NULL", SYM(h, MI_AI_SetPubAttr)(0, NULL), NULL);
	next_rc = 0xa0042003;
	CALL("ai SetPubAttr refused", SYM(h, MI_AI_SetPubAttr)(0, &at), NULL);
	next_rc = -1;
	CALL("ai SetPubAttr ioctl fails", SYM(h, MI_AI_SetPubAttr)(0, &at), NULL);
	next_rc = 0;
	CALL("ai EnableChn before attr", SYM(h, MI_AI_EnableChn)(0, 0), NULL);
	CALL("ai SetPubAttr", SYM(h, MI_AI_SetPubAttr)(0, &at), NULL);
	memset(&got, 0, sizeof(got));
	begin();
	{
		int rc = SYM(h, MI_AI_GetPubAttr)(0, &got);

		hex(out, (uint8_t *)&got, sizeof(got));
		report("ai GetPubAttr", rc, out);
	}
	CALL("ai GetPubAttr dev 12", SYM(h, MI_AI_GetPubAttr)(12, &got), NULL);
	CALL("ai GetFrame dev not enabled", SYM(h, MI_AI_GetFrame)(0, 0, &scratch, NULL, 0), NULL);
	next_rc = 0xa0042012;
	CALL("ai Enable refused", SYM(h, MI_AI_Enable)(0), NULL);
	next_rc = 0;
	CALL("ai Enable", SYM(h, MI_AI_Enable)(0), NULL);
	CALL("ai Enable dev -3", SYM(h, MI_AI_Enable)(-3), NULL);
	CALL("ai EnableChn chn 1 of 1", SYM(h, MI_AI_EnableChn)(0, 1), NULL);
	CALL("ai EnableChn chn -1", SYM(h, MI_AI_EnableChn)(0, -1), NULL);
	getfd_rc = 0xa0092004;
	CALL("ai EnableChn GetFd fails", SYM(h, MI_AI_EnableChn)(0, 0), NULL);
	getfd_rc = 0;
	next_rc = 0xa0042017;
	CALL("ai EnableChn refused", SYM(h, MI_AI_EnableChn)(0, 0), NULL);
	next_rc = 0;
	setenv("MI_AI_DUMP_PCM_ENABLE", "1", 1);
	setenv("MI_AI_DUMP_ECHO_ENABLE", "1", 1);
	setenv("MI_AI_DUMP_PATH", dumps, 1);
	CALL("ai EnableChn", SYM(h, MI_AI_EnableChn)(0, 0), NULL);
	CALL("ai EnableChn again", SYM(h, MI_AI_EnableChn)(0, 0), NULL);
	CALL("ai GetFrame NULL", SYM(h, MI_AI_GetFrame)(0, 0, NULL, NULL, 0), NULL);
	CALL("ai GetFrame timeout -2", SYM(h, MI_AI_GetFrame)(0, 0, &scratch, NULL, -2), NULL);
	frame_case(h, "ai GetFrame nothing ready", 0, 0, 1, 0);
	frame_case(h, "ai GetFrame nothing ready 5 ms", 0, 0, 0, 5);
	if (write(port_pipe[1], "x", 1) != 1)
		exit(3);
	getbuf_rc = 0xa0092013;
	probe_timeout = 1;
	frame_case(h, "ai GetFrame 1001 ms", 0, 0, 0, 1001);
	probe_timeout = 0;
	frame_case(h, "ai GetFrame GetBuf fails", 0, 0, 0, -1);
	getbuf_rc = 0;
	k_data = 1, k_ref = 1, buf_size = 0x280;
	frame_case(h, "ai GetFrame mono", 0, 0, 1, -1);
	CALL("ai ReleaseFrame", SYM(h, MI_AI_ReleaseFrame)(0, 0), NULL);
	k_mute = 1;
	buf_seq = 9;
	frame_case(h, "ai GetFrame mono muted, seq jump", 0, 0, 1, 20);
	k_mute = 0;
	next_rc = -1, rc_nr = 0x10;
	frame_case(h, "ai GetFrame mute ioctl fails", 0, 0, 0, 0);
	next_rc = 0, rc_nr = -1;
	k_data = 1, k_ref = 0;
	frame_case(h, "ai GetFrame mono no reference", 0, 0, 1, 0);
	k_data = 1, k_ref = 2, buf_size = 0x3c0;
	frame_case(h, "ai GetFrame mono two references", 0, 0, 1, 0);
	CALL("ai ReleaseFrame chn 3", SYM(h, MI_AI_ReleaseFrame)(0, 3), NULL);
	CALL("ai SetChnParam", SYM(h, MI_AI_SetChnParam)(0, 0, param), NULL);
	CALL("ai SetChnParam NULL", SYM(h, MI_AI_SetChnParam)(0, 0, NULL), NULL);
	memset(pv, 0x77, sizeof(pv));
	begin();
	{
		int rc = SYM(h, MI_AI_GetChnParam)(0, 0, pv);

		hex(out, (uint8_t *)pv, sizeof(pv));
		report("ai GetChnParam", rc, out);
	}
	CALL("ai GetChnParam NULL", SYM(h, MI_AI_GetChnParam)(0, 0, NULL), NULL);
	CALL("ai SetVqeVolume", SYM(h, MI_AI_SetVqeVolume)(0, 0, 12), NULL);
	vol = 0x77;
	begin();
	{
		int rc = SYM(h, MI_AI_GetVqeVolume)(0, 0, &vol);

		snprintf(out, sizeof(out), "%d", vol);
		report("ai GetVqeVolume", rc, out);
	}
	CALL("ai GetVqeVolume NULL", SYM(h, MI_AI_GetVqeVolume)(0, 0, NULL), NULL);
	next_rc = 0xa0042003;
	CALL("ai GetVqeVolume refused", SYM(h, MI_AI_GetVqeVolume)(0, 0, &vol), NULL);
	next_rc = 0;
	CALL("ai SetExtAecChn", SYM(h, MI_AI_SetExtAecChn)(0, 0, 1), NULL);
	CALL("ai SetMute", SYM(h, MI_AI_SetMute)(0, 0, 1), NULL);
	mute = 0x77, k_mute = 1;
	begin();
	{
		int rc = SYM(h, MI_AI_GetMute)(0, 0, &mute);

		snprintf(out, sizeof(out), "%u", mute);
		report("ai GetMute", rc, out);
	}
	k_mute = 0;
	CALL("ai ClrPubAttr", SYM(h, MI_AI_ClrPubAttr)(0), NULL);
	next_rc = 0xa0042012;
	CALL("ai DisableChn refused", SYM(h, MI_AI_DisableChn)(0, 0), NULL);
	next_rc = 0;
	CALL("ai DisableChn", SYM(h, MI_AI_DisableChn)(0, 0), NULL);
	CALL("ai DisableChn again", SYM(h, MI_AI_DisableChn)(0, 0), NULL);
	CALL("ai Disable", SYM(h, MI_AI_Disable)(0), NULL);
	CALL("ai ReleaseFrame disabled", SYM(h, MI_AI_ReleaseFrame)(0, 0), NULL);
	dumps_list(dumps, "ai");

	/* stereo: two channels of one device, the second enabled and disabled without its own DisableChn */
	at = (struct attr){ 48000, 0, 0, 1, 0, 256, 0, 2 };
	CALL("ai SetPubAttr stereo", SYM(h, MI_AI_SetPubAttr)(5, &at), NULL);
	CALL("ai Enable stereo", SYM(h, MI_AI_Enable)(5), NULL);
	CALL("ai EnableChn stereo 1", SYM(h, MI_AI_EnableChn)(5, 1), NULL);
	k_data = 2, k_ref = 2, buf_size = 0x800;
	frame_case(h, "ai GetFrame stereo", 5, 1, 1, -1);
	k_mute = 1;
	frame_case(h, "ai GetFrame stereo muted", 5, 1, 1, -1);
	k_mute = 0;
	CALL("ai Disable stereo, channel left on", SYM(h, MI_AI_Disable)(5), NULL);
	CALL("ai EnableChn stereo 1 after", SYM(h, MI_AI_EnableChn)(5, 1), NULL);
	dumps_list(dumps, "ai");

	/* queue: one channel carrying all of them */
	at = (struct attr){ 16000, 0, 0, 2, 0, 128, 0, 4 };
	CALL("ai SetPubAttr queue", SYM(h, MI_AI_SetPubAttr)(1, &at), NULL);
	CALL("ai Enable queue", SYM(h, MI_AI_Enable)(1), NULL);
	CALL("ai EnableChn queue", SYM(h, MI_AI_EnableChn)(1, 0), NULL);
	k_data = 4, k_ref = 2, buf_size = 0x600;
	frame_case(h, "ai GetFrame queue", 1, 0, 1, -1);
	k_mute = 1;
	frame_case(h, "ai GetFrame queue muted", 1, 0, 1, -1);
	k_mute = 0;
	k_ref = 0;
	frame_case(h, "ai GetFrame queue no reference", 1, 0, 1, -1);
	CALL("ai DisableChn queue", SYM(h, MI_AI_DisableChn)(1, 0), NULL);
	dumps_list(dumps, "ai");
	unsetenv("MI_AI_DUMP_PCM_ENABLE");
	unsetenv("MI_AI_DUMP_ECHO_ENABLE");

	/* DupChn: a device another process set up */
	CALL("ai DupChn", SYM(h, MI_AI_DupChn)(3, 0), NULL);
	next_rc = 0xa0042007, rc_nr = 0x02;
	CALL("ai DupChn enable refused", SYM(h, MI_AI_DupChn)(4, 0), NULL);
	next_rc = 0, rc_nr = -1;
	for (i = 0; i < sizeof(ai_gone) / sizeof(ai_gone[0]); i++) {
		gone = must(h, ai_gone[i]);
		CALL(ai_gone[i], gone(), NULL);
	}
	CALL("ai DeInit", SYM(h, MI_AI_DeInit)(), NULL);
	next_rc = -1;
	CALL("ai DeInit ioctl fails", SYM(h, MI_AI_DeInit)(), NULL);
	next_rc = 0;
	CALL("ai DeInitDev", SYM(h, MI_AI_DeInitDev)(), NULL);
	CALL("ai DeInitDev again", SYM(h, MI_AI_DeInitDev)(), NULL);
	begin();
	report("ai version string", 0, *(const char *)must(h, "sstar_mi_so_version_string") ? "set" : "empty");
}

/* ---- libmi_ao ---- */

struct state { uint32_t total, free, busy; };

int MI_AO_InitDev(void *);
int MI_AO_DeInitDev(void);
int MI_AO_Init(void);
int MI_AO_DeInit(void);
int MI_AO_SetPubAttr(int, struct attr *);
int MI_AO_GetPubAttr(int, struct attr *);
int MI_AO_ClrPubAttr(int);
int MI_AO_Enable(int);
int MI_AO_Disable(int);
int MI_AO_EnableChn(int, int);
int MI_AO_DisableChn(int, int);
int MI_AO_DupChn(int, int);
int MI_AO_SendFrame(int, int, struct frame *, int);
int MI_AO_QueryChnStat(int, int, struct state *);
int MI_AO_PauseChn(int, int);
int MI_AO_ResumeChn(int, int);
int MI_AO_ClearChnBuf(int, int);
int MI_AO_SetVolume(int, int, int, uint32_t);
int MI_AO_GetVolume(int, int, int *);
int MI_AO_SetLRVolume(int, int, int, int, uint32_t);
int MI_AO_GetLRVolume(int, int, int *, int *);
int MI_AO_SetMute(int, int, uint8_t);
int MI_AO_GetMute(int, int, uint8_t *);
int MI_AO_SetChnParam(int, int, uint32_t *);
int MI_AO_GetChnParam(int, int, uint32_t *);
int MI_AO_SetSrcGain(int, int);

static const char *const ao_gone[] = {
	"MI_AO_GetAoStartPts", "MI_AO_ReadAoData", "MI_AO_LseekAoData", "MI_AO_EnableReSmp", "MI_AO_DisableReSmp",
	"MI_AO_SetVqeAttr", "MI_AO_GetVqeAttr", "MI_AO_EnableVqe", "MI_AO_DisableVqe", "MI_AO_SetAdecAttr",
	"MI_AO_GetAdecAttr", "MI_AO_EnableAdec", "MI_AO_DisableAdec",
};

static uint8_t pcm[2][0xd000];

static void states(int n, ...)
{
	va_list ap;

	va_start(ap, n);
	for (k_nstates = 0; k_nstates < (uint32_t)n; k_nstates++) {
		k_states[k_nstates][0] = va_arg(ap, uint32_t);
		k_states[k_nstates][1] = va_arg(ap, uint32_t);
		k_states[k_nstates][2] = k_states[k_nstates][0] - k_states[k_nstates][1];
	}
	va_end(ap);
	k_state_at = 0;
}

static void send_case(void *h, const char *name, int dev, int chn, uint32_t len0, uint32_t len1, int ms)
{
	struct frame f;

	memset(&f, 0, sizeof(f));
	f.va[0] = pcm[0];
	f.va[1] = pcm[1];
	f.len[0] = len0;
	f.len[1] = len1;
	CALL(name, SYM(h, MI_AO_SendFrame)(dev, chn, &f, ms), NULL);
}

static void ao_tests(void *h, const char *dumps)
{
	struct attr at = { 48000, 0, 0, 0, 0, 1024, 0, 1 }, got;
	uint32_t param[3] = { 0x00f60001, 3, 0 }, pv[3];
	struct state st;
	int l, r;
	uint8_t mute;
	char out[256];
	int (*gone)(void);
	size_t i;

	for (i = 0; i < sizeof(pcm[0]); i++) {
		pcm[0][i] = (uint8_t)(i * 13 + 1);
		pcm[1][i] = (uint8_t)(i * 5 + 2);
	}
	CALL("ao InitDev", SYM(h, MI_AO_InitDev)(NULL), NULL);
	CALL("ao Init", SYM(h, MI_AO_Init)(), NULL);
	CALL("ao SetPubAttr dev 6", SYM(h, MI_AO_SetPubAttr)(6, &at), NULL);
	CALL("ao SetPubAttr NULL", SYM(h, MI_AO_SetPubAttr)(0, NULL), NULL);
	CALL("ao Enable before attr", SYM(h, MI_AO_Enable)(0), NULL);
	CALL("ao EnableChn before attr", SYM(h, MI_AO_EnableChn)(0, 0), NULL);
	CALL("ao SetPubAttr", SYM(h, MI_AO_SetPubAttr)(0, &at), NULL);
	begin();
	{
		int rc = SYM(h, MI_AO_GetPubAttr)(0, &got);

		hex(out, (uint8_t *)&got, sizeof(got));
		report("ao GetPubAttr", rc, out);
	}
	CALL("ao Disable not enabled", SYM(h, MI_AO_Disable)(0), NULL);
	CALL("ao EnableChn device not enabled", SYM(h, MI_AO_EnableChn)(0, 0), NULL);
	next_rc = 0xa0052012;
	CALL("ao Enable refused", SYM(h, MI_AO_Enable)(0), NULL);
	next_rc = 0;
	CALL("ao Enable", SYM(h, MI_AO_Enable)(0), NULL);
	CALL("ao Enable again", SYM(h, MI_AO_Enable)(0), NULL);
	CALL("ao QueryChnStat channel off", SYM(h, MI_AO_QueryChnStat)(0, 0, &st), NULL);
	send_case(h, "ao SendFrame channel off", 0, 0, 0x800, 0, 0);
	setenv("MI_AO_DUMP_PCM_ENABLE", "1", 1);
	setenv("MI_AO_DUMP_PATH", dumps, 1);
	CALL("ao EnableChn", SYM(h, MI_AO_EnableChn)(0, 0), NULL);
	CALL("ao EnableChn chn 1 of 1", SYM(h, MI_AO_EnableChn)(0, 1), NULL);
	CALL("ao Disable channel on", SYM(h, MI_AO_Disable)(0), NULL);
	states(1, 0x10000, 0x10000);
	begin();
	{
		int rc = SYM(h, MI_AO_QueryChnStat)(0, 0, &st);

		snprintf(out, sizeof(out), "%x/%x/%x", st.total, st.free, st.busy);
		report("ao QueryChnStat", rc, out);
	}
	CALL("ao QueryChnStat NULL", SYM(h, MI_AO_QueryChnStat)(0, 0, NULL), NULL);
	send_case(h, "ao SendFrame NULL", 0, 0, 0, 0, 0);
	CALL("ao SendFrame NULL frame", SYM(h, MI_AO_SendFrame)(0, 0, NULL, 0), NULL);
	send_case(h, "ao SendFrame chn 1", 0, 1, 0x800, 0, 0);
	send_case(h, "ao SendFrame timeout -2", 0, 0, 0x800, 0, -2);
	send_case(h, "ao SendFrame len 0", 0, 0, 0, 0, 0);
	send_case(h, "ao SendFrame len 0xc801", 0, 0, 0xc801, 0, 0);
	states(1, 0x10000, 0x10000);
	send_case(h, "ao SendFrame mono", 0, 0, 0x1000, 0, 0);
	states(4, 0x10000, 0x100, 0x10000, 0x200, 0x10000, 0x300, 0x10000, 0x10000);
	send_case(h, "ao SendFrame waits 3 polls", 0, 0, 0x400, 0, 100);
	states(4, 0x10000, 0x100, 0x10000, 0x200, 0x10000, 0x300, 0x10000, 0x10000);
	send_case(h, "ao SendFrame 30 ms is too short", 0, 0, 0x400, 0, 30);
	states(1, 0x10000, 0x100);
	send_case(h, "ao SendFrame no wait", 0, 0, 0x400, 0, 0);
	states(1, 0x100, 0x100);
	send_case(h, "ao SendFrame ring smaller than frame", 0, 0, 0x400, 0, -1);
	states(3, 0x10000, 0x10000, 0x10000, 0x10000, 0x10000, 0x400);
	send_case(h, "ao SendFrame room gone between chunks", 0, 0, 0x7000, 0, 0);
	states(1, 0x10000, 0x10000);
	send_case(h, "ao SendFrame queue overflows", 0, 0, 0xc800, 0, 0);
	states(1, 0x10000, 0x10000);
	next_rc = 0xa0052017, rc_nr = 0x06;
	send_case(h, "ao SendFrame kernel refuses", 0, 0, 0x400, 0, 0);
	next_rc = 0, rc_nr = -1;
	states(1, 0x10000, 0x10000);
	CALL("ao ClearChnBuf", SYM(h, MI_AO_ClearChnBuf)(0, 0), NULL);
	send_case(h, "ao SendFrame after clear", 0, 0, 0x200, 0, 0);
	CALL("ao PauseChn", SYM(h, MI_AO_PauseChn)(0, 1), NULL);
	CALL("ao PauseChn again", SYM(h, MI_AO_PauseChn)(0, 0), NULL);
	states(2, 0x10000, 0x10, 0x10000, 0x10000);
	send_case(h, "ao SendFrame paused, waiting forever", 0, 0, 0x200, 0, -1);
	CALL("ao ResumeChn", SYM(h, MI_AO_ResumeChn)(0, 0), NULL);
	CALL("ao ResumeChn again", SYM(h, MI_AO_ResumeChn)(0, 0), NULL);
	CALL("ao SetVolume", SYM(h, MI_AO_SetVolume)(0, 0, -10, 3), NULL);
	l = 0x77;
	begin();
	{
		int rc = SYM(h, MI_AO_GetVolume)(0, 0, &l);

		snprintf(out, sizeof(out), "%d", l);
		report("ao GetVolume", rc, out);
	}
	CALL("ao SetLRVolume", SYM(h, MI_AO_SetLRVolume)(0, 1, -10, 5, 2), NULL);
	l = r = 0x77;
	begin();
	{
		int rc = SYM(h, MI_AO_GetLRVolume)(0, 1, &l, &r);

		snprintf(out, sizeof(out), "%d/%d", l, r);
		report("ao GetLRVolume", rc, out);
	}
	CALL("ao SetMute", SYM(h, MI_AO_SetMute)(0, 1, 1), NULL);
	mute = 0x77, k_mute = 1;
	begin();
	{
		int rc = SYM(h, MI_AO_GetMute)(0, 1, &mute);

		snprintf(out, sizeof(out), "%u", mute);
		report("ao GetMute", rc, out);
	}
	k_mute = 0;
	CALL("ao SetChnParam", SYM(h, MI_AO_SetChnParam)(0, 0, param), NULL);
	memset(pv, 0x77, sizeof(pv));
	begin();
	{
		int rc = SYM(h, MI_AO_GetChnParam)(0, 0, pv);

		hex(out, (uint8_t *)pv, sizeof(pv));
		report("ao GetChnParam", rc, out);
	}
	CALL("ao SetSrcGain", SYM(h, MI_AO_SetSrcGain)(0, -3), NULL);
	states(1, 0x10000, 0x10000);
	send_case(h, "ao SendFrame len 0xc800", 0, 0, 0xc800, 0, 0);
	send_case(h, "ao SendFrame mono 0x8001 (odd, two chunks)", 0, 0, 0x8001, 0, -1);
	CALL("ao ClrPubAttr", SYM(h, MI_AO_ClrPubAttr)(0), NULL);
	CALL("ao DisableChn", SYM(h, MI_AO_DisableChn)(0, 0), NULL);
	CALL("ao DisableChn again", SYM(h, MI_AO_DisableChn)(0, 0), NULL);
	CALL("ao Disable", SYM(h, MI_AO_Disable)(0), NULL);
	dumps_list(dumps, "ao");

	/* two mono channels interleaved into one stereo stream */
	at = (struct attr){ 16000, 0, 0, 0, 0, 160, 0, 2 };
	CALL("ao SetPubAttr two mono", SYM(h, MI_AO_SetPubAttr)(1, &at), NULL);
	CALL("ao Enable two mono", SYM(h, MI_AO_Enable)(1), NULL);
	CALL("ao EnableChn two mono 0", SYM(h, MI_AO_EnableChn)(1, 0), NULL);
	states(1, 0x10000, 0x10000);
	send_case(h, "ao SendFrame second channel off", 1, 0, 0x400, 0x400, 0);
	CALL("ao EnableChn two mono 1", SYM(h, MI_AO_EnableChn)(1, 1), NULL);
	states(1, 0x10000, 0x10000);
	send_case(h, "ao SendFrame two mono", 1, 0, 0x400, 0x400, 0);
	states(1, 0x10000, 0x10000);
	send_case(h, "ao SendFrame two mono, uneven", 1, 0, 0x400, 0x300, 0);
	states(1, 0x10000, 0x10000);
	send_case(h, "ao SendFrame two mono, rest", 1, 0, 0x200, 0x300, 0);
	states(1, 0x10000, 0x10000);
	send_case(h, "ao SendFrame two mono, second len 0", 1, 0, 0x200, 0, 0);
	states(1, 0x40000, 0x40000);
	send_case(h, "ao SendFrame two mono, large", 1, 0, 0x9000, 0x9000, 0);
	CALL("ao DisableChn two mono 1", SYM(h, MI_AO_DisableChn)(1, 1), NULL);
	CALL("ao DisableChn two mono 0", SYM(h, MI_AO_DisableChn)(1, 0), NULL);
	CALL("ao Disable two mono", SYM(h, MI_AO_Disable)(1), NULL);
	dumps_list(dumps, "ao");

	/* stereo: one channel, interleaved already */
	at = (struct attr){ 48000, 0, 0, 1, 0, 480, 0, 1 };
	CALL("ao SetPubAttr stereo", SYM(h, MI_AO_SetPubAttr)(4, &at), NULL);
	CALL("ao Enable stereo", SYM(h, MI_AO_Enable)(4), NULL);
	CALL("ao EnableChn stereo", SYM(h, MI_AO_EnableChn)(4, 0), NULL);
	states(1, 0x10000, 0x10000);
	send_case(h, "ao SendFrame stereo", 4, 0, 0x1000, 0, 0);
	states(1, 0x10000, 0x10000);
	send_case(h, "ao SendFrame stereo, 6 bytes", 4, 0, 6, 0, 0);
	CALL("ao DupChn", SYM(h, MI_AO_DupChn)(4, 0), NULL);
	CALL("ao DisableChn stereo", SYM(h, MI_AO_DisableChn)(4, 0), NULL);
	CALL("ao Disable stereo", SYM(h, MI_AO_Disable)(4), NULL);
	dumps_list(dumps, "ao");
	unsetenv("MI_AO_DUMP_PCM_ENABLE");

	/* queue mode: refused by SendFrame */
	at = (struct attr){ 48000, 0, 0, 2, 0, 480, 0, 1 };
	CALL("ao SetPubAttr queue", SYM(h, MI_AO_SetPubAttr)(2, &at), NULL);
	CALL("ao Enable queue", SYM(h, MI_AO_Enable)(2), NULL);
	CALL("ao EnableChn queue", SYM(h, MI_AO_EnableChn)(2, 0), NULL);
	send_case(h, "ao SendFrame queue", 2, 0, 0x100, 0, 0);
	CALL("ao DupChn device 3", SYM(h, MI_AO_DupChn)(3, 0), NULL);
	for (i = 0; i < sizeof(ao_gone) / sizeof(ao_gone[0]); i++) {
		gone = must(h, ao_gone[i]);
		CALL(ao_gone[i], gone(), NULL);
	}
	CALL("ao DeInit", SYM(h, MI_AO_DeInit)(), NULL);
	CALL("ao DeInitDev", SYM(h, MI_AO_DeInitDev)(), NULL);
	begin();
	report("ao version string", 0, *(const char *)must(h, "sstar_mi_so_version_string") ? "set" : "empty");
}

int main(int argc, char **argv)
{
	void *ai, *ao;
	int unused;

	if (argc != 4 && argc != 5) {
		fprintf(stderr, "usage: audiolibcalls <libmi_ai.so> <libmi_ao.so> <dump dir> [ours]\n");
		return 2;
	}
	if (pipe(port_pipe))
		return 3;
	ai = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
	ao = dlopen(argv[2], RTLD_NOW | RTLD_LOCAL);
	if (!ai || !ao) {
		fprintf(stderr, "dlopen: %s\n", dlerror());
		return 2;
	}
	ai_tests(ai, argv[3]);
	ao_tests(ao, argv[3]);
	if (argc == 5 && !strcmp(argv[4], "ours")) {
		CALL("ai GetPubAttr NULL", SYM(ai, MI_AI_GetPubAttr)(0, NULL), NULL);
		CALL("ai GetMute NULL", SYM(ai, MI_AI_GetMute)(0, 0, NULL), NULL);
		CALL("ao GetVolume NULL", SYM(ao, MI_AO_GetVolume)(0, 0, NULL), NULL);
		CALL("ao GetLRVolume NULL left", SYM(ao, MI_AO_GetLRVolume)(0, 0, NULL, &unused), NULL);
		CALL("ao GetLRVolume NULL right", SYM(ao, MI_AO_GetLRVolume)(0, 0, &unused, NULL), NULL);
		CALL("ao GetMute NULL", SYM(ao, MI_AO_GetMute)(0, 0, NULL), NULL);
		CALL("ao SetChnParam NULL", SYM(ao, MI_AO_SetChnParam)(0, 0, NULL), NULL);
		CALL("ao GetChnParam NULL", SYM(ao, MI_AO_GetChnParam)(0, 0, NULL), NULL);
	}
	return 0;
}
