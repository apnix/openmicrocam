// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * The generator's numbers: 32.32 fixed point for the angles and roots, Q15 for positions, and the float conversions
 * the vendor's tables are built with. Every function gives the vendor's results bit for bit (ldc-2-eptz-lib.md §8.1):
 * the tables a caller gets depend on each rounding here.
 *
 * Built for the kernel (no libgcc float helpers there) and for the host tester alike, so the conversions between
 * doubles and 64-bit integers are done on the bits.
 */
#include "gen.h"

/* ---- 32.32 ---- */

/* bits 32..95 of the 128-bit product, as two's complement: the integer part of the exact product, rounded down */
fx fx_mul(fx a, fx b)
{
	u64 al = (u32)a, bl = (u32)b;
	s64 ah = a >> 32, bh = b >> 32;
	u64 mid = (al * bl) >> 32;

	return (fx)(((u64)(ah * bh) << 32) + (u64)(ah * (s64)bl) + (u64)(bh * (s64)al) + mid);
}

/* 1/v by six Newton steps from a power of two at or above it */
fx fx_inv(fx v)
{
	bool neg = v < 0;
	u64 m, g = ~0ull;
	fx u;
	int i;

	if (neg)
		v = -v;
	for (m = (u64)v; m; m >>= 1)
		g >>= 1;
	u = (fx)g;
	for (i = 0; i < 6; i++)
		u = fx_mul(u, FX_ONE * 2 - fx_mul(v, u));
	return neg ? -u : u;
}

/* the series near zero: |x| up to π/4 */
static fx near_sin(fx x)
{
	static const fx k[] = { 0x01a41a41, 0x0253c825, 0x038e38e3, 0x06186186, 0x0ccccccc, 0x2aaaaaaa };
	fx x2 = fx_mul(x, x), r = x - fx_mul(x2, k[0]);
	int i;

	for (i = 1; i < 6; i++)
		r = x - fx_mul(fx_mul(x2, r), k[i]);
	return r;
}

static fx near_cos(fx x)
{
	static const fx k[] = { 0x01f07c1f, 0x02d82d82, 0x04924924, 0x08888888, 0x15555555 };
	fx x2 = fx_mul(x, x), r = FX_ONE - fx_mul(x2, k[0]);
	int i;

	for (i = 1; i < 5; i++)
		r = FX_ONE - fx_mul(fx_mul(x2, r), k[i]);
	return FX_ONE - (fx_mul(x2, r) >> 1);
}

#define FX_2_PI		0xa2f9836eLL		/* 2/π */
#define FX_PI_2		0x1921fb544LL		/* π/2 */

/* x brought into [−π/4, π/4]: the quarter turns taken off, their count rounded to the nearest */
static fx quarter(fx x, s32 *n)
{
	*n = (s32)((fx_mul(x, FX_2_PI) + 0x80000000LL) >> 32);
	return x - (fx)*n * FX_PI_2;
}

fx fx_sin(fx x)
{
	s32 n;

	x = quarter(x, &n);
	switch (n & 3) {
	case 0: return near_sin(x);
	case 1: return near_cos(x);
	case 2: return -near_sin(x);
	}
	return -near_cos(x);
}

fx fx_cos(fx x)
{
	s32 n;

	x = quarter(x, &n);
	switch (n & 3) {
	case 0: return near_cos(x);
	case 1: return -near_sin(x);
	case 2: return -near_cos(x);
	}
	return near_sin(x);
}

fx fx_tan(fx x)
{
	s32 n;
	fx c, s;

	x = quarter(x, &n);
	c = near_cos(x);
	s = near_sin(x);
	if (n & 1)
		return -fx_mul(c, fx_inv(s));
	return fx_mul(s, fx_inv(c));
}

/* atan near zero: a two-term guess, then twice the remaining angle's tangent and its own two-term atan */
static fx near_atan_guess(fx t)
{
	return fx_mul(t, FX_ONE - fx_mul(t, fx_mul(t, FX_THIRD)));
}

static fx near_atan(fx x)
{
	fx y = near_atan_guess(x), sum, d, e, tn;

	tn = fx_mul(fx_sin(y), fx_inv(fx_cos(y)));
	d = fx_mul(x - tn, fx_inv(fx_mul(tn, x) + FX_ONE));
	e = near_atan_guess(d);
	sum = y + e;
	tn = fx_mul(fx_sin(e), fx_inv(fx_cos(e)));
	d = fx_mul(d - tn, fx_inv(fx_mul(tn, d) + FX_ONE));
	return sum + near_atan_guess(d);
}

fx fx_atan(fx x)
{
	if (x < -FX_ONE)
		return -0x1921fb544LL - near_atan(fx_inv(x));
	if (x <= FX_ONE)
		return near_atan(x);
	return FX_PI_2 - near_atan(fx_inv(x));
}

/* atan2 by an odd polynomial of the smaller over the larger magnitude, folded into the quadrant */
fx fx_atan2(fx y, fx x)
{
	fx ay = y < 0 ? -y : y, ax = x < 0 ? -x : x;
	fx lo = ax < ay ? ax : ay, hi = ay < ax ? ax : ay;
	fx a, a2, p;

	a = fx_mul(lo, fx_inv(hi));
	a2 = fx_mul(a, a);
	p = fx_mul(-0x0be73167LL, a2) + 0x28c8d114LL;
	p = fx_mul(p, a2) - 0x53df15e0LL;
	p = fx_mul(p, a2);
	a += fx_mul(p, a);
	if (ax < ay)
		a = 0x1921fb5fdLL - a;
	if (x < 0)
		a = 0x3243f6bfbLL - a;
	return y < 0 ? -a : a;
}

/* the root: the argument scaled by fours into [0.5, 2), four Newton steps from 1, the scale put back */
fx fx_sqrt(fx x)
{
	fx s = FX_ONE, g = FX_ONE;
	int i;

	if (x <= 0 || x == FX_ONE)
		return x;
	if (x >= 2 * FX_ONE) {
		do {
			x >>= 2;
			s += s;
		} while (x >= 2 * FX_ONE);
	} else if (x < FX_ONE / 2) {
		do {
			x <<= 2;
			s >>= 1;
		} while (x < FX_ONE / 2);
	}
	if (x == FX_ONE)
		return s;
	for (i = 0; i < 4; i++)
		g -= (g - fx_mul(x, fx_inv(g))) >> 1;
	return fx_mul(s, g);
}

/* ---- doubles and 32.32, on the bits ---- */

union dbits { double d; u64 u; };
union fbits { float f; u32 u; };

/* the value · 2^32 truncated toward zero; exponents of denormals give 0 */
fx fx_from_double(double d)
{
	union dbits b = { .d = d };
	u32 e = (b.u >> 52) & 0x7ff;
	u64 m;
	int sh;

	if (!e)
		return 0;
	m = (b.u & ((1ull << 52) - 1)) << 10 | 1ull << 62;
	sh = 1053 - (int)e;
	if (sh >= 64)
		m = 0;
	else if (sh > 0)
		m >>= sh;
	else if (sh < 0)
		m <<= -sh;
	return (s64)b.u < 0 ? -(fx)m : (fx)m;
}

/* the value / 2^32, its magnitude cut to 53 significant bits (truncated, not rounded) */
double fx_to_double(fx v)
{
	union dbits b;
	u64 m, sign = 0;
	int top = 63, e;

	if (!v)
		return 0.0;
	if (v < 0) {
		sign = 1ull << 63;
		m = -(u64)v;
	} else {
		m = (u64)v;
	}
	while (!(m >> top))
		top--;
	e = top - 32 + 1023;
	m = top >= 52 ? m >> (top - 52) : m << (52 - top);
	b.u = sign | (u64)e << 52 | (m & ((1ull << 52) - 1));
	return b.d;
}

float f_sin(float a) { return (float)fx_to_double(fx_sin(fx_from_double(a))); }
float f_cos(float a) { return (float)fx_to_double(fx_cos(fx_from_double(a))); }
float f_tan(float a) { return (float)fx_to_double(fx_tan(fx_from_double(a))); }
float f_sqrt(float a) { return (float)fx_to_double(fx_sqrt(fx_from_double(a))); }
float f_atan2(float y, float x) { return (float)fx_to_double(fx_atan2(fx_from_double(y), fx_from_double(x))); }

/* ---- Q15 ---- */

/* ·2^15 truncated toward zero and held to s32, as the VFP's fixed-point conversion does */
s32 q15_of(float f)
{
	float v = f * 32768.0f;

	if (v != v)
		return 0;
	if (v >= 2147483648.0f)
		return 0x7fffffff;
	if (v <= -2147483648.0f)
		return (s32)0x80000000;
	return (s32)v;
}

/* a float truncated toward zero and held to s32 */
s32 int_of(float f)
{
	if (f != f)
		return 0;
	if (f >= 2147483648.0f)
		return 0x7fffffff;
	if (f <= -2147483648.0f)
		return (s32)0x80000000;
	return (s32)f;
}

float q15_float(s32 q)
{
	return (float)q * (1.0f / 32768.0f);
}

