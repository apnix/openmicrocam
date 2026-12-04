/*
 * libispcompare: our libmi_isp.so against the vendor's, function by function, with no ISP: this program stands in for
 * the kernel (ioctl on /dev/mi_isp) and for libcus3a, so each call's whole effect is seen — the answer, what the caller
 * gets back, and every ioctl payload, API data block and 3A call it makes. Every export of the vendor's library is
 * called on both with the same arguments, in the same order, under kernel and 3A answers of success, failure and
 * "not mine"; the API dispatchers over the control ids, the IQ file loader over the camera's IQ file and made ones.
 * One line a call that differs; the decided differences named. Exit code: the number of calls that differ.
 *
 * usage (camera): PUT=libs/mi_isp/libmi_isp.so LDLIBS=$MICROCAM_SYSROOT/rootfs/lib/libdl.so.2 \
 *   tools/cam/ctester.sh tools/cam/test/libispcompare.c /config/lib/libmi_isp.so /tmp/libmi_isp.so [IQ file]
 * (the IQ file: the camera's, default /customer/iq_file_gc8613.bin)
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>

typedef uint32_t u32;
typedef uintptr_t W;
typedef int (*fn5)(W, W, W, W, W);

#define NOT_MINE 0xA0078008u
#define BUF 0x20000
#define HALF (BUF / 2)

/* ---- what the calls do, as text ---- */

static char trace[1 << 20];
static size_t tlen;
static u32 data_cap = BUF; /* bytes of an API data block the trace takes */
static u32 blind_get;      /* a get id whose block the vendor starts from its stack: its data not traced */

static void tr(const char *f, ...)
{
	va_list a;

	va_start(a, f);
	if (tlen < sizeof trace - 256)
		tlen += vsnprintf(trace + tlen, sizeof trace - tlen, f, a);
	va_end(a);
}

static u32 hash(const void *p, size_t n)
{
	const uint8_t *b = p;
	u32 h = 2166136261u;

	while (n--)
		h = (h ^ *b++) * 16777619u;
	return h;
}

static void fill(void *p, size_t n, u32 seed)
{
	uint8_t *b = p;

	for (size_t i = 0; i < n; i++)
		b[i] = (uint8_t)(seed + i * 7 + (i >> 8));
}

/* ---- the stand-ins: the kernel ---- */

static int k_rc;         /* the kernel's answer; -1: ioctl fails */
static int k_rc2, k_rc2_set, k_calls; /* the answer of a call's second ioctl, when it differs; the ioctls made so far */
static u32 k_version[2]; /* the IQ version the kernel answers for id 0x1001: major, minor */
static int next_fd = 40;

int open(const char *path, int flags, ...)
{
	tr("open %s; ", path);
	return next_fd++;
}

int close(int fd)
{
	tr("close; ");
	return 0;
}

int fcntl(int fd, int cmd, ...)
{
	va_list a;
	int arg;

	va_start(a, cmd);
	arg = va_arg(a, int);
	va_end(a);
	return cmd == F_DUPFD ? (arg > fd ? arg : fd) + 1 : 0;
}

int ioctl(int fd, unsigned long cmd, ...)
{
	va_list a;
	struct { u32 len, pad; uint64_t ptr; } *w;
	uint8_t *p;
	int api = (cmd & 0xff) == 0x10 || (cmd & 0xff) == 0x11;

	va_start(a, cmd);
	w = va_arg(a, void *);
	va_end(a);
	p = (uint8_t *)(uintptr_t)w->ptr;
	tr("ioctl %08lx len %u:", cmd, w->len);
	/* an API call's payload ends in the data's address: the data itself is what is compared */
	for (u32 i = 0; i < w->len && i < (api ? 0x18u : 0x58u); i += 4)
		tr(" %08x", *(u32 *)(p + i));
	if (api) {
		u32 *h = (u32 *)p, n = h[1] < data_cap ? h[1] : data_cap;

		if ((cmd & 0xff) == 0x11 && h[2] == blind_get)
			n = 0;
		uint8_t *data = (uint8_t *)(uintptr_t)h[6];

		tr(" data %08x", hash(data, n));
		if (k_rc == 0 && (cmd & 0xff) == 0x11) {
			fill(data, h[1] < BUF ? h[1] : BUF, 0x5a);
			if (h[2] == 0x1001 && h[1] >= 12)
				memcpy(data + 4, k_version, 8);
		}
	}
	tr("; ");
	int rc = k_calls++ == 1 && k_rc2_set ? k_rc2 : k_rc;

	if (rc == -1) {
		errno = ENODEV;
		return -1;
	}
	if (_IOC_DIR(cmd) & _IOC_READ)
		fill(p, w->len, 0xa5);
	return rc;
}

/* The libraries' prints are their own words: not compared (this program writes with fprintf). */
int printf(const char *f, ...) { return 0; }
int puts(const char *s) { return 0; }

/* ---- the stand-ins: libmi_sys's descriptor table, CamOs, libcus3a ---- */

int g_mi_fd_table[64] = { [0 ... 63] = -1 };
int g_last_fd_index = -1;
u32 g_mi_fd_semalock[8];
void CamOsTsemDown(void *s) {}
void CamOsTsemUp(void *s) {}

static u32 agent_rc = NOT_MINE;

int CUS3A_Init(u32 dev) { tr("CUS3A_Init %u; ", dev); return 0; }
int CUS3A_Release(u32 dev) { tr("CUS3A_Release %u; ", dev); return 0; }
int CUS3A_EnableUserspaceAE(u32 d, u32 c, int on) { tr("AE %u %u %d; ", d, c, on); return 0; }
int CUS3A_EnableUserspaceAWB(u32 d, u32 c, int on) { tr("AWB %u %u %d; ", d, c, on); return 0; }
int CUS3A_EnableUserspaceAF(u32 d, u32 c, int on) { tr("AF %u %u %d; ", d, c, on); return 0; }

static int agent(const char *dir, u32 *h, uint8_t *data)
{
	u32 n = h[1] < data_cap ? h[1] : data_cap;

	if (*dir == 'g' && h[2] == blind_get)
		n = 0;
	tr("agent %s %08x %08x %08x %08x %08x %08x data %08x; ", dir, h[0], h[1], h[2], h[3], h[4], h[5], hash(data, n));
	if (*dir == 'g')
		fill(data, h[1] < BUF ? h[1] : BUF, 0x3c);
	return agent_rc;
}

int Cus3A_SetIspApiData(u32 *h, uint8_t *data) { return agent("set", h, data); }
int Cus3A_GetIspApiData(u32 *h, uint8_t *data) { return agent("get", h, data); }

/* ---- one call on both libraries ---- */

static void *lib[2];
static const char *const who[2] = { "vendor", "ours" };
static uint8_t *buf[2];
static int failed, calls, decided;

/* B0 / B1 in a call's arguments: the library's own copy of the case's buffer, its first / second half; B2: an array
 * of one pointer, to the buffer */
#define B0 ((W)-1)
#define B1 ((W)-2)
#define B2 ((W)-3)
static W to_buf[2];

/* A case's setting, cleared after each call. */
static void (*setup)(uint8_t *b); /* puts the case's structures into the buffer after its fill */
static const char *why;           /* a decided difference: its reason */
static int rc_undefined;          /* the vendor's answer is an uninitialised register when it made no call */
static int out_undefined;         /* the vendor leaves the caller's buffer undefined in this case */

static void cond(int kernel, u32 agent_answer)
{
	k_rc = kernel;
	agent_rc = agent_answer;
}

static void call_both(const char *name, const char *label, W a0, W a1, W a2, W a3, W a4)
{
	W a[5] = { a0, a1, a2, a3, a4 };
	int rc[2], kr = k_rc;
	u32 out[2], ar = agent_rc;
	char *t[2];

	for (int l = 0; l < 2; l++) {
		fn5 f = (fn5)dlsym(lib[l], name);
		W b[5];

		if (!f) {
			fprintf(stdout, "DIFF %s: missing in %s\n", name, who[l]);
			failed++;
			goto out;
		}
		fill(buf[l], BUF, 0x11);
		if (setup)
			setup(buf[l]);
		for (int i = 0; i < 5; i++)
			b[i] = a[i] == B0 ? (W)buf[l] : a[i] == B1 ? (W)(buf[l] + HALF) : a[i] == B2 ? (W)&to_buf[l] : a[i];
		k_rc = kr;
		agent_rc = ar;
		tlen = 0;
		k_calls = 0;
		rc[l] = f(b[0], b[1], b[2], b[3], b[4]);
		out[l] = hash(buf[l], BUF);
		t[l] = strdup(trace);
	}
	calls++;
	int same_rc = rc[0] == rc[1] || (rc_undefined && !strstr(t[0], "ioctl") && !strstr(t[0], "agent"));
	int same_out = out[0] == out[1] || out_undefined;
	int same_trace = !strcmp(t[0], t[1]);

	if (!(same_rc && same_out && same_trace)) {
		if (why) {
			decided++;
			fprintf(stdout, "decided %s %s: %s\n", name, label, why);
		} else {
			failed++;
			fprintf(stdout, "DIFF %s %s:%s%s%s\n  vendor rc %08x out %08x %s\n  ours   rc %08x out %08x %s\n",
				name, label, same_rc ? "" : " answer", same_out ? "" : " out-buffer",
				same_trace ? "" : " effects", rc[0], out[0], t[0], rc[1], out[1], t[1]);
		}
	}
	free(t[0]);
	free(t[1]);
out:
	setup = NULL;
	why = NULL;
	k_rc2_set = 0;
	rc_undefined = out_undefined = 0;
}

/* ---- the export lists ---- */

struct names { char **v; int n; };

static struct names exports(const char *path)
{
	struct names r = { malloc(sizeof(char *) * 1024), 0 };
	FILE *f = fopen(path, "rb");
	long len;
	uint8_t *e;

	if (!f) {
		fprintf(stdout, "cannot read %s\n", path);
		exit(100);
	}
	fseek(f, 0, SEEK_END);
	len = ftell(f);
	fseek(f, 0, SEEK_SET);
	e = malloc(len);
	if (fread(e, 1, len, f) != (size_t)len)
		exit(100);
	fclose(f);
	Elf32_Ehdr *eh = (Elf32_Ehdr *)e;
	Elf32_Shdr *sh = (Elf32_Shdr *)(e + eh->e_shoff);
	for (int i = 0; i < eh->e_shnum; i++) {
		if (sh[i].sh_type != SHT_DYNSYM)
			continue;
		Elf32_Sym *s = (Elf32_Sym *)(e + sh[i].sh_offset);
		const char *str = (const char *)(e + sh[sh[i].sh_link].sh_offset);
		for (u32 k = 0; k < sh[i].sh_size / sizeof *s; k++)
			if (s[k].st_shndx != SHN_UNDEF && ELF32_ST_BIND(s[k].st_info) != STB_LOCAL)
				r.v[r.n++] = strdup(str + s[k].st_name);
	}
	free(e);
	return r;
}

static int has(const struct names *s, const char *n)
{
	for (int i = 0; i < s->n; i++)
		if (!strcmp(s->v[i], n))
			return 1;
	return 0;
}

/* The exports with an argument list of their own; every other MI_ISP_* is an API call (dev, chn, data). */
static const char *const special[] = {
	"MI_ISP_CreateDevice", "MI_ISP_DestoryDevice", "MI_ISP_CreateChannel", "MI_ISP_DestroyChannel",
	"MI_ISP_SetInputPortCrop", "MI_ISP_GetInputPortCrop", "MI_ISP_SetChnParam", "MI_ISP_GetChnParam",
	"MI_ISP_StartChannel", "MI_ISP_StopChannel", "MI_ISP_SetOutputPortParam", "MI_ISP_GetOutputPortParam",
	"MI_ISP_EnableOutputPort", "MI_ISP_DisableOutputPort", "MI_ISP_Alloc_IQDataBuf", "MI_ISP_Free_IQDataBuf",
	"MI_ISP_SetIQApiData", "MI_ISP_GetIQApiData", "MI_ISP_CallBackTask_Register", "MI_ISP_CallBackTask_Unregister",
	"MI_ISP_SkipFrame", "MI_ISP_LoadPortZoomTable", "MI_ISP_StartPortZoom", "MI_ISP_StopPortZoom",
	"MI_ISP_GetPortCurZoomAttr", "MI_ISP_RegisterIspApiAgent", "_MI_ISP_SetIspApiData", "_MI_ISP_GetIspApiData",
	"MI_ISP_EnableUserspace3A", "MI_ISP_DisableUserspace3A", "MI_ISP_SET_ALL", "MI_ISP_GET_ALL",
	"MI_ISP_ALGO_SET_ALL", "MI_ISP_ALGO_GET_ALL", "MI_ISP_API_Reset", "MI_ISP_API_CRC32", "MI_ISP_API_DUMP_PARAM",
	"MI_ISP_API_EXCUTE_CMD", "MI_ISP_ALGO_API_CmdLoadBinFile", "MI_ISP_API_CmdLoadBinFile",
	"MI_ISP_ALGO_API_CmdLoadCaliData", "MI_ISP_API_CmdLoadCaliData", "MI_ISP_ALGO_API_DisableAllApi", NULL,
};

static int is_special(const char *n)
{
	for (int i = 0; special[i]; i++)
		if (!strcmp(special[i], n))
			return 1;
	return 0;
}

/* ---- the device and its channels ---- */

static const int kernel_answers[] = { 0, -1, (int)0xA0078003 };

static void device_calls(void)
{
	static const struct { int kernel; const char *label; } seq[] = {
		{ 0, "first" }, { 0, "second" }, { 0, "one of two" }, { -1, "ioctl fails" },
		{ (int)0xA0078003, "refused" }, { 0, "the last" }, { 0, "none left" }, { -1, "none left, ioctl fails" },
	};

	/* the descriptor: opened by the first call, closed when the last device created goes */
	for (size_t i = 0; i < sizeof seq / sizeof *seq; i++) {
		cond(seq[i].kernel, NOT_MINE);
		call_both(i < 2 ? "MI_ISP_CreateDevice" : "MI_ISP_DestoryDevice", seq[i].label, 0, B0, 0, 0, 0);
	}
	cond(-1, NOT_MINE);
	call_both("MI_ISP_CreateDevice", "ioctl fails", 0, B0, 0, 0, 0);
	cond(0, NOT_MINE);
	call_both("MI_ISP_DestoryDevice", "the count wrapped", 0, 0, 0, 0, 0);
	call_both("MI_ISP_CreateDevice", "the count back", 0, B0, 0, 0, 0);
	why = "answers the kernel's answer, counts down from a positive count only, and closes the descriptor when a device "
	      "this process made is gone (the vendor's close is its count's, 16-bit and wrapped)";
	call_both("MI_ISP_DestoryDevice", "the count back", 0, 0, 0, 0, 0);
	for (size_t k = 0; k < 3; k++) {
		char l[32];

		cond(kernel_answers[k], NOT_MINE);
		snprintf(l, sizeof l, "kernel %08x", kernel_answers[k]);
		why = k == 0 ? "the user 3A is turned on after the kernel's answer, a refused channel gets none; and the "
			       "descriptor opens again, closed at the destroy of the last device above (decided: DestoryDevice)" :
			       "the user 3A follows the kernel's answer: a refused channel gets none";
		call_both("MI_ISP_CreateChannel", l, 0, 3, B0, 0, 0);
		why = "the user 3A is turned off after the kernel's answer, and not when the kernel refused the destroy";
		call_both("MI_ISP_DestroyChannel", l, 0, 3, 0, 0, 0);
		call_both("MI_ISP_SetInputPortCrop", l, 0, 3, B0, 0, 0);
		if (k)
			why = "a failed getter writes nothing into the caller's data";
		call_both("MI_ISP_GetInputPortCrop", l, 0, 3, B0, 0, 0);
		call_both("MI_ISP_SetChnParam", l, 0, 3, B0, 0, 0);
		if (k)
			why = "a failed getter writes nothing into the caller's data";
		call_both("MI_ISP_GetChnParam", l, 0, 3, B0, 0, 0);
		call_both("MI_ISP_StartChannel", l, 0, 3, 0, 0, 0);
		call_both("MI_ISP_StopChannel", l, 1, 31, 0, 0, 0);
		call_both("MI_ISP_SetOutputPortParam", l, 0, 3, 2, B0, 0);
		if (k)
			why = "a failed getter writes nothing into the caller's data";
		call_both("MI_ISP_GetOutputPortParam", l, 0, 3, 1, B0, 0);
		call_both("MI_ISP_EnableOutputPort", l, 0, 3, 2, 0, 0);
		call_both("MI_ISP_DisableOutputPort", l, 0, 3, 0, 0, 0);
		if (k)
			why = "a failed getter writes nothing into the caller's data";
		call_both("MI_ISP_Alloc_IQDataBuf", l, 0x1000, B0, 0, 0, 0);
		why = "the payload's second word: the vendor's is its own wrapper's length, 8, ours 0; the kernel reads "
		      "only the first";
		call_both("MI_ISP_Free_IQDataBuf", l, 0x12345000, 0, 0, 0, 0);
		call_both("MI_ISP_SkipFrame", l, 0, 3, 7, 0, 0);
		call_both("MI_ISP_LoadPortZoomTable", l, 0, 3, B0, 0, 0);
		call_both("MI_ISP_StartPortZoom", l, 0, 3, B0, 0, 0);
		call_both("MI_ISP_StopPortZoom", l, 0, 3, 0, 0, 0);
		why = "the payload past dev and chn: the vendor's is its stack (the kernel reads only dev and chn), and a "
		      "failed call hands it back; ours writes the caller's data only when the call succeeded";
		call_both("MI_ISP_GetPortCurZoomAttr", l, 0, 3, B0, 0, 0);
		call_both("MI_ISP_CallBackTask_Register", l, 0, 3, B0, 0, 0);
		call_both("MI_ISP_CallBackTask_Unregister", l, 0, 3, B0, 0, 0);
	}
}

/* ---- the API: routing, agents, the calls ---- */

static u32 h_chn, h_id = 0x1005, h_len = 0x4c;

/* An API header in the second half, as a caller of the routing functions builds it. */
static void put_hdr(uint8_t *b)
{
	u32 *h = (u32 *)(b + HALF);

	h[0] = 0x18, h[1] = h_len, h[2] = h_id, h[3] = h_chn, h[4] = 0, h[5] = 0;
}

static void routing_calls(void)
{
	static const char *const r[] = { "_MI_ISP_SetIspApiData", "_MI_ISP_GetIspApiData", "MI_ISP_SetIQApiData",
					 "MI_ISP_GetIQApiData" };

	cond(0, NOT_MINE);
	call_both("MI_ISP_CreateChannel", "agents of chn 1", 0, 1, B0, 0, 0);
	for (int i = 0; i < 4; i++) {
		for (h_chn = 0; h_chn < 3; h_chn++) {
			for (size_t k = 0; k < 3; k++) {
				char l[48];

				snprintf(l, sizeof l, "chn %u kernel %08x", h_chn, kernel_answers[k]);
				cond(kernel_answers[k], k == 2 ? 0 : NOT_MINE);
				setup = put_hdr;
				call_both(r[i], l, B1, B0, 0, 0, 0);
			}
		}
	}
	/* the agent table: a channel past 15 refused; another device's channel; a channel's agents taken off */
	cond(0, NOT_MINE);
	call_both("MI_ISP_RegisterIspApiAgent", "chn 16", 0, 16, 0, 0, 0);
	call_both("MI_ISP_RegisterIspApiAgent", "dev 1 chn 3", 1, 3, (W)Cus3A_SetIspApiData, (W)Cus3A_GetIspApiData, 0);
	call_both("MI_ISP_IQ_SetContrast", "dev 1 chn 3, its agent", 1, 3, B0, 0, 0);
	why = "a channel past 15 has no agent: the call goes to the kernel (the vendor's took the slot of the next device)";
	call_both("MI_ISP_IQ_SetContrast", "dev 0 chn 19: the slot of dev 1 chn 3", 0, 19, B0, 0, 0);
	{ /* a device past 1 has no table: the vendor's writes past its tables, so only ours is asked */
		int r = ((int (*)(W, W, W, W))dlsym(lib[1], "MI_ISP_RegisterIspApiAgent"))(2, 0, 0, 0);

		calls++;
		if (r == (int)NOT_MINE) {
			decided++;
			fprintf(stdout, "decided MI_ISP_RegisterIspApiAgent dev 2: refused with the kernel's code, "
				"where the vendor's writes past its tables\n");
		} else {
			failed++;
			fprintf(stdout, "DIFF MI_ISP_RegisterIspApiAgent dev 2: ours answered %08x, not %08x\n", r, NOT_MINE);
		}
	}
	call_both("MI_ISP_RegisterIspApiAgent", "dev 1 chn 3 off", 1, 3, 0, 0, 0);
	call_both("MI_ISP_IQ_SetContrast", "dev 1 chn 3, no agent", 1, 3, B0, 0, 0);
	call_both("MI_ISP_EnableUserspace3A", "chn 2", 0, 2, 0, 0, 0);
	call_both("MI_ISP_IQ_GetContrast", "chn 2, user 3A on", 0, 2, B0, 0, 0);
	call_both("MI_ISP_DisableUserspace3A", "chn 2", 0, 2, 0, 0, 0);
	call_both("MI_ISP_IQ_GetContrast", "chn 2, user 3A off", 0, 2, B0, 0, 0);
}

/* Day and night detection is two parts, AE and AWB: the first ioctl is the AE's, the second the AWB's. */
static void daynight_calls(void)
{
	static const char *const n[] = { "MI_ISP_IQ_SetDayNightDetection", "MI_ISP_IQ_QueryDayNightInfo" };
	static const struct { int ae, awb; const char *label; } c[] = {
		{ 0, 0, "both answer 0" }, { (int)0xA0078003, 0, "AE fails" }, { 0, (int)0xA0078003, "AWB fails" },
		{ (int)0xA0078003, (int)0xA0078004, "both fail" },
	};

	for (size_t i = 0; i < 2; i++) {
		for (size_t k = 0; k < sizeof c / sizeof *c; k++) {
			k_rc2 = c[k].awb;
			k_rc2_set = 1;
			cond(c[k].ae, NOT_MINE);
			if (c[k].ae || c[k].awb)
				why = "answers the first failure (the vendor's answers the bitwise AND of the two, which hides "
				      "the failure of one part)";
			call_both(n[i], c[k].label, 0, 3, B0, 0, 0);
		}
	}
}

static void api_calls(const struct names *v)
{
	static const struct { u32 dev, chn; int kernel; u32 agent; const char *label; } c[] = {
		{ 0, 1, 0, NOT_MINE, "agent: not mine" },
		{ 0, 1, 0, 0, "agent serves" },
		{ 0, 1, -1, NOT_MINE, "agent: not mine, ioctl fails" },
		{ 0, 1, 0, 0xA0071234, "agent fails" },
		{ 0, 5, 0, 0, "no agent" },
		{ 0, 5, (int)0xA0078003, 0, "no agent, kernel refuses" },
		{ 1, 15, -1, 0, "dev 1, no agent, ioctl fails" },
	};

	for (int i = 0; i < v->n; i++) {
		const char *n = v->v[i];

		if (is_special(n) || strncmp(n, "MI_ISP_", 7))
			continue;
		for (size_t k = 0; k < sizeof c / sizeof *c; k++) {
			cond(c[k].kernel, c[k].agent);
			if (!strcmp(n, "MI_ISP_CUS3A_SetAFFilter")) {
				data_cap = 0x54; /* past it the vendor sends its stack */
			} else if (!strcmp(n, "MI_ISP_CUS3A_GetAFFilter")) {
				data_cap = 0; /* the block a get starts from: the vendor's stack, ours zeros */
				if (c[k].kernel != 0)
					why = "a failed get: the vendor hands back its stack, ours zeros";
			}
			call_both(n, c[k].label, c[k].dev, c[k].chn, B0, 0, 0);
			data_cap = BUF;
		}
	}
}

static void helper_calls(const struct names *v)
{
	for (int i = 0; i < v->n; i++) {
		if (strncmp(v->v[i], "call_MI_ISP_", 12))
			continue;
		for (size_t k = 0; k < 2; k++) {
			cond(kernel_answers[k], NOT_MINE);
			call_both(v->v[i], k ? "ioctl fails" : "kernel", 0, 6, B2, 1, 0);
		}
	}
}

/* ---- the IQ tool's entry by id ---- */

static u32 cali_ver = 0x100, cali_bad;

/* A calibration file at the start: {version, data length, checksum, 0, 0} and 0x40 bytes. */
static void put_cali(uint8_t *b)
{
	u32 *h = (u32 *)b, sum = 0;

	h[0] = cali_ver, h[1] = 0x54, h[3] = h[4] = 0;
	for (int i = 0x14; i < 0x54; i++)
		sum += b[i];
	h[2] = sum + cali_bad;
}

static void by_id_calls(void)
{
	static const u32 ranges[][2] = {
		{ 0x0ff8, 0x1042 }, { 0x13f8, 0x141c }, { 0x17f8, 0x180c }, { 0x1bf8, 0x1c34 }, { 0x23f8, 0x2420 },
		{ 0x27f8, 0x2808 }, { 0x2bf8, 0x2c0a }, { 0x2df8, 0x2e2c }, { 0x2ff8, 0x3006 }, { 0x66, 0x67 },
		{ 0x1fff, 0x2001 }, { 0xfffe, 0x10000 },
	};
	char l[40];

	for (size_t r = 0; r < sizeof ranges / sizeof *ranges; r++) {
		for (u32 id = ranges[r][0]; id < ranges[r][1]; id++) {
			u32 size;
			int cali = (id >= 0x240f && id <= 0x2417);

			cond(0, NOT_MINE);
			snprintf(l, sizeof l, "id %04x", id);
			/* the AF filter: the vendor's block past 0x54 bytes is its stack */
			data_cap = id == 0x2e0f ? 0 : BUF;
			call_both("MI_ISP_GET_ALL", l, 0, 1, id, B1, B0);
			size = *(u32 *)(buf[0] + HALF);
			call_both("MI_ISP_ALGO_GET_ALL", l, 0, 1, id, B1, B0);
			if (size == 0x11111111 || size == 0)
				size = 0x4c; /* an id the vendor's get does not know: any size */
			if (cali)
				size = 0x54;
			for (int extra = 0; extra < 2; extra++) {
				snprintf(l, sizeof l, "id %04x size %x", id, size + extra);
				setup = cali ? put_cali : NULL;
				data_cap = id == 0x2e0f ? 0x54 : BUF;
				call_both("MI_ISP_SET_ALL", l, 0, 1, id, size + extra, B0);
				setup = cali ? put_cali : NULL;
				data_cap = id == 0x2e0f ? 0x54 : BUF;
				call_both("MI_ISP_ALGO_SET_ALL", l, 0, 1, id, size + extra, B0);
			}
			data_cap = BUF;
		}
	}
}

/* ---- the IQ file ---- */

/* A made IQ file at the start of the buffer: the head, then records {key, class, length, command}. */
static struct { u32 major, minor, key, check, bad, empty, class4, last_unknown; } bin;

static uint8_t *put_cmd(uint8_t *at, u32 class, uint16_t op, u32 n, u32 data)
{
	u32 *r = (u32 *)at, len = 4 + 4 * n + data;
	uint16_t *c = (uint16_t *)(r + 3);

	r[0] = bin.key, r[1] = class, r[2] = len;
	c[0] = op, c[1] = n;
	for (u32 i = 0; i < n; i++)
		((u32 *)(c + 2))[i] = (n - 1 - i) * 4; /* argument 0 last */
	return at + 12 + len;
}

static void put_bin(uint8_t *b)
{
	u32 *h = (u32 *)b, sum = 0;
	uint8_t *e = b + 0x20;

	if (!bin.empty) {
		e = put_cmd(e, 5, 0x1005, 1, 0x4c);                 /* contrast */
		e = put_cmd(e, 5, 0x1403, 2, 8 + 4);                /* EV compensation, two arguments */
		e = put_cmd(e, bin.class4 ? 4 : 5, 0x1012, 1, 0x1328); /* sharpness */
		e = put_cmd(e, 5, 0x103a, 1, 0xc);                  /* day and night */
		if (bin.last_unknown)
			e = put_cmd(e, 5, 0x1234, 1, 4);
	}
	for (uint8_t *p = b + 0x20; p < e; p++)
		sum += *p;
	h[0] = 0, h[1] = 3 << 16 | 7, h[2] = e - (b + 0x20), h[3] = sum + bin.bad, h[4] = 0x99, h[5] = 0;
	h[6] = bin.check, h[7] = 0;
}

static void put_cmd_only(uint8_t *b)
{
	put_cmd(b + HALF - 12, bin.class4 ? 4 : 5, (uint16_t)bin.minor, bin.major, 0x40);
}

static void bin_calls(const char *iq)
{
	blind_get = 0x1001; /* the loader asks the IQ version into its stack */
	static const struct { const char *label; u32 major, minor, key, check, bad, empty, class4, last; int agent; } c[] = {
		{ "good, checked", 3, 7, 0, 1, 0, 0, 0, 0, 0 },
		{ "checksum wrong", 3, 7, 0, 1, 1, 0, 0, 0, 0 },
		{ "checksum wrong, not checked", 3, 7, 0, 0x100, 1, 0, 0, 0, 0 },
		{ "key asked, the file's", 3, 7, 0x99, 1, 0, 0, 0, 0, 0 },
		{ "key asked, another", 3, 7, 0x98, 1, 0, 0, 0, 0, 0 },
		{ "major version other", 4, 7, 0, 1, 0, 0, 0, 0, 0 },
		{ "minor version other", 3, 8, 0, 1, 0, 0, 0, 0, 0 },
		{ "no records", 3, 7, 0, 1, 0, 1, 0, 0, 0 },
		{ "a class-4 record", 3, 7, 0, 1, 0, 0, 1, 0, 0 },
		{ "an unknown command last", 3, 7, 0, 1, 0, 0, 0, 1, 0 },
		{ "through the agent", 3, 7, 0, 1, 0, 0, 0, 0, 1 },
	};
	char l[64];

	for (size_t i = 0; i < sizeof c / sizeof *c; i++) {
		bin.key = 0x99, bin.check = c[i].check, bin.bad = c[i].bad, bin.empty = c[i].empty;
		bin.class4 = c[i].class4, bin.last_unknown = c[i].last;
		k_version[0] = c[i].major, k_version[1] = c[i].minor;
		cond(0, NOT_MINE);
		setup = put_bin;
		call_both("MI_ISP_ALGO_API_CmdLoadBinFile", c[i].label, 0, c[i].agent ? 1 : 6, B0, c[i].key, 0);
	}
	k_version[0] = 3, k_version[1] = 7;
	cond(-1, NOT_MINE);
	bin.check = 1, bin.bad = 0, bin.empty = 0, bin.class4 = 0, bin.last_unknown = 0;
	setup = put_bin;
	call_both("MI_ISP_ALGO_API_CmdLoadBinFile", "ioctl fails", 0, 6, B0, 0, 0);

	/* one command: every op of the ranges, its argument count and class */
	static const u32 ops[][2] = { { 0x0fff, 0x1040 }, { 0x1400, 0x141a }, { 0x1800, 0x180b }, { 0x1c00, 0x1c32 },
				      { 0x2c00, 0x2c07 } };
	cond(0, NOT_MINE);
	for (size_t r = 0; r < sizeof ops / sizeof *ops; r++) {
		for (u32 op = ops[r][0]; op < ops[r][1]; op++) {
			for (u32 n = 1; n <= 2; n++) {
				snprintf(l, sizeof l, "op %04x, %u arguments", op, n);
				bin.minor = op, bin.major = n, bin.class4 = 0;
				setup = put_cmd_only;
				call_both("MI_ISP_API_EXCUTE_CMD", l, 0, 6, 5, B1, 0);
			}
			snprintf(l, sizeof l, "op %04x, class 4", op);
			bin.minor = op, bin.major = 1, bin.class4 = 1;
			setup = put_cmd_only;
			call_both("MI_ISP_API_EXCUTE_CMD", l, 0, 6, 4, B1, 0);
		}
	}

	/* from a file: the camera's IQ file, a made one, none */
	FILE *f = fopen(iq, "rb");
	u32 head[8];

	if (!f || fread(head, 4, 8, f) != 8) {
		fprintf(stdout, "DIFF the IQ file %s: cannot read it\n", iq);
		failed++;
	} else {
		k_version[0] = head[1] >> 16, k_version[1] = head[1] & 0xffff;
		call_both("MI_ISP_API_CmdLoadBinFile", "the camera's IQ file", 0, 6, (W)iq, 0, 0);
		call_both("MI_ISP_API_CmdLoadBinFile", "the camera's IQ file, through the agent", 0, 1, (W)iq, 0, 0);
		call_both("MI_ISP_API_CmdLoadBinFile", "the camera's IQ file, its key", 0, 6, (W)iq, head[4], 0);
		call_both("MI_ISP_API_CmdLoadBinFile", "the camera's IQ file, another key", 0, 6, (W)iq, head[4] + 1, 0);
	}
	if (f)
		fclose(f);
	{
		static const char path[] = "/tmp/libispcompare.bin";
		static uint8_t b[0x2000];

		fill(b, sizeof b, 0x11);
		bin.check = 1, bin.bad = 0, bin.empty = 0, bin.class4 = 0, bin.last_unknown = 0;
		put_bin(b);
		f = fopen(path, "wb");
		fwrite(b, 1, 0x20 + ((u32 *)b)[2], f);
		fclose(f);
		k_version[0] = 3, k_version[1] = 7;
		call_both("MI_ISP_API_CmdLoadBinFile", "a made file", 0, 6, (W)path, 0, 0);
		call_both("MI_ISP_API_CmdLoadBinFile", "no file", 0, 6, (W)"/tmp/libispcompare.none", 0, 0);
	}
	blind_get = 0;
}

/* ---- parameters reset, checksum, calibration ---- */

static u32 crc_len;

static void loader_calls(const char *iq)
{
	char l[48];

	cond(0, NOT_MINE);
	for (u32 item = 0; item < 0x2a; item++) {
		snprintf(l, sizeof l, "item %u", item);
		rc_undefined = 1;
		call_both("MI_ISP_API_Reset", l, 0, 1, item, 0, 0);
	}
	static const u32 lens[] = { 0, 1, 15, 16, 17, 255, 4096, 0x8001 };
	for (size_t i = 0; i < sizeof lens / sizeof *lens; i++) {
		crc_len = lens[i];
		snprintf(l, sizeof l, "%u bytes", crc_len);
		call_both("MI_ISP_API_CRC32", l, B0, crc_len, 0, 0, 0);
	}
	call_both("MI_ISP_ALGO_API_DisableAllApi", "", 0, 1, 0, 0, 0);
	rc_undefined = 1;
	call_both("MI_ISP_API_DUMP_PARAM", "", 0, 0, 0, 0, 0);

	/* calibration: checksum on, off, wrong; every item */
	static const struct { u32 ver, bad; const char *label; } cv[] = {
		{ 0x100, 0, "checksum kept" }, { 0x100, 1, "checksum wrong" }, { 0, 1, "no checksum, wrong" },
		{ 0x4, 1, "checksum printed only, wrong" }, { 0x10104, 0, "checksum kept, version bits" },
	};
	for (size_t i = 0; i < sizeof cv / sizeof *cv; i++) {
		for (u32 item = 0; item < 6; item++) {
			cali_ver = cv[i].ver, cali_bad = cv[i].bad;
			snprintf(l, sizeof l, "%s, item %u", cv[i].label, item);
			setup = put_cali;
			call_both("MI_ISP_ALGO_API_CmdLoadCaliData", l, 0, 1, B0, 0x54, item);
		}
	}
	cali_ver = 0x100, cali_bad = 0;
	{
		static const char path[] = "/tmp/libispcompare.cali";
		uint8_t b[0x54];
		FILE *f = fopen(path, "wb");

		fill(b, sizeof b, 0x11);
		put_cali(b);
		fwrite(b, 1, sizeof b, f);
		fclose(f);
		for (u32 item = 0; item < 6; item++) {
			snprintf(l, sizeof l, "file, item %u", item);
			call_both("MI_ISP_API_CmdLoadCaliData", l, 0, 1, item, (W)path, 0);
		}
		call_both("MI_ISP_API_CmdLoadCaliData", "no file", 0, 1, 0, (W)"/tmp/libispcompare.none", 0);
	}
	bin_calls(iq);
}

int main(int argc, char **argv)
{
	const char *iq = argc > 3 ? argv[3] : "/customer/iq_file_gc8613.bin";

	if (argc < 3) {
		fprintf(stdout, "usage: libispcompare VENDOR.so OURS.so [IQ file]\n");
		return 100;
	}
	for (int l = 0; l < 2; l++) {
		lib[l] = dlopen(argv[1 + l], RTLD_NOW | RTLD_LOCAL);
		if (!lib[l]) {
			fprintf(stdout, "cannot load %s: %s\n", argv[1 + l], dlerror());
			return 100;
		}
		buf[l] = malloc(BUF);
		to_buf[l] = (W)buf[l];
	}
	struct names v = exports(argv[1]), o = exports(argv[2]);

	for (int i = 0; i < v.n; i++)
		if (!has(&o, v.v[i]))
			fprintf(stdout, "DIFF export %s: missing in ours\n", v.v[i]), failed++;
	for (int i = 0; i < o.n; i++)
		if (!has(&v, o.v[i]))
			fprintf(stdout, "DIFF export %s: only in ours\n", o.v[i]), failed++;
	device_calls();
	routing_calls();
	daynight_calls();
	api_calls(&v);
	helper_calls(&v);
	by_id_calls();
	loader_calls(iq);
	fprintf(stdout, "libispcompare: %d exports, %d calls, %d differ, %d decided\n", v.n, calls, failed, decided);
	return failed;
}
