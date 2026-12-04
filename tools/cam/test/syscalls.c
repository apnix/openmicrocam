/*
 * syscalls.c: libmi_sys's calls on /dev/mi_sys, good and wrong, one line a call — "name: rc=XXXXXXXX what came back" —
 * for syscompare.py to compare between the stock mi_sys.ko and microcam_sys.ko. It runs beside microcamd and leaves
 * what microcamd set as it found it (an output depth it changes is put back).
 * Build and run: tools/cam/ctester.sh tools/cam/test/syscalls.c
 */
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <poll.h>
#include <unistd.h>
#include "mi.h"

typedef struct { uint16_t x, y, w, h; } Rect;
typedef struct {
	uint32_t tile, fmt, compress, scan, field, layout;
	uint16_t w, h;
	uint32_t va[3];
	uint64_t pa[3];
	uint32_t stride[3], size;
	uint8_t rest[0x68 - 0x50];
} __attribute__((aligned(8))) Frame;

int MI_SYS_GetVersion(uint16_t soc, MI_SYS_Version_t *v);
int MI_SYS_GetCurPts(uint16_t soc, uint64_t *pts);
int MI_SYS_MMA_Free(uint16_t soc, uint64_t pa);
int MI_SYS_Mmap(uint64_t pa, uint32_t size, void **va, unsigned char cache);
int MI_SYS_Munmap(void *va, uint32_t size);
int MI_SYS_Va2Pa(void *va, uint64_t *pa);
int MI_SYS_FlushInvCache(void *va, uint32_t len);
int MI_SYS_MemsetPa(uint16_t soc, uint64_t pa, uint32_t val, uint32_t len);
int MI_SYS_MemcpyPa(uint16_t soc, uint64_t dst, uint64_t src, uint32_t len);
int MI_SYS_BufFillPa(uint16_t soc, Frame *f, uint32_t val, Rect *r);
int MI_SYS_BufBlitPa(uint16_t soc, Frame *d, Rect *dr, Frame *s, Rect *sr);
int MI_SYS_GetReg(uint16_t soc, uint32_t addr, uint16_t *val);
int MI_SYS_SetChnMMAConf(uint16_t soc, int mod, uint32_t dev, uint32_t chn, char *heap);
int MI_SYS_GetChnMMAConf(uint16_t soc, int mod, uint32_t dev, uint32_t chn, void *buf, uint32_t len);
int MI_SYS_GetChnOutputPortDepth(uint16_t soc, MI_SYS_ChnPort_t *cp, uint32_t *user, uint32_t *queue);
int MI_SYS_SetChnOutputPortDepth(uint16_t soc, MI_SYS_ChnPort_t *cp, uint32_t user, uint32_t queue);
int MI_SYS_GetBindbyDest(uint16_t soc, MI_SYS_ChnPort_t *dst, MI_SYS_ChnPort_t *src, uint32_t *type);
int MI_SYS_ChnOutputPortGetBuf(MI_SYS_ChnPort_t *cp, MI_SYS_BufInfo_t *b, MI_SYS_BUF_HANDLE *h);
int MI_SYS_ChnOutputPortPutBuf(MI_SYS_BUF_HANDLE h);
int MI_SYS_DupBuf(MI_SYS_BUF_HANDLE h, MI_SYS_BUF_HANDLE *n);
int MI_SYS_GetFd(MI_SYS_ChnPort_t *cp, int *fd);
int MI_SYS_CloseFd(int fd);
int MI_SYS_PrivateDevChnHeapAlloc(uint16_t soc, int mod, uint32_t dev, uint32_t chn, char *name, uint32_t size,
				  uint64_t *pa, unsigned char flag);
int MI_SYS_PrivateDevChnHeapFree(uint16_t soc, int mod, uint32_t dev, uint32_t chn, uint64_t pa);
int MI_SYS_ReadUuid(uint16_t soc, uint64_t *u);
int MI_SYS_EnableChnOutputPortLowLatency(uint16_t soc, MI_SYS_ChnPort_t *cp, unsigned char on, uint32_t param);
int MI_SYS_ChnPortInjectBuf(MI_SYS_BUF_HANDLE h, MI_SYS_ChnPort_t *dst);

#define SZ 0x10000
#define SCL 34
#define ISP 33
#define VENC 2
#define VIF 6
#define SENSOR 27

static void line(const char *name, int rc, const char *fmt, ...)
{
	va_list ap;

	printf("%s: rc=%08x", name, (unsigned)rc);
	if (fmt) {
		putchar(' ');
		va_start(ap, fmt);
		vprintf(fmt, ap);
		va_end(ap);
	}
	putchar('\n');
	fflush(stdout);
}

static unsigned sum(const uint8_t *p, int n)
{
	unsigned s = 0;

	while (n--)
		s = s * 31 + *p++;
	return s;
}

int main(void)
{
	MI_SYS_Version_t v;
	MI_SYS_ChnPort_t cp = { SCL, 0, 0, 0 }, src;
	MI_SYS_BufInfo_t b;
	MI_SYS_BUF_HANDLE h;
	uint64_t pts1, pts2, pa = 0, pa2, priv;
	uint32_t user, queue, type, i;
	uint16_t reg;
	char heap[0x40];
	uint8_t *va = NULL;
	void *vv;
	int rc, fd = -1;
	Frame f, g;
	Rect r1 = { 4, 2, 16, 4 }, r2 = { 0, 0, 16, 4 };

	line("Init", MI_SYS_Init(0), NULL);
	rc = MI_SYS_GetVersion(0, &v);
	line("GetVersion", rc, "%s", (char *)v.u8Version);
	MI_SYS_GetCurPts(0, &pts1);
	usleep(20000);
	rc = MI_SYS_GetCurPts(0, &pts2);
	line("GetCurPts", rc, "step %s", pts2 - pts1 >= 15000 && pts2 - pts1 < 200000 ? "ok" : "off");

	/* memory */
	rc = MI_SYS_MMA_Alloc(0, NULL, SZ, &pa);
	line("MMA_Alloc", rc, "pa %s", pa ? "set" : "0");
	line("MMA_Alloc nosuch heap", MI_SYS_MMA_Alloc(0, (unsigned char *)"nosuch_heap", SZ, &pa2), NULL);
	/* no size-0 allocation: the stock mi_sys BUGs in MmaAlloc_ByChn and the caller dies */
	rc = MI_SYS_Mmap(pa, SZ, &vv, 0);
	va = vv;
	line("Mmap", rc, "va %s", va ? "set" : "0");
	line("Mmap unaligned", MI_SYS_Mmap(pa + 0x10, 0x100, &vv, 0), NULL);
	if (va) {
		uint64_t back = 0;

		rc = MI_SYS_Va2Pa(va + 0x3000, &back);
		line("Va2Pa", rc, "%s", back == pa + 0x3000 ? "matches" : "differs");
		memset(va, 0x11, SZ);
		line("FlushInvCache", MI_SYS_FlushInvCache(va, SZ), NULL);
		rc = MI_SYS_MemsetPa(0, pa, 0x5a5a5a5a, 0x1000);
		line("MemsetPa", rc, "sum %08x", sum(va, 0x1100));
		rc = MI_SYS_MemcpyPa(0, pa + 0x2000, pa, 0x800);
		line("MemcpyPa", rc, "sum %08x", sum(va + 0x1f00, 0x1000));
		memset(&f, 0, sizeof(f));
		f.fmt = 0;		/* YUYV */
		f.w = 64, f.h = 16;
		f.pa[0] = pa + 0x4000;
		f.stride[0] = 128;
		f.size = 128 * 16;
		memset(va + 0x4000, 0, 0x1000);
		MI_SYS_FlushInvCache(va + 0x4000, 0x1000);
		rc = MI_SYS_BufFillPa(0, &f, 0x80108010, &r1);
		line("BufFillPa", rc, "sum %08x", sum(va + 0x4000, 128 * 16));
		g = f;
		g.pa[0] = pa + 0x6000;
		memset(va + 0x6000, 0, 0x1000);
		MI_SYS_FlushInvCache(va + 0x6000, 0x1000);
		rc = MI_SYS_BufBlitPa(0, &g, &r2, &f, &r1);
		line("BufBlitPa", rc, "sum %08x", sum(va + 0x6000, 128 * 16));
		f.fmt = 0x52;
		line("BufFillPa bad format", MI_SYS_BufFillPa(0, &f, 0, &r1), NULL);
		line("Munmap", MI_SYS_Munmap(va, SZ), NULL);
	}
	line("FlushInvCache none", MI_SYS_FlushInvCache(NULL, 0), NULL);
	line("FlushInvCache size 0", MI_SYS_FlushInvCache(&reg, 0), NULL);
	line("FlushInvCache off the heaps", MI_SYS_FlushInvCache(&reg, sizeof(reg)), NULL);
	line("MMA_Free", MI_SYS_MMA_Free(0, pa), NULL);
	line("MMA_Free again", MI_SYS_MMA_Free(0, pa), NULL);

	/* registers: the chip's id word, and an address outside the register window */
	rc = MI_SYS_GetReg(0, 0x1F003C00, &reg);
	line("GetReg", rc, "%04x", reg);
	line("GetReg outside", MI_SYS_GetReg(0, 0x20000000, &reg), NULL);

	/* a channel's heap */
	line("SetChnMMAConf no device", MI_SYS_SetChnMMAConf(0, 0, 0, 0, "x"), NULL);
	line("SetChnMMAConf bad chn", MI_SYS_SetChnMMAConf(0, SCL, 0, 99, "x"), NULL);
	line("SetChnMMAConf venc", MI_SYS_SetChnMMAConf(0, VENC, 0, 0, "x"), NULL);
	memset(heap, 0x55, sizeof(heap));
	rc = MI_SYS_GetChnMMAConf(0, SCL, 0, 0, heap, sizeof(heap));
	line("GetChnMMAConf", rc, "'%s'", rc ? "" : heap);

	/* depths, put back as found */
	rc = MI_SYS_GetChnOutputPortDepth(0, &cp, &user, &queue);
	line("GetChnOutputPortDepth", rc, "%u %u", user, queue);
	line("SetChnOutputPortDepth user over queue", MI_SYS_SetChnOutputPortDepth(0, &cp, 5, 2), NULL);
	if (!rc)
		line("SetChnOutputPortDepth same", MI_SYS_SetChnOutputPortDepth(0, &cp, user, queue), NULL);
	cp.u32PortId = 9;
	line("GetChnOutputPortDepth bad port", MI_SYS_GetChnOutputPortDepth(0, &cp, &user, &queue), NULL);
	cp.u32PortId = 0;

	/* microcamd's binds */
	{
		MI_SYS_ChnPort_t dsts[] = { { ISP, 0, 0, 0 }, { SCL, 0, 0, 0 }, { VENC, 0, 0, 0 }, { VIF, 0, 0, 0 } };
		const char *names[] = { "GetBindbyDest isp", "GetBindbyDest scl", "GetBindbyDest venc",
					"GetBindbyDest vif" };

		for (i = 0; i < 4; i++) {
			memset(&src, 0xff, sizeof(src));
			type = 0xffffffff;
			rc = MI_SYS_GetBindbyDest(0, &dsts[i], &src, &type);
			line(names[i], rc, "%d %u %u %u type %u", rc ? -1 : (int)src.eModId, rc ? 0 : src.u32DevId,
			     rc ? 0 : src.u32ChnId, rc ? 0 : src.u32PortId, rc ? 0 : type);
		}
	}

	/* buffers and handles */
	cp.u32PortId = 5;
	rc = MI_SYS_ChnOutputPortGetBuf(&cp, &b, &h);
	line("ChnOutputPortGetBuf no depth", rc, NULL);
	if (!rc)
		MI_SYS_ChnOutputPortPutBuf(h);
	cp.u32PortId = 0;
	line("ChnOutputPortPutBuf bad", MI_SYS_ChnOutputPortPutBuf(0x2fff), NULL);
	line("DupBuf bad", MI_SYS_DupBuf(0x2fff, &h), NULL);
	line("ChnPortInjectBuf bad", MI_SYS_ChnPortInjectBuf(0x2fff, &cp), NULL);
	rc = MI_SYS_GetFd(&cp, &fd);
	line("GetFd", rc, "%s", fd >= 0 ? "fd" : "none");
	if (!rc && fd >= 0) {
		struct pollfd p = { fd, POLLIN, 0 };

		line("poll", 0, "%d", poll(&p, 1, 0) >= 0 ? 1 : -1);
		line("CloseFd", MI_SYS_CloseFd(fd), NULL);
	}
	line("EnableChnOutputPortLowLatency off", MI_SYS_EnableChnOutputPortLowLatency(0, &cp, 0, 0), NULL);

	/* a module's private heap from user space, and the eFuse id */
	priv = 0;
	rc = MI_SYS_PrivateDevChnHeapAlloc(0, SCL, 0, 0, "test", 0x1000, &priv, 0);
	line("PrivateDevChnHeapAlloc", rc, "%s", priv ? "set" : "0");
	if (!rc)
		line("PrivateDevChnHeapFree", MI_SYS_PrivateDevChnHeapFree(0, SCL, 0, 0, priv), NULL);
	/* no allocation for a device nobody registered: the stock mi_sys dereferences NULL and the caller dies */
	{
		uint64_t u = 0;

		rc = MI_SYS_ReadUuid(0, &u);
		line("ReadUuid", rc, "%016llx", (unsigned long long)u);
	}
	/* the calls that kill their caller in the stock mi_sys, on ours only: the decided answers */
	if (!access("/sys/module/microcam_sys", F_OK)) {
		MI_SYS_ChnPort_t snr = { SENSOR, 0, 0, 0 }, sclin = { SCL, 0, 1, 0 };

		pa2 = 0;
		line("ours MMA_Alloc size 0", MI_SYS_MMA_Alloc(0, NULL, 0, &pa2), NULL);
		priv = 0;
		line("ours PrivateDevChnHeapAlloc no device", MI_SYS_PrivateDevChnHeapAlloc(0, 0, 0, 0, "test", 0x1000,
										     &priv, 0), NULL);
		line("ours bind from a module without capabilities", MI_SYS_BindChnPort2(0, &snr, &sclin, 30, 30, 1, 0),
		     NULL);
	}
	line("Exit", MI_SYS_Exit(0), NULL);
	return 0;
}
