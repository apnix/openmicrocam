/* SPDX-License-Identifier: MIT-0 */
/*
 * libmi_ipu: the user-space MI library of the NPU ("IPU") over /dev/mi_ipu for SigmaStar SSC8836 / Mercury6.
 * Specification: docs/firmware/components/ipu-host.md §5 (this library), §4.4 (the ioctls it sends), §3.6 (what the
 * firmware answers); mi-user-abi.md §2–§4 (the descriptor, the call, the answer), §8 (CamFs).
 *
 * The 11 MI_IPU_* functions of the vendor's library, with its answers. What it does above the ioctls:
 * - the first process to create the device boots the firmware: the image file is read whole into a buffer of the
 *   firmware's runtime size, a variable buffer and the firmware's heap are allocated beside it, the kernel starts the
 *   core, and the firmware's version must carry the hash of this interface and major version 0; the kernel keeps where
 *   it all is, so a second process attaches to the running firmware;
 * - a channel loads a model file (an "offline model", header magic SGSI) whole into a buffer of its own; the firmware
 *   fills the channel's tensor description; the library allocates the input and output tensor buffers per depth from
 *   the channel's private pool and hands them out with Get / Put;
 * - an invoke sends the tensors' MIU addresses; float-flagged INT16 tensors are converted in place: inputs from FP32
 *   before, outputs to FP32 after.
 */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>

#include "mi_dev.h"

#define PUB __attribute__((visibility("default")))

PUB __attribute__((weak)) const char sstar_mi_so_version_string[] = "OpenMicroCam libmi_ipu";

/* ---- libmi_sys, libcam_fs_wrapper ---- */
int MI_SYS_PrivateDevChnHeapAlloc(uint16_t soc, uint32_t mod, uint32_t dev, int32_t chn, const char *name,
				  uint32_t size, uint64_t *pa, int tail);
int MI_SYS_PrivateDevChnHeapFree(uint16_t soc, uint32_t mod, uint32_t dev, int32_t chn, uint64_t pa);
int MI_SYS_Mmap(uint64_t pa, uint32_t size, void **va, int cached);
int MI_SYS_Munmap(void *va, uint32_t size);
int MI_SYS_FlushInvCache(void *va, uint32_t size);
int MI_SYS_ConfigPrivateMMAPool(uint16_t soc, void *conf);
int CamFsOpen(int *fd, const char *path, uint32_t flags, uint32_t mode);
int CamFsClose(int fd);
int CamFsRead(int fd, void *buf, uint32_t n);
int CamFsSeek(int fd, uint32_t off, uint32_t whence);

/* ---- the interface (the public M6 mi_ipu_datatype.h, spec §5) ---- */
enum {
	E_INVALID_CHNID = 0x01, E_NOMEM = 0x04, E_NOBUF = 0x05, E_BADADDR = 0x06, E_FILE_OPERATION = 0x08,
	E_ILLEGAL_TENSOR_BUFFER_SIZE = 0x09, E_ILLEGAL_BUFFER_DEPTH = 0x0a, E_ILLEGAL_INPUT_OUTPUT_DESC = 0x0b,
	E_ILLEGAL_INPUT_OUTPUT_PARAM = 0x0c, E_MAP = 0x0d, E_INIT_FIRMWARE = 0x0e, E_SET_IPU_PARAMETER = 0x13,
	E_INVALID_PITCH_ALIGNMENT = 0x14, E_NO_CREATED_IPU_DEVICE = 0x15, E_MISMATCH_IPU_HEAD_FILE = 0x17,
	E_FAILED = 0x19, E_GET_FIRMWARE_INFO = 0x1b, E_NO_AVAILABLE_CHNID = 0x100,
};
#define CHNS		48
#define TENSORS		61
#define DEPTH_MAX	3
#define FORMAT_INT16	2
#define FORMAT_FP32	5

typedef int (*read_fn)(void *dst, int offset, int size, char *ctx);

struct dev_attr { uint32_t max_variable, yuv_w_align, yuv_h_align, xrgb_w_align; };
struct chn_attr { uint32_t subnet, out_depth, in_depth; };
struct tensor { void *va[2]; uint64_t pa[2]; };
struct tensor_vec { uint32_t count; struct tensor t[TENSORS]; };
struct tensor_desc {
	uint32_t dims, format, shape[8];
	char name[256];
	uint32_t inner_stride;
	float scale;
	int64_t zero_point;
	int32_t aligned_size;
};
struct io_desc {
	uint32_t in_count, out_count;
	struct tensor_desc in[TENSORS], out[TENSORS];
};
struct static_info { uint32_t variable_size, model_size; };

_Static_assert(sizeof(struct tensor_vec) == 8 + TENSORS * 24, "tensor_vec");
_Static_assert(sizeof(struct tensor_desc) == 0x140, "tensor_desc");

/* the firmware's description of a channel's tensors, the channel's "desc" buffer (spec §5.6) */
struct fw_tensor {
	uint32_t dims, inner_stride, aligned_size, format;
	uint8_t out_float, in_float, rsv0[2];
	float scale;
	int64_t zero_point;
	uint32_t shape[8];
	char name[256];
	uint8_t rsv1[8];
};
struct fw_desc {
	uint32_t in_count, out_count;
	struct fw_tensor in[TENSORS], out[TENSORS];
};
#define DESC_SIZE	0x9c58
_Static_assert(sizeof(struct fw_tensor) == 0x148, "fw_tensor");
_Static_assert(sizeof(struct fw_desc) == DESC_SIZE, "fw_desc");

/* the model file's header as far as the library reads it (spec §5.4) */
#define HEAD_SIZE	0x13a4
#define HEAD_MODEL	0x131c
#define HEAD_VARIABLE	0x1320
#define HEAD_COMMANDS	0x1324
#define HEAD_PAGE	0x1362
#define HEAD_VERSION	0x136e
#define HEAD_FAST	0x13a0

/* ---- the ioctls (spec §4.4) ---- */
#define IPU_WR(nr, sz)	_IOC(_IOC_READ | _IOC_WRITE, 'i', (nr), (sz))
#define IPU_NONE(nr)	_IOC(_IOC_NONE, 'i', (nr), 0)
#define IO_INIT_FW	IPU_WR(2, 0x18)
#define IO_DESTROY_FW	IPU_NONE(3)
#define IO_INVOKE	IPU_WR(6, 0x7c0)
#define IO_GET_ID	IPU_WR(7, 4)
#define IO_PUT_ID	IPU_WR(8, 4)
#define IO_CREATE_CHN	IPU_WR(9, 0x24)
#define IO_DESTROY_CHN	IPU_WR(10, 0x24)
#define IO_PARAMETER	IPU_WR(12, 0x24)
#define IO_LOCK		IPU_NONE(13)
#define IO_UNLOCK	IPU_NONE(14)
#define IO_ALIVE	IPU_NONE(15)
#define IO_RECORD_UP	IPU_NONE(16)
#define IO_RECORD_DOWN	IPU_NONE(17)
#define IO_SET_FWMEM	IPU_WR(18, 0x148)
#define IO_GET_FWMEM	IPU_WR(19, 0x148)
#define IO_VERSION	IPU_WR(20, 0x18)
#define IO_MMA_NAME	IPU_WR(21, 0x40)
#define IO_FW_INFO	IPU_WR(22, 0x0c)
#define IO_LIB_VER	IPU_WR(23, 0x50)

#define IPU_HASH	"579e2d5fa321b41c4f00ea5d76ec9fc8"
#define IPU_LIB_VER	"T_0.0.1_210525"
#define IPU_MAJOR	"0"
#define FW_DEFAULT	"/config/dla/ipu_firmware.bin"
#define MOD_IPU		0x1d
#define DEVICE_WIDE	(-1)
#define RECORD_SIZE	0x7c0

/* a request to the firmware: {n, n words} in nine */
struct words { uint32_t n, w[8]; };
/* what the processes share through the kernel: where this firmware's buffers are (ioctl 18 / 19) */
struct fw_mem {
	uint8_t rsv0[0x10];
	uint64_t fw_pa;
	uint8_t rsv1[0xa0 - 0x18];
	uint64_t variable_pa, heap_pa;
	uint8_t rsv2[0xb8 - 0xb0];
	char sdk_version[0x80];
	uint32_t max_variable;
	uint8_t rsv3[0x148 - 0x13c];
};
_Static_assert(sizeof(struct fw_mem) == 0x148, "fw_mem");
/* the private-pool request of MI_SYS_ConfigPrivateMMAPool, a channel's kind */
struct pool_conf {
	uint32_t kind, create, mod, dev, chn;
	char heap[32];
	uint32_t size;
	uint8_t rsv[0x10];
};

/* a tensor buffer set of one depth */
struct slot {
	uint64_t pa[TENSORS];
	void *va[TENSORS];
	uint8_t free;
};
struct channel {
	uint32_t id, model_size;
	uint64_t net_pa, desc_pa;
	void *net_va;
	struct fw_desc *desc;
	uint32_t pool_size;
	uint8_t in_depth, out_depth;
	struct slot in[DEPTH_MAX], out[DEPTH_MAX];
	pthread_mutex_t in_lock, out_lock;
};

static struct mi_dev ipu = MI_DEV("ipu");
static int devices;			/* this process's CreateDevice calls not destroyed */
static pthread_mutex_t chn_lock = PTHREAD_MUTEX_INITIALIZER;
static struct channel *channels[CHNS];
static struct {
	struct dev_attr attr;
	uint32_t runtime_size;		/* the firmware's code and data */
	uint64_t fw_pa, variable_pa, heap_pa, heap_end;
	void *fw_va;
	char path[0x80], sdk_version[0x80];
} fw;

/* ---- helpers ---- */

static int alloc(int32_t chn, const char *name, uint32_t size, uint64_t *pa)
{
	return MI_SYS_PrivateDevChnHeapAlloc(0, MOD_IPU, 0, chn, name, size, pa, 0);
}

static void release(int32_t chn, uint64_t pa)
{
	MI_SYS_PrivateDevChnHeapFree(0, MOD_IPU, 0, chn, pa);
}

/* an ioctl with its payload in the MI wrapper; the ones without a payload pass 0 */
static int call(unsigned long cmd, void *payload)
{
	int rc;

	if (payload)
		return mi_dev_call(&ipu, __func__, cmd, payload);
	rc = ioctl(mi_dev_fd(&ipu), cmd, 0);
	if (rc == -1)
		printf("[%s] ioctl 0x%08lx: %s\n", __func__, cmd, strerror(errno));
	return rc;
}

/* Read the whole range when the caller supplies no reader. */
static int read_file(void *dst, int offset, int size, char *path)
{
	int fd = -1, got = 0, n;

	if (CamFsOpen(&fd, path, 0, 0644) || fd < 0)
		return -1;
	if (offset > 0 && CamFsSeek(fd, offset, SEEK_SET) != offset)
		goto out;
	while (got < size) {
		n = CamFsRead(fd, (uint8_t *)dst + got, size - got);
		if (n <= 0)
			break;
		got += n;
	}
out:
	CamFsClose(fd);
	return got == size ? 0 : -1;
}

static uint32_t page_up(uint32_t v, uint32_t page)
{
	uint32_t rest = v & (page - 1);

	return rest ? v + page - rest : v;
}

/* the model's buffer: the header and its three parts, each to the model's page */
static uint32_t model_size(const uint8_t *head)
{
	uint32_t page, sz;

	memcpy(&page, head + HEAD_PAGE, 4);
	sz = page_up(HEAD_SIZE, page);
	sz += page_up(*(const uint32_t *)(head + HEAD_MODEL), page);
	sz += page_up(*(const uint32_t *)(head + HEAD_COMMANDS), page);
	sz += page_up(*(const uint32_t *)(head + HEAD_FAST), page);
	return sz;
}

static void put_id(uint32_t id)
{
	call(IO_PUT_ID, &id);
}

/* ---- the device: the firmware's start (spec §5.2) ---- */

static void free_fw_buffers(void)
{
	release(DEVICE_WIDE, fw.heap_pa);
	release(DEVICE_WIDE, fw.variable_pa);
	release(DEVICE_WIDE, fw.fw_pa);
}

static int stop_fw(int rc)
{
	int stop_rc = call(IO_DESTROY_FW, NULL);

	if (!stop_rc)
		free_fw_buffers();
	else
		printf("mi_ipu: firmware stop failed (%d), keeping its buffers\n", stop_rc);
	return rc;
}

/* The digits before the first '.' of the firmware's version, as text: what must equal this library's major. */
static int major_matches(const char *ver)
{
	const char *dot = strchr(ver, '.');
	const char *start = dot;
	size_t n;

	if (!dot) {
		printf("mi_ipu: firmware version '%s' has no major separator\n", ver);
		return 0;
	}
	while (start > ver && start[-1] >= '0' && start[-1] <= '9')
		start--;
	n = (size_t)(dot - start);
	if (!n) {
		printf("mi_ipu: firmware version '%s' has no major digits\n", ver);
		return 0;
	}
	if (n == strlen(IPU_MAJOR) && memcmp(start, IPU_MAJOR, n) == 0)
		return 1;
	printf("mi_ipu: firmware major '%.*s' does not match library major '%s'\n", (int)n, start, IPU_MAJOR);
	return 0;
}

/* The firmware's version through a small buffer the firmware writes; our version to the kernel; the check. */
static int check_version(void)
{
	struct { uint64_t va, pa; uint32_t len, rsv; } v = { .len = 0x80 };
	struct { char hash[0x30], ver[0x20]; } lib;
	char got[0x80];
	void *va;
	char *dash;
	int rc;

	if (alloc(DEVICE_WIDE, "ipu_version", v.len, &v.pa)) {
		printf("mi_ipu: failed to allocate version buffer\n");
		return stop_fw(E_NOMEM);
	}
	if (MI_SYS_Mmap(v.pa, v.len, &va, 1)) {
		release(DEVICE_WIDE, v.pa);
		printf("mi_ipu: failed to map version buffer\n");
		return stop_fw(E_MAP);
	}
	MI_SYS_FlushInvCache(va, v.len);
	v.va = (uintptr_t)va;
	rc = call(IO_VERSION, &v);
	if (rc) {
		MI_SYS_Munmap(va, v.len);
		release(DEVICE_WIDE, v.pa);
		printf("mi_ipu: version query failed (%d)\n", rc);
		return stop_fw(rc);
	}
	MI_SYS_FlushInvCache(va, v.len);
	strcpy(got, va);
	MI_SYS_Munmap(va, v.len);
	release(DEVICE_WIDE, v.pa);

	memset(&lib, 0, sizeof(lib));
	strncpy(lib.hash, IPU_HASH, sizeof(lib.hash) - 1);
	strncpy(lib.ver, IPU_LIB_VER, sizeof(lib.ver) - 1);
	if (call(IO_LIB_VER, &lib))
		printf("mi_ipu: failed to report library version\n");

	/* "<hash>-<version>" */
	dash = strchr(got, '-');
	fw.sdk_version[0] = 0;
	if (dash) {
		if (dash[1]) {
			printf("mi_ipu: firmware SDK %s\n", dash + 1);
			snprintf(fw.sdk_version, sizeof(fw.sdk_version), "%s", dash + 1);
		} else {
			printf("mi_ipu: firmware SDK version missing\n");
		}
		*dash = 0;
	} else {
		printf("mi_ipu: firmware SDK version missing\n");
	}
	if (strcmp(IPU_HASH, got) || !major_matches(fw.sdk_version)) {
		printf("mi_ipu: firmware/library interface mismatch\n");
		return stop_fw(E_MISMATCH_IPU_HEAD_FILE);
	}
	return 0;
}

static int boot(const struct dev_attr *a, read_fn rd, char *path, uint32_t size)
{
	uint32_t info[3];
	char heap[0x40] = "", name[0x80];
	struct { uint64_t fw, heap, heap_end; } start;
	struct words par = { 0 };
	void *va;
	int rc;

	if (!a->yuv_w_align || !a->yuv_h_align || !a->xrgb_w_align || a->yuv_w_align % 16 || a->yuv_h_align % 2 ||
	    a->xrgb_w_align % 16) {
		printf("mi_ipu: invalid pitch alignment\n");
		return E_INVALID_PITCH_ALIGNMENT;
	}
	if (!a->max_variable) {
		printf("mi_ipu: zero variable buffer size\n");
		return E_ILLEGAL_TENSOR_BUFFER_SIZE;
	}
	if (!rd)
		rd = read_file;
	if (!path)
		path = FW_DEFAULT;
	if (!size) {
		int fd;

		CamFsOpen(&fd, path, 0, 0644);
		size = CamFsSeek(fd, 0, SEEK_END);
		CamFsClose(fd);
		if (size == (uint32_t)-1) {
			printf("mi_ipu: cannot open firmware %s\n", path);
			return E_FILE_OPERATION;
		}
	}
	if (call(IO_FW_INFO, info)) {
		printf("mi_ipu: firmware info ioctl failed\n");
		return E_GET_FIRMWARE_INFO;
	}
	fw.runtime_size = info[0] + info[1];
	if (fw.runtime_size < size) {
		printf("mi_ipu: firmware image (%u) exceeds runtime size (%u)\n", size, fw.runtime_size);
		return E_FAILED;
	}
	snprintf(fw.path, sizeof(fw.path), "%s", path);

	/* the buffer is named for the IPU's own heap when the kernel names one: ipu_firmware#<heap> */
	if (call(IO_MMA_NAME, heap)) {
		heap[0] = 0;
		printf("mi_ipu: failed to query heap name\n");
	} else if (strlen(heap) == sizeof(heap) - 1) {
		heap[0] = 0;
		printf("mi_ipu: heap name buffer truncated\n");
	} else {
		memmove(heap + 1, heap, strlen(heap));
		heap[0] = '#';
	}
	snprintf(name, sizeof(name), "%s%s", "ipu_firmware", heap);
	if (alloc(DEVICE_WIDE, name, fw.runtime_size, &fw.fw_pa)) {
		printf("mi_ipu: failed to allocate firmware buffer (%u)\n", fw.runtime_size);
		return E_NOMEM;
	}
	if (MI_SYS_Mmap(fw.fw_pa, fw.runtime_size, &va, 1)) {
		release(DEVICE_WIDE, fw.fw_pa);
		printf("mi_ipu: failed to map firmware buffer\n");
		return E_MAP;
	}
	if (rd(va, 0, size, path)) {
		printf("mi_ipu: failed to load firmware %s\n", path);
		MI_SYS_Munmap(va, fw.runtime_size);
		release(DEVICE_WIDE, fw.fw_pa);
		return E_FILE_OPERATION;
	}
	fw.attr = *a;
	fw.fw_va = va;
	if (alloc(DEVICE_WIDE, "ipu_variable", a->max_variable, &fw.variable_pa)) {
		printf("mi_ipu: failed to allocate variable buffer (%u)\n", a->max_variable);
		MI_SYS_Munmap(va, fw.runtime_size);
		release(DEVICE_WIDE, fw.fw_pa);
		return E_NOMEM;
	}
	if (alloc(DEVICE_WIDE, "ipu_heap", info[2], &fw.heap_pa)) {
		printf("mi_ipu: failed to allocate firmware heap (%u)\n", info[2]);
		release(DEVICE_WIDE, fw.variable_pa);
		MI_SYS_Munmap(va, fw.runtime_size);
		release(DEVICE_WIDE, fw.fw_pa);
		return E_NOMEM;
	}
	fw.heap_end = fw.heap_pa + info[2] - 1;
	MI_SYS_FlushInvCache(va, fw.runtime_size);
	MI_SYS_Munmap(fw.fw_va, fw.runtime_size);

	start.fw = fw.fw_pa;
	start.heap = fw.heap_pa;
	start.heap_end = fw.heap_end;
	rc = call(IO_INIT_FW, &start);
	if (rc) {
		int alive;

		printf("mi_ipu: firmware start failed (%d)\n", rc);
		/* Stock returns E_INIT_FIRMWARE only after launch, even with ALIVE still clear. */
		if (rc == E_INIT_FIRMWARE)
			return stop_fw(rc);
		alive = call(IO_ALIVE, NULL);
		if (alive == 1)
			return stop_fw(rc);
		if (!alive)
			free_fw_buffers();
		return rc;
	}
	rc = check_version();
	if (rc)
		return rc;

	par.n = 3;
	par.w[0] = a->yuv_w_align;
	par.w[1] = a->yuv_h_align;
	par.w[2] = a->xrgb_w_align;
	rc = call(IO_PARAMETER, &par);
	if (rc == 0)
		return 0;
	stop_fw(0);
	printf("mi_ipu: alignment parameter ioctl failed (%d)\n", rc);
	return E_SET_IPU_PARAMETER;
}

/* where the running firmware's buffers are, for the next process (ioctl 18) or from the first one (ioctl 19) */
static void publish_fw(void)
{
	struct fw_mem m;

	memset(&m, 0, sizeof(m));
	m.fw_pa = fw.fw_pa;
	m.variable_pa = fw.variable_pa;
	m.heap_pa = fw.heap_pa;
	m.max_variable = fw.attr.max_variable;
	strcpy(m.sdk_version, fw.sdk_version);
	call(IO_SET_FWMEM, &m);
}

static void attach_fw(void)
{
	struct fw_mem m;
	int rc = call(IO_GET_FWMEM, &m);

	if (rc) {
		printf("mi_ipu: failed to query firmware buffers (%d)\n", rc);
		return;
	}
	fw.fw_pa = m.fw_pa;
	fw.variable_pa = m.variable_pa;
	fw.heap_pa = m.heap_pa;
	fw.attr.max_variable = m.max_variable;
	strcpy(fw.sdk_version, m.sdk_version);
}

PUB int32_t MI_IPU_CreateDevice(struct dev_attr *a, read_fn rd, char *path, uint32_t size)
{
	int rc = 0, alive;

	call(IO_LOCK, NULL);
	if (devices) {
		devices++;
		printf("mi_ipu: pid %d device create (refs=%d)\n", getpid(), devices);
		call(IO_UNLOCK, NULL);
		return 0;
	}
	alive = call(IO_ALIVE, NULL);
	if (alive == 0) {
		rc = boot(a, rd, path, size);
		if (rc == 0) {
			publish_fw();
			devices++;
			call(IO_RECORD_UP, NULL);
			printf("mi_ipu: pid %d device create (refs=%d)\n", getpid(), devices);
		}
		call(IO_UNLOCK, NULL);
		return rc;
	}
	/* the firmware runs (or the kernel did not say): this process uses it as it is */
	attach_fw();
	devices++;
	call(IO_RECORD_UP, NULL);
	call(IO_UNLOCK, NULL);
	printf("mi_ipu: pid %d device create (refs=%d)\n", getpid(), devices);
	return 0;
}

PUB int32_t MI_IPU_DestroyDevice(void)
{
	call(IO_LOCK, NULL);
	if (!devices) {
		call(IO_UNLOCK, NULL);
		return E_NO_CREATED_IPU_DEVICE;
	}
	if (--devices) {
		printf("mi_ipu: pid %d device destroy (refs=%d)\n", getpid(), devices);
		call(IO_UNLOCK, NULL);
		return 0;
	}
	/* the last user of the firmware stops it */
	if (call(IO_RECORD_DOWN, NULL) == 0)
		stop_fw(0);
	printf("mi_ipu: pid %d device destroy (refs=%d)\n", getpid(), devices);
	/* the descriptor's close lets the device lock go */
	mi_dev_close(&ipu);
	return 0;
}

/* ---- channels (spec §5.4) ---- */

static void free_slots(struct channel *c, struct slot *s, uint8_t depth, uint8_t count, const struct fw_tensor *t)
{
	for (int d = 0; d < depth; d++) {
		for (int i = 0; i < count; i++) {
			if (s[d].va[i]) {
				MI_SYS_FlushInvCache(s[d].va[i], t[i].aligned_size);
				MI_SYS_Munmap(s[d].va[i], t[i].aligned_size);
			}
			if (s[d].pa[i])
				release(c->id, s[d].pa[i]);
		}
	}
	memset(s, 0, sizeof(c->in));
}

/* every tensor's buffer on every depth, mapped and free */
static int make_slots(struct channel *c, struct slot *s, uint8_t depth, uint8_t count, const struct fw_tensor *t,
		      const char *kind)
{
	char name[0x30];
	int rc;

	for (int d = 0; d < depth; d++) {
		for (int i = 0; i < count; i++) {
			snprintf(name, sizeof(name), "ipu_chn%d_%s_port%d_depth%d", c->id, kind, i, d);
			rc = alloc(c->id, name, t[i].aligned_size, &s[d].pa[i]);
			if (rc) {
				printf("mi_ipu: ch%u %s tensor %d depth %d alloc failed (%d)\n", c->id, kind, i, d, rc);
				return rc;
			}
			rc = MI_SYS_Mmap(s[d].pa[i], t[i].aligned_size, &s[d].va[i], 1);
			if (rc) {
				printf("mi_ipu: ch%u %s tensor %d depth %d mmap failed (%d)\n", c->id, kind, i, d, rc);
				return rc;
			}
		}
		s[d].free = 1;
	}
	return 0;
}

static void pool(struct channel *c, uint32_t create)
{
	struct pool_conf p = { .kind = 1, .create = create, .mod = MOD_IPU, .chn = c->id, .size = c->pool_size };
	int rc = MI_SYS_ConfigPrivateMMAPool(0, &p);

	if (rc)
		printf("mi_ipu: ch%u private pool %s failed (0x%x)\n", c->id, create ? "create" : "destroy", rc);
}

/* the sum of the tensors' buffers, each to a page, times the depth */
static uint32_t pool_need(const struct fw_tensor *t, uint8_t count, uint32_t depth)
{
	uint32_t sum = 0;

	for (int i = 0; i < count; i++)
		sum += (t[i].aligned_size + 0xfff) & ~0xfffu;
	return sum * depth;
}

/* The firmware takes the model: the description it fills, the pool and the tensor buffers. 0 or the answer; *made
 * tells whether the firmware's half of the channel exists. */
static int open_model(struct channel *c, const struct chn_attr *a, int *made)
{
	struct words w = { 5, { c->id, (uint32_t)c->net_pa, (uint32_t)c->desc_pa, (uint32_t)fw.variable_pa,
				fw.attr.max_variable } };
	struct fw_desc *d = c->desc;
	int rc;

	*made = 0;
	rc = call(IO_CREATE_CHN, &w);
	if (rc) {
		printf("mi_ipu: ch%u firmware create failed (%d)\n", c->id, rc);
		return rc;
	}
	*made = 1;
	MI_SYS_FlushInvCache(d, DESC_SIZE);
	if (!d->in_count || !d->out_count) {
		printf("mi_ipu: ch%u empty tensor counts (in=%u out=%u)\n", c->id, d->in_count, d->out_count);
		return E_ILLEGAL_INPUT_OUTPUT_DESC;
	}
	c->pool_size = (a->in_depth ? pool_need(d->in, (uint8_t)d->in_count, a->in_depth) : 0) +
		       (a->out_depth ? pool_need(d->out, (uint8_t)d->out_count, a->out_depth) : 0);
	if (c->pool_size)
		pool(c, 1);
	memset(c->in, 0, sizeof(c->in));
	if (make_slots(c, c->in, a->in_depth, d->in_count, d->in, "input") == 0) {
		memset(c->out, 0, sizeof(c->out));
		if (make_slots(c, c->out, a->out_depth, d->out_count, d->out, "output") == 0)
			return 0;
		free_slots(c, c->out, a->out_depth, d->out_count, d->out);
	}
	free_slots(c, c->in, a->in_depth, d->in_count, d->in);
	if (c->pool_size)
		pool(c, 0);
	return E_NOBUF;
}

PUB int32_t MI_IPU_CreateCHN(uint32_t *out, struct chn_attr *a, read_fn rd, char *path)
{
	uint32_t id = E_NO_AVAILABLE_CHNID, size;
	int made = 0;
	struct channel *c;
	uint8_t *head;
	int rc;

	pthread_mutex_lock(&chn_lock);
	if (!devices) {
		rc = E_NO_CREATED_IPU_DEVICE;
		goto out;
	}
	if (a->in_depth > DEPTH_MAX || a->out_depth > DEPTH_MAX) {
		printf("mi_ipu: buffer depth exceeds max (%d)\n", DEPTH_MAX);
		rc = E_ILLEGAL_BUFFER_DEPTH;
		goto out;
	}
	if (!rd)
		rd = read_file;
	if (!path) {
		printf("mi_ipu: missing model path\n");
		rc = E_FAILED;
		goto out;
	}
	head = malloc(HEAD_SIZE);
	if (!head) {
		printf("mi_ipu: failed to allocate model header\n");
		rc = E_NOMEM;
		goto out;
	}
	if (rd(head, 0, HEAD_SIZE, path)) {
		free(head);
		printf("mi_ipu: failed to read model header %s\n", path);
		rc = E_FILE_OPERATION;
		goto out;
	}
	if (*(uint32_t *)(head + HEAD_VARIABLE) > fw.attr.max_variable) {
		printf("mi_ipu: variable buffer (%u) smaller than model requirement (%u)\n", fw.attr.max_variable,
		       *(uint32_t *)(head + HEAD_VARIABLE));
		free(head);
		rc = E_ILLEGAL_TENSOR_BUFFER_SIZE;
		goto out;
	}
	printf("mi_ipu: model version %s\n", (char *)head + HEAD_VERSION);
	size = model_size(head);
	free(head);

	call(IO_GET_ID, &id);
	if (id == E_NO_AVAILABLE_CHNID) {
		printf("mi_ipu: no free channel id\n");
		rc = E_NO_AVAILABLE_CHNID;
		goto out;
	}
	c = calloc(1, sizeof(*c));
	if (!c) {
		printf("mi_ipu: out of memory for ch%u\n", id);
		put_id(id);
		rc = E_NOMEM;
		goto out;
	}
	c->id = id;
	c->model_size = size;
	{
		char name[0x80];

		snprintf(name, sizeof(name), "ipu_chn%u_network", id);
		rc = alloc(id, name, size, &c->net_pa);
		if (rc) {
			rc = E_NOMEM;
			goto drop;
		}
		if (MI_SYS_Mmap(c->net_pa, size, &c->net_va, 1)) {
			printf("mi_ipu: ch%u failed to map model\n", id);
			rc = E_MAP;
			goto drop_net;
		}
		if (rd(c->net_va, 0, size, path)) {
			rc = E_FILE_OPERATION;
			goto unmap_net;
		}
		snprintf(name, sizeof(name), "ipu_chn%u_desc", id);
		if (alloc(id, name, DESC_SIZE, &c->desc_pa)) {
			rc = E_NOMEM;
			goto unmap_net;
		}
		if (MI_SYS_Mmap(c->desc_pa, DESC_SIZE, (void **)&c->desc, 1)) {
			release(id, c->desc_pa);
			rc = E_MAP;
			goto unmap_net;
		}
	}
	memset(c->desc, 0, DESC_SIZE);
	MI_SYS_FlushInvCache(c->net_va, size);
	MI_SYS_FlushInvCache(c->desc, DESC_SIZE);
	rc = open_model(c, a, &made);
	if (rc == 0) {
		c->in_depth = a->in_depth;
		c->out_depth = a->out_depth;
		pthread_mutex_init(&c->in_lock, NULL);
		pthread_mutex_init(&c->out_lock, NULL);
		channels[id] = c;
		*out = id;
		MI_SYS_Munmap(c->net_va, size);
		printf("mi_ipu: pid %d ch%u created\n", getpid(), id);
		goto out;
	}
	/* the firmware's half, when it was made */
	if (made) {
		struct words w = { 1, { id } };

		call(IO_DESTROY_CHN, &w);
	}
	MI_SYS_Munmap(c->desc, DESC_SIZE);
	release(id, c->desc_pa);
unmap_net:
	MI_SYS_Munmap(c->net_va, size);
drop_net:
	release(id, c->net_pa);
drop:
	free(c);
	put_id(id);
out:
	pthread_mutex_unlock(&chn_lock);
	return rc;
}

static struct channel *channel_of(uint32_t id)
{
	return id < CHNS ? channels[id] : NULL;
}

PUB int32_t MI_IPU_DestroyCHN(uint32_t id)
{
	struct channel *c;
	struct words w = { 1, { id } };
	int rc;

	pthread_mutex_lock(&chn_lock);
	if (!devices) {
		rc = E_NO_CREATED_IPU_DEVICE;
		goto out;
	}
	c = channel_of(id);
	if (!c) {
		printf("mi_ipu: unknown channel %u\n", id);
		rc = E_INVALID_CHNID;
		goto out;
	}
	pthread_mutex_destroy(&c->in_lock);
	pthread_mutex_destroy(&c->out_lock);
	free_slots(c, c->out, c->out_depth, c->desc->out_count, c->desc->out);
	free_slots(c, c->in, c->in_depth, c->desc->in_count, c->desc->in);
	if (c->pool_size)
		pool(c, 0);
	call(IO_DESTROY_CHN, &w);
	MI_SYS_Munmap(c->desc, DESC_SIZE);
	release(id, c->desc_pa);
	release(id, c->net_pa);
	free(c);
	channels[id] = NULL;
	rc = call(IO_PUT_ID, &id);
	printf("mi_ipu: pid %d ch%u destroyed\n", getpid(), id);
out:
	pthread_mutex_unlock(&chn_lock);
	return rc;
}

/* An INT16 tensor the firmware flags as float is FP32 to the caller: scale 1, zero point 0. */
static void describe(struct tensor_desc *o, const struct fw_tensor *t, int as_float, int output)
{
	o->dims = t->dims;
	memcpy(o->shape, t->shape, sizeof(o->shape));
	strcpy(o->name, t->name);
	o->aligned_size = t->aligned_size;
	o->inner_stride = t->inner_stride;
	if (as_float) {
		o->format = FORMAT_FP32;
		o->scale = 1.0f;
		o->zero_point = 0;
		if (output)
			o->inner_stride = t->inner_stride * 2;
	} else {
		o->format = t->format;
		o->scale = t->scale;
		o->zero_point = t->zero_point;
	}
}

PUB int32_t MI_IPU_GetInOutTensorDesc(uint32_t id, struct io_desc *out)
{
	struct channel *c;
	struct fw_desc *d;

	if (!devices)
		return E_NO_CREATED_IPU_DEVICE;
	c = channel_of(id);
	if (!c) {
		printf("mi_ipu: unknown channel %u\n", id);
		return E_INVALID_CHNID;
	}
	d = c->desc;
	if (d->in_count > TENSORS || d->out_count > TENSORS) {
		printf("mi_ipu: ch%u tensor count out of range (in=%u out=%u)\n", id, d->in_count, d->out_count);
		return E_ILLEGAL_INPUT_OUTPUT_DESC;
	}
	out->in_count = d->in_count;
	out->out_count = d->out_count;
	for (uint32_t i = 0; i < d->in_count; i++)
		describe(&out->in[i], &d->in[i], d->in[i].format == FORMAT_INT16 && d->in[i].in_float, 0);
	for (uint32_t i = 0; i < d->out_count; i++)
		describe(&out->out[i], &d->out[i], d->out[i].format == FORMAT_INT16 && d->out[i].out_float, 1);
	return 0;
}

/* ---- the tensor buffers (spec §5.5) ---- */

static int get_slot(uint32_t id, struct tensor_vec *v, int output)
{
	struct channel *c;
	pthread_mutex_t *lock;
	struct slot *s;
	uint8_t depth, count;
	int rc = E_NOBUF;

	if (!devices)
		return E_NO_CREATED_IPU_DEVICE;
	c = channel_of(id);
	if (!c) {
		printf("mi_ipu: unknown channel %u\n", id);
		return E_INVALID_CHNID;
	}
	lock = output ? &c->out_lock : &c->in_lock;
	s = output ? c->out : c->in;
	depth = output ? c->out_depth : c->in_depth;
	count = output ? (uint8_t)c->desc->out_count : (uint8_t)c->desc->in_count;
	pthread_mutex_lock(lock);
	for (int d = 0; d < depth; d++) {
		if (!s[d].free)
			continue;
		v->count = count;
		for (int i = 0; i < count; i++) {
			v->t[i].va[0] = s[d].va[i];
			v->t[i].pa[0] = s[d].pa[i];
		}
		s[d].free = 0;
		rc = 0;
		break;
	}
	if (rc)
		printf("mi_ipu: ch%u no free %s slot\n", id, output ? "output" : "input");
	pthread_mutex_unlock(lock);
	return rc;
}

/* the depth whose buffers the caller's tensors are, by their MIU addresses, free again */
static int put_slot(uint32_t id, const struct tensor_vec *v, int output)
{
	struct channel *c;
	pthread_mutex_t *lock;
	struct slot *s;
	uint8_t depth, count;
	int rc = E_BADADDR;

	if (!devices)
		return E_NO_CREATED_IPU_DEVICE;
	c = channel_of(id);
	if (!c) {
		printf("mi_ipu: unknown channel %u\n", id);
		return E_INVALID_CHNID;
	}
	lock = output ? &c->out_lock : &c->in_lock;
	s = output ? c->out : c->in;
	depth = output ? c->out_depth : c->in_depth;
	count = output ? (uint8_t)c->desc->out_count : (uint8_t)c->desc->in_count;
	pthread_mutex_lock(lock);
	for (int d = 0; d < depth && rc; d++) {
		int i = 0;

		while (i < count && v->t[i].pa[0] == s[d].pa[i])
			i++;
		if (i == count) {
			s[d].free = 1;
			rc = 0;
		}
	}
	if (rc)
		printf("mi_ipu: ch%u unmatched %s tensor address\n", id, output ? "output" : "input");
	pthread_mutex_unlock(lock);
	return rc;
}

PUB int32_t MI_IPU_GetInputTensors(uint32_t id, struct tensor_vec *v)
{
	return get_slot(id, v, 0);
}

PUB int32_t MI_IPU_PutInputTensors(uint32_t id, struct tensor_vec *v)
{
	return put_slot(id, v, 0);
}

PUB int32_t MI_IPU_GetOutputTensors(uint32_t id, struct tensor_vec *v)
{
	return get_slot(id, v, 1);
}

PUB int32_t MI_IPU_PutOutputTensors(uint32_t id, struct tensor_vec *v)
{
	return put_slot(id, v, 1);
}

/* ---- invoke (spec §5.5) ---- */

/* FP32 to INT16 times 1/scale, toward zero, saturated */
static int16_t to_int16(float x)
{
	if (x != x)
		return 0;
	if (x >= 32767.0f)
		return 32767;
	if (x <= -32768.0f)
		return -32768;
	return (int16_t)(int32_t)x;
}

/* the elements of a float-flagged input: its shape's product, at most eight sides; one for a scalar */
static uint32_t elements(const struct fw_tensor *t)
{
	uint32_t n = 1;

	if (!t->dims)
		return 1;
	for (uint32_t i = 0; i < t->dims && i < 8; i++)
		n *= t->shape[i];
	return n;
}

static void input_to_int16(const struct fw_tensor *t, void *va)
{
	float inv = 1.0f / t->scale, *src = va;
	int16_t *dst = va;
	uint32_t n = elements(t);

	for (uint32_t i = 0; i < n; i++)
		dst[i] = to_int16(src[i] * inv);
}

/* A float-flagged output: INT16 in the buffer's second half, row by row to FP32 from the start; a row is the inner
 * side, or the whole inner stride when the padding is under three elements. */
static void output_to_fp32(const struct fw_tensor *t, void *va)
{
	uint32_t stride = t->inner_stride >> 1, rows = 1, inner, pad;
	const int16_t *src = (const int16_t *)((uint8_t *)va + t->aligned_size / 2);
	float *dst = va;

	for (uint32_t i = 0; i < t->dims - 1 && i < 8; i++)
		rows *= t->shape[i];
	inner = *(const uint32_t *)((const uint8_t *)t->shape + 4 * (int32_t)(t->dims - 1));
	pad = stride - inner;
	if ((int32_t)pad < 3) {
		pad = 0;
		inner = stride;
	}
	for (int32_t r = 0; r < (int32_t)rows; r++) {
		for (uint32_t i = 0; i < inner; i++)
			dst[i] = (float)src[i] * t->scale;
		src += inner + pad;
		dst += inner + pad;
	}
}

PUB int32_t MI_IPU_Invoke(uint32_t id, struct tensor_vec *in, struct tensor_vec *out)
{
	uint8_t rec[RECORD_SIZE] = { 0 };
	struct channel *c;
	struct fw_desc *d;
	uint32_t n_in, n_out;
	int rc;

	if (!devices)
		return E_NO_CREATED_IPU_DEVICE;
	c = channel_of(id);
	if (!c) {
		printf("mi_ipu: unknown channel %u\n", id);
		return E_INVALID_CHNID;
	}
	d = c->desc;
	if (out->count != d->out_count || in->count != d->in_count) {
		printf("mi_ipu: ch%u tensor count mismatch\n", id);
		return E_ILLEGAL_INPUT_OUTPUT_PARAM;
	}
	n_in = d->in_count < TENSORS ? d->in_count : TENSORS;
	n_out = d->out_count < TENSORS ? d->out_count : TENSORS;

	/* the record: the channel, then each input's and each output's two MIU addresses */
	memcpy(rec, &id, 4);
	memcpy(rec + 0x08, &n_in, 4);
	for (uint32_t i = 0; i < n_in; i++)
		memcpy(rec + 0x10 + 16 * i, in->t[i].pa, 16);
	memcpy(rec + 0x3e0, &n_out, 4);
	for (uint32_t i = 0; i < n_out; i++) {
		if (d->out[i].out_float) {
			uint64_t pa = out->t[i].pa[0] + (int64_t)(d->out[i].aligned_size / 2);

			memcpy(rec + 0x3e8 + 16 * i, &pa, 8);
		} else {
			memcpy(rec + 0x3e8 + 16 * i, out->t[i].pa, 16);
		}
	}
	for (uint32_t i = 0; i < n_in; i++) {
		if (d->in[i].in_float && d->in[i].format == FORMAT_INT16) {
			input_to_int16(&d->in[i], in->t[i].va[0]);
			MI_SYS_FlushInvCache(in->t[i].va[0], elements(&d->in[i]) * 2);
		}
	}
	for (uint32_t i = 0; i < n_out; i++)
		MI_SYS_FlushInvCache(out->t[i].va[0], d->out[i].aligned_size);

	rc = call(IO_INVOKE, rec);
	if (rc)
		return rc;
	for (uint32_t i = 0; i < n_out; i++) {
		if (!d->out[i].out_float)
			continue;
		if (d->out[i].format != FORMAT_INT16) {
			printf("mi_ipu: ch%u float output %u requires int16 (format=%u)\n", id, i, d->out[i].format);
			return E_ILLEGAL_INPUT_OUTPUT_PARAM;
		}
		output_to_fp32(&d->out[i], out->t[i].va[0]);
	}
	return 0;
}

PUB int32_t MI_IPU_GetOfflineModeStaticInfo(read_fn rd, char *path, struct static_info *info)
{
	uint8_t *head;

	if (!rd)
		rd = read_file;
	if (!path) {
		printf("mi_ipu: missing model path\n");
		return E_FAILED;
	}
	head = malloc(HEAD_SIZE);
	if (!head) {
		printf("mi_ipu: failed to allocate model header\n");
		return E_NOMEM;
	}
	if (rd(head, 0, HEAD_SIZE, path)) {
		free(head);
		printf("mi_ipu: failed to read model header %s\n", path);
		return E_FILE_OPERATION;
	}
	info->model_size = model_size(head);
	info->variable_size = *(uint32_t *)(head + HEAD_VARIABLE);
	free(head);
	return 0;
}
