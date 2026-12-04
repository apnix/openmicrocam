// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * A view's configuration from its JSON object (stack §4.4). A key that is missing or not a number reads 0;
 * `ptconfig_para`, `rsc_region` and `m33` must be there, and `zoom_lens_param` with calib_type 3.
 */
#include "gen.h"

/* the module's decimal reader over the number's characters (sign, digits, '.', exponent) */
static bool decimal(const char *s, double *out)
{
	const char *p = s;
	double v = 0.0, scale, base;
	char sign = 0;
	u32 e;

	while (*p == ' ' || (*p >= '\t' && *p <= '\r'))
		p++;
	if (*p == '+' || *p == '-')
		sign = *p++;
	while (*p >= '0' && *p <= '9')
		v = (double)(*p++ - '0') + v * 10.0;
	if (*p == '.') {
		p++;
		scale = 1.0;
		while (*p >= '0' && *p <= '9') {
			scale *= 0.1;
			v += (double)(*p++ - '0') * scale;
		}
	}
	if ((*p | 0x20) == 'e') {
		base = 10.0;
		if (p[1] == '-' || p[1] == '+') {
			if (p[1] == '-')
				base = 0.1;
			p += 2;
		} else if (p[1] >= '0' && p[1] <= '9') {
			p++;
		} else {
			if (sign != '-')
				return false;
			*out = -0.0;
			return true;
		}
		for (e = 0; *p >= '0' && *p <= '9'; p++)
			e = e * 10 + (u32)(*p - '0');
		for (; e; e >>= 1) {
			if (e & 1)
				v *= base;
			if (e >> 1)
				base *= base;
		}
	}
	if (p == s)
		return false;
	*out = sign == '-' ? -v : v;
	return true;
}

/* a number's two readings, the double and the s32 it is held to; false (and zeros) for anything else.
 * Floating point: the caller is inside gen_fpu. */
bool json_number(struct json *n, s32 *i, double *d)
{
	double v = 0.0;
	const char *t = json_text(n);
	bool ok = t && decimal(t, &v);

	if (!ok)
		v = 0.0;
	if (d)
		*d = v;
	if (i)
		*i = !ok ? 0 : v >= 2147483647.0 ? 0x7fffffff : v > -2147483648.0 ? (s32)v : (s32)0x80000000;
	return ok;
}


static s32 num(struct json *o, const char *key)
{
	s32 v;

	json_number(json_get(o, key), &v, NULL);
	return v;
}

static float fnum(struct json *o, const char *key)
{
	double d;

	json_number(json_get(o, key), NULL, &d);
	return (float)d;
}

/* a double held to s32, truncated toward zero */
static s32 int_of_double(double d)
{
	if (d != d)
		return 0;
	if (d >= 2147483647.0)
		return 0x7fffffff;
	if (d <= -2147483648.0)
		return (s32)0x80000000;
	return (s32)d;
}

static u32 fbits(float f)
{
	union { float f; u32 u; } b = { .f = f };

	return b.u;
}

static float bitsf(u32 u)
{
	union { float f; u32 u; } b = { .u = u };

	return b.f;
}

/* the 3×3 matrix from its floats to the fixed scales the RSC model reads (stack §4.4): rounded half away from
 * zero; m6 lands back in the float bits, m8 stays the float */
static void m33_scale(u32 *m)
{
	static const u8 dbl14[] = { 0, 1, 3, 4 };
	float f;
	double d;
	u32 i;

	for (i = 0; i < ARRAY_LEN(dbl14); i++) {
		f = bitsf(m[dbl14[i]]);
		d = (double)f * 16384.0;
		d = f >= 0.0f ? d + 0.5 : d - 0.5;
		m[dbl14[i]] = (u32)int_of_double(d);
	}
	for (i = 2; i <= 5; i += 3) {
		f = bitsf(m[i]);
		f = f >= 0.0f ? f * 8.0f + 0.5f : f * 8.0f - 0.5f;
		m[i] = (u32)int_of(f);
	}
	f = bitsf(m[6]);
	d = (double)f * 33554432.0;
	d = f >= 0.0f ? d + 0.5 : d - 0.5;
	m[6] = fbits((float)int_of_double(d));
	f = bitsf(m[7]);
	d = (double)f * 33554432.0;
	d = f >= 0.0f ? d + 0.5 : d - 0.5;
	m[7] = (u32)int_of_double(d);
}

static int from_json(struct json *v, struct json *p, struct gen_cfg *c)
{
	struct json *o, *m;
	u32 n, i;
	double d;

	c->mode = num(p, "ldc_mode");
	c->in_w = num(p, "in_width");
	c->in_h = num(p, "in_height");
	c->out_w = num(p, "out_width");
	c->out_h = num(p, "out_height");
	c->xc = num(p, "in_xc");
	c->yc = num(p, "in_yc");
	c->radius = num(p, "in_fisheye_radius");
	c->grid_w = num(p, "grid_size");
	c->grid_h = num(p, "grid_size_h");
	c->pan_lo = num(p, "pan_min");
	c->pan_hi = num(p, "pan_max");
	c->tilt_lo = num(p, "tilt_min");
	c->tilt_hi = num(p, "tilt_max");
	c->zoom_lo = num(p, "zoom_min");
	c->zoom_hi = num(p, "zoom_max");
	c->rot_lo = num(p, "rotate_min");
	c->rot_hi = num(p, "rotate_max");
	c->rad_lo = num(p, "radius_min");
	c->rad_hi = num(p, "radius_max");
	c->hw_mode = num(p, "hw_mode");
	c->xc_off = num(p, "in_xc_offset");
	c->yc_off = num(p, "in_yc_offset");
	c->eis_split = num(p, "ldc_eis_split");
	c->table_w = num(p, "table_width");
	c->xbits = num(p, "xBaseBits");
	c->ybits = num(p, "yBaseBits");
	c->fov_out = num(p, "fov_out_1p");
	c->map_w = num(p, "map_width");
	c->map_h = num(p, "map_height");
	c->off_x = num(p, "output_offset_x");
	c->off_y = num(p, "output_offset_y");
	c->x_ratio = num(p, "x_resize_ratio");
	c->y_ratio = num(p, "y_resize_ratio");
	c->calib_type = num(p, "calib_type");
	c->crop = num(p, "crop_en");
	c->table_mode = num(p, "table_mode");
	c->out_x = num(p, "out_x");
	c->out_y = num(p, "out_y");
	c->pixel_size = num(p, "pixel_size");
	c->calib = NULL;
	c->calib_size = 0;
	c->view = num(v, "view_index");
	c->pan = num(v, "pan");
	c->tilt = num(v, "tilt");
	c->rotate = num(v, "rotate");
	c->zoom = fnum(v, "zoom");
	c->zoom_h = fnum(v, "zoom_h");
	c->zoom_v = fnum(v, "zoom_v");
	c->fc = fnum(v, "fc");
	c->out_rot = num(v, "out_rot");
	c->r_in = num(v, "r_inside");
	c->r_out = num(v, "r_outside");
	c->th_start = num(v, "theta_start");
	c->th_end = num(v, "theta_end");
	c->debug = num(v, "deb_state");
	c->distort = num(v, "distort_intensity");
	if (c->calib_type == 3) {
		o = json_get(v, "zoom_lens_param");
		if (!o)
			return -1;
		c->fov_h = fnum(o, "fov_h");
		c->fov_v = fnum(o, "fov_v");
	}
	o = json_get(v, "rsc_region");
	if (!o)
		return -1;
	c->rsc[0] = num(o, "x");
	c->rsc[1] = num(o, "y");
	c->rsc[2] = num(o, "w");
	c->rsc[3] = num(o, "h");
	m = json_get(v, "m33");
	if (!m)
		return -1;
	n = json_count(m);
	for (i = 0; i < n && i < 9; i++) {
		json_number(json_item(m, i), NULL, &d);
		c->m33[i] = fbits((float)d);
	}
	m33_scale(c->m33);
	return 0;
}

/* floating point: the caller is inside gen_fpu */
int cfg_from_json(struct json *v, struct gen_cfg *c)
{
	struct json *p = json_get(v, "ptconfig_para");

	if (!v || !p)
		return -1;
	return from_json(v, p, c);
}

