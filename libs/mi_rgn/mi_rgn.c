// SPDX-License-Identifier: MIT-0
/*
 * libmi_rgn: the MI region (OSD) library, ours in place of the vendor's libmi_rgn.so of the YIZHAN 4K camera
 * (SigmaStar SSC8836 / Mercury6), for the vendor's callers unchanged. Each function is one /dev/mi_rgn call with the
 * vendor's command and payload. The interface: docs/firmware/components/rgn-gop.md §2.
 *
 * Besides the calls, the library maps a region's canvas into the caller when its info is asked for, and unmaps it at
 * the region's update: the canvas a caller draws into is its own mapping, kept per region handle.
 * The SoC id first argument of the newer API is not sent.
 */
#include <stddef.h>
#include "../mi_sys/mi_dev.h"

typedef unsigned char u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;

#define CMD(dir, nr, size) _IOC(dir, 'i', nr, size)
#define WR _IOC_WRITE
#define RW (_IOC_READ | _IOC_WRITE)

#define RGN_MAP_FAILED 0xA0032011 /* the canvas could not be mapped or unmapped */
#define OPEN_FAILED 0x1F         /* InitDev without the device: a bare number, as the vendor's */
#define HANDLES 1024

#define ATTR_SIZE 16   /* MI_RGN_Attr_t */
#define BITMAP_SIZE 16 /* MI_RGN_Bitmap_t */
#define PORT_SIZE 16   /* MI_RGN_ChnPort_t */
#define PARAM_SIZE 40  /* MI_RGN_ChnPortParam_t */
#define CANVAS_SIZE 32 /* MI_RGN_CanvasInfo_t */

__attribute__((weak)) const char sstar_mi_so_version_string[] = "OpenMicroCam libmi_rgn";

int CamOsTsemInit(void *sem, u32 value);
int CamOsTsemDeinit(void *sem);
int MI_SYS_Mmap(u64 phys, u32 size, void **va, u8 cached);
int MI_SYS_Munmap(void *va, u32 size);
int MI_SYS_FlushInvCache(void *va, u32 len);

static struct mi_dev rgn = MI_DEV("rgn");

/* the canvases mapped into this process, by region handle */
static struct {
	void *va;
	u32 len;
} canvas[HANDLES];
static u32 canvas_lock[5]; /* a CamOsTsem */

static int call(const char *fn, unsigned long cmd, void *payload)
{
	return mi_dev_call(&rgn, fn, cmd, payload);
}

/* ---- life -------------------------------------------------------------------------------------------------------- */

static int init(const char *fn, void *palette)
{
	u32 m[2] = { (uintptr_t)palette, 0 };
	int rc;

	CamOsTsemInit(canvas_lock, 1);
	rc = call(fn, CMD(WR, 0x00, sizeof(m)), m);
	memset(canvas, 0, sizeof(canvas));
	return rc;
}

int MI_RGN_Init(u16 soc, void *palette)
{
	return init(__func__, palette);
}

/* the init parameters begin with the palette's address */
int MI_RGN_InitDev(u16 soc, void **param)
{
	if (mi_dev_fd(&rgn) < 0)
		return OPEN_FAILED;
	return init(__func__, *param);
}

static int deinit(const char *fn)
{
	int rc = ioctl(mi_dev_fd(&rgn), _IO('i', 0x01), 0);

	if (rc == -1)
		printf("[%s] ioctl 0x%08x: %s\n", fn, _IO('i', 0x01), strerror(errno));
	CamOsTsemDeinit(canvas_lock);
	return rc;
}

int MI_RGN_DeInit(u16 soc)
{
	return deinit(__func__);
}

/* as DeInit, then this process's descriptor is closed */
int MI_RGN_DeInitDev(u16 soc)
{
	int rc = deinit(__func__);

	return rc < 0 ? rc : mi_dev_close(&rgn);
}

/* ---- regions ----------------------------------------------------------------------------------------------------- */

struct handle_blob {
	u32 handle;
	u8 blob[16];
};

int MI_RGN_Create(u16 soc, u32 handle, void *attr)
{
	struct handle_blob m = { handle };

	memcpy(m.blob, attr, ATTR_SIZE);
	return call(__func__, CMD(WR, 0x02, sizeof(m)), &m);
}

/* a canvas mapped for the region is unmapped once the kernel has destroyed the region (the vendor's stayed mapped, and a
 * region made later under the handle was given its address and size) */
int MI_RGN_Destroy(u16 soc, u32 handle)
{
	int rc = call(__func__, CMD(WR, 0x03, 4), &handle);

	if (rc == 0 && handle < HANDLES) {
		CamOsTsemDown(canvas_lock);
		if (canvas[handle].va)
			MI_SYS_Munmap(canvas[handle].va, canvas[handle].len);
		canvas[handle].va = NULL;
		canvas[handle].len = 0;
		CamOsTsemUp(canvas_lock);
	}
	return rc;
}

int MI_RGN_GetAttr(u16 soc, u32 handle, void *attr)
{
	struct handle_blob m = { handle };
	int rc;

	memcpy(m.blob, attr, ATTR_SIZE);
	rc = call(__func__, CMD(RW, 0x04, sizeof(m)), &m);
	if (rc == 0)
		memcpy(attr, m.blob, ATTR_SIZE);
	return rc;
}

/* the kernel copies the pixels from the caller's memory itself */
int MI_RGN_SetBitMap(u16 soc, u32 handle, void *bitmap)
{
	struct handle_blob m = { handle };

	memcpy(m.blob, bitmap, BITMAP_SIZE);
	return call(__func__, CMD(WR, 0x05, sizeof(m)), &m);
}

/* ---- regions on channel ports ------------------------------------------------------------------------------------ */

struct on_port {
	u32 handle;
	u8 port[PORT_SIZE];
	u8 param[PARAM_SIZE];
};

static int on_port(const char *fn, unsigned nr, u32 handle, const void *port, const void *param)
{
	struct on_port m = { handle };

	memcpy(m.port, port, PORT_SIZE);
	if (param)
		memcpy(m.param, param, PARAM_SIZE);
	return call(fn, CMD(WR, nr, param ? sizeof(m) : offsetof(struct on_port, param)), &m);
}

int MI_RGN_AttachToChn(u16 soc, u32 handle, void *port, void *param)
{
	return on_port(__func__, 0x06, handle, port, param);
}

int MI_RGN_DetachFromChn(u16 soc, u32 handle, void *port)
{
	return on_port(__func__, 0x07, handle, port, NULL);
}

int MI_RGN_SetDisplayAttr(u16 soc, u32 handle, void *port, void *param)
{
	return on_port(__func__, 0x08, handle, port, param);
}

int MI_RGN_GetDisplayAttr(u16 soc, u32 handle, void *port, void *param)
{
	struct on_port m = { handle };
	int rc;

	memcpy(m.port, port, PORT_SIZE);
	rc = call(__func__, CMD(RW, 0x09, sizeof(m)), &m);
	if (rc == 0)
		memcpy(param, m.param, PARAM_SIZE);
	return rc;
}

/* the canvas and screen sizes of a channel port, {width, height} each */
int MI_RGN_ScaleRect(u16 soc, void *port, void *canvas_size, void *screen_size)
{
	struct {
		u8 port[PORT_SIZE];
		u32 canvas[2], screen[2];
	} m;

	memcpy(m.port, port, PORT_SIZE);
	memcpy(m.canvas, canvas_size, sizeof(m.canvas));
	memcpy(m.screen, screen_size, sizeof(m.screen));
	return call(__func__, CMD(WR, 0x0c, sizeof(m)), &m);
}

/* ---- canvases ---------------------------------------------------------------------------------------------------- */

/* MI_RGN_CanvasInfo_t as the kernel fills it */
struct canvas_info {
	u64 phys;
	u32 va, width, height, stride, format, unused;
};

/* the region's canvas, mapped into this process at the first ask after an update; its address goes back as virtAddr */
int MI_RGN_GetCanvasInfo(u16 soc, u32 handle, struct canvas_info *info)
{
	struct {
		u32 handle;
		u32 unused;
		struct canvas_info c;
	} m = { handle };
	int rc = call(__func__, CMD(RW, 0x0a, sizeof(m)), &m);

	if (rc != 0)
		return rc;
	CamOsTsemDown(canvas_lock);
	if (!canvas[handle].va) {
		u32 len = m.c.height * m.c.stride;
		void *va = NULL;

		if (MI_SYS_Mmap(m.c.phys, len, &va, 1) != 0 || !va) {
			CamOsTsemUp(canvas_lock);
			return RGN_MAP_FAILED;
		}
		canvas[handle].va = va;
		canvas[handle].len = len;
	}
	m.c.va = (uintptr_t)canvas[handle].va;
	CamOsTsemUp(canvas_lock);
	*info = m.c;
	return 0;
}

/* what the caller drew is flushed to memory and the mapping given back before the kernel takes the canvas; a handle
 * outside the table has no canvas here and goes to the kernel, which refuses it */
int MI_RGN_UpdateCanvas(u16 soc, u32 handle)
{
	CamOsTsemDown(canvas_lock);
	if (handle < HANDLES && canvas[handle].va) {
		if (MI_SYS_FlushInvCache(canvas[handle].va, canvas[handle].len) != 0 ||
		    MI_SYS_Munmap(canvas[handle].va, canvas[handle].len) != 0) {
			CamOsTsemUp(canvas_lock);
			return RGN_MAP_FAILED;
		}
		canvas[handle].va = NULL;
		canvas[handle].len = 0;
	}
	CamOsTsemUp(canvas_lock);
	return call(__func__, CMD(WR, 0x0b, 4), &handle);
}

_Static_assert(sizeof(struct on_port) == 0x3c, "attach payload");
_Static_assert(sizeof(struct canvas_info) == CANVAS_SIZE, "canvas info");
