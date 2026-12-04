// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * A stand-in sensor driver for mhal_snr_compare.py, linked at a fixed address and mapped into the emulator beside the
 * mhal under test. It registers through the sensor ABI (mhal-csi-snr.md §2) as a real driver does: its init function
 * fills the handle's fields and callbacks from `fk`, which the test writes before a case. Every callback appends
 * {id, r0..r3, two stack words} to `fk.log` and answers from `fk`; power-on, power-off, init and post-init also run a
 * script of calls into the tables mhal handed over (ISensorIfAPI, the I2C table, the VCM tables), logging each return.
 */
typedef unsigned int u32;
typedef unsigned short u16;
typedef unsigned char u8;

#define HANDLE_SIZE	0xa1c
#define CB_FIRST	0x98c
#define CB_COUNT	36	/* 0x98c .. 0xa18 */
#define VCM_CB_FIRST	0x3c
#define VCM_CB_COUNT	6	/* 0x3c .. 0x50 */

#define F(h, off)	(*(u32 *)((u8 *)(h) + (off)))

struct step {
	u32 table;		/* 0 ISensorIfAPI, 1 I2C table (h, &cfg, a0, a1, a2), 2 none: end */
	u32 off;
	u32 a[4];
};

#define NSTEP 24
#define NLOG 512

struct fake {
	u32 cb_mask[2];			/* bit n: callback n present */
	u32 vcm_cb_mask;
	u32 ret[CB_COUNT + VCM_CB_COUNT];
	u32 out[CB_COUNT + VCM_CB_COUNT][3];	/* values written through pointer arguments 1..3 */
	u32 outptr[CB_COUNT + VCM_CB_COUNT];	/* bit k: argument k (1..3) is an output pointer */
	u32 fields[HANDLE_SIZE / 4];		/* the handle's data fields as the driver fills them */
	u32 fields_mask[HANDLE_SIZE / 4 / 32 + 1];
	u32 vcm_fields[0x54 / 4];
	struct step script[4][NSTEP];		/* poweron, poweroff, init, post_init */
	u32 buf[64];				/* outputs of scripted I2C reads, inputs of writes */
	u32 handle, vcm_handle;
	u32 nlog;
	u32 log[NLOG][7];
	u32 init_ret, vcm_init_ret;
};

struct fake fk;

static void record(u32 id, u32 r0, u32 r1, u32 r2, u32 r3, u32 s0, u32 s1)
{
	u32 *e;

	if (fk.nlog >= NLOG)
		return;
	e = fk.log[fk.nlog++];
	e[0] = id; e[1] = r0; e[2] = r1; e[3] = r2; e[4] = r3; e[5] = s0; e[6] = s1;
}

typedef u32 (*fn4)(u32, u32, u32, u32);
typedef u32 (*fn5)(u32, u32, u32, u32, u32);

static u32 arg(u32 v)
{
	/* 0xFEEDxxxx: the address of fk.buf word xxxx */
	if ((v & 0xffff0000) == 0xfeed0000)
		return (u32)&fk.buf[v & 0x3f];
	return v;
}

static void run_script(u32 which, u32 h, u32 vcm)
{
	struct step *s;
	u32 i, r, base, fn;

	for (i = 0; i < NSTEP; i++) {
		s = &fk.script[which][i];
		if (s->table == 2 || (s->table == 0 && s->off == 0))
			break;
		base = s->table == 0 ? F(h, 0x44) : F(h, 0x40);
		if (vcm)
			base = s->table == 0 ? F(h, 0x38) : F(h, 0x34);
		fn = F(base, s->off);
		if (!fn) {
			record(0x200 + which, s->table, s->off, 0, 0, 0, 0);
			continue;
		}
		if (s->table == 0)
			r = ((fn4)fn)(arg(s->a[0]), arg(s->a[1]), arg(s->a[2]), arg(s->a[3]));
		else
			r = ((fn5)fn)(base, h + (vcm ? 0x20 : 0x30), arg(s->a[0]), arg(s->a[1]), arg(s->a[2]));
		record(0x100 + which, s->table, s->off, r, 0, 0, 0);
	}
}

static u32 answer(u32 id, u32 h, u32 r1, u32 r2, u32 r3)
{
	u32 k, p[3] = { r1, r2, r3 };

	for (k = 0; k < 3; k++)
		if ((fk.outptr[id] >> (k + 1)) & 1 && p[k])
			*(u32 *)p[k] = fk.out[id][k];
	return fk.ret[id];
}

#define CB(n)									\
static u32 cb##n(u32 h, u32 r1, u32 r2, u32 r3)				\
{										\
	record(n, h, r1, r2, r3, 0, 0);						\
	return answer(n, h, r1, r2, r3);					\
}

/* 0 poweron, 1 poweroff, 2 init, 3 post_init: scripted */
static u32 cb0(u32 h, u32 r1) { record(0, h, r1, 0, 0, 0, 0); run_script(0, h, 0); return fk.ret[0]; }
static u32 cb1(u32 h, u32 r1) { record(1, h, r1, 0, 0, 0, 0); run_script(1, h, 0); return fk.ret[1]; }
static u32 cb2(u32 h) { record(2, h, 0, 0, 0, 0, 0); run_script(2, h, 0); return fk.ret[2]; }
static u32 cb3(u32 h, u32 r1) { record(3, h, r1, 0, 0, 0, 0); run_script(3, h, 0); return fk.ret[3]; }
CB(4) CB(5) CB(6) CB(7) CB(8)
/* 9 GetVideoRes(h, idx, res **), 10 GetCurVideoRes(h, *cur, res **), 11 SetVideoRes(h, idx) */
static u32 cb9(u32 h, u32 idx, u32 res)
{
	record(9, h, idx, res, 0, 0, 0);
	if (fk.ret[9] == 0 && res)
		*(u32 *)res = idx < F(h, 0x90) ? h + 0x98 + 72 * idx : 0;
	return fk.ret[9];
}
static u32 cb10(u32 h, u32 cur, u32 res)
{
	record(10, h, cur, res, 0, 0, 0);
	if (fk.ret[10] == 0) {
		if (cur)
			*(u32 *)cur = F(h, 0x94);
		if (res)
			*(u32 *)res = h + 0x98 + 72 * F(h, 0x94);
	}
	return fk.ret[10];
}
static u32 cb11(u32 h, u32 idx)
{
	record(11, h, idx, 0, 0, 0, 0);
	if (fk.ret[11] == 0 && idx < F(h, 0x90))
		F(h, 0x94) = idx;
	return fk.ret[11];
}
CB(12) CB(13) CB(14) CB(15) CB(16) CB(17) CB(18) CB(19) CB(20) CB(21) CB(22) CB(23)
CB(24) CB(25) CB(27) CB(29) CB(32) CB(33) CB(34) CB(35)
/* 26 GetShutterInfo(h, info): the 16-byte record's words 1..3 (longest, shortest, step), word 0 left as a sensor
 * driver leaves it */
static u32 cb26(u32 h, u32 info)
{
	record(26, h, info, 0, 0, 0, 0);
	if (info && (fk.outptr[26] & 2)) {
		((u32 *)info)[1] = fk.out[26][0];
		((u32 *)info)[2] = fk.out[26][1];
		((u32 *)info)[3] = fk.out[26][2];
	}
	return fk.ret[26];
}
/* 30 GetSrcAttr(h, plane, attr): writes three words of the record; 31 SetSrcAttr logs the three it gets */
static u32 cb30(u32 h, u32 plane, u32 attr)
{
	record(30, h, plane, attr, 0, 0, 0);
	if (attr && (fk.outptr[30] & 4)) {
		((u32 *)attr)[0] = fk.out[30][0];
		((u32 *)attr)[1] = fk.out[30][1];
		((u32 *)attr)[2] = fk.out[30][2];
	}
	return fk.ret[30];
}
static u32 cb31(u32 h, u32 plane, u32 attr)
{
	record(31, h, plane, attr, attr ? ((u32 *)attr)[0] : 0, attr ? ((u32 *)attr)[1] : 0,
	       attr ? ((u32 *)attr)[2] : 0);
	if (attr)
		record(0x131, ((u32 *)attr)[3], ((u32 *)attr)[4], ((u32 *)attr)[5], 0, 0, 0);
	return fk.ret[31];
}

/* 28 CustDefineFunction: every argument the caller passes, two of them on the stack */
static u32 cb28(u32 h, u32 r1, u32 r2, u32 r3, u32 s0, u32 s1)
{
	record(28, h, r1, r2, r3, s0, s1);
	return answer(28, h, r1, r2, r3);
}

static void *const cbs[CB_COUNT] = {
	cb0, cb1, cb2, cb3, cb4, cb5, cb6, cb7, cb8, cb9, cb10, cb11, cb12, cb13, cb14, cb15, cb16, cb17,
	cb18, cb19, cb20, cb21, cb22, cb23, cb24, cb25, cb26, cb27, cb28, cb29, cb30, cb31, cb32, cb33, cb34, cb35,
};

/* VCM: 36 PowerOn(h, pad), 37 PowerOff, 38 Init(h), 39 SetPos(h, pos), 40 GetCurPos(h, *pos), 41 GetMinMaxPos */
static u32 vcb36(u32 h, u32 r1) { record(36, h, r1, 0, 0, 0, 0); return fk.ret[36]; }
CB(37)
static u32 vcb38(u32 h) { record(38, h, 0, 0, 0, 0, 0); return fk.ret[38]; }
CB(39) CB(40) CB(41)

static void *const vcbs[VCM_CB_COUNT] = { vcb36, cb37, vcb38, cb39, cb40, cb41 };

u32 fake_init(u32 h)
{
	u32 i;

	record(0x80, h, F(h, 0x28), F(h, 0x40), F(h, 0x44), F(h, 0x88), 0);
	fk.handle = h;
	for (i = 0; i < HANDLE_SIZE / 4; i++)
		if ((fk.fields_mask[i / 32] >> (i % 32)) & 1)
			F(h, 4 * i) = fk.fields[i];
	for (i = 0; i < CB_COUNT; i++)
		F(h, CB_FIRST + 4 * i) = ((fk.cb_mask[i / 32] >> (i % 32)) & 1) ? (u32)cbs[i] : 0;
	return fk.init_ret;
}

u32 fake_vcm_init(u32 h)
{
	u32 i;

	record(0x81, h, F(h, 0x34), F(h, 0x38), 0, 0, 0);
	fk.vcm_handle = h;
	for (i = 0; i < 0x3c / 4; i++)
		if (fk.vcm_fields[i])
			F(h, 4 * i) = fk.vcm_fields[i];
	for (i = 0; i < VCM_CB_COUNT; i++)
		F(h, VCM_CB_FIRST + 4 * i) = ((fk.vcm_cb_mask >> i) & 1) ? (u32)vcbs[i] : 0;
	return fk.vcm_init_ret;
}

/* Runs a script outside any callback: the driver calling its tables on its own (from a timer, an ioctl). */
u32 fake_run(u32 which, u32 h, u32 vcm)
{
	run_script(which, h, vcm);
	return 0;
}
