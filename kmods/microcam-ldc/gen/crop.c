// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/* Keep only the node-map rectangle whose samples stay inside the input, then stretch it over the output (lib §5). */
#include "gen.h"
#include "int.h"

struct crop_rect { s32 max_x, min_x, max_y, min_y; };

static s32 clamp(s32 v, s32 lo, s32 hi)
{
	return v < lo ? lo : v > hi ? hi : v;
}

static bool valid(const struct gen *g, s32 x, s32 y)
{
	x = clamp(x, 0, g->nx - 1);
	y = clamp(y, 0, g->ny - 1);
	return g->mx[y * g->nx + x] >= 0 && g->mx[y * g->nx + x] <= Q15(g->in_w - 1) &&
	       g->my[y * g->nx + x] >= 0 && g->my[y * g->nx + x] <= Q15(g->in_h - 1);
}

/* The four border finders are one scan with axes and direction exchanged (lib §5.2). */
static s32 border(const struct gen *g, s32 line0, s32 line1, s32 pos0, s32 pos1,
		  bool y_axis, bool high)
{
	s32 n = y_axis ? g->ny : g->nx, best = high ? 0x10000 : 0;
	s32 line, pos, mid, step, d = high ? -1 : 1, c, walk;
	bool held = false, hit, v, before1, before2, before3, after1, after2, after3;

	if (line0 >= line1)
		return clamp(best, 0, n - 1);
	mid = (line0 + line1) >> 1;
	for (line = line0; line < line1; line++) {
		step = line <= mid ? 4 : -4;
		pos = high ? pos1 - 1 : pos0;
		while (high ? pos > pos0 : pos < pos1) {
			v = y_axis ? valid(g, line, pos) : valid(g, pos, line);
			if (!v) {
				hit = held;
			} else {
				before1 = y_axis ? valid(g, line, pos - d) : valid(g, pos - d, line);
				before2 = y_axis ? valid(g, line, pos - 2 * d) : valid(g, pos - 2 * d, line);
				before3 = y_axis ? valid(g, line, pos - 3 * d) : valid(g, pos - 3 * d, line);
				after1 = y_axis ? valid(g, line, pos + d) : valid(g, pos + d, line);
				after2 = y_axis ? valid(g, line, pos + 2 * d) : valid(g, pos + 2 * d, line);
				after3 = y_axis ? valid(g, line, pos + 3 * d) : valid(g, pos + 3 * d, line);
				/* max_y checks only X on its three inner nodes. For the normal camera dimensions this differs
				 * only when Y lies outside while X is valid (lib §5.2). */
				if (y_axis && high) {
					s32 p1 = clamp(pos + d, 0, g->ny - 1) * g->nx + clamp(line, 0, g->nx - 1);
					s32 p2 = clamp(pos + 2 * d, 0, g->ny - 1) * g->nx + clamp(line, 0, g->nx - 1);
					s32 p3 = clamp(pos + 3 * d, 0, g->ny - 1) * g->nx + clamp(line, 0, g->nx - 1);
					after1 = g->mx[p1] >= 0 && g->mx[p1] <= Q15(g->in_w - 1);
					after2 = g->mx[p2] >= 0 && g->mx[p2] <= Q15(g->in_w - 1);
					after3 = g->mx[p3] >= 0 && g->mx[p3] <= Q15(g->in_w - 1);
				}
				hit = !before3 && !before2 && !before1 && after1 && after2 && after3;
				c = pos - d;
				walk = line + 1;
				if (hit && (high ? c < n : c > 0)) {
					for (;;) {
						walk += step;
						if (y_axis ? valid(g, walk, c) : valid(g, c, walk)) {
							hit = false;
							break;
						}
						c -= 4 * d;
						if (high ? c >= n : c <= 0)
							break;
					}
				}
			}
			if (hit) {
				if ((!high && best < pos) || (high && pos < best)) {
					best = pos;
					held = true;
					break;
				}
				held = true;
			} else {
				held = false;
			}
			pos += high ? -1 : 1;
		}
	}
	return clamp(best, 0, n - 1);
}

static int find_rect(const struct gen *g, struct crop_rect *r)
{
	s32 d, top, bottom, t, n;

	r->min_x = border(g, g->ny >> 2, (g->ny >> 2) + (g->ny >> 1), 0, g->nx, false, false);
	r->max_x = border(g, g->ny >> 2, (g->ny >> 2) + (g->ny >> 1), 0, g->nx, false, true);
	r->min_y = border(g, r->min_x, r->max_x, 0, g->ny >> 1, true, false);
	r->max_y = border(g, r->min_x, r->max_x, g->ny >> 1, g->ny, true, true);
	d = r->max_y - r->min_y;
	if (d <= 0)
		return CROP_NONE;
	top = r->min_y;
	bottom = r->max_y;
	n = (d + 1) / 2;
	for (t = 0; t < n; t++) {
		s32 a = top * g->nx + r->min_x, b = top * g->nx + r->max_x;
		bool top_ok = g->mx[a] >= 0 && g->mx[a] < Q15(g->in_w) && g->my[a] >= 0 && g->my[a] < Q15(g->in_h) &&
			      g->mx[b] >= 0 && g->mx[b] < Q15(g->in_w) && g->my[b] >= 0 && g->my[b] < Q15(g->in_h);
		a = bottom * g->nx + r->min_x;
		b = bottom * g->nx + r->max_x;
		if (!top_ok) {
			top = r->min_y + t;
		} else if (g->mx[a] >= 0 && g->mx[a] < Q15(g->in_w) && g->my[a] >= 0 && g->my[a] < Q15(g->in_h) &&
			   g->mx[b] >= 0 && g->mx[b] < Q15(g->in_w) && g->my[b] >= 0 && g->my[b] < Q15(g->in_h)) {
			r->min_y = top;
			r->max_y = bottom;
			return GEN_OK;
		} else {
			bottom = r->max_y - t;
		}
	}
	return CROP_NONE;
}

static s32 interp(const s32 *m, s32 nx, s32 qx, s32 qy)
{
	s32 x = qx >> 15, y = qy >> 15, wx = qx & 0x7fff, wy = qy & 0x7fff;
	s32 a = m[y * nx + x], b = m[y * nx + x + 1];
	s32 c = m[(y + 1) * nx + x], d = m[(y + 1) * nx + x + 1];
	s32 p = a + q15_mul(b - a, wx);
	s32 q = c + q15_mul(d - c, wx);

	return p + q15_mul(q - p, wy);
}

int crop_maps(struct gen *g)
{
	struct crop_rect r;
	float sx, sy, fx, fy;
	s32 w, h, i, j, k, qx, qy;
	int e;

	if (!g->c.crop)
		return GEN_OK;
	if (!g->dmx || !g->dmy)
		return 0x232;
	e = find_rect(g, &r);
	if (e != GEN_OK)
		return e;
	if (g->c.crop == 2) {
		w = r.max_x - r.min_x + 1;
		h = r.max_y - r.min_y + 1;
		i = (s32)(((float)h / (float)g->ny) * (float)g->nx);
		if (i < w) {
			i = (w - i) >> 1;
			r.min_x += i;
			r.max_x -= i;
		} else {
			i = (s32)(((float)w / (float)g->nx) * (float)g->ny);
			if (i < h) {
				i = (h - i) >> 1;
				r.min_y += i;
				r.max_y -= i;
			}
		}
	}
	sx = (float)(r.max_x - r.min_x) / (float)g->nx;
	sy = (float)(r.max_y - r.min_y) / (float)g->ny;
	for (j = 0, k = 0; j < g->ny; j++) {
		fy = (float)r.min_y + (float)j * sy;
		qy = q15_of(fy);
		for (i = 0; i < g->nx; i++, k++) {
			fx = (float)r.min_x + (float)i * sx;
			qx = q15_of(fx);
			g->dmx[k] = interp(g->mx, g->nx, qx, qy);
			g->dmy[k] = interp(g->my, g->nx, qx, qy);
		}
	}
	memcpy(g->mx, g->dmx, (u32)(g->nx * g->ny) * 4);
	memcpy(g->my, g->dmy, (u32)(g->nx * g->ny) * 4);
	return GEN_OK;
}
