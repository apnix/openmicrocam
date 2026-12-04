// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * The lens: where a ray from the camera lands on the sensor (lib §9). Ideal equidistant fisheye from the centre and
 * radius alone (calib_type 2), or a measured lens: a header and two radius curves (incidence up to 90° and beyond),
 * from the channel's calibration or from files (CalibPoly_new.bin, or Cali_LDCpoly.bin with trdu0to180.bin and
 * trdu180to220.bin).
 */
#include "gen.h"
#include "int.h"

/* ---- the reciprocal the curves' slopes are computed with: NEON's estimate refined twice (lib §9.2) ---- */

#if defined(__arm__) && defined(__ARM_NEON__)
#ifdef __KERNEL__
#include <microcam_linux.h>
#include MC_NEON_INTRINSICS
#else
#include <arm_neon.h>
#endif

static void slopes_neon(const s32 *knots, const float *bounds, float *slope, u32 n)
{
	float d[4], k[4];
	float32x4_t vd, r;
	u32 i;

	for (i = 0; i < n; i++) {
		d[i] = bounds[i + 1] - bounds[i];
		k[i] = (float)knots[i];
	}
	vd = vld1q_f32(d);
	r = vrecpeq_f32(vd);
	r = vmulq_f32(r, vrecpsq_f32(r, vd));
	r = vmulq_f32(r, vrecpsq_f32(r, vd));
	r = vmulq_f32(vld1q_f32(k), r);
	vst1q_f32(d, r);
	for (i = 0; i < n; i++)
		slope[i] = d[i];
}
#else
union fb { float f; u32 u; };

/* VRECPE on one lane: an 8-bit estimate from the mantissa's top bits (the ARM architecture's table) */
static float recip_estimate(float x)
{
	union fb a = { .f = x }, r;
	u32 e = (a.u >> 23) & 0xff, q, s;

	if (e == 0xff)
		return (a.u & 0x7fffff) ? 0.0f / 0.0f : (a.u >> 31 ? -0.0f : 0.0f);
	if (e == 0) {
		r.u = (a.u & 0x80000000) | 0x7f800000;
		return r.f;
	}
	if (e >= 253) {
		r.u = a.u & 0x80000000;
		return r.f;
	}
	q = 256 + ((a.u >> 15) & 0xff);
	s = (524288 + 2 * q + 1) / (2 * (2 * q + 1));
	r.u = (a.u & 0x80000000) | (253 - e) << 23 | (s - 256) << 15;
	return r.f;
}

static float flush(float f)
{
	union fb a = { .f = f };

	if (!(a.u & 0x7f800000))
		a.u &= 0x80000000;
	return a.f;
}

/* VRECPS: 2 − a·b, the product rounded first (the vendor's results under emulation) */
static float recip_step(float a, float b)
{
	return flush(2.0f - flush(flush(a) * flush(b)));
}

static void slopes_neon(const s32 *knots, const float *bounds, float *slope, u32 n)
{
	float d, r;
	u32 i;

	for (i = 0; i < n; i++) {
		d = flush(bounds[i + 1] - bounds[i]);
		r = recip_estimate(d);
		r = flush(r * recip_step(r, d));
		r = flush(r * recip_step(r, d));
		slope[i] = flush((float)knots[i] * r);
	}
}
#endif

/* each segment's samples per unit of the input: four at once, or the first two at once, the rest divided */
static void curve_slopes(struct curve *c)
{
	u32 n = (u32)c->n, i = 0;

	if (n == 4) {
		slopes_neon(c->knots, c->bounds, c->slope, 4);
		return;
	}
	if (n == 3) {
		slopes_neon(c->knots, c->bounds, c->slope, 2);
		i = 2;
	}
	for (; i < n; i++)
		c->slope[i] = (float)c->knots[i] / (c->bounds[i + 1] - c->bounds[i]);
}

/* ---- the calibration's records (lib §9.2) ---- */

struct src {
	const u8 *p;
	u32 left;
};

static bool take(struct src *s, void *to, u32 n)
{
	if (s->left < n)
		return false;
	memcpy(to, s->p, n);
	s->p += n;
	s->left -= n;
	return true;
}

/* a curve record: segments, knots, bounds, then each segment's radius table packed into the curve's buffer */
static int read_curve(struct src *s, struct curve *c)
{
	s32 n, count;
	u32 used = 0, i;

	if (!take(s, &n, 4) || n > CURVE_SEGS)
		return LENS_BAD;
	c->n = n;
	if (n < 1)
		return take(s, &c->bounds[0], 4) ? GEN_OK : LENS_BAD;
	if (!take(s, c->knots, 4 * (u32)n) || !take(s, c->bounds, 4 * ((u32)n + 1)))
		return LENS_BAD;
	curve_slopes(c);
	for (i = 0; i < (u32)n; i++) {
		if (!take(s, &count, 4))
			return LENS_BAD;
		c->count[i] = count;
		c->lut[i] = c->table + used;
		if (count > 0) {
			if (used + (u32)count > CURVE_TABLE || !take(s, c->lut[i], 2 * (u32)count))
				return LENS_BAD;
			used += (u32)count;
		}
	}
	return GEN_OK;
}

static int read_header(struct src *s, struct lens *l)
{
	return take(s, &l->calib_w, 4) && take(s, &l->calib_h, 4) && take(s, &l->scale, 4) && take(s, &l->c3, 4) &&
	       take(s, &l->c4, 4) && take(s, &l->c5, 4) && take(s, &l->c6, 4) ? GEN_OK : LENS_BAD;
}

static u8 *source(const struct lens *l, int k, struct src *s)
{
	s->p = l->file[k];
	s->left = l->file_size[k];
	return l->file[k];
}

/* what the header gives the model: centre, scales, the focal factor k (lib §9.3) */
static void lens_finish(struct lens *l, s32 xc, s32 yc, s32 radius, s32 xc_off, s32 yc_off)
{
	l->inv_scale = 1.0f / l->scale;
	if ((xc & yc) == -1) {
		xc = xc_off + l->calib_w / 2;
		yc = yc_off + l->calib_h / 2;
	}
	l->xc = xc;
	l->yc = yc;
	l->r = (float)radius;
	l->q_scale = q15_of(l->scale);
	l->q_c3 = q15_of(l->c3);
	l->q_c4 = q15_of(l->c4);
	l->q_c5 = q15_of(l->c5);
	l->q_r = q15_of(l->r);
	l->q_c6 = q15_of(l->c6);
	l->q_inv_scale = q15_of(l->inv_scale);
}

static int poly_new(struct lens *l, const struct gen_cfg *c)
{
	struct src s;
	int r;

	if (c->calib) {
		s.p = c->calib;
		s.left = c->calib_size;
	} else if (!source(l, 0, &s)) {
		return LENS_BAD;
	}
	r = read_header(&s, l);
	if (r == GEN_OK)
		r = read_curve(&s, &l->curve[0]);
	if (r == GEN_OK)
		r = read_curve(&s, &l->curve[1]);
	if (r != GEN_OK)
		return r;
	lens_finish(l, c->xc, c->yc, c->radius, c->xc_off, c->yc_off);
	return GEN_OK;
}

static int poly_old(struct lens *l, const struct gen_cfg *c)
{
	struct src s;
	int r, i;

	if (!source(l, 0, &s))
		return LENS_BAD;
	r = read_header(&s, l);
	if (r != GEN_OK)
		return r;
	lens_finish(l, c->xc, c->yc, c->radius, c->xc_off, c->yc_off);
	for (i = 0; i < 2; i++) {
		r = source(l, i + 1, &s) ? read_curve(&s, &l->curve[i]) : LENS_BAD;
		if (r != GEN_OK)
			return r;
	}
	return GEN_OK;
}

/* the focal factor k from c4 and the half field of view c6 (lib §9.3) */
static void lens_k(struct lens *l)
{
	float t;

	if (!(l->c6 > 0.0f)) {
		l->k = 1.0f;
		return;
	}
	t = f_tan(l->c6 == 180.0f ? 1.5699236f : l->c6 * 0.008726646f);
	t = l->c4 / t;
	l->k = (float)int_of((t < 0.0f ? -t : t) * 1000.0f) * 0.001f;
}

/* a negative c5 gives the lens radius in the calibration's units (lib §9.3), then k */
static void lens_derived(struct lens *l)
{
	float t;

	if (l->c5 < 0.0f) {
		t = l->c5;
		l->c5 = -t;
		l->r = (-l->r / t) * l->c3;
		l->q_r = q15_of(l->r);
	}
	lens_k(l);
}

static int zoom_lens(struct lens *l, const struct gen_cfg *c)
{
	struct src s;
	s32 z, i;
	int r;

	if (!c->calib || c->calib_size < 4 || !l->steps || l->nsteps < 1)
		return LENS_BAD;
	s.p = c->calib;
	s.left = c->calib_size;
	if (!take(&s, &z, 4) || z != l->nsteps)
		return LENS_BAD;
	for (i = 0; i < z; i++) {
		struct lens *p = &l->steps[i];

		p->q_one = Q15(1);
		r = read_header(&s, p);
		if (r == GEN_OK)
			r = read_curve(&s, &p->curve[0]);
		if (r == GEN_OK)
			r = read_curve(&s, &p->curve[1]);
		if (r != GEN_OK)
			return r;
		lens_finish(p, c->xc, c->yc, c->radius, c->xc_off, c->yc_off);
		lens_k(p);	/* a zoom step keeps its radius whatever its c5 */
	}
	/* The runtime's common dimensions and pixel factor come from step 0. */
	l->calib_w = l->steps[0].calib_w;
	l->calib_h = l->steps[0].calib_h;
	l->c3 = l->steps[0].c3;
	l->r = l->steps[0].r;
	l->q_r = l->steps[0].q_r;
	l->xc = l->steps[0].xc;
	l->yc = l->steps[0].yc;
	l->k = l->steps[0].k;
	return GEN_OK;
}

int lens_init(struct lens *l, const struct gen_cfg *c)
{
	int r;

	l->q_one = Q15(1);
	switch (c->calib_type) {
	case 2:
		if ((c->xc & c->yc) == -1)
			return LENS_BAD;
		l->xc = c->xc;
		l->yc = c->yc;
		l->r = (float)c->radius;
		l->q_r = q15_of(l->r);
		break;
	case 1:
		r = poly_new(l, c);
		if (r != GEN_OK)
			return r;
		break;
	case 3:
		r = zoom_lens(l, c);
		if (r != GEN_OK)
			return r;
		break;
	default:
		r = poly_old(l, c);
		if (r != GEN_OK)
			return r;
	}
	if (c->calib_type != 3)
		lens_derived(l);
	return GEN_OK;
}

/* ---- a ray to the sensor (lib §9.4) ---- */

/* the radius of curve 0 at s: the segment holding s, then the table read between two samples */
static s32 curve0_radius(const struct curve *c, float s)
{
	float base = c->bounds[0], t;
	s32 i = 0, k, a, b;

	if (c->n > 0 && !(s >= c->bounds[0] && s <= c->bounds[1]) && c->n != 1) {
		for (i = 1; i < c->n && i < 4; i++)
			if (s >= c->bounds[i] && s <= c->bounds[i + 1])
				break;
		if (i >= c->n || i >= 4)
			i = 0;
		base = c->bounds[i];
	}
	t = (s - base) * c->slope[i];
	k = int_of(t);
	a = k < c->count[i] - 1 ? k : c->count[i] - 1;
	b = k + 1 <= c->count[i] - 1 ? k + 1 : c->count[i] - 1;
	return (s32)c->lut[i][a] + q15_mul(q15_of(t - (float)k), (s32)c->lut[i][b] - (s32)c->lut[i][a]);
}

/* curve 1's bounds fall: segment i holds bounds[i+1] ≤ s ≤ bounds[i]; its table is read at the sample below */
static s32 curve1_radius(const struct curve *c, float s)
{
	float base = c->bounds[0];
	s32 i = 0, k, a;

	if (c->n >= 1 && !(c->bounds[1] <= s && s <= c->bounds[0]) && c->n != 1) {
		for (i = 1; i < c->n && i < 4; i++)
			if (c->bounds[i + 1] <= s && s <= c->bounds[i])
				break;
		if (i >= c->n || i >= 4)
			i = 0;
		base = c->bounds[i];
	}
	k = int_of((s - base) * c->slope[i]);
	a = k < c->count[i] - 1 ? k : c->count[i] - 1;
	return (s32)c->lut[i][a];
}

s32 lens_curve_radius(const struct lens *l, float s, bool front)
{
	if (s > 1.0f)
		s = 1.0f;
	return front ? curve0_radius(&l->curve[0], s) : curve1_radius(&l->curve[1], s);
}

void lens_point(const struct lens *l, s32 qxc, s32 qyc, const s32 *ray, s32 *uv, s32 kind)
{
	float x = q15_float(ray[0]), y = q15_float(ray[1]), z = q15_float(ray[2]);
	float phi = f_atan2(y, x), rr = y * y + x * x, s, f;
	s32 r, rp;

	if (kind == 2) {
		r = q15_of(l->k * l->fc * 0.63661981f * f_atan2(f_sqrt(rr), z));
	} else {
		s = l->inv_scale * l->k * l->fc * f_sqrt(rr);
		if (s > 1.0f)
			s = 1.0f;
		r = lens_curve_radius(l, s, ray[2] < 0);
	}
	if (l->distort != 0.0f) {
		f = q15_float(r);
		r = q15_of(f + (f * f) * (f * f) * l->distort * f);
	}
	rp = q15_mul(r, l->m);
	uv[0] = q15_mul(rp, q15_of(f_cos(phi))) + qxc;
	uv[1] = q15_mul(rp, q15_of(f_sin(phi))) + qyc;
}
