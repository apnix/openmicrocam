// SPDX-License-Identifier: MIT-0
/*
 * libmi_sys: the MI system library, ours in place of the vendor's libmi_sys.so of the YIZHAN 4K camera (SigmaStar
 * SSC8836 / Mercury6), for the vendor's callers unchanged. Every function is one /dev/mi_sys call with the vendor's
 * command and payload; what it gives back, and when, is the vendor library's. The interface:
 * docs/firmware/components/mi-user-abi.md §2–§6, §10 (the calls prog_uvc makes), mi_sys-2-interfaces.md §3 (the kernel's
 * side of every command), §5 (the other calls).
 *
 * The library also holds the table of the MI descriptors every MI library keeps its own above (mi_dev.h).
 *
 * The SoC id first argument of the M6 header is not sent: the kernel has one SoC.
 * Bytes of a payload no caller fills are sent as zero; every payload struct names its padding, so none goes unset.
 *
 * Where ours differs from the vendor's:
 * - A call whose ioctl failed (−1) leaves the caller's outputs as they were; the vendor's gave back its stack bytes.
 * - A process whose descriptor table is full, or whose descriptor cannot be moved above the last, gets −1 from the
 *   call that needed it; the vendor's ended it (mi_dev.h).
 * - MI_SYS_Exit takes the table's lock down only when no other MI library holds a descriptor.
 * - A heap name of 0x40 bytes or more is cut to 0x3f.
 */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "mi_dev.h"

typedef unsigned char u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef int32_t s32;
typedef uint64_t u64;

#define CMD(dir, nr, size) _IOC(dir, 'i', nr, size)
#define WR _IOC_WRITE
#define RD _IOC_READ
#define RW (_IOC_READ | _IOC_WRITE)

/* the vendor's code for a failure this library finds itself */
#define SYS_FAILED 0xA009201F

/* sizes of the structs the calls pass through whole */
#define PORT_SIZE 0x10    /* MI_SYS_ChnPort_t */
#define BUFCONF_SIZE 0x78 /* MI_SYS_BufConf_t */
#define BUFINFO_SIZE 0x108 /* MI_SYS_BufInfo_t */
#define FRAME_SIZE 0x68   /* MI_SYS_FrameData_t */
#define RECT_SIZE 8       /* MI_SYS_WindowRect_t */

int g_mi_fd_table[MI_FD_SLOTS];
int g_last_fd_index = -1;
uint32_t g_mi_fd_semalock[5];
__attribute__((weak)) const char sstar_mi_so_version_string[] = "OpenMicroCam libmi_sys";

int CamOsTsemInit(void *sem, u32 value);
int CamOsTsemDeinit(void *sem);

static struct mi_dev sys = MI_DEV("sys");

static int call(const char *fn, unsigned long cmd, void *payload)
{
	return mi_dev_call(&sys, fn, cmd, payload);
}

/* ---- life, binds, version, time ---------------------------------------------------------------------------------- */

int MI_SYS_Init(u16 soc)
{
	u32 zero = 0;

	CamOsTsemInit(g_mi_fd_semalock, 1);
	return call(__func__, CMD(RD, 0x00, 4), &zero);
}

/* A descriptor of another MI library in the table: it opens through the table's lock still. */
static int others_open(void)
{
	for (int i = 0; i <= g_last_fd_index; i++)
		if (g_mi_fd_table[i] >= 0 && g_mi_fd_table[i] != sys.fd)
			return 1;
	return 0;
}

int MI_SYS_Exit(u16 soc)
{
	u32 zero = 0;
	int rc = call(__func__, CMD(RD, 0x01, 4), &zero);

	if (!others_open())
		CamOsTsemDeinit(g_mi_fd_semalock);
	return rc;
}

struct bind {
	u8 src[PORT_SIZE], dst[PORT_SIZE];
	u32 src_fps, dst_fps, type, param;
};

static void ports(struct bind *b, const void *src, const void *dst)
{
	if (src)
		memcpy(b->src, src, PORT_SIZE);
	if (dst)
		memcpy(b->dst, dst, PORT_SIZE);
}

int MI_SYS_BindChnPort(u16 soc, void *src, void *dst, u32 src_fps, u32 dst_fps)
{
	struct bind b = { .src_fps = src_fps, .dst_fps = dst_fps };

	ports(&b, src, dst);
	return call(__func__, CMD(WR, 0x02, sizeof(b)), &b);
}

int MI_SYS_BindChnPort2(u16 soc, void *src, void *dst, u32 src_fps, u32 dst_fps, u32 type, u32 param)
{
	struct bind b = { .src_fps = src_fps, .dst_fps = dst_fps, .type = type, .param = param };

	ports(&b, src, dst);
	return call(__func__, CMD(WR, 0x03, sizeof(b)), &b);
}

int MI_SYS_UnBindChnPort(u16 soc, void *src, void *dst)
{
	struct bind b = { 0 };

	ports(&b, src, dst);
	return call(__func__, CMD(WR, 0x04, sizeof(b)), &b);
}

int MI_SYS_GetBindbyDest(u16 soc, void *dst, void *src, u32 *type)
{
	struct bind b = { 0 };
	int rc;

	ports(&b, NULL, dst);
	rc = call(__func__, CMD(RW, 0x05, sizeof(b)), &b);
	if (rc == 0) {
		memcpy(src, b.src, PORT_SIZE);
		*type = b.type;
	}
	return rc;
}

/* the calls whose one argument is what the kernel writes: the block points at the caller's own */
int MI_SYS_GetVersion(u16 soc, void *version)
{
	return call(__func__, CMD(RD, 0x06, 0x80), version);
}

int MI_SYS_GetCurPts(u16 soc, u64 *pts)
{
	return call(__func__, CMD(RD, 0x07, 8), pts);
}

int MI_SYS_ReadUuid(u16 soc, u64 *uuid)
{
	return call(__func__, CMD(RD, 0x1f, 8), uuid);
}

int MI_SYS_InitPtsBase(u16 soc, u64 base)
{
	return call(__func__, CMD(WR, 0x08, 8), &base);
}

int MI_SYS_SyncPts(u16 soc, u64 pts)
{
	return call(__func__, CMD(WR, 0x09, 8), &pts);
}

/* ---- memory ------------------------------------------------------------------------------------------------------ */

int MI_SYS_Mmap(u64 phys, u32 size, void **va, u8 cached)
{
	struct {
		u32 cached; /* in its low byte */
		u32 size;
		u32 va;
		u32 unused;
		u64 phys;
	} m = { cached, size, 0, 0, phys };
	int rc = call(__func__, CMD(RW, 0x0a, sizeof(m)), &m);

	if (rc != -1)
		*va = (void *)(uintptr_t)m.va;
	return rc;
}

int MI_SYS_Munmap(void *va, u32 size)
{
	u32 m[2] = { (uintptr_t)va, size };

	return call(__func__, CMD(WR, 0x0b, sizeof(m)), m);
}

int MI_SYS_Va2Pa(void *va, u64 *pa)
{
	struct {
		u32 va;
		u32 unused;
		u64 pa;
	} m = { (uintptr_t)va, 0, ~0ull }; /* the address field goes all ones, as the vendor's sends it */
	int rc = call(__func__, CMD(RW, 0x0c, sizeof(m)), &m);

	if (rc == 0)
		*pa = m.pa;
	return rc;
}

int MI_SYS_FlushInvCache(void *va, u32 len)
{
	u32 m[2] = { (uintptr_t)va, len };

	return call(__func__, CMD(WR, 0x1e, sizeof(m)), m);
}

/* a heap name as the kernel takes it: at most `max` bytes of it, the rest of the field zero */
static void heap_name(char *field, const char *name, size_t max)
{
	if (name)
		strncpy(field, name, strnlen(name, max));
}

int MI_SYS_MMA_Alloc(u16 soc, const char *heap, u32 size, u64 *phys)
{
	struct {
		char heap[0x20];
		u32 owner; /* the kernel's scratch */
		u32 size;
		u64 phys;
	} m = { .size = size };
	int rc;

	heap_name(m.heap, heap, sizeof(m.heap) - 1);
	rc = call(__func__, CMD(RW, 0x1c, sizeof(m)), &m);
	if (rc == 0)
		*phys = m.phys;
	return rc;
}

int MI_SYS_MMA_Free(u16 soc, u64 phys)
{
	return call(__func__, CMD(WR, 0x1d, 8), &phys);
}

struct heap_req {
	char name[0x20];
	u32 owner; /* the kernel's scratch */
	u32 size;
	u64 phys;
	u32 module, dev, chn;
	u32 tail; /* in its low byte */
};

int MI_SYS_PrivateDevChnHeapAlloc(u16 soc, u32 module, u32 dev, s32 chn, const char *name, u32 size, u64 *phys,
				  u8 tail)
{
	struct heap_req m = { .size = size, .module = module, .dev = dev, .chn = chn, .tail = tail };
	int rc;

	heap_name(m.name, name ? name : "app-privAlloc", sizeof(m.name) - 1);
	rc = call(__func__, CMD(RW, 0x25, sizeof(m)), &m);
	if (rc == 0)
		*phys = m.phys;
	return rc;
}

int MI_SYS_PrivateDevChnHeapFree(u16 soc, u32 module, u32 dev, s32 chn, u64 phys)
{
	struct {
		u64 phys;
		u32 module, dev, chn, unused;
	} m = { phys, module, dev, chn, 0 };

	return call(__func__, CMD(WR, 0x26, sizeof(m)), &m);
}

/*
 * The four ways to give a module a private heap (MI_SYS_GlobalPrivPoolConfig_t: a type, bCreate, then the type's own
 * struct), each put into the one flat request the kernel takes.
 */
enum { POOL_VPE_VENC_RING, POOL_CHN, POOL_DEV, POOL_OUTPUT_PORT };

int MI_SYS_ConfigPrivateMMAPool(u16 soc, const void *config)
{
	const u32 *c = config; /* in words: [0] type, [1] bCreate, [2]… the type's struct */
	const char *name = config;
	struct {
		u32 type, module;
		u32 create; /* in its low byte */
		u32 dev, chn, port, size;
		char heap[0x20];
	} m = { .type = c[0], .create = *(const u8 *)&c[1] };

	switch (m.type) {
	case POOL_VPE_VENC_RING: /* size, heap */
		m.size = c[2];
		heap_name(m.heap, name + 0x0c, 0x1f);
		break;
	case POOL_CHN: /* module, dev, chn, heap, size */
		m.module = c[2], m.dev = c[3], m.chn = c[4], m.size = c[13];
		heap_name(m.heap, name + 0x14, 0x1f);
		break;
	case POOL_DEV: /* module, dev, a reserved word, heap, size */
		m.module = c[2], m.dev = c[3], m.size = c[13];
		heap_name(m.heap, name + 0x14, 0x1f);
		break;
	case POOL_OUTPUT_PORT: /* module, dev, chn, port, heap, size */
		m.module = c[2], m.dev = c[3], m.chn = c[4], m.port = c[5], m.size = c[14];
		heap_name(m.heap, name + 0x18, 0x20);
		break;
	default:
		return SYS_FAILED;
	}
	return call(__func__, CMD(WR, 0x20, sizeof(m)), &m);
}

int MI_SYS_SetChnMMAConf(u16 soc, u32 module, u32 dev, u32 chn, const char *heap)
{
	struct {
		u32 module, dev, chn;
		char heap[0x40];
	} m = { module, dev, chn };

	memcpy(m.heap, heap, strnlen(heap, sizeof(m.heap) - 1) + 1);
	return call(__func__, CMD(WR, 0x0f, sizeof(m)), &m);
}

int MI_SYS_GetChnMMAConf(u16 soc, u32 module, u32 dev, u32 chn, void *heap, u32 len)
{
	struct {
		u32 module, dev, chn;
		char heap[0x40];
		u32 len;
	} m = { module, dev, chn, "", len };
	int rc = call(__func__, CMD(RW, 0x10, sizeof(m)), &m);

	if (rc != -1)
		memcpy(heap, m.heap, len < sizeof(m.heap) ? len : sizeof(m.heap));
	return rc;
}

/* ---- registers --------------------------------------------------------------------------------------------------- */

int MI_SYS_SetReg(u16 soc, u32 addr, u16 value, u16 mask)
{
	struct {
		u32 addr;
		u16 value, mask;
	} m = { addr, value, mask };

	return call(__func__, CMD(WR, 0x0d, sizeof(m)), &m);
}

int MI_SYS_GetReg(u16 soc, u32 addr, u16 *value)
{
	struct {
		u32 addr;
		u16 value, unused;
	} m = { addr };
	int rc = call(__func__, CMD(RW, 0x0e, sizeof(m)), &m);

	if (rc != -1)
		*value = m.value;
	return rc;
}

/* ---- buffers ----------------------------------------------------------------------------------------------------- */

#define MAP_INTO_CALLER 0x80000000u
#define OUTPUT_GET_BIT29 0x20000000u /* set by the vendor's output GetBuf too; what the kernel does with it is not known */

struct in_get {
	u8 port[PORT_SIZE];
	u8 conf[BUFCONF_SIZE];
	u8 info[BUFINFO_SIZE];
	s32 handle;
	s32 timeout_ms;
	u32 flags;
	u32 unused;
};

static int input_get(const char *fn, u32 flags, void *port, void *conf, void *info, s32 *handle, s32 timeout_ms)
{
	struct in_get m = { .timeout_ms = timeout_ms, .flags = flags };
	int rc;

	memcpy(m.port, port, PORT_SIZE);
	memcpy(m.conf, conf, BUFCONF_SIZE);
	rc = call(fn, CMD(RW, 0x11, sizeof(m)), &m);
	if (rc != -1) {
		memcpy(info, m.info, BUFINFO_SIZE);
		*handle = m.handle;
	}
	return rc;
}

int MI_SYS_ChnInputPortGetBuf(void *port, void *conf, void *info, s32 *handle, s32 timeout_ms)
{
	return input_get(__func__, MAP_INTO_CALLER, port, conf, info, handle, timeout_ms);
}

int MI_SYS_ChnInputPortGetBufPa(void *port, void *conf, void *info, s32 *handle, s32 timeout_ms)
{
	return input_get(__func__, 0, port, conf, info, handle, timeout_ms);
}

/* a handle and a BufInfo: what a filled input buffer is put back with, and a user picture is made of */
struct handle_info {
	s32 handle;
	u32 unused;
	u8 info[BUFINFO_SIZE];
	u32 last; /* PutBuf: bDrop in its low byte; SetUserPicture: the frame rate */
	u32 unused2;
};

static int input_put(const char *fn, s32 handle, void *info, u8 drop)
{
	struct handle_info m = { .handle = handle, .last = drop };

	memcpy(m.info, info, BUFINFO_SIZE);
	return call(fn, CMD(WR, 0x12, sizeof(m)), &m);
}

int MI_SYS_ChnInputPortPutBuf(s32 handle, void *info, u8 drop)
{
	return input_put(__func__, handle, info, drop);
}

int MI_SYS_ChnInputPortPutBufPa(s32 handle, void *info, u8 drop)
{
	return input_put(__func__, handle, info, drop);
}

static int output_get(const char *fn, u32 flags, void *port, void *info, s32 *handle)
{
	struct {
		u8 port[PORT_SIZE];
		u8 info[BUFINFO_SIZE];
		s32 handle;
		u32 unused;
		u32 flags;
		u32 unused2;
	} m = { .flags = flags };
	int rc;

	memcpy(m.port, port, PORT_SIZE);
	rc = call(fn, CMD(RW, 0x13, sizeof(m)), &m);
	if (rc != -1) {
		memcpy(info, m.info, BUFINFO_SIZE);
		*handle = m.handle;
	}
	return rc;
}

int MI_SYS_ChnOutputPortGetBuf(void *port, void *info, s32 *handle)
{
	return output_get(__func__, MAP_INTO_CALLER | OUTPUT_GET_BIT29, port, info, handle);
}

int MI_SYS_ChnOutputPortGetBufPa(void *port, void *info, s32 *handle)
{
	return output_get(__func__, 0, port, info, handle);
}

int MI_SYS_ChnOutputPortPutBuf(s32 handle)
{
	return call(__func__, CMD(WR, 0x14, 4), &handle);
}

int MI_SYS_ChnOutputPortPutBufPa(s32 handle)
{
	return call(__func__, CMD(WR, 0x14, 4), &handle);
}

int MI_SYS_DupBuf(s32 handle, s32 *dup)
{
	s32 m[2] = { handle, 0 };
	int rc = call(__func__, CMD(RW, 0x28, sizeof(m)), m);

	if (rc != -1)
		*dup = m[1];
	return rc;
}

int MI_SYS_ChnPortInjectBuf(s32 handle, void *port)
{
	struct {
		s32 handle;
		u8 port[PORT_SIZE];
	} m = { handle };

	memcpy(m.port, port, PORT_SIZE);
	return call(__func__, CMD(WR, 0x1b, sizeof(m)), &m);
}

/* ---- output ports ------------------------------------------------------------------------------------------------ */

struct port_pair {
	u8 port[PORT_SIZE];
	u32 a, b;
};

int MI_SYS_SetChnOutputPortDepth(u16 soc, void *port, u32 user_depth, u32 queue_depth)
{
	struct port_pair m = { .a = user_depth, .b = queue_depth };

	memcpy(m.port, port, PORT_SIZE);
	return call(__func__, CMD(WR, 0x15, sizeof(m)), &m);
}

int MI_SYS_GetChnOutputPortDepth(u16 soc, void *port, u32 *user_depth, u32 *queue_depth)
{
	struct port_pair m = { 0 };
	int rc;

	memcpy(m.port, port, PORT_SIZE);
	rc = call(__func__, CMD(RW, 0x16, sizeof(m)), &m);
	if (rc == -1)
		return rc;
	if (user_depth)
		*user_depth = m.a;
	if (queue_depth)
		*queue_depth = m.b;
	return rc;
}

int MI_SYS_EnableChnOutputPortLowLatency(u16 soc, void *port, u8 enable, u32 param)
{
	struct port_pair m = { .a = enable, .b = param };

	memcpy(m.port, port, PORT_SIZE);
	return call(__func__, CMD(WR, 0x27, sizeof(m)), &m);
}

/*
 * A poll descriptor for an output port: the one already registered for the port, or a new /dev/mi_poll descriptor
 * bound to the port's poll object and registered.
 */
struct port_fd {
	u8 port[PORT_SIZE];
	s32 val; /* a descriptor, or the poll object's id */
};

int MI_SYS_CloseFd(s32 fd)
{
	int rc = call(__func__, CMD(WR, 0x18, 4), &fd);

	if (close(fd) != 0)
		rc |= SYS_FAILED;
	return rc;
}

int MI_SYS_GetFd(void *port, s32 *fd)
{
	struct port_fd known = { .val = 0 }, obj = { .val = 0 };
	int pollfd;

	memcpy(known.port, port, PORT_SIZE);
	if (call(__func__, CMD(RW, 0x19, sizeof(known)), &known) == 0) {
		*fd = known.val;
		return 0;
	}

	pollfd = open("/dev/mi_poll", O_RDWR);
	if (pollfd < 0)
		return SYS_FAILED;
	memcpy(obj.port, port, PORT_SIZE);
	if (call(__func__, CMD(RW, 0x17, sizeof(obj)), &obj) != 0) {
		close(pollfd);
		return SYS_FAILED;
	}
	known.val = pollfd;
	if (ioctl(pollfd, 0, obj.val) != 0 || call(__func__, CMD(WR, 0x1a, sizeof(known)), &known) != 0) {
		MI_SYS_CloseFd(pollfd);
		return SYS_FAILED;
	}
	*fd = pollfd;
	return 0;
}

/* ---- user pictures ----------------------------------------------------------------------------------------------- */

int MI_SYS_ChnInputPortSetUserPicture(s32 handle, void *info, const u32 *picture)
{
	struct handle_info m = { .handle = handle, .last = picture[0] };

	memcpy(m.info, info, BUFINFO_SIZE);
	return call(__func__, CMD(WR, 0x29, sizeof(m)), &m);
}

int MI_SYS_EnableUserPicture(s32 handle)
{
	return call(__func__, CMD(WR, 0x2a, 4), &handle);
}

int MI_SYS_DisableUserPicture(s32 handle)
{
	return call(__func__, CMD(WR, 0x2b, 4), &handle);
}

/* ---- DMA on physical memory -------------------------------------------------------------------------------------- */

int MI_SYS_MemsetPa(u16 soc, u64 pa, u32 value, u32 len)
{
	struct {
		u64 pa;
		u32 value, len;
	} m = { pa, value, len };

	return call(__func__, CMD(WR, 0x21, sizeof(m)), &m);
}

int MI_SYS_MemcpyPa(u16 soc, u64 dst, u64 src, u32 len)
{
	struct {
		u64 dst, src;
		u32 len, unused;
	} m = { dst, src, len, 0 };

	return call(__func__, CMD(WR, 0x22, sizeof(m)), &m);
}

int MI_SYS_BufFillPa(u16 soc, void *frame, u32 value, void *rect)
{
	struct {
		u8 frame[FRAME_SIZE];
		u32 value;
		u8 rect[RECT_SIZE];
		u32 unused;
	} m = { .value = value };

	memcpy(m.frame, frame, FRAME_SIZE);
	memcpy(m.rect, rect, RECT_SIZE);
	return call(__func__, CMD(WR, 0x23, sizeof(m)), &m);
}

int MI_SYS_BufBlitPa(u16 soc, void *dst, void *dst_rect, void *src, void *src_rect)
{
	struct {
		u8 dst[FRAME_SIZE], dst_rect[RECT_SIZE];
		u8 src[FRAME_SIZE], src_rect[RECT_SIZE];
	} m;

	memcpy(m.dst, dst, FRAME_SIZE);
	memcpy(m.dst_rect, dst_rect, RECT_SIZE);
	memcpy(m.src, src, FRAME_SIZE);
	memcpy(m.src_rect, src_rect, RECT_SIZE);
	return call(__func__, CMD(WR, 0x24, sizeof(m)), &m);
}

/* ---- the MI libraries' print level ------------------------------------------------------------------------------- */

int _MI_PRINT_GetDebugLevel(const char *module)
{
	char path[0x100];
	int level = 0;
	FILE *f;

	snprintf(path, sizeof(path), "/proc/mi_modules/mi_%s/debug_level", module);
	f = fopen(path, "r");
	if (f) {
		if (fscanf(f, "%d", &level) != 1)
			level = 0;
		fclose(f);
	}
	return level;
}

_Static_assert(sizeof(struct bind) == 0x30, "bind payload");
_Static_assert(sizeof(struct in_get) == 0x1a0, "input GetBuf payload");
_Static_assert(sizeof(struct handle_info) == 0x118, "PutBuf payload");
_Static_assert(sizeof(struct heap_req) == 0x40, "heap alloc payload");
_Static_assert(sizeof(struct port_pair) == 0x18, "port pair payload");
_Static_assert(sizeof(struct port_fd) == 0x14, "poll fd payload");
_Static_assert(BUFINFO_SIZE % 8 == 0, "BufInfo keeps the payloads' u64 alignment");
