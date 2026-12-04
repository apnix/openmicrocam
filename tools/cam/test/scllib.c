/* SPDX-License-Identifier: MIT-0 */
/*
 * scllib: libmi_scl, the vendor's against ours — every exported function with valid and invalid
 * arguments, unconditional Get* copy-back on error and on syscall -1, device refcount and fd
 * close semantics (including g_last_fd_index), a frame scaled through channel 9 on dev 1 beside
 * microcamd, and MI_SCL_StretchBuf on dev 3 — run in one process and compared call by call via
 * libpair.h.
 *
 * Safe beside microcamd: /dev/mi_scl refcounts its openers, device 2 uses the free HW scaler 4
 * (mask 0x10), channel 9 on device 1 sits beside microcamd's channels 0..2, and device 3 is shared.
 *
 * After the pair, ours alone: a NULL pointer, which the vendor's library ends the process on, is answered
 * MI_ERR_SCL_NULL_PTR; each line «<call>: ok» or «<call>: WRONG».
 *
 * usage: scllib <vendor libmi_scl.so> <our libmi_scl.so>
 */
#include <signal.h>
#include <sys/wait.h>
#include "mi.h"
#include "libpair.h"

/* The three SCL functions not declared in mi.h (microcamd does not call them). */
int MI_SCL_SetInputPortCrop(unsigned int DevId, unsigned int ChnId, MI_SYS_WindowRect_t *pstCropInfo);
int MI_SCL_GetInputPortCrop(unsigned int DevId, unsigned int ChnId, MI_SYS_WindowRect_t *pstCropInfo);
int MI_SCL_GetChnParam(unsigned int DevId, unsigned int ChnId, MI_SCL_ChnParam_t *pstChnParam);
int MI_SCL_GetOutputPortParam(unsigned int DevId, unsigned int ChnId, unsigned int PortId,
                              MI_SCL_OutPortParam_t *pstOutPortParam);

extern int g_last_fd_index;
extern int g_mi_fd_table[];

#define UP_DEV   1 /* microcamd's frame-mode device (HW scaler 3) */
#define UP_CHN   9 /* our channel beside microcamd's 0..2 */
#define FREE_DEV 2 /* free device on HW scaler 4 (mask 0x10) */

#define NV12 E_MI_SYS_PIXEL_FRAME_YUV_SEMIPLANAR_420
#define YUYV E_MI_SYS_PIXEL_FRAME_YUV422_YUYV
#define ARGB E_MI_SYS_PIXEL_FRAME_ARGB8888

struct mem {
	MI_PHY pa;
	void *va;
	unsigned size;
};

static struct mem stretch_src, stretch_dst;
static MI_SYS_BUF_HANDLE held = -1;
static MI_SYS_BufInfo_t held_info;

static void on_signal(int s)
{
	(void)s;
	if (held != -1)
		MI_SYS_ChnInputPortPutBufPa(held, &held_info, 1);
	_exit(1);
}

static unsigned crc32(const unsigned char *p, unsigned n, unsigned c)
{
	c = ~c;
	while (n--) {
		c ^= *p++;
		for (int k = 0; k < 8; k++)
			c = c & 1 ? (c >> 1) ^ 0xedb88320u : c >> 1;
	}
	return ~c;
}

static unsigned frame_crc(unsigned char *va, unsigned fmt, unsigned w, unsigned h,
                          unsigned stride, unsigned c_off)
{
	unsigned crc = 0, y, bytes = fmt == YUYV ? w * 2 : fmt == ARGB ? w * 4 : w;

	for (y = 0; y < h; y++)
		crc = crc32(va + y * stride, bytes, crc);
	if (fmt == NV12)
		for (y = 0; y < h / 2; y++)
			crc = crc32(va + c_off + y * stride, w, crc);
	return crc;
}

static void paint(unsigned char *va, unsigned fmt, unsigned w, unsigned h,
                  unsigned stride, unsigned c_off, int k)
{
	for (unsigned y = 0; y < h; y++)
		for (unsigned x = 0; x < w; x++) {
			unsigned char v = (unsigned char)((x * 3 + y * 5 + 11 * k) & 0xff);
			if (fmt == NV12) {
				va[y * stride + x] = v;
			} else if (fmt == YUYV) {
				va[y * stride + x * 2] = v;
				va[y * stride + x * 2 + 1] = x & 1 ? 100 + (y & 63) : 160 - (x & 63);
			} else {
				va[y * stride + x * 4] = v;
				va[y * stride + x * 4 + 1] = (unsigned char)x;
				va[y * stride + x * 4 + 2] = (unsigned char)y;
				va[y * stride + x * 4 + 3] = 0xff;
			}
		}
	if (fmt == NV12)
		for (unsigned y = 0; y < h / 2; y++)
			for (unsigned x = 0; x < w; x++)
				va[c_off + y * stride + x] = x & 1 ? 128 + (y & 31) : 128 - (x & 63);
}

static int mem_get(struct mem *m, unsigned size)
{
	m->size = size;
	if (MI_SYS_MMA_Alloc(0, (unsigned char *)"mma_heap_name0", size, &m->pa))
		return -1;
	if (MI_SYS_Mmap(m->pa, size, &m->va, 0)) {
		MI_SYS_MMA_Free(0, m->pa);
		return -1;
	}
	memset(m->va, 0x5a, size);
	MI_SYS_FlushInvCache(m->va, size);
	return 0;
}

static void mem_put(struct mem *m)
{
	if (!m->va)
		return;
	MI_SYS_Munmap(m->va, m->size);
	MI_SYS_MMA_Free(0, m->pa);
	m->va = NULL;
}

static void fill_direct(MI_SCL_DirectBuf_t *d, unsigned fmt, unsigned w, unsigned h,
                        struct mem *m, unsigned stride)
{
	uint64_t chroma = m->pa + (uint64_t)stride * h;

	memset(d, 0, sizeof(*d));
	d->ePixelFormat = fmt;
	d->u32Width = w;
	d->u32Height = h;
	d->phyAddr[0] = m->pa;
	d->phyAddr[1] = fmt == NV12 ? chroma : 0;
	d->u32Stride[0] = stride;
	d->u32Stride[1] = fmt == NV12 ? stride : 0;
	d->u32BuffSize = fmt == NV12 ? stride * h * 3 / 2 : stride * h;
}

static void run_frame(const char *tag, unsigned in_fmt, unsigned iw, unsigned ih,
                      unsigned out_fmt, int k)
{
	MI_SYS_ChnPort_t cp = { E_MI_MODULE_ID_SCL, UP_DEV, UP_CHN, 0 };
	MI_SYS_BufConf_t conf;
	MI_SYS_BufInfo_t out_b;
	MI_SYS_BUF_HANDLE hd;
	void *va = NULL;
	uint32_t res[5] = { 0 };
	int r;

	memset(&conf, 0, sizeof(conf));
	conf.eBufType = E_MI_SYS_BUFDATA_FRAME;
	conf.stFrameCfg.u16Width = iw;
	conf.stFrameCfg.u16Height = ih;
	conf.stFrameCfg.eFormat = in_fmt;
	memset(&held_info, 0, sizeof(held_info));
	r = MI_SYS_ChnInputPortGetBufPa(&cp, &conf, &held_info, &hd, 1000);
	if (r == 0) {
		MI_SYS_FrameData_t *f = &held_info.stFrameData;
		held = hd;
		if (!MI_SYS_Mmap(f->phyAddr[0], f->u32BufSize, &va, 0)) {
			paint(va, in_fmt, iw, ih, f->u32Stride[0],
			      (unsigned)(f->phyAddr[1] - f->phyAddr[0]), k);
			MI_SYS_FlushInvCache(va, f->u32BufSize);
			MI_SYS_Munmap(va, f->u32BufSize);
		}
		held_info.u64Pts = 2000 + k;
		r = MI_SYS_ChnInputPortPutBufPa(hd, &held_info, 0);
		held = -1;
	}
	res[0] = (uint32_t)r;
	if (r == 0) {
		int gr = -1;
		for (int i = 0; i < 100 && gr; i++) {
			memset(&out_b, 0, sizeof(out_b));
			gr = MI_SYS_ChnOutputPortGetBufPa(&cp, &out_b, &hd);
			if (gr)
				usleep(10000);
		}
		res[1] = (uint32_t)gr;
		if (gr == 0) {
			MI_SYS_FrameData_t *f = &out_b.stFrameData;
			res[2] = ((uint32_t)f->u16Width << 16) | f->u16Height;
			res[3] = f->u32Stride[0];
			if (!MI_SYS_Mmap(f->phyAddr[0], f->u32BufSize, &va, 0)) {
				MI_SYS_FlushInvCache(va, f->u32BufSize);
				res[4] = frame_crc(va, out_fmt, f->u16Width, f->u16Height,
				                   f->u32Stride[0],
				                   (unsigned)(f->phyAddr[1] - f->phyAddr[0]));
				MI_SYS_Munmap(va, f->u32BufSize);
			}
			MI_SYS_ChnOutputPortPutBufPa(hd);
		}
	}
	NOTE(tag, res, sizeof(res));
}

static void note_fd_index(const char *tag)
{
	int idx = g_last_fd_index;
	NOTE(tag, &idx, sizeof(idx));
}

static void scenario(void)
{
	MI_SCL_DevAttr_t dev_attr;
	MI_SCL_ChannelAttr_t chn_attr = { 0 };
	MI_SCL_ChnParam_t chn_param;
	MI_SYS_WindowRect_t crop;
	MI_SCL_OutPortParam_t out_param;
	MI_SCL_DirectBuf_t sbuf, dbuf;
	uint32_t crc;

	/* ---- 1. Reads and refusals on microcamd's dev 0 + fd lifecycle at open_devs == 0 ---- */
	memset(&chn_param, 0x5a, sizeof(chn_param));
	DO("GetChnParam dev0 chn0", L(MI_SCL_GetChnParam)(0, 0, &chn_param),
	   &chn_param, sizeof(chn_param));
	note_fd_index("fd_index after first open");

	/* DestroyDevice while open_devs == 0: ioctl fails (0xA0222003), library closes fd and returns 0 */
	DO("DestroyDevice absent at count 0", L(MI_SCL_DestroyDevice)(FREE_DEV), NULL, 0);
	note_fd_index("fd_index after DestroyDevice at count 0");

	/* Re-open on next call */
	memset(&crop, 0x5a, sizeof(crop));
	DO("GetInputPortCrop dev0 chn0", L(MI_SCL_GetInputPortCrop)(0, 0, &crop),
	   &crop, sizeof(crop));
	note_fd_index("fd_index after reopen");

	/* Unconditional copy-back on MI error: pre-filled 0x5a buffers get zeroed */
	memset(&chn_param, 0x5a, sizeof(chn_param));
	DO("GetChnParam absent chn30", L(MI_SCL_GetChnParam)(0, 30, &chn_param),
	   &chn_param, sizeof(chn_param));

	memset(&crop, 0x5a, sizeof(crop));
	DO("GetInputPortCrop absent chn30", L(MI_SCL_GetInputPortCrop)(0, 30, &crop),
	   &crop, sizeof(crop));

	memset(&out_param, 0x5a, sizeof(out_param));
	DO("GetOutputPortParam absent chn30", L(MI_SCL_GetOutputPortParam)(0, 30, 0, &out_param),
	   &out_param, sizeof(out_param));

	memset(&out_param, 0x5a, sizeof(out_param));
	DO("GetOutputPortParam dev0 chn0 port0", L(MI_SCL_GetOutputPortParam)(0, 0, 0, &out_param),
	   &out_param, sizeof(out_param));

	/* ---- 2. Syscall -1 behaviour (FAKE(-1)) on all three Get* + Create/DestroyDevice ---- */
	memset(&chn_param, 0x5a, sizeof(chn_param));
	FAKE(-1);
	DO("GetChnParam ioctl -1", L(MI_SCL_GetChnParam)(0, 0, &chn_param),
	   &chn_param, sizeof(chn_param));

	memset(&crop, 0x5a, sizeof(crop));
	FAKE(-1);
	DO("GetInputPortCrop ioctl -1", L(MI_SCL_GetInputPortCrop)(0, 0, &crop),
	   &crop, sizeof(crop));

	memset(&out_param, 0x5a, sizeof(out_param));
	FAKE(-1);
	DO("GetOutputPortParam ioctl -1", L(MI_SCL_GetOutputPortParam)(0, 0, 0, &out_param),
	   &out_param, sizeof(out_param));

	dev_attr.u32NeedUseHWOutPortMask = 0x10;
	FAKE(-1);
	DO("CreateDevice ioctl -1", L(MI_SCL_CreateDevice)(FREE_DEV, &dev_attr), NULL, 0);
	note_fd_index("fd_index after CreateDevice -1");

	/* DestroyDevice ioctl -1 while open_devs == 0 still closes fd and returns 0 */
	FAKE(-1);
	DO("DestroyDevice ioctl -1 at count 0", L(MI_SCL_DestroyDevice)(FREE_DEV), NULL, 0);
	note_fd_index("fd_index after DestroyDevice -1 at count 0");

	/* ---- 3. Device lifecycle, refcount, invalid args ---- */
	dev_attr.u32NeedUseHWOutPortMask = 7;
	DO("CreateDevice dev 4", L(MI_SCL_CreateDevice)(4, &dev_attr), NULL, 0);
	dev_attr.u32NeedUseHWOutPortMask = 0;
	DO("CreateDevice mask 0", L(MI_SCL_CreateDevice)(FREE_DEV, &dev_attr), NULL, 0);
	dev_attr.u32NeedUseHWOutPortMask = 0x10000;
	DO("CreateDevice mask 0x10000", L(MI_SCL_CreateDevice)(FREE_DEV, &dev_attr), NULL, 0);
	dev_attr.u32NeedUseHWOutPortMask = 0x10;
	DO("CreateDevice dev3 bad mask", L(MI_SCL_CreateDevice)(3, &dev_attr), NULL, 0);
	dev_attr.u32NeedUseHWOutPortMask = 1;
	DO("CreateDevice conflict scaler", L(MI_SCL_CreateDevice)(FREE_DEV, &dev_attr), NULL, 0);

	/* Create FREE_DEV twice (open_devs -> 2) */
	dev_attr.u32NeedUseHWOutPortMask = 0x10;
	DO("CreateDevice free #1", L(MI_SCL_CreateDevice)(FREE_DEV, &dev_attr), NULL, 0);
	DO("CreateDevice free #2", L(MI_SCL_CreateDevice)(FREE_DEV, &dev_attr), NULL, 0);

	/* DestroyDevice bad dev while open_devs == 2: returns kernel error, does NOT close fd */
	DO("DestroyDevice dev4 at count 2", L(MI_SCL_DestroyDevice)(4), NULL, 0);
	note_fd_index("fd_index after DestroyDevice dev4 at count 2");

	/* ---- 4. Full channel / port lifecycle on FREE_DEV ---- */
	chn_attr.u32Reserved = 0x12345678;
	DO("CreateChannel free bad chn", L(MI_SCL_CreateChannel)(FREE_DEV, 0x22, &chn_attr), NULL, 0);
	DO("CreateChannel free chn0", L(MI_SCL_CreateChannel)(FREE_DEV, 0, &chn_attr), NULL, 0);
	DO("CreateChannel free again", L(MI_SCL_CreateChannel)(FREE_DEV, 0, &chn_attr), NULL, 0);

	crop = (MI_SYS_WindowRect_t){ 16, 16, 320, 240 };
	DO("SetInputPortCrop dev2 refused", L(MI_SCL_SetInputPortCrop)(FREE_DEV, 0, &crop), NULL, 0);

	chn_param.eRot = E_MI_SYS_ROTATE_NONE;
	DO("SetChnParam free rot0", L(MI_SCL_SetChnParam)(FREE_DEV, 0, &chn_param), NULL, 0);
	chn_param.eRot = (MI_SYS_Rotate_e)1;
	DO("SetChnParam free rot1 refused", L(MI_SCL_SetChnParam)(FREE_DEV, 0, &chn_param), NULL, 0);
	memset(&chn_param, 0x5a, sizeof(chn_param));
	DO("GetChnParam free chn0", L(MI_SCL_GetChnParam)(FREE_DEV, 0, &chn_param),
	   &chn_param, sizeof(chn_param));

	memset(&out_param, 0, sizeof(out_param));
	out_param.stSCLOutCropRect = (MI_SYS_WindowRect_t){ 4, 8, 640, 480 };
	out_param.stSCLOutputSize = (MI_SYS_WindowSize_t){ 320, 240 };
	out_param.bMirror = 1;
	out_param.bFlip = 1;
	out_param.ePixelFormat = NV12;
	out_param.eCompressMode = E_MI_SYS_COMPRESS_MODE_NONE;
	DO("SetOutputPortParam free bad port", L(MI_SCL_SetOutputPortParam)(FREE_DEV, 0, 5, &out_param), NULL, 0);
	DO("SetOutputPortParam free port0", L(MI_SCL_SetOutputPortParam)(FREE_DEV, 0, 0, &out_param), NULL, 0);
	memset(&out_param, 0x5a, sizeof(out_param));
	DO("GetOutputPortParam free port0", L(MI_SCL_GetOutputPortParam)(FREE_DEV, 0, 0, &out_param),
	   &out_param, sizeof(out_param));

	DO("EnableOutputPort free bad port", L(MI_SCL_EnableOutputPort)(FREE_DEV, 0, 5), NULL, 0);
	DO("EnableOutputPort free port0", L(MI_SCL_EnableOutputPort)(FREE_DEV, 0, 0), NULL, 0);
	DO("StartChannel free chn0", L(MI_SCL_StartChannel)(FREE_DEV, 0), NULL, 0);
	DO("StopChannel free chn0", L(MI_SCL_StopChannel)(FREE_DEV, 0), NULL, 0);
	DO("DisableOutputPort free port0", L(MI_SCL_DisableOutputPort)(FREE_DEV, 0, 0), NULL, 0);
	DO("DestroyChannel free chn0", L(MI_SCL_DestroyChannel)(FREE_DEV, 0), NULL, 0);
	DO("DestroyChannel free absent", L(MI_SCL_DestroyChannel)(FREE_DEV, 0), NULL, 0);

	/* ---- 5. Frame-mode channel on UP_DEV (dev 1, chn 9) + live frame scaling ---- */
	chn_attr.u32Reserved = 0;
	DO("CreateChannel dev1 chn9", L(MI_SCL_CreateChannel)(UP_DEV, UP_CHN, &chn_attr), NULL, 0);
	crop = (MI_SYS_WindowRect_t){ 32, 16, 256, 192 };
	DO("SetInputPortCrop dev1 chn9", L(MI_SCL_SetInputPortCrop)(UP_DEV, UP_CHN, &crop), NULL, 0);
	memset(&crop, 0x5a, sizeof(crop));
	DO("GetInputPortCrop dev1 chn9", L(MI_SCL_GetInputPortCrop)(UP_DEV, UP_CHN, &crop),
	   &crop, sizeof(crop));

	memset(&out_param, 0, sizeof(out_param));
	out_param.stSCLOutputSize = (MI_SYS_WindowSize_t){ 160, 120 };
	out_param.ePixelFormat = NV12;
	DO("SetOutputPortParam dev1 chn9", L(MI_SCL_SetOutputPortParam)(UP_DEV, UP_CHN, 0, &out_param), NULL, 0);
	DO("EnableOutputPort dev1 chn9", L(MI_SCL_EnableOutputPort)(UP_DEV, UP_CHN, 0), NULL, 0);
	DO("StartChannel dev1 chn9", L(MI_SCL_StartChannel)(UP_DEV, UP_CHN), NULL, 0);

	MI_SYS_ChnPort_t cp = { E_MI_MODULE_ID_SCL, UP_DEV, UP_CHN, 0 };
	MI_SYS_SetChnOutputPortDepth(0, &cp, 2, 4);
	run_frame("dev1 chn9 cropped frame", NV12, 320, 240, NV12, 1);

	/* Clear input crop and scale again */
	crop = (MI_SYS_WindowRect_t){ 0, 0, 0, 0 };
	DO("SetInputPortCrop clear", L(MI_SCL_SetInputPortCrop)(UP_DEV, UP_CHN, &crop), NULL, 0);
	run_frame("dev1 chn9 uncropped frame", NV12, 320, 240, NV12, 2);

	DO("StopChannel dev1 chn9", L(MI_SCL_StopChannel)(UP_DEV, UP_CHN), NULL, 0);
	DO("DisableOutputPort dev1 chn9", L(MI_SCL_DisableOutputPort)(UP_DEV, UP_CHN, 0), NULL, 0);
	DO("DestroyChannel dev1 chn9", L(MI_SCL_DestroyChannel)(UP_DEV, UP_CHN), NULL, 0);

	/* ---- 6. StretchBuf on dev 3 (real MMA buffers + error case) ---- */
	paint(stretch_src.va, NV12, 320, 240, 320, 320 * 240, 3);
	MI_SYS_FlushInvCache(stretch_src.va, stretch_src.size);
	memset(stretch_dst.va, 0x5a, stretch_dst.size);
	MI_SYS_FlushInvCache(stretch_dst.va, stretch_dst.size);
	fill_direct(&sbuf, NV12, 320, 240, &stretch_src, 320);
	fill_direct(&dbuf, NV12, 160, 120, &stretch_dst, 160);
	crop = (MI_SYS_WindowRect_t){ 16, 16, 288, 208 };
	DO("StretchBuf NV12->NV12 crop", L(MI_SCL_StretchBuf)(&sbuf, &crop, &dbuf, 0), NULL, 0);
	MI_SYS_FlushInvCache(stretch_dst.va, stretch_dst.size);
	crc = frame_crc(stretch_dst.va, NV12, 160, 120, 160, 160 * 120);
	NOTE("StretchBuf NV12->NV12 crc", &crc, sizeof(crc));

	paint(stretch_src.va, YUYV, 320, 240, 640, 0, 4);
	MI_SYS_FlushInvCache(stretch_src.va, stretch_src.size);
	memset(stretch_dst.va, 0x5a, stretch_dst.size);
	MI_SYS_FlushInvCache(stretch_dst.va, stretch_dst.size);
	fill_direct(&sbuf, YUYV, 320, 240, &stretch_src, 640);
	fill_direct(&dbuf, NV12, 160, 120, &stretch_dst, 160);
	crop = (MI_SYS_WindowRect_t){ 0, 0, 320, 240 };
	DO("StretchBuf YUYV->NV12 filter1", L(MI_SCL_StretchBuf)(&sbuf, &crop, &dbuf, 1), NULL, 0);
	MI_SYS_FlushInvCache(stretch_dst.va, stretch_dst.size);
	crc = frame_crc(stretch_dst.va, NV12, 160, 120, 160, 160 * 120);
	NOTE("StretchBuf YUYV->NV12 crc", &crc, sizeof(crc));

	/* Bad crop (width 0 / outside src) */
	crop = (MI_SYS_WindowRect_t){ 400, 0, 100, 100 };
	DO("StretchBuf bad crop", L(MI_SCL_StretchBuf)(&sbuf, &crop, &dbuf, 2), NULL, 0);

	/* ---- 7. Tear down FREE_DEV refcount 2 -> 1 -> 0 and check fd close ---- */
	DO("DestroyDevice free #1", L(MI_SCL_DestroyDevice)(FREE_DEV), NULL, 0);
	note_fd_index("fd_index after DestroyDevice #1 (count 1)");
	DO("DestroyDevice free #2", L(MI_SCL_DestroyDevice)(FREE_DEV), NULL, 0);
	note_fd_index("fd_index after DestroyDevice #2 (count 0)");

	/* ---- 7b. A forked child: its device count, and its table after a close out of order ---- */
	dev_attr.u32NeedUseHWOutPortMask = 0x10;
	DO("CreateDevice before fork", L(MI_SCL_CreateDevice)(FREE_DEV, &dev_attr), NULL, 0);
	{
		/* the child creates and destroys a device of its own: ours counts from 0 in the child, the vendor's from the
		 * parent's count, so only ours closes the child's descriptor */
		int pipefd[2], seen[2] = { -99, -99 };

		if (pipe(pipefd) == 0) {
			pid_t pid = fork();

			if (pid == 0) {
				int idx[2];

				L(MI_SCL_CreateDevice)(FREE_DEV, &dev_attr);
				L(MI_SCL_DestroyDevice)(FREE_DEV);
				idx[0] = g_last_fd_index;
				idx[1] = 0;
				if (write(pipefd[1], idx, sizeof(idx)) < 0)
					_exit(1);
				_exit(0);
			}
			close(pipefd[1]);
			if (pid > 0) {
				if (read(pipefd[0], seen, sizeof(seen)) < 0)
					seen[0] = -98;
				waitpid(pid, NULL, 0);
			}
			close(pipefd[0]);
		}
		seen[0] -= g_last_fd_index;     /* the child's table top against the parent's */
		NOTE("forked child table top after create and destroy from the parent's", &seen[0], sizeof(seen[0]));
	}
	DO("DestroyDevice after fork", L(MI_SCL_DestroyDevice)(FREE_DEV), NULL, 0);
	{
		/* the child's descriptor of this library, then another library's above it, then this one's closed: the
		 * vendor's table keeps the slot of the closed one */
		int pipefd[2], seen[2] = { -99, -99 };

		if (pipe(pipefd) == 0) {
			pid_t pid = fork();

			if (pid == 0) {
				int idx[2], slot;
				unsigned n;
				MI_VIF_DevPortStat_t st;

				L(MI_SCL_CreateDevice)(FREE_DEV, &dev_attr);
				slot = g_last_fd_index;
				if (pair_run_no == 0)
					MI_SNR_QueryResCount(0, &n);
				else
					MI_VIF_Query(0, 0, &st);
				L(MI_SCL_DestroyDevice)(FREE_DEV);
				idx[0] = g_mi_fd_table[slot] == -1 ? -1 : 1;    /* the slot taken off, or left */
				idx[1] = g_last_fd_index - slot;
				if (write(pipefd[1], idx, sizeof(idx)) < 0)
					_exit(1);
				_exit(0);
			}
			close(pipefd[1]);
			if (pid > 0) {
				if (read(pipefd[0], seen, sizeof(seen)) < 0)
					seen[0] = -98;
				waitpid(pid, NULL, 0);
			}
			close(pipefd[0]);
		}
		NOTE("forked child scl slot taken off (-1) or left (1) and the top above it after a close out of order",
		     seen, sizeof(seen));
	}

	/* ---- 8. u16 underflow on DestroyDevice succeeding at count 0, then wrap back ---- */
	FAKE(0);
	DO("DestroyDevice ok at count 0 (underflow)", L(MI_SCL_DestroyDevice)(FREE_DEV), NULL, 0);
	note_fd_index("fd_index after underflow (count 0xffff, still open)");
	dev_attr.u32NeedUseHWOutPortMask = 0x10;
	FAKE(0);
	DO("CreateDevice wrap 0xffff->0", L(MI_SCL_CreateDevice)(FREE_DEV, &dev_attr), NULL, 0);
	FAKE(-1);
	DO("DestroyDevice cleanup close at 0", L(MI_SCL_DestroyDevice)(FREE_DEV), NULL, 0);
	note_fd_index("fd_index after cleanup close");
}

/* A NULL pointer: the vendor's library ends the process, ours answers MI_ERR_SCL_NULL_PTR. */
static void ours_only(const char *ours)
{
	MI_SYS_WindowRect_t crop = { 0, 0, 16, 16 };
	MI_SCL_DirectBuf_t sbuf, dbuf;
	unsigned rc[11], i = 0;

	pair_lib = dlopen(ours, RTLD_NOW | RTLD_LOCAL);
	if (!pair_lib)
		return;
	memset(&sbuf, 0, sizeof(sbuf));
	memset(&dbuf, 0, sizeof(dbuf));
	rc[i++] = L(MI_SCL_CreateDevice)(FREE_DEV, NULL);
	rc[i++] = L(MI_SCL_CreateChannel)(FREE_DEV, 0, NULL);
	rc[i++] = L(MI_SCL_SetInputPortCrop)(UP_DEV, UP_CHN, NULL);
	rc[i++] = L(MI_SCL_GetInputPortCrop)(UP_DEV, UP_CHN, NULL);
	rc[i++] = L(MI_SCL_SetChnParam)(UP_DEV, UP_CHN, NULL);
	rc[i++] = L(MI_SCL_GetChnParam)(UP_DEV, UP_CHN, NULL);
	rc[i++] = L(MI_SCL_SetOutputPortParam)(UP_DEV, UP_CHN, 0, NULL);
	rc[i++] = L(MI_SCL_GetOutputPortParam)(UP_DEV, UP_CHN, 0, NULL);
	rc[i++] = L(MI_SCL_StretchBuf)(NULL, &crop, &dbuf, 0);
	rc[i++] = L(MI_SCL_StretchBuf)(&sbuf, NULL, &dbuf, 0);
	rc[i++] = L(MI_SCL_StretchBuf)(&sbuf, &crop, NULL, 0);
	static const char *const names[] = {
		"CreateDevice", "CreateChannel", "SetInputPortCrop", "GetInputPortCrop", "SetChnParam", "GetChnParam",
		"SetOutputPortParam", "GetOutputPortParam", "StretchBuf src", "StretchBuf crop", "StretchBuf dst",
	};
	for (i = 0; i < sizeof(rc) / sizeof(rc[0]); i++)
		printf("decided NULL %s: %s\n", names[i], rc[i] == 0xA0222006u ? "ok" : "WRONG");
}

int main(int argc, char **argv)
{
	signal(SIGTERM, on_signal);
	signal(SIGINT, on_signal);
	MI_SYS_Init(0);
	if (mem_get(&stretch_src, 320 * 240 * 4) || mem_get(&stretch_dst, 320 * 240 * 4)) {
		printf("scllib: MMA alloc failed\n");
		mem_put(&stretch_src);
		mem_put(&stretch_dst);
		return 2;
	}
	int r = pair_main(argc, argv, scenario);
	if (argc > 2)
		ours_only(argv[2]);
	mem_put(&stretch_src);
	mem_put(&stretch_dst);
	return r;
}
