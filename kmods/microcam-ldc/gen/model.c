// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * The projection models: for every node of the output grid, the input position it shows (lib §4). The output
 * layout of each ldc_mode (lib §4.1), its per-view parameters, then its node maps.
 */
#include "gen.h"
#include "int.h"

#define DEG	0.0055555557f		/* 1/180 */
#define PI	3.1415927f

/* v within [lo, hi], the top bound applied first: a range given the wrong way round gives lo */
static s32 clampi(s32 v, s32 lo, s32 hi)
{
	if (v > hi)
		v = hi;
	return v < lo ? lo : v;
}

/* the same with the bottom bound first: a range the wrong way round gives hi */
static s32 clampr(s32 v, s32 lo, s32 hi)
{
	if (v < lo)
		v = lo;
	return v > hi ? hi : v;
}

/* zoom within [lo, hi]; a NaN is never below hi, so it takes hi */
static float clampz(float z, s32 lo, s32 hi)
{
	float top = z < (float)hi ? z : (float)hi;

	return (float)lo < top ? top : (float)lo;
}

static bool within(s32 v, s32 lo, s32 hi)
{
	return v >= lo && v <= hi;
}

static void swap_s32(s32 *a, s32 *b)
{
	s32 t = *a;

	*a = *b;
	*b = t;
}

static void rect_set(struct rect *r, s32 w, s32 h, s32 x, s32 y)
{
	r->w = w;
	r->h = h;
	r->x = x;
	r->y = y;
	r->hw = (s32)((u32)w >> 1);
	r->hh = (s32)((u32)h >> 1);
}

/* the view's corner on a screen of four (4R) or of up to four (bypass): views 1, 2, 3 go right, down, both */
static void quadrant(s32 view, s32 w, s32 h, s32 *x, s32 *y)
{
	*x = view == 1 || view >= 3 ? w : 0;
	*y = view >= 2 ? h : 0;
}

/* the node grid over the view: a node every grid step, one more past the aligned edge */
static void grid_set(struct gen *g)
{
	u32 gw = (u32)g->c.grid_w, gh = (u32)g->c.grid_h;

	g->grid_w = (s32)gw;
	g->grid_h = (s32)gh;
	g->nx = (s32)((((u32)g->v.w + gw - 1) & -gw) + gw) / (s32)gw;
	g->ny = (s32)((((u32)g->v.h + gh - 1) & -gh) + gh) / (s32)gh;
	g->map_w = g->c.map_w;
	g->map_h = g->c.map_h;
}

/* the fisheye views (lib §4.1): a turned 1R / 4R view of a ceiling lens is shown flipped by 180° */
static int layout_fisheye(struct gen *g, s32 view)
{
	const struct gen_cfg *c = &g->c;
	s32 sw = c->screen_w, sh = c->screen_h, x = c->out_x, y = c->out_y;
	bool four = c->mode == 0 || c->mode == 1, wall = c->mode == 1 || c->mode == 7;

	if (c->mode != 0 && c->mode != 1 && c->mode != 2 && c->mode != 7)
		return MODE_BAD;
	if (wall) {
		g->rot = g->out_rot + g->rotate;
		g->flip = 0;
	} else if (within(g->rotate, 90, 270)) {
		g->rot = g->out_rot + 180;
		g->flip = 3;
	} else {
		g->rot = g->out_rot;
		g->flip = 0;
	}
	if (four) {
		sw = 2 * c->out_w;
		sh = 2 * c->out_h;
		quadrant(view, c->out_w, c->out_h, &x, &y);
	} else if (!sw && !sh) {
		sw = c->out_w;
		sh = c->out_h;
	}
	rect_set(&g->s, sw, sh, 0, 0);
	rect_set(&g->v, c->out_w, c->out_h, x, y);
	grid_set(g);
	return GEN_OK;
}

static int layout_bypass(struct gen *g, s32 view)
{
	const struct gen_cfg *c = &g->c;
	s32 sw = c->screen_w, sh = c->screen_h, x = c->out_x, y = c->out_y;

	if (!sw && !sh) {
		sw = 2 * c->out_w;
		sh = 2 * c->out_h;
		quadrant(view, sw, sh, &x, &y);
	}
	g->rot = g->out_rot;
	g->flip = 0;
	rect_set(&g->s, sw, sh, 0, 0);
	rect_set(&g->v, c->out_w, c->out_h, x, y);
	grid_set(g);
	return GEN_OK;
}

/*
 * The donut's ring order and its turn: a 2P view whose two angles lie in the same half-turn window comes flipped
 * (lib §4.1) — for the ceiling mode 3 the windows [−365, −175] and [−5, 185], for the desk mode 8 [−185, 5] and
 * [175, 365]; a flipped view takes its radii and angles in the other order.
 */
static void ring_flip(struct gen *g)
{
	s32 ts = g->th_start, te = g->th_end;
	bool ceiling = g->c.mode == 3, flip;

	if (ceiling)
		flip = (within(ts, -365, -175) && within(te, -365, -175)) || (within(ts, -5, 185) && within(te, -5, 185));
	else
		flip = (within(ts, -185, 5) && within(te, -185, 5)) || (within(ts, 175, 365) && within(te, 175, 365));
	if (flip && (ceiling ? g->r_out < g->r_in : g->r_in < g->r_out))
		swap_s32(&g->r_in, &g->r_out);
	if (flip && (ceiling ? g->th_start < g->th_end : g->th_end < g->th_start))
		swap_s32(&g->th_start, &g->th_end);
	g->flip = flip ? 3 : 0;
}

/* modes 3 / 8: two views stacked (view 0 above, the others below); 4, 10, 5, 11: one view on its screen */
static int layout_panorama(struct gen *g, s32 view)
{
	const struct gen_cfg *c = &g->c;
	s32 sw = c->screen_w, sh = c->screen_h;

	if (c->mode == 3 || c->mode == 8) {
		g->rot = g->rotate + g->out_rot;
		ring_flip(g);
		rect_set(&g->s, c->out_w, 2 * c->out_h, 0, 0);
		rect_set(&g->v, c->out_w, c->out_h, 0, view > 0 ? c->out_h : 0);
	} else {
		g->flip = 0;
		if (!sw && !sh) {
			sw = c->out_w;
			sh = c->out_h;
		}
		rect_set(&g->s, sw, sh, 0, 0);
		rect_set(&g->v, c->out_w, c->out_h, c->out_x, c->out_y);
	}
	grid_set(g);
	return GEN_OK;
}

static int layout_rsc(struct gen *g)
{
	const struct gen_cfg *c = &g->c;

	/* the region is taken as it is (the vendor's layout checks nothing); a grid of 0 has no nodes */
	if (c->grid_w <= 0 || c->grid_h <= 0)
		return RSC_LAYOUT;
	g->rot = 0;
	g->flip = 0;
	rect_set(&g->s, c->out_w, c->out_h, 0, 0);
	rect_set(&g->v, g->rsc[2], g->rsc[3], g->rsc[0], g->rsc[1]);
	grid_set(g);
	g->col0 = (g->rsc[0] + c->grid_w - 1) / c->grid_w;
	g->row0 = (g->rsc[1] + c->grid_h - 1) / c->grid_h;
	return GEN_OK;
}

static int layout(struct gen *g, s32 view)
{
	switch (g->c.mode) {
	case 9:
		return layout_rsc(g);
	case 6:
		return layout_bypass(g, view);
	case 3: case 4: case 8: case 10:
	case 5: case 11:
		return layout_panorama(g, view);
	default:
		return layout_fisheye(g, view);
	}
}

/* the ring between r_in and r_out, the angles from th_start to th_end at most a turn apart, ordered as the mode
 * reads them: ceiling (3, 4) from the outer radius in, desk (8, 10) from the inner out (lib §4.4) */
static int donut_params(struct gen *g, const struct gen_cfg *c)
{
	s32 a = clampr(c->r_in, g->c.rad_lo, g->c.rad_hi), b = clampr(c->r_out, g->c.rad_lo, g->c.rad_hi);
	s32 ts = c->th_start, te = c->th_end;
	bool ceiling = g->c.mode == 3 || g->c.mode == 4;

	g->r_in = a ? a : 1;
	g->r_out = b ? b : 1;
	g->out_rot = c->out_rot;
	if ((te - ts < 0 ? ts - te : te - ts) > 360)
		te = ts <= te ? ts + 360 : ts - 360;
	g->th_start = ts;
	g->th_end = te;
	if (ceiling ? g->r_in < g->r_out : g->r_out < g->r_in)
		swap_s32(&g->r_in, &g->r_out);
	if (ceiling ? te < ts : ts < te)
		swap_s32(&g->th_start, &g->th_end);
	g->fc = c->fc <= 0.0f ? 1.0f : c->fc;
	return layout(g, g->view);
}

/* zoom_h: the range's top unless below it, then its bottom unless above */
static float zoom_up(float z, s32 lo, s32 hi)
{
	if (!(z < (float)hi))
		z = (float)hi;
	return z <= (float)lo ? (float)lo : z;
}

static int erp_params(struct gen *g, const struct gen_cfg *c)
{
	g->pan = clampi(c->pan, g->c.pan_lo, g->c.pan_hi);
	g->tilt = clampi(c->tilt, g->c.tilt_lo, g->c.tilt_hi);
	g->rotate = c->rotate > 359 ? 360 : c->rotate < 0 ? 0 : c->rotate;
	g->zoom_h = zoom_up(c->zoom_h, g->c.zoom_lo, g->c.zoom_hi) * 0.01f;
	g->zoom_v = clampz(c->zoom_v, g->c.zoom_lo, g->c.zoom_hi) * 0.01f;
	g->out_rot = c->out_rot > 359 ? 360 : c->out_rot < 0 ? 0 : c->out_rot;
	g->fc = c->fc <= 0.0f ? 1.0f : c->fc;
	g->lens.distort = (float)clampi(c->distort, -100, 100) * 0.01f;
	return layout(g, g->view);
}

static int cylinder_params(struct gen *g, const struct gen_cfg *c)
{
	g->pan = clampi(c->pan, g->c.pan_lo, g->c.pan_hi);
	g->tilt = clampi(c->tilt, g->c.tilt_lo, g->c.tilt_hi);
	g->zoom_h = zoom_up(c->zoom_h, g->c.zoom_lo, g->c.zoom_hi) * 0.01f;
	g->zoom_v = clampz(c->zoom_v, g->c.zoom_lo, g->c.zoom_hi) * 0.01f;
	g->fc = c->fc <= 0.0f ? 1.0f : c->fc;
	g->lens.distort = (float)clampi(c->distort, -100, 100) * 0.01f;
	return layout(g, g->view);
}

/* at init: the configuration's own view index */
int model_layout(struct gen *g)
{
	return layout(g, g->c.view);
}

int model_params(struct gen *g, struct gen_cfg *c)
{
	int r;

	g->view = c->view;
	switch (g->c.mode) {
	case 9:
		g->pan = g->tilt = g->rotate = g->out_rot = 0;
		g->zoom = clampz(c->zoom, g->c.zoom_lo, g->c.zoom_hi) * 0.01f;
		memcpy(g->rsc, c->rsc, sizeof(g->rsc));
		memcpy(g->m33, c->m33, sizeof(g->m33));
		r = layout_rsc(g);
		break;
	case 6:
		g->out_rot = c->out_rot;
		r = layout(g, g->view);
		break;
	case 3: case 4: case 8: case 10:
		r = donut_params(g, c);
		break;
	case 5:
		r = erp_params(g, c);
		break;
	case 11:
		r = cylinder_params(g, c);
		break;
	default:
		g->pan = clampi(c->pan, g->c.pan_lo, g->c.pan_hi);
		g->tilt = clampi(c->tilt, g->c.tilt_lo, g->c.tilt_hi);
		g->rotate = clampi(c->rotate, g->c.rot_lo, g->c.rot_hi);
		g->zoom = clampz(c->zoom, g->c.zoom_lo, g->c.zoom_hi) * 0.01f;
		g->out_rot = c->out_rot > 359 ? 360 : c->out_rot;
		g->distort = c->distort;
		g->fov_h = c->fov_h;
		g->fov_v = c->fov_v;
		r = layout(g, g->view);
		g->lens.distort = (float)clampi(c->distort, -100, 100) * 0.01f;
		break;
	}
	return r;
}

/* ---- node maps ---- */

/* the output's turn about the view centre, as Q15 cosine and sine */
static void turn(s32 deg, s32 *qc, s32 *qs)
{
	float a = (float)(u32)deg * (PI * DEG);

	*qc = q15_of(f_cos(a));
	*qs = q15_of(f_sin(a));
}

static void trig(float a, s32 *qc, s32 *qs)
{
	*qc = q15_of(f_cos(a));
	*qs = q15_of(f_sin(a));
}

/* a ray from longitude and latitude (Q15 radians) */
static void sphere(s32 lon, s32 lat, s32 *ray)
{
	float fl = q15_float(lon), ft = q15_float(lat);
	s32 cl = q15_of(f_cos(fl)), sl = q15_of(f_sin(fl)), ct = q15_of(f_cos(ft)), st = q15_of(f_sin(ft));

	ray[0] = q15_mul(st, cl);
	ray[1] = q15_mul(st, sl);
	ray[2] = ct;
}

/* a ray in front of (z > 0) or behind the lens, divided by its depth; the sign picks the lens curve */
static void to_plane(const s32 *v, s32 *ray)
{
	s32 z = v[2], den = -z, sign;

	if (z >= 1) {
		sign = -1;
	} else {
		sign = 1;
		if (z == 0)
			den = 1;
	}
	ray[0] = sign * q15_div(v[0], den);
	ray[1] = sign * q15_div(v[1], den);
	ray[2] = Q15(sign);
}

static void to_input(const struct gen *g, const s32 *ray, s32 kind, s32 *mx, s32 *my)
{
	s32 uv[2];

	lens_point(&g->lens, Q15(g->lens.xc), Q15(g->lens.yc), ray, uv, kind);
	*mx = q15_mul(uv[0], g->rx);
	*my = q15_mul(uv[1], g->ry);
}

/* the vector a pinhole view's model leaves, turned by tilt about x, then pan about y */
static void tilt_pan(const s32 *a, s32 ct, s32 st, s32 cp, s32 sp, s32 *out)
{
	s32 x = a[0], y = q15_mul(ct, a[1]) + q15_mul(st, a[2]);
	s32 z = q15_mul(ct, a[2]) - q15_mul(st, a[1]);

	out[0] = q15_mul(cp, x) - q15_mul(sp, z);
	out[1] = y;
	out[2] = q15_mul(sp, x) + q15_mul(cp, z);
}

static void spin(s32 *a, s32 cr, s32 sr)
{
	s32 x = q15_mul(cr, a[0]) + q15_mul(sr, a[1]);

	a[1] = q15_mul(cr, a[1]) - q15_mul(sr, a[0]);
	a[0] = x;
}

/* through the lens to the input; the ideal lens takes the ray as it is */
static void project(const struct gen *g, const s32 *a, s32 *mx, s32 *my)
{
	s32 ray[3];

	if (g->c.calib_type == 2) {
		to_input(g, a, 2, mx, my);
	} else {
		to_plane(a, ray);
		to_input(g, ray, g->c.calib_type, mx, my);
	}
}

/* the virtual camera's focal length in pixels (lib §4.2) */
static float focal(const struct gen *g)
{
	double pf = (double)g->pf;

	if (pf >= 0.9 && g->pf <= 10.0f)
		return g->lens.k * 1000.0f / g->pf;
	return (float)(s32)((u32)g->calib_w >> 1) * (1.0f / f_tan(2.09439510f * 0.5f));
}

/* modes 0, 1, 2, 7: a pinhole view turned by pan, tilt, rotate (lib §4.2) */
static int fisheye(struct gen *g)
{
	s32 cp, sp, ct, st, cr, sr, co, so, i, j, x, y, dx, dy, u, v, k, a[3];
	float fu, fv, rho, f;

	if (g->zoom == 0.0f)
		return ZOOM_ZERO;
	trig((float)-g->tilt * DEG * PI, &ct, &st);
	trig((float)-g->pan * DEG * PI, &cp, &sp);
	trig((float)g->rotate * DEG * PI, &cr, &sr);
	turn(g->rot, &co, &so);
	f = focal(g);
	for (j = 0, y = 0; j < g->ny; j++, y += g->grid_h) {
		if (y >= g->v.h)
			y = g->v.h;
		dy = y - g->cy;
		for (i = 0, x = 0; i < g->nx; i++, x += g->grid_w) {
			if (x >= g->v.w)
				x = g->v.w;
			dx = x - g->cx;
			u = dx * co - dy * so;
			v = dx * so + dy * co;
			fu = q15_float(u);
			fv = q15_float(v);
			rho = f_sqrt(fv * fv + fu * fu);
			sphere(q15_of(f_atan2(fv, fu)), q15_of(f_atan2((1.0f / g->zoom) * rho, f)), a);
			tilt_pan(a, ct, st, cp, sp, a);
			spin(a, cr, sr);
			k = j * g->nx + i;
			project(g, a, &g->mx[k], &g->my[k]);
		}
	}
	return GEN_OK;
}

static int zoom_steps(const struct gen *g, float f, s32 *ia, s32 *ib, float *wa, float *wb, s32 *qm, float *is)
{
	const struct lens *l = &g->lens;
	float target = g->pf * f * 0.001f, inv, da, db;
	s32 i, a, b;

	if (!l->steps || l->nsteps < 1 || f == 0.0f)
		return LENS_BAD;
	for (i = 1; i < l->nsteps; i++)
		if (l->steps[i].k < l->steps[i - 1].k)
			return ZOOM_ZERO;
	if (target < l->steps[0].k) {
		a = b = 0;
		*wa = *wb = 0.5f;
	} else if (target >= l->steps[l->nsteps - 1].k) {
		a = b = l->nsteps - 1;
		*wa = *wb = 0.5f;
	} else {
		for (b = 1; b < l->nsteps && target >= l->steps[b].k; b++)
			;
		a = b - 1;
		inv = 999.99994f / (g->pf * f);
		da = 1.0f / l->steps[a].k;
		db = 1.0f / l->steps[b].k;
		*wa = (inv - db) / (da - db);
		*wb = (da - inv) / (da - db);
	}
	*ia = a;
	*ib = b;
	*is = *wa * l->steps[a].inv_scale + *wb * l->steps[b].inv_scale;
	*qm = q15_of((*wa * l->steps[a].c3 + *wb * l->steps[b].c3) * 1000.0f / g->pf);
	return GEN_OK;
}

/* calib_type 3, mode 2: two neighbouring calibrated focal positions blended for the requested FOV (lib §9.5). */
static int zoom_lens_map(struct gen *g)
{
	const struct lens *l = &g->lens;
	/* the half angles in double, the half sizes in whole pixels, as the vendor's library takes them (lib §9.5) */
	float ah = (float)((double)g->fov_h * 0.5 * (double)PI * (1.0 / 180.0));
	float av = (float)((double)g->fov_v * 0.5 * (double)PI * (1.0 / 180.0));
	float fh = (float)(g->calib_w >> 1) / f_tan(ah);
	float fv = (float)(g->calib_h >> 1) / f_tan(av);
	float f = fh < fv ? fh : fv, wa, wb, inv_scale, x, y, rho, phi, s, rr, rf;
	s32 ia, ib, qm, qr, cp, sp, ct, st, cr, sr, co, so, i, j, px, py, u, v, k, a[3], ray[3];
	int e = zoom_steps(g, f, &ia, &ib, &wa, &wb, &qm, &inv_scale);

	if (e == GEN_OK && g->zoom == 0.0f)
		e = ZOOM_ZERO;
	if (e != GEN_OK)
		return e;
	trig((float)-g->tilt * DEG * PI, &ct, &st);
	trig((float)-g->pan * DEG * PI, &cp, &sp);
	trig((float)g->rotate * DEG * PI, &cr, &sr);
	turn(g->zl_rot, &co, &so);
	for (j = 0, py = 0; j < g->ny; j++, py += g->grid_h) {
		if (py >= g->v.h)
			py = g->v.h;
		for (i = 0, px = 0; i < g->nx; i++, px += g->grid_w) {
			if (px >= g->v.w)
				px = g->v.w;
			u = (px - g->v.hw) * co - (py - g->v.hh) * so;
			v = (px - g->v.hw) * so + (py - g->v.hh) * co;
			x = q15_float(u);
			y = q15_float(v);
			rho = f_sqrt(x * x + y * y);
			phi = f_atan2(y, x);
			sphere(q15_of(phi), q15_of(f_atan2((1.0f / g->zoom) * rho, f)), a);
			tilt_pan(a, ct, st, cp, sp, a);
			spin(a, cr, sr);
			to_plane(a, ray);
			x = q15_float(ray[0]);
			y = q15_float(ray[1]);
			rr = f_sqrt(x * x + y * y);
			phi = f_atan2(y, x);
			s = g->pf * f * 0.001f * inv_scale * rr;
			if (s > 1.0f)
				s = 1.0f;	/* past the curves' end: their last radius */
			rf = (float)(q15_mul(lens_curve_radius(&l->steps[ia], s, ray[2] < 0), q15_of(wa)) +
				     q15_mul(lens_curve_radius(&l->steps[ib], s, ray[2] < 0), q15_of(wb)));
			if (l->distort != 0.0f) {
				x = rf * (1.0f / 32768.0f);
				rf = (x + x * x * x * x * l->distort * x) * 32768.0f;	/* in this order */
			}
			qr = q15_mul((s32)rf, qm);	/* an integer: past 2^24 a float would round it */
			k = j * g->nx + i;
			g->mx[k] = q15_mul(qr, q15_of(f_cos(phi))) + Q15(l->xc);
			g->my[k] = q15_mul(qr, q15_of(f_sin(phi))) + Q15(l->yc);
			g->mx[k] = q15_mul(g->mx[k], g->rx);
			g->my[k] = q15_mul(g->my[k], g->ry);
		}
	}
	return GEN_OK;
}

/* mode 6: no lens, the output turned about its centre and scaled to the input (lib §4.3) */
static int bypass(struct gen *g)
{
	s32 qx = Q15(g->cx), qy = Q15(g->cy), co, so, i, j, x, y, dx, dy, k;
	s32 fx = q15_of((float)g->in_w / (float)g->v.w), fy = q15_of((float)g->in_h / (float)g->v.h);

	turn(g->rot, &co, &so);
	for (j = 0, y = 0; j < g->ny; j++, y += g->grid_h) {
		if (y >= g->v.h)
			y = g->v.h;
		dy = y - g->cy;
		for (i = 0, x = 0; i < g->nx; i++, x += g->grid_w) {
			if (x >= g->v.w)
				x = g->v.w;
			dx = x - g->cx;
			k = j * g->nx + i;
			g->mx[k] = q15_mul(dx * co - dy * so + qx, fx);
			g->my[k] = q15_mul(dx * so + dy * co + qy, fy);
		}
	}
	return GEN_OK;
}

/* modes 3, 4, 8, 10: the ring of a fisheye unrolled — x runs along the angle, y across the radius (lib §4.4) */
static int donut(struct gen *g)
{
	float pi = PI, hr = (pi * 0.5f) / g->lens.r, ts, span, step_r, r_in, cxf, cyf, fu, fv, al, r, th, ca, sa, sn, z;
	s32 co, so, i, j, x, y, dx, dy, u, v, k, a[3], start = g->flip == 3;

	if (!g->v.h || !g->v.w || g->lens.r == 0.0f)
		return DONUT_ZERO;
	turn(g->out_rot, &co, &so);
	ts = (float)g->th_start * DEG * pi;
	span = ((float)g->th_end * DEG * pi - ts) / (float)g->v.w;
	step_r = (float)(g->r_out - g->r_in) / (float)g->v.h;
	r_in = (float)g->r_in;
	cxf = (float)(u32)g->cx;
	cyf = (float)(u32)g->cy;
	for (j = 0, y = start; j < g->ny; j++, y += g->grid_h) {
		if (y >= g->v.h)
			y = g->v.h;
		dy = y - g->cy;
		for (i = 0, x = start; i < g->nx; i++, x += g->grid_w) {
			if (x >= g->v.w)
				x = g->v.w;
			dx = x - g->cx;
			u = dx * co - dy * so;
			v = dx * so + dy * co;
			fu = q15_float(u);
			fv = q15_float(v);
			al = ts + (fu + cxf) * span;
			r = r_in + (fv + cyf) * step_r;
			th = hr * r;
			ca = f_cos(al) * r;
			sa = f_sin(al) * r;
			sn = f_sin(th);
			z = f_cos(th);
			z = sn != 0.0f ? (r * z) / sn : 1.0f / 32768.0f + z * __builtin_inff() * r;
			if (z == 0.0f)
				z = 1.0f / 32768.0f;
			a[0] = q15_of(ca);
			a[1] = q15_of(sa);
			a[2] = q15_of(z);
			k = j * g->nx + i;
			project(g, a, &g->mx[k], &g->my[k]);
		}
	}
	return GEN_OK;
}

/* the reordered ray of a longitude / latitude view: x right, y down, z forward */
static void lonlat(s32 lon, s32 lat, s32 *out)
{
	s32 s[3];

	sphere(lon, lat, s);
	out[0] = s[1];
	out[1] = s[2];
	out[2] = s[0];
}

/* mode 5: an equirectangular view, a zoom-1 view 180° wide (lib §4.5) */
static int erp(struct gen *g)
{
	float pi = PI, w;
	s32 half = q15_of(pi * 0.5f), h, izh, izv, cp, sp, ct, st, cr, sr, co, so;
	s32 i, j, x, y, dx, dy, u, v, lon, lat, k, a[3];

	h = q15_of((float)g->fov_out * (pi * 0.5f) * DEG);
	if (g->zoom_v == 0.0f || g->zoom_h == 0.0f || !g->v.w || g->fc == 0.0f)
		return ERP_ZERO;
	izh = q15_of(1.0f / g->zoom_h);
	izv = q15_of(1.0f / g->zoom_v);
	trig((float)-g->tilt * DEG * pi, &ct, &st);
	trig((float)-g->pan * DEG * pi, &cp, &sp);
	trig((float)g->rotate * DEG * pi, &cr, &sr);
	turn(g->out_rot, &co, &so);
	w = (float)g->v.w;
	for (j = 0, y = 0; j < g->ny; j++, y += g->grid_h) {
		if (y >= g->v.h)
			y = g->v.h;
		dy = y - g->cy;
		for (i = 0, x = 0; i < g->nx; i++, x += g->grid_w) {
			if (x >= g->v.w)
				x = g->v.w;
			dx = x - g->cx;
			u = dx * co - dy * so;
			v = dx * so + dy * co;
			lon = q15_mul(q15_of((pi / w) * q15_float(u)), izh);
			lat = q15_mul(q15_of((pi / w) * q15_float(v)), izv);
			if (h <= lon)
				lon = h;
			if (h <= lat)
				lat = h;
			if (lon < -h)
				lon = -h;
			lonlat(lon, half + (-h < lat ? -lat : h), a);
			tilt_pan(a, ct, st, cp, sp, a);
			spin(a, cr, sr);
			k = j * g->nx + i;
			project(g, a, &g->mx[k], &g->my[k]);
		}
	}
	return GEN_OK;
}

/* mode 11: a cylinder — x along the angle (90° across at zoom 1), y straight (lib §4.6) */
static int cylinder(struct gen *g)
{
	float pi = PI, ax, iy, t;
	s32 half = q15_of(pi * 0.5f), hz, cp, sp, ct, st, i, j, x, y, k, lon, a[3];

	if (g->zoom_v == 0.0f || g->zoom_h == 0.0f || g->fc == 0.0f || !g->v.w || !g->v.h)
		return CYL_ZERO;
	hz = q15_of(0.5f / g->zoom_h);
	trig((float)-g->tilt * DEG * pi, &ct, &st);
	trig((float)-g->pan * DEG * pi, &cp, &sp);
	ax = pi / (float)g->v.w;
	iy = 1.0f / ((float)g->v.h * g->zoom_v);
	for (j = 0, y = 0; j < g->ny; j++, y += g->grid_h) {
		if (y >= g->v.h)
			y = g->v.h;
		t = (float)(y - g->cy) * iy;
		for (i = 0, x = 0; i < g->nx; i++, x += g->grid_w) {
			if (x >= g->v.w)
				x = g->v.w;
			lon = q15_mul(q15_of((float)(x - g->cx) * ax), hz);
			lonlat(lon, half - q15_of(f_atan2(t, 1.0f)), a);
			tilt_pan(a, ct, st, cp, sp, a);
			k = j * g->nx + i;
			project(g, a, &g->mx[k], &g->my[k]);
		}
	}
	return GEN_OK;
}

static float m33q(const struct gen *g, int i)
{
	if (i == 0 || i == 1 || i == 3 || i == 4)
		return (float)(s32)g->m33[i] * (1.0f / 16384.0f);
	if (i == 2 || i == 5)
		return (float)(s32)g->m33[i] * 0.125f;
	return (float)(s32)g->m33[i] * (1.0f / 33554432.0f);
}

static float rsc_disp_node(s32 at, s32 grid, s32 map, s32 input)
{
	s32 p = at * grid;

	if (p < 0)
		p = 0;
	if (p >= map)
		p = map;
	return (float)(p * input) * (1.0f / (float)map);
}

/* RSC makes a linear float map and samples it bilinearly. Keep that operation order: even a linear
 * map differs by a few Q15 units when the intermediate single-precision roundings are removed. */
static float rsc_sample(float px, float py, s32 gw, s32 gh, s32 mw, s32 mh, s32 input, bool xmap)
{
	float xmax = (float)((mw - 1 + 2 * gw) / gw - 1);
	float ymax = (float)((mh - 1 + 2 * gh) / gh - 1);
	float fx, fy, a, b, c, d, top, bottom;
	s32 ix, iy;

	if (px < 0.0f)
		px = 0.0f;
	if (py < 0.0f)
		py = 0.0f;
	if (px > xmax)
		px = xmax;
	if (py > ymax)
		py = ymax;
	ix = (s32)px;
	iy = (s32)py;
	fx = px - (float)ix;
	fy = py - (float)iy;

	if (xmap) {
		a = rsc_disp_node(ix, gw, mw, input);
		b = rsc_disp_node(ix + 1, gw, mw, input);
		c = a;
		d = b;
	} else {
		a = rsc_disp_node(iy, gh, mh, input);
		b = a;
		c = rsc_disp_node(iy + 1, gh, mh, input);
		d = c;
	}
	top = a + (b - a) * fx;
	bottom = c + (d - c) * fx;
	return top + (bottom - top) * fy;
}

/* mode 9: rolling-shutter correction. Its ordinary split samples a linear displacement map; evaluating that
 * linear map directly gives the same positions without keeping a second full pair of maps (lib §4.7). */
static int rsc(struct gen *g)
{
	float m0 = m33q(g, 0), m1 = m33q(g, 1), m2 = m33q(g, 2);
	float m3 = m33q(g, 3), m4 = m33q(g, 4), m5 = m33q(g, 5);
	float m6 = m33q(g, 6), m7 = m33q(g, 7), x, y, sx, sy, den, px, py;
	float ox, oy;
	s32 i, j, k;

	if (g->c.eis_split != 0 && g->c.eis_split != 1)
		return RSC_SPLIT;
	if (g->zoom == 0.0f || g->fc == 0.0f)
		return ZOOM_ZERO;
	if (g->c.eis_split == 0 && (!g->c.map_w || !g->c.map_h))
		return ZOOM_ZERO;
	ox = (float)(g->c.map_w / 2 - g->cx);
	oy = (float)(g->c.map_h / 2 - g->cy);
	if (ox < 0.0f)
		ox = -ox;
	if (oy < 0.0f)
		oy = -oy;
	for (j = 0, k = 0; j < g->ny; j++) {
		y = (float)(g->row0 * g->grid_h + j * (g->c.eis_split ? g->grid_w : g->grid_h));
		for (i = 0; i < g->nx; i++, k++) {
			x = (float)((g->col0 + i) * g->grid_w);
			if (g->c.eis_split == 1) {
				den = 1.0f + m7 * y + m6 * x;
				g->mx[k] = q15_of((m2 + m1 * y + m0 * x) / den);
				g->my[k] = q15_of((m5 + m4 * y + m3 * x) / den);
			} else {
				sx = ox + m2 + m1 * y + m0 * x;
				sy = oy + m5 + m4 * y + m3 * x;
				px = sx * (1.0f / (float)g->grid_w);
				py = sy * (1.0f / (float)g->grid_h);
				g->mx[k] = q15_of(rsc_sample(px, py, g->grid_w, g->grid_h, g->c.map_w,
							      g->c.map_h, g->in_w, true));
				g->my[k] = q15_of(rsc_sample(px, py, g->grid_w, g->grid_h, g->c.map_w,
							      g->c.map_h, g->in_h, false));
			}
		}
	}
	return GEN_OK;
}

int model_maps(struct gen *g)
{
	if (g->c.calib_type == 3)
		return zoom_lens_map(g);
	switch (g->c.mode) {
	case 9:
		return rsc(g);
	case 6:
		return bypass(g);
	case 3: case 4: case 8: case 10:
		return donut(g);
	case 5:
		return erp(g);
	case 11:
		return cylinder(g);
	default:
		return fisheye(g);
	}
}

/* the configuration as the vendor's init leaves it for the views that follow: pan, tilt, rotate, zoom and the
 * output turn within their ranges, the donut radii from radius_min / radius_max (lib §1.4) */
static void clamp_cfg(struct gen_cfg *c)
{
	c->pan = clampi(c->pan, c->pan_lo, c->pan_hi);
	c->tilt = clampi(c->tilt, c->tilt_lo, c->tilt_hi);
	c->rotate = clampi(c->rotate, c->rot_lo, c->rot_hi);
	c->zoom = clampz(c->zoom, c->zoom_lo, c->zoom_hi);
	if (c->out_rot > 359)
		c->out_rot = 360;
	c->r_in = c->rad_lo;
	c->r_out = c->rad_hi;
}

/* the lens radius multiplier from the pixel factor (lib §9.3) */
static int scale_lens(struct gen *g)
{
	struct lens *l = &g->lens;
	double pf;

	if (g->c.pixel_size == 0) {
		g->pf = l->c3 * 1000.0f / l->r;
	} else {
		g->pf = (float)g->c.pixel_size * 0.01f;
		if ((double)g->pf < 0.9 || (float)g->c.pixel_size > 1000.0f)
			return PIXEL_BAD;
	}
	pf = (double)g->pf;
	if (pf >= 0.9 && g->pf <= 10.0f)
		l->m = q15_of(l->c3 * 1000.0f / g->pf);
	else
		l->m = l->q_r;
	if (g->c.calib_type == 3) {
		s32 i;

		for (i = 0; i < l->nsteps; i++)
			l->steps[i].m = pf >= 0.9 && g->pf <= 10.0f ?
				q15_of(l->steps[i].c3 * 1000.0f / g->pf) : l->steps[i].q_r;
	}
	return GEN_OK;
}

/* the generator set up for a view: ranges clamped, the lens loaded and scaled, the output laid out (lib §1.5) */
int gen_setup(struct gen *g, struct gen_cfg *c)
{
	float rx, ry;
	int r;

	clamp_cfg(c);
	g->c = *c;
	g->view = c->view;
	g->pan = c->pan;
	g->tilt = c->tilt;
	g->rotate = c->rotate;
	g->zoom = c->zoom * 0.01f;
	g->out_rot = c->out_rot;
	memcpy(g->rsc, c->rsc, sizeof(g->rsc));
	g->fc = 1.0f;
	g->fov_out = c->fov_out ? c->fov_out : 180;
	g->state = 2;
	if (c->calib_type == 3 && c->mode != 2) {
		r = ZOOM_MODE;
		return r;
	}
	if (c->mode != 9) {
		r = lens_init(&g->lens, c);
		if (r != GEN_OK)
			return r;
		g->lens.fc = 1.0f;
		r = scale_lens(g);
		if (r != GEN_OK)
			return r;
	}
	g->in_w = c->in_w;
	g->in_h = c->in_h;
	rx = (float)c->x_ratio * 0.01f;
	ry = (float)c->y_ratio * 0.01f;
	if (c->calib_type == 2) {
		g->calib_w = c->in_w;
		g->calib_h = c->in_h;
	} else {
		g->calib_w = g->lens.calib_w;
		g->calib_h = g->lens.calib_h;
		rx = rx * ((float)(u32)c->in_w / (float)g->lens.calib_w);
		ry = ry * ((float)(u32)c->in_h / (float)g->lens.calib_h);
	}
	g->rx = q15_of(rx);
	g->ry = q15_of(ry);
	g->r_in = c->r_in;
	g->r_out = c->r_out;
	g->th_start = c->th_start;
	g->th_end = c->th_end;
	r = model_layout(g);
	if (r != GEN_OK)
		return r;
	g->zl_rot = g->rot;	/* the zoom lens lays its node rays out once, at this turn (lib §9.5) */
	/* a flipped 2P view leaves its ring and angles reordered for the views that follow */
	c->r_in = g->r_in;
	c->r_out = g->r_out;
	c->th_start = g->th_start;
	c->th_end = g->th_end;
	g->cx = c->mode == 9 ? g->s.hw : g->v.hw;
	g->cy = c->mode == 9 ? g->s.hh : g->v.hh;
	split_setup(g);
	return GEN_OK;
}

/* a table's maps and blocks for the view's current position */
int gen_compute(struct gen *g, struct gen_cfg *c)
{
	int r = model_params(g, c);

	if (r == GEN_OK && (g->nx < 1 || g->ny < 1 || (u32)g->nx * (u32)g->ny > g->cap))
		r = RSC_LAYOUT;		/* a view laid out larger than the maps the generator holds */
	g->cx = (g->c.mode == 9 ? g->s.hw : g->v.hw) - g->c.off_x;
	g->cy = (g->c.mode == 9 ? g->s.hh : g->v.hh) - g->c.off_y;
	if (r != GEN_OK)
		return r;
	split_setup(g);
	g->lens.fc = g->fc > 0.0f ? (g->fc > 50.0f ? 50.0f : g->fc) : 1.0f;
	g->state = 1;
	r = model_maps(g);
	if (r == GEN_OK)
		r = crop_maps(g);
	if (r == GEN_OK)
		r = split_run(g);
	return r;
}
