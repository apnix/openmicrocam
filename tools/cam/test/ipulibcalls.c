/* SPDX-License-Identifier: MIT-0 */
/*
 * ipulibcalls: libmi_ipu.so called function by function against a kernel, an mi_sys and a CamFs this process plays
 * itself — no device opened, nothing on the camera touched. Every call prints one line: its answer, each ioctl it sent
 * (command, wrapper length, what the kernel reads of the payload), the mi_sys calls it made (allocations by name and
 * size, maps, flushes, pools) and what it gave back to the caller. ipulibcompare.py runs it on the vendor's library and
 * on ours and compares the lines.
 *
 * The played memory hands out MIU addresses from 0x20000000 in the order of the allocations, so both libraries get the
 * same addresses when they allocate alike; addresses are printed as p+<offset> and caller pointers as a+<offset>.
 *
 * usage: ipulibcalls <libmi_ipu.so> <empty directory for the played files>
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>

/* ---- libmi_sys's data, libcam_os_wrapper ---- */

int g_mi_fd_table[36];
int g_last_fd_index = -1;
uint32_t g_mi_fd_semalock[5];
void CamOsTsemDown(void *s) { (void)s; }
void CamOsTsemUp(void *s) { (void)s; }
void *CamOsMemAlloc(uint32_t n) { return malloc(n); }
void *CamOsMemCalloc(uint32_t n, uint32_t m) { return calloc(n, m); }
void CamOsMemRelease(void *p) { free(p); }
int CamOsMutexInit(void *m) { (void)m; return 0; }
int CamOsMutexDestroy(void *m) { (void)m; return 0; }
int CamOsMutexLock(void *m) { (void)m; return 0; }
int CamOsMutexUnlock(void *m) { (void)m; return 0; }
void CamOsPrintf(const char *fmt, ...) { (void)fmt; }

/* the log of a call */
static char log_[16384];
static void say(const char *fmt, ...)
{
	size_t n = strlen(log_);
	va_list ap;

	if (n >= sizeof(log_) - 64)
		return;
	va_start(ap, fmt);
	vsnprintf(log_ + n, sizeof(log_) - n, fmt, ap);
	va_end(ap);
}

/* ---- the played memory ---- */

#define BASE		0x20000000ull
#define ARENA		(8u << 20)
static uint8_t *arena;
static uint32_t used;
static int nallocs, fail_alloc = -1, nmaps, fail_mmap = -1, pool_rc;
static int k_started, k_init_rc;

static void *va_of(uint64_t pa)
{
	return pa >= BASE && pa < BASE + ARENA ? arena + (pa - BASE) : NULL;
}

static const char *pa_text(uint64_t pa)
{
	static char s[8][24];
	static int k;
	char *t = s[k++ & 7];

	if (pa >= BASE && pa < BASE + ARENA)
		sprintf(t, "p+%x", (unsigned)(pa - BASE));
	else
		sprintf(t, "%llx", (unsigned long long)pa);
	return t;
}

static const char *va_text(const void *va)
{
	static char s[8][24];
	static int k;
	char *t = s[k++ & 7];

	if ((const uint8_t *)va >= arena && (const uint8_t *)va < arena + ARENA)
		sprintf(t, "a+%x", (unsigned)((const uint8_t *)va - arena));
	else
		sprintf(t, "%s", va ? "other" : "0");
	return t;
}

int MI_SYS_PrivateDevChnHeapAlloc(uint16_t soc, uint32_t mod, uint32_t dev, int32_t chn, const char *name,
				  uint32_t size, uint64_t *pa, int tail)
{
	say(" alloc(%u,%x,%u,%d,%s,%x,%d)", soc, mod, dev, chn, name, size, tail);
	if (nallocs++ == fail_alloc || used + size > ARENA)
		return 0xa0012004;
	*pa = BASE + used;
	used = (used + size + 0xfff) & ~0xfffu;
	say("=%s", pa_text(*pa));
	return 0;
}

int MI_SYS_PrivateDevChnHeapFree(uint16_t soc, uint32_t mod, uint32_t dev, int32_t chn, uint64_t pa)
{
	say(" free(%u,%x,%u,%d,%s)", soc, mod, dev, chn, pa_text(pa));
	if (k_started && k_init_rc == 0xe)
		say(" npu-running");
	return 0;
}

int MI_SYS_Mmap(uint64_t pa, uint32_t size, void **va, int cached)
{
	say(" mmap(%s,%x,%d)", pa_text(pa), size, cached);
	if (nmaps++ == fail_mmap || !va_of(pa))
		return 0xa0012003;
	*va = va_of(pa);
	return 0;
}

int MI_SYS_Munmap(void *va, uint32_t size)
{
	say(" munmap(%s,%x)", va_text(va), size);
	return 0;
}

int MI_SYS_FlushInvCache(void *va, uint32_t size)
{
	say(" flush(%s,%x)", va_text(va), size);
	return 0;
}

int MI_SYS_ConfigPrivateMMAPool(uint16_t soc, uint32_t *c)
{
	say(" pool(%u,kind%u,create%u,mod%x,dev%u,chn%u,heap'%.32s',size%x)", soc, c[0], c[1], c[2], c[3], c[4],
	    (char *)(c + 5), c[13]);
	return pool_rc;
}

/* ---- CamFs: the played files ---- */

static int reads;
int CamFsOpen(int *fd, const char *path, uint32_t flags, uint32_t mode)
{
	*fd = syscall(SYS_openat, AT_FDCWD, path, flags, mode);
	return 0;
}
int CamFsClose(int fd) { return syscall(SYS_close, fd); }
int CamFsRead(int fd, void *buf, uint32_t n) { reads++; return syscall(SYS_read, fd, buf, n); }
int CamFsSeek(int fd, uint32_t off, uint32_t whence) { return syscall(SYS_lseek, fd, off, whence); }

/* ---- the kernel: /dev/mi_ipu ---- */

#define IPU_FD 117
static int opens, closes;
static int next_rc, next_errno, rc_nr = -1;	/* rc_nr: only that nr answers next_rc; -1 every one */
static int k_alive, k_records, k_id = 3, k_param_rc, k_version_rc, k_mma_rc, k_create_rc, k_invoke_rc;
static uint32_t k_info[3] = { 0x1000, 0x800, 0x2000 };
static char k_mma[0x40] = "mma_heap_ipu", k_version[0x80];
static uint8_t k_fwmem[0x148];

/* the firmware's description of the next channel */
struct fw_tensor {
	uint32_t dims, inner, aligned, format;
	uint8_t out_float, in_float, rsv0[2];
	float scale;
	int64_t zero;
	uint32_t shape[8];
	char name[256];
	uint8_t rsv1[8];
};
struct fw_desc {
	uint32_t n_in, n_out;
	struct fw_tensor in[61], out[61];
};
static struct fw_desc k_desc;

static uint32_t sum(const void *p, uint32_t n)
{
	const uint8_t *b = p;
	uint32_t s = 0x811c9dc5;

	while (n--)
		s = (s ^ *b++) * 0x01000193;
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
	if (!strcmp(path, "/dev/mi_ipu")) {
		opens++;
		return IPU_FD;
	}
	return syscall(SYS_openat, AT_FDCWD, path, flags, mode);
}

int close(int fd)
{
	if (fd == IPU_FD) {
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
	if (fd == IPU_FD)
		return cmd == F_DUPFD ? fd : 0;
	return syscall(SYS_fcntl64, fd, cmd, arg);
}

static void hex(const uint8_t *p, uint32_t n)
{
	say(" in=");
	while (n--)
		say("%02x", *p++);
}

/* what the kernel reads of each payload, as text */
static void show_payload(unsigned nr, const uint8_t *p, uint32_t len)
{
	const uint32_t *w = (const uint32_t *)p;
	uint32_t n;

	switch (nr) {
	case 2: say(" fw=%s heap=%s end=%s", pa_text(w[0] | (uint64_t)w[1] << 32), pa_text(w[2] | (uint64_t)w[3] << 32),
		    pa_text(w[4] | (uint64_t)w[5] << 32)); break;
	case 6:
		say(" chn=%u nin=%u", w[0], w[2]);
		for (n = 0; n < w[2] && n < 61; n++)
			say(" i%u=%s/%s", n, pa_text(*(uint64_t *)(p + 0x10 + 16 * n)),
			    pa_text(*(uint64_t *)(p + 0x18 + 16 * n)));
		say(" nout=%u", w[0x3e0 / 4]);
		for (n = 0; n < w[0x3e0 / 4] && n < 61; n++)
			say(" o%u=%s", n, pa_text(*(uint64_t *)(p + 0x3e8 + 16 * n)));
		break;
	case 7: case 8: hex(p, 4); break;
	case 9: case 10: case 11: case 12:
		n = w[0] < 8 ? w[0] : 8;
		hex(p, 4 * (n + 1));
		break;
	case 18: say(" fw=%s var=%s heap=%s sdk='%s' max=%x", pa_text(*(uint64_t *)(p + 0x10)),
		     pa_text(*(uint64_t *)(p + 0xa0)), pa_text(*(uint64_t *)(p + 0xa8)), p + 0xb8, w[0x138 / 4]); break;
	case 20: say(" va=%s pa=%s len=%x", va_text((void *)(uintptr_t)w[0]), pa_text(w[2] | (uint64_t)w[3] << 32), w[4]);
		break;
	case 21: hex(p, len); break;
	case 23: say(" hash='%.48s' ver='%.32s'", p, p + 0x30); break;
	}
}

/* the played firmware's answer to an invoke: every output written with its own pattern; the inputs as they came */
static void play_invoke(const uint8_t *rec)
{
	const uint32_t *w = (const uint32_t *)rec;

	for (uint32_t i = 0; i < w[2] && i < k_desc.n_in; i++) {
		uint8_t *v = va_of(*(uint64_t *)(rec + 0x10 + 16 * i));

		if (v)
			say(" in%u=%08x", i, sum(v, k_desc.in[i].aligned));
	}
	for (uint32_t i = 0; i < w[0x3e0 / 4] && i < k_desc.n_out; i++) {
		uint8_t *v = va_of(*(uint64_t *)(rec + 0x3e8 + 16 * i));
		uint32_t n = k_desc.out[i].out_float ? k_desc.out[i].aligned / 2 : k_desc.out[i].aligned;

		for (uint32_t j = 0; v && j < n / 2; j++)
			((int16_t *)v)[j] = (int16_t)(j * 2654435761u >> 16) - (int16_t)(i * 77);
	}
}

static int answer(unsigned nr, uint8_t *p)
{
	uint32_t *w = (uint32_t *)p;

	switch (nr) {
	case 2:
		k_started = 1;
		if (!k_init_rc)
			k_alive = 1;
		return k_init_rc;
	case 3: k_started = k_alive = 0; return 0;
	case 6: if (!k_invoke_rc) play_invoke(p); return k_invoke_rc;
	case 7: w[0] = k_id; return 0;
	case 9:
		if (!k_create_rc) {
			void *d = va_of(w[3]);

			if (d)
				memcpy(d, &k_desc, sizeof(k_desc));
		}
		return k_create_rc;
	case 12: return k_param_rc;
	case 13: case 14: return 0;
	case 15: return k_alive;
	case 16: return ++k_records;
	case 17: return --k_records;
	case 18: memcpy(k_fwmem, p, sizeof(k_fwmem)); return 0;
	case 19: memcpy(p, k_fwmem, sizeof(k_fwmem)); return 0;
	case 20:
		if (!k_version_rc) {
			char *v = va_of(w[2] | (uint64_t)w[3] << 32);

			if (v)
				strcpy(v, k_version);
		}
		return k_version_rc;
	case 21: if (!k_mma_rc) memcpy(p, k_mma, sizeof(k_mma)); return k_mma_rc;
	case 22: memcpy(p, k_info, 12); return 0;
	}
	return 0;
}

int ioctl(int fd, unsigned long cmd, ...)
{
	struct { uint32_t len, pad; uint64_t ptr; } *wr;
	unsigned nr = _IOC_NR(cmd);
	va_list ap;
	uint8_t *p;

	va_start(ap, cmd);
	wr = va_arg(ap, void *);
	va_end(ap);
	if (fd != IPU_FD)
		return syscall(SYS_ioctl, fd, cmd, wr);
	p = wr ? (uint8_t *)(uintptr_t)wr->ptr : NULL;
	say(" io=%08lx/%x", cmd, wr ? wr->len : 0xffffffffu);
	if (p)
		show_payload(nr, p, wr->len);
	if (next_rc && (rc_nr < 0 || rc_nr == (int)nr)) {
		if (next_rc == -1) {
			errno = next_errno ? next_errno : EIO;
			return -1;
		}
		return next_rc;
	}
	return answer(nr, p);
}

/* ---- the report ---- */

static void __attribute__((noinline)) paint(void)
{
	uint8_t below[32768];

	memset(below, 0xaa, sizeof below);
	__asm__ volatile("" : : "r"(below) : "memory");
}

static void begin(void)
{
	log_[0] = 0;
	nallocs = nmaps = 0;
	reads = 0;
	paint();
}

static void report(const char *name, int rc, const char *out)
{
	printf("%s: rc=%08x%s%s%s opens=%d closes=%d\n", name, (uint32_t)rc, log_, out ? " out=" : "", out ? out : "",
	       opens, closes);
	fflush(stdout);
}

static void reset_faults(void)
{
	next_rc = next_errno = 0;
	rc_nr = -1;
	fail_alloc = fail_mmap = -1;
	pool_rc = 0;
	k_init_rc = k_param_rc = k_version_rc = k_mma_rc = k_create_rc = k_invoke_rc = 0;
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

/* ---- the public interface ---- */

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
typedef int (*read_fn)(void *, int, int, char *);

int MI_IPU_CreateDevice(struct dev_attr *, read_fn, char *, uint32_t);
int MI_IPU_DestroyDevice(void);
int MI_IPU_CreateCHN(uint32_t *, struct chn_attr *, read_fn, char *);
int MI_IPU_DestroyCHN(uint32_t);
int MI_IPU_GetInOutTensorDesc(uint32_t, struct io_desc *);
int MI_IPU_GetInputTensors(uint32_t, struct vec *);
int MI_IPU_PutInputTensors(uint32_t, struct vec *);
int MI_IPU_GetOutputTensors(uint32_t, struct vec *);
int MI_IPU_PutOutputTensors(uint32_t, struct vec *);
int MI_IPU_Invoke(uint32_t, struct vec *, struct vec *);
int MI_IPU_GetOfflineModeStaticInfo(read_fn, char *, struct static_info *);

static void *lib;
static char dir[256], fw_path[300], model_path[300], bad_path[300];

static int reader_fails(void *dst, int off, int size, char *ctx)
{
	(void)dst; (void)off; (void)size; (void)ctx;
	say(" reader");
	return -7;
}

/* a reader that reads the file and says what it was asked */
static int reader_says(void *dst, int off, int size, char *ctx)
{
	int fd = syscall(SYS_openat, AT_FDCWD, ctx, O_RDONLY, 0), n;

	say(" reader(%s,%x,%x)", va_text(dst), off, size);
	if (fd < 0)
		return -1;
	syscall(SYS_lseek, fd, off, 0);
	n = syscall(SYS_read, fd, dst, size);
	syscall(SYS_close, fd);
	return n < 0 ? n : 0;
}

static void write_file(const char *path, const void *data, uint32_t n)
{
	int fd = syscall(SYS_openat, AT_FDCWD, path, O_CREAT | O_TRUNC | O_WRONLY, 0644);

	syscall(SYS_write, fd, data, n);
	syscall(SYS_close, fd);
}

/* a model file: the header the library reads, then its parts; variable need, page, part sizes */
static void make_model(const char *path, uint32_t var, uint32_t page, uint32_t a, uint32_t b, uint32_t c)
{
	static uint8_t m[0x8000];

	memset(m, 0, sizeof(m));
	memcpy(m, "SGSI", 4);
	memcpy(m + 0x131c, &a, 4);
	memcpy(m + 0x1320, &var, 4);
	memcpy(m + 0x1324, &b, 4);
	memcpy(m + 0x1362, &page, 4);
	strcpy((char *)m + 0x136e, "Q_0.9_verified_21091510");
	memcpy(m + 0x13a0, &c, 4);
	for (uint32_t i = 0x13a4; i < sizeof(m); i++)
		m[i] = (uint8_t)(i * 13);
	write_file(path, m, sizeof(m));
}

static void tensor(struct fw_tensor *t, uint32_t dims, const uint32_t *shape, uint32_t inner, uint32_t aligned,
		   uint32_t format, int out_f, int in_f, float scale, const char *name)
{
	memset(t, 0, sizeof(*t));
	t->dims = dims;
	memcpy(t->shape, shape, 8 * 4);
	t->inner = inner;
	t->aligned = aligned;
	t->format = format;
	t->out_float = out_f;
	t->in_float = in_f;
	t->scale = scale;
	t->zero = -3;
	snprintf(t->name, sizeof(t->name), "%s", name);
}

/* the channel the tests use: an FP32-flagged INT16 input and a U8 one; three outputs, two float-flagged */
static void desc_default(void)
{
	static const uint32_t s_in0[8] = { 1, 4, 5, 3 }, s_in1[8] = { 1, 8, 8, 4 };
	static const uint32_t s_o0[8] = { 1, 3, 6, 10 }, s_o1[8] = { 1, 2, 5, 13 }, s_o2[8] = { 2, 2, 2, 2 };

	memset(&k_desc, 0, sizeof(k_desc));
	k_desc.n_in = 2;
	k_desc.n_out = 3;
	tensor(&k_desc.in[0], 4, s_in0, 6, 0x100, 2, 0, 1, 0.01f, "images");
	tensor(&k_desc.in[1], 4, s_in1, 32, 0x1000, 0, 0, 0, 1.0f, "aux");
	tensor(&k_desc.out[0], 4, s_o0, 32, 0x2000, 2, 1, 0, 0.0005f, "head0");	/* pad 6: rows of 10 */
	tensor(&k_desc.out[1], 4, s_o1, 30, 0x1000, 2, 1, 0, 0.125f, "head1");	/* pad 2: whole stride */
	tensor(&k_desc.out[2], 4, s_o2, 2, 0x40, 3, 0, 0, 2.5f, "plain");
}

static struct dev_attr good = { 0x4000, 16, 2, 16 };

static void case_static(void)
{
	struct static_info si;
	char out[64];
	int rc;

	reset_faults();
	make_model(model_path, 0x3000, 0x1000, 0x1234, 0x10, 0x2001);
	memset(&si, 0x5a, sizeof(si));
	begin();
	rc = SYM(lib, MI_IPU_GetOfflineModeStaticInfo)(NULL, model_path, &si);
	sprintf(out, "%x/%x", si.var, si.size);
	report("static default", rc, out);
	make_model(model_path, 0x10, 0x40, 0x41, 0, 0);
	begin();
	rc = SYM(lib, MI_IPU_GetOfflineModeStaticInfo)(reader_says, model_path, &si);
	sprintf(out, "%x/%x", si.var, si.size);
	report("static page 0x40, reader", rc, out);
	make_model(model_path, 0x10, 0, 0x1000, 0x10, 0);
	begin();
	rc = SYM(lib, MI_IPU_GetOfflineModeStaticInfo)(NULL, model_path, &si);
	sprintf(out, "%x/%x", si.var, si.size);
	report("static page 0", rc, out);
	begin();
	report("static no path", SYM(lib, MI_IPU_GetOfflineModeStaticInfo)(NULL, NULL, &si), NULL);
	begin();
	report("static no file", SYM(lib, MI_IPU_GetOfflineModeStaticInfo)(NULL, bad_path, &si), NULL);
	begin();
	report("static reader fails", SYM(lib, MI_IPU_GetOfflineModeStaticInfo)(reader_fails, model_path, &si), NULL);
}

static void device_case(const char *name, struct dev_attr *a, read_fn rd, char *path, uint32_t size)
{
	int rc;

	begin();
	rc = SYM(lib, MI_IPU_CreateDevice)(a, rd, path, size);
	report(name, rc, NULL);
	if (rc == 0) {
		begin();
		report("  its destroy", SYM(lib, MI_IPU_DestroyDevice)(), NULL);
	}
	reset_faults();
	k_alive = 0;
	k_records = 0;
	used = 0;
	k_started = 0;
}

static void case_device(void)
{
	static const struct { const char *name; struct dev_attr a; } bad[] = {
		{ "attr yuv_w 0", { 0x4000, 0, 2, 16 } }, { "attr yuv_w 8", { 0x4000, 8, 2, 16 } },
		{ "attr yuv_h 0", { 0x4000, 16, 0, 16 } }, { "attr yuv_h 3", { 0x4000, 16, 3, 16 } },
		{ "attr xrgb 24", { 0x4000, 16, 2, 24 } }, { "attr max_var 0", { 0, 16, 2, 16 } },
		{ "attr max_var 0, bad pitch", { 0, 16, 1, 16 } },
	};
	static const char *const versions[] = {
		"579e2d5fa321b41c4f00ea5d76ec9fc8-Q_0.1.0_verified_21110517",
		"579e2d5fa321b41c4f00ea5d76ec9fc8-Q_1.1.0_verified",
		"579e2d5fa321b41c4f00ea5d76ec9fc8-Q_0x9.1",
		"579e2d5fa321b41c4f00ea5d76ec9fc8-Q_.1",
		"579e2d5fa321b41c4f00ea5d76ec9fc8-12a3.4",
		"579e2d5fa321b41c4f00ea5d76ec9fc8-",
		"579e2d5fa321b41c4f00ea5d76ec9fc8",
		"079e2d5fa321b41c4f00ea5d76ec9fc8-Q_0.1",
		"579e2d5fa321b41c4f00ea5d76ec9fc8-Q_0",
	};
	uint8_t fwimg[0x1800];
	char name[96];

	for (uint32_t i = 0; i < sizeof(fwimg); i++)
		fwimg[i] = (uint8_t)(i * 7 + 1);
	write_file(fw_path, fwimg, sizeof(fwimg));
	strcpy(k_version, versions[0]);
	for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
		device_case(bad[i].name, (struct dev_attr *)&bad[i].a, NULL, fw_path, 0);
	device_case("boot, file size", &good, NULL, fw_path, 0);
	device_case("boot, given size", &good, reader_says, fw_path, 0x400);
	device_case("boot, no file", &good, NULL, bad_path, 0);
	device_case("boot, default path (none here)", &good, NULL, NULL, 0);
	device_case("boot, size over the runtime", &good, NULL, fw_path, 0x1801);
	device_case("boot, size = runtime", &good, reader_says, fw_path, 0x1800);
	device_case("boot, reader fails", &good, reader_fails, fw_path, 0);
	write_file(model_path, fwimg, 0x200);
	/* Fail the later handshake in the stock path, so that it cannot publish the short image. */
	k_init_rc = 0xe;
	device_case("boot, short firmware file", &good, NULL, model_path, 0x400);
	next_rc = -1; rc_nr = 22;
	device_case("fw info -1", &good, NULL, fw_path, 0);
	next_rc = 0x1b; rc_nr = 22;
	device_case("fw info code", &good, NULL, fw_path, 0);
	k_mma_rc = 0x15;
	device_case("mma name fails", &good, NULL, fw_path, 0);
	memset(k_mma, 'h', 0x3f);
	k_mma[0x3f] = 0;
	device_case("mma name 63", &good, NULL, fw_path, 0);
	memset(k_mma, 0, sizeof(k_mma));
	device_case("mma name empty", &good, NULL, fw_path, 0);
	strcpy(k_mma, "mma_heap_ipu");
	for (int k = 0; k < 6; k++) {
		fail_alloc = k;
		snprintf(name, sizeof(name), "alloc %d fails", k);
		device_case(name, &good, NULL, fw_path, 0);
	}
	for (int k = 0; k < 2; k++) {
		fail_mmap = k;
		snprintf(name, sizeof(name), "mmap %d fails", k);
		device_case(name, &good, NULL, fw_path, 0);
	}
	k_init_rc = 0xe;
	device_case("init firmware 0xe", &good, NULL, fw_path, 0);
	k_init_rc = 0xe;
	next_rc = -1; rc_nr = 3;
	device_case("init firmware 0xe, stop fails", &good, NULL, fw_path, 0);
	next_rc = -1; rc_nr = 2;
	device_case("init firmware -1", &good, NULL, fw_path, 0);
	k_version_rc = 0x16;
	device_case("version 0x16", &good, NULL, fw_path, 0);
	next_rc = -1; rc_nr = 20;
	device_case("version -1", &good, NULL, fw_path, 0);
	next_rc = 9; rc_nr = 23;
	device_case("lib version fails", &good, NULL, fw_path, 0);
	for (unsigned i = 0; i < sizeof(versions) / sizeof(versions[0]); i++) {
		strcpy(k_version, versions[i]);
		snprintf(name, sizeof(name), "version '%s'", versions[i] + 32);
		device_case(name, &good, NULL, fw_path, 0);
	}
	strcpy(k_version, versions[0]);
	k_param_rc = 0x13;
	device_case("parameter 0x13", &good, NULL, fw_path, 0);
	next_rc = -1; rc_nr = 12;
	device_case("parameter -1", &good, NULL, fw_path, 0);
	next_rc = -1; rc_nr = 13;
	device_case("lock -1", &good, NULL, fw_path, 0);

	/* another process booted it: this one attaches */
	k_alive = 1;
	memset(k_fwmem, 0, sizeof(k_fwmem));
	*(uint64_t *)(k_fwmem + 0x10) = BASE + 0x5000;
	*(uint64_t *)(k_fwmem + 0xa0) = BASE + 0x9000;
	*(uint64_t *)(k_fwmem + 0xa8) = BASE + 0xd000;
	strcpy((char *)k_fwmem + 0xb8, "Q_0.1.0_attached");
	*(uint32_t *)(k_fwmem + 0x138) = 0x3333;
	device_case("attach", &good, NULL, fw_path, 0);
	k_alive = 1;
	next_rc = -1; rc_nr = 19;
	device_case("attach, fwmem -1", &good, NULL, fw_path, 0);
	next_rc = -1; rc_nr = 15;
	device_case("alive -1", &good, NULL, fw_path, 0);

	/* counts */
	begin();
	report("destroy none", SYM(lib, MI_IPU_DestroyDevice)(), NULL);
	begin();
	report("create 1", SYM(lib, MI_IPU_CreateDevice)(&good, NULL, fw_path, 0), NULL);
	begin();
	report("create 2", SYM(lib, MI_IPU_CreateDevice)(&good, NULL, fw_path, 0), NULL);
	begin();
	report("destroy 2", SYM(lib, MI_IPU_DestroyDevice)(), NULL);
	k_records = 2;	/* another process still uses the firmware */
	begin();
	report("destroy 1, others left", SYM(lib, MI_IPU_DestroyDevice)(), NULL);
	begin();
	report("destroy 0", SYM(lib, MI_IPU_DestroyDevice)(), NULL);
	next_rc = -1; rc_nr = 17;
	begin();
	report("create again", SYM(lib, MI_IPU_CreateDevice)(&good, NULL, fw_path, 0), NULL);
	begin();
	report("destroy, record -1", SYM(lib, MI_IPU_DestroyDevice)(), NULL);
	reset_faults();
	k_records = 0;
	k_alive = 0;
	used = 0;
}

static char *desc_text(const struct io_desc *d)
{
	static char s[8192];
	size_t n = sprintf(s, "in%u,out%u", d->n_in, d->n_out);

	for (uint32_t k = 0; k < 2; k++) {
		const struct tdesc *t = k ? d->out : d->in;
		uint32_t c = k ? d->n_out : d->n_in;

		for (uint32_t i = 0; i < c && i < 61 && n < sizeof(s) - 256; i++)
			n += sprintf(s + n, " %s%u{dims%u,f%u,%u/%u/%u/%u/%u/%u/%u/%u,'%s',in%u,sc%08x,z%lld,al%d}",
				     k ? "o" : "i", i, t[i].dims, t[i].format, t[i].shape[0], t[i].shape[1], t[i].shape[2],
				     t[i].shape[3], t[i].shape[4], t[i].shape[5], t[i].shape[6], t[i].shape[7], t[i].name,
				     t[i].inner, *(uint32_t *)&t[i].scale, (long long)t[i].zero, t[i].aligned);
	}
	return s;
}

static char *vec_text(const struct vec *v)
{
	static char s[2048];
	size_t n = sprintf(s, "n%u", v->count);

	for (uint32_t i = 0; i < v->count && i < 61 && n < sizeof(s) - 64; i++)
		n += sprintf(s + n, " %s/%s", va_text(v->t[i].va[0]), pa_text(v->t[i].pa[0]));
	return s;
}

static int dev_up(void)
{
	reset_faults();
	k_alive = 0;
	k_records = 0;
	begin();
	return SYM(lib, MI_IPU_CreateDevice)(&good, NULL, fw_path, 0);
}

static void dev_down(void)
{
	begin();
	SYM(lib, MI_IPU_DestroyDevice)();
	used = 0;
}

static void chn_case(const char *name, struct chn_attr *a, read_fn rd, char *path)
{
	uint32_t chn = 0x77;
	char out[32];
	int rc;

	begin();
	rc = SYM(lib, MI_IPU_CreateCHN)(&chn, a, rd, path);
	sprintf(out, "chn%x", chn);
	report(name, rc, out);
	if (rc == 0) {
		begin();
		report("  its destroy", SYM(lib, MI_IPU_DestroyCHN)(chn), NULL);
	}
	reset_faults();
	k_id = 3;
	desc_default();
}

static void case_channel(void)
{
	struct chn_attr a = { 0, 2, 2 }, deep = { 0, 4, 1 }, deep_in = { 0, 1, 4 }, zero = { 0, 0, 0 };
	struct chn_attr only_in = { 0, 0, 3 }, only_out = { 0, 3, 0 };
	char name[64], short_path[300];

	make_model(model_path, 0x3000, 0x1000, 0x1234, 0x10, 0x2001);
	desc_default();
	chn_case("no device", &a, NULL, model_path);
	if (dev_up()) {
		report("channel cases: no device", -1, NULL);
		return;
	}
	chn_case("depth out 4", &deep, NULL, model_path);
	chn_case("depth in 4", &deep_in, NULL, model_path);
	chn_case("no path", &a, NULL, NULL);
	chn_case("no file", &a, NULL, bad_path);
	chn_case("reader fails", &a, reader_fails, model_path);
	make_model(model_path, 0x4001, 0x1000, 0x1234, 0x10, 0x2001);
	chn_case("variable over", &a, NULL, model_path);
	make_model(model_path, 0x4000, 0x1000, 0x1234, 0x10, 0x2001);
	chn_case("variable equal", &a, reader_says, model_path);
	k_id = 0x100;
	chn_case("no id", &a, NULL, model_path);
	next_rc = -1; rc_nr = 7;
	chn_case("id -1", &a, NULL, model_path);
	for (int k = 0; k < 9; k++) {
		fail_alloc = k;
		snprintf(name, sizeof(name), "alloc %d fails", k);
		chn_case(name, &a, NULL, model_path);
	}
	for (int k = 0; k < 6; k++) {
		fail_mmap = k;
		snprintf(name, sizeof(name), "mmap %d fails", k);
		chn_case(name, &a, NULL, model_path);
	}
	k_create_rc = 0xf;
	chn_case("create 0xf", &a, NULL, model_path);
	next_rc = -1; rc_nr = 9;
	chn_case("create -1", &a, NULL, model_path);
	k_desc.n_in = 0;
	chn_case("no inputs", &a, NULL, model_path);
	k_desc.n_out = 0;
	chn_case("no outputs", &a, NULL, model_path);
	pool_rc = 0xa0012005;
	chn_case("pool fails", &a, NULL, model_path);
	chn_case("depth 0/0", &zero, NULL, model_path);
	chn_case("only inputs", &only_in, NULL, model_path);
	chn_case("only outputs", &only_out, NULL, model_path);
	k_desc.n_in = 0x101;	/* read as a byte for the pool and the buffers */
	chn_case("in count 0x101", &a, NULL, model_path);
	k_id = 47;
	chn_case("id 47", &a, NULL, model_path);
	snprintf(short_path, sizeof(short_path), "%s/short.img", dir);
	make_model(short_path, 0x4000, 0x1000, 0x1234, 0x10, 0x2001);
	if (truncate(short_path, 0x2000) != 0) {
		perror(short_path);
		exit(3);
	}
	k_create_rc = 0xf;
	chn_case("short model body", &a, NULL, short_path);
	dev_down();
}

static void fill_float(float *f, uint32_t n)
{
	static const float pick[] = { 0.0f, 1.0f, -1.0f, 0.004f, -0.006f, 327.66f, 327.68f, -327.68f, -327.69f, 1e9f,
				      -1e9f, 12.345f, -0.0f, 0.333f, 100.0f, -100.0f };

	for (uint32_t i = 0; i < n; i++)
		f[i] = pick[i % 16] + (float)(i / 16) * 0.5f;
	f[2] = NAN;
	f[3] = INFINITY;
	f[4] = -INFINITY;
}

static char *bufs_text(const struct vec *v, const struct fw_desc *d, int output)
{
	static char s[1024];
	size_t n = 0;

	s[0] = 0;
	for (uint32_t i = 0; i < v->count && i < 61; i++) {
		uint32_t len = output ? d->out[i].aligned : d->in[i].aligned;

		n += snprintf(s + n, sizeof(s) - n, "%s%u=%08x", i ? "," : "", i, v->t[i].va[0] ? sum(v->t[i].va[0], len) : 0);
	}
	return s;
}

static void case_tensors(void)
{
	struct chn_attr a = { 0, 2, 2 };
	static struct io_desc io;
	static struct vec in, out, in2, out2, in3, wrong;
	uint32_t chn = 0;
	char text[4096];
	int rc;

	reset_faults();
	desc_default();
	begin();
	report("desc, no device", SYM(lib, MI_IPU_GetInOutTensorDesc)(0, &io), NULL);
	begin();
	report("get in, no device", SYM(lib, MI_IPU_GetInputTensors)(0, &in), NULL);
	begin();
	report("put out, no device", SYM(lib, MI_IPU_PutOutputTensors)(0, &out), NULL);
	begin();
	report("invoke, no device", SYM(lib, MI_IPU_Invoke)(0, &in, &out), NULL);
	begin();
	report("destroy chn, no device", SYM(lib, MI_IPU_DestroyCHN)(0), NULL);
	if (dev_up())
		return;
	k_id = 5;
	begin();
	rc = SYM(lib, MI_IPU_CreateCHN)(&chn, &a, NULL, model_path);
	report("create", rc, NULL);
	if (rc)
		return;
	begin();
	report("desc, chn 48", SYM(lib, MI_IPU_GetInOutTensorDesc)(48, &io), NULL);
	begin();
	report("desc, chn 4", SYM(lib, MI_IPU_GetInOutTensorDesc)(4, &io), NULL);
	memset(&io, 0x5a, sizeof(io));
	begin();
	rc = SYM(lib, MI_IPU_GetInOutTensorDesc)(chn, &io);
	report("desc", rc, desc_text(&io));

	memset(&in, 0x5a, sizeof(in));
	memset(&out, 0x5a, sizeof(out));
	begin();
	rc = SYM(lib, MI_IPU_GetInputTensors)(chn, &in);
	report("get in 1", rc, vec_text(&in));
	begin();
	rc = SYM(lib, MI_IPU_GetInputTensors)(chn, &in2);
	report("get in 2", rc, vec_text(&in2));
	begin();
	rc = SYM(lib, MI_IPU_GetInputTensors)(chn, &in3);
	report("get in 3 (none left)", rc, NULL);
	begin();
	report("get in, chn 6", SYM(lib, MI_IPU_GetInputTensors)(6, &in3), NULL);
	begin();
	rc = SYM(lib, MI_IPU_GetOutputTensors)(chn, &out);
	report("get out 1", rc, vec_text(&out));
	begin();
	rc = SYM(lib, MI_IPU_GetOutputTensors)(chn, &out2);
	report("get out 2", rc, vec_text(&out2));
	begin();
	report("get out 3 (none left)", SYM(lib, MI_IPU_GetOutputTensors)(chn, &in3), NULL);

	/* invoke: the input's floats to INT16, the outputs' INT16 to floats */
	fill_float(in.t[0].va[0], 60);
	memset(in.t[1].va[0], 0x33, 0x1000);
	for (int k = 0; k < 3; k++)
		memset(out.t[k].va[0], 0x11, k_desc.out[k].aligned);
	begin();
	rc = SYM(lib, MI_IPU_Invoke)(chn, &in, &out);
	snprintf(text, sizeof(text), "in{%s} out{%s}", bufs_text(&in, &k_desc, 0), bufs_text(&out, &k_desc, 1));
	report("invoke", rc, text);
	begin();
	rc = SYM(lib, MI_IPU_Invoke)(chn, &in2, &out2);
	snprintf(text, sizeof(text), "in{%s} out{%s}", bufs_text(&in2, &k_desc, 0), bufs_text(&out2, &k_desc, 1));
	report("invoke depth 2, zeros", rc, text);
	wrong = in;
	wrong.count = 1;
	begin();
	report("invoke, 1 input", SYM(lib, MI_IPU_Invoke)(chn, &wrong, &out), NULL);
	wrong = out;
	wrong.count = 4;
	begin();
	report("invoke, 4 outputs", SYM(lib, MI_IPU_Invoke)(chn, &in, &wrong), NULL);
	begin();
	report("invoke, chn 7", SYM(lib, MI_IPU_Invoke)(7, &in, &out), NULL);
	k_invoke_rc = 0x11;
	begin();
	report("invoke 0x11", SYM(lib, MI_IPU_Invoke)(chn, &in, &out), NULL);
	k_invoke_rc = 0;
	next_rc = -1; rc_nr = 6;
	begin();
	report("invoke -1", SYM(lib, MI_IPU_Invoke)(chn, &in, &out), NULL);
	reset_faults();
	/* a float-flagged output the firmware says is not INT16 */
	k_desc.out[1].format = 4;
	{
		struct fw_desc *live = NULL;

		/* the library reads the description from its own copy: change it there */
		for (uint32_t off = 0; off + sizeof(struct fw_desc) <= ARENA && !live; off += 0x1000)
			if (!memcmp(arena + off, &k_desc, 8) && !strcmp(((struct fw_desc *)(arena + off))->out[1].name, "head1"))
				live = (struct fw_desc *)(arena + off);
		if (live)
			live->out[1].format = 4;
		begin();
		report("invoke, float output not int16", SYM(lib, MI_IPU_Invoke)(chn, &in, &out), live ? NULL : "no desc");
		if (live)
			live->out[1].format = 2;
		k_desc.out[1].format = 2;
	}

	/* the buffers back */
	begin();
	report("put in 1", SYM(lib, MI_IPU_PutInputTensors)(chn, &in), NULL);
	begin();
	report("put in 1 again", SYM(lib, MI_IPU_PutInputTensors)(chn, &in), NULL);
	wrong = in2;
	wrong.t[1].pa[0] += 0x10;
	begin();
	report("put in, wrong address", SYM(lib, MI_IPU_PutInputTensors)(chn, &wrong), NULL);
	wrong = in2;
	wrong.t[0].va[0] = NULL;
	begin();
	report("put in 2, va changed", SYM(lib, MI_IPU_PutInputTensors)(chn, &wrong), NULL);
	begin();
	report("put out 2", SYM(lib, MI_IPU_PutOutputTensors)(chn, &out2), NULL);
	begin();
	report("put out 1", SYM(lib, MI_IPU_PutOutputTensors)(chn, &out), NULL);
	begin();
	report("put out, chn 48", SYM(lib, MI_IPU_PutOutputTensors)(48, &out), NULL);
	memset(&out2, 0, sizeof(out2));
	begin();
	rc = SYM(lib, MI_IPU_GetOutputTensors)(chn, &out2);
	report("get out after puts", rc, vec_text(&out2));

	begin();
	report("destroy chn 48", SYM(lib, MI_IPU_DestroyCHN)(48), NULL);
	begin();
	report("destroy chn 9", SYM(lib, MI_IPU_DestroyCHN)(9), NULL);
	next_rc = 0x10; rc_nr = 10;
	begin();
	report("destroy chn", SYM(lib, MI_IPU_DestroyCHN)(chn), NULL);
	reset_faults();
	begin();
	report("destroy chn again", SYM(lib, MI_IPU_DestroyCHN)(chn), NULL);

	/* the other shapes of float outputs: a scalar, one side, the stride under four */
	{
		static const uint32_t s0[8] = { 0, 0, 0, 0, 0, 0, 0, 0 }, s1[8] = { 9 }, s3[8] = { 2, 3, 3 };

		desc_default();
		k_desc.n_out = 3;
		tensor(&k_desc.out[0], 0, s0, 8, 0x40, 2, 1, 0, 0.5f, "scalar");
		k_desc.out[0].zero = (int64_t)2 << 32;	/* the word before the shape: the zero point's high half */
		tensor(&k_desc.out[1], 1, s1, 18, 0x40, 2, 1, 0, 0.25f, "line");
		tensor(&k_desc.out[2], 3, s3, 6, 0x40, 2, 1, 0, 1.5f, "narrow");
		tensor(&k_desc.in[0], 0, s0, 2, 0x10, 2, 0, 1, 0.5f, "scalar in");
		k_id = 6;
		begin();
		rc = SYM(lib, MI_IPU_CreateCHN)(&chn, &a, NULL, model_path);
		report("create shapes", rc, NULL);
		if (!rc) {
			begin();
			SYM(lib, MI_IPU_GetInputTensors)(chn, &in);
			SYM(lib, MI_IPU_GetOutputTensors)(chn, &out);
			fill_float(in.t[0].va[0], 4);
			begin();
			rc = SYM(lib, MI_IPU_Invoke)(chn, &in, &out);
			snprintf(text, sizeof(text), "in{%s} out{%s}", bufs_text(&in, &k_desc, 0), bufs_text(&out, &k_desc, 1));
			report("invoke shapes", rc, text);
			begin();
			report("destroy shapes", SYM(lib, MI_IPU_DestroyCHN)(chn), NULL);
		}
	}
	dev_down();
}

int main(int argc, char **argv)
{
	if (argc != 3) {
		fprintf(stderr, "usage: ipulibcalls <libmi_ipu.so> <directory>\n");
		return 2;
	}
	lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
	if (!lib) {
		printf("dlopen: %s\n", dlerror());
		return 2;
	}
	arena = calloc(1, ARENA);
	snprintf(dir, sizeof(dir), "%s", argv[2]);
	snprintf(fw_path, sizeof(fw_path), "%s/fw.bin", dir);
	snprintf(model_path, sizeof(model_path), "%s/model.img", dir);
	snprintf(bad_path, sizeof(bad_path), "%s/missing", dir);
	case_static();
	case_device();
	case_channel();
	case_tensors();
	printf("done: rc=0\n");
	return 0;
}
