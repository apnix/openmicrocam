// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * One view's generator: opened from the view's configuration (the ranges clamped, the lens loaded, the output laid
 * out), then asked for a table for the view's current pan, tilt, rotate and zoom (lib §1.5).
 * Unlike the vendor's library it keeps no 7 MB tile array: a block's 42 × 32 samples are taken from the node maps
 * when its table record is written.
 */
#include "gen.h"
#include "int.h"

/* a file as a source (the text configuration's folder, or the JSON's empty one: "/name") */
static void load(struct lens *l, int k, const char *folder, const char *name)
{
	char path[GEN_PATH + 32];
	u32 n;

	n = strlen(folder);
	if (n > GEN_PATH - 1)
		n = GEN_PATH - 1;
	memcpy(path, folder, n);
	path[n] = '/';
	strcpy(path + n + 1, name);
	l->file[k] = gen_read_file(path, &l->file_size[k]);
}

/* the files a calibration is read from, read before any floating point (lib §9.2) */
void lens_load(struct lens *l, const struct gen_cfg *c, const char *folder)
{
	if (c->calib_type == 3 && c->calib && c->calib_size >= 4) {
		s32 z;

		memcpy(&z, c->calib, 4);
		if (z > 0 && (u32)z <= (c->calib_size - 4) / 36 &&
		    (u32)z <= 0xffffffffu / (u32)sizeof(struct lens)) {
			l->steps = gen_alloc((u32)z * sizeof(struct lens));
			if (l->steps)
				l->nsteps = z;
		}
	} else if (c->calib_type == 1 && !c->calib) {
		load(l, 0, folder, "CalibPoly_new.bin");
	} else if (c->calib_type != 1 && c->calib_type != 2 && c->calib_type != 3) {
		load(l, 0, folder, "Cali_LDCpoly.bin");
		load(l, 1, folder, "trdu0to180.bin");
		load(l, 2, folder, "trdu180to220.bin");
	}
}

void lens_unload(struct lens *l)
{
	int k;

	for (k = 0; k < 3; k++) {
		gen_free(l->file[k]);
		l->file[k] = NULL;
	}
}

/* the node grid over the whole output, as grid_set counts a view's (model.c) */
static u32 screen_nodes(const struct gen_cfg *c)
{
	u32 gw = (u32)c->grid_w, gh = (u32)c->grid_h;

	if (c->grid_w <= 0 || c->grid_h <= 0 || c->out_w <= 0 || c->out_h <= 0)
		return 0;
	return (((((u32)c->out_w + gw - 1) & -gw) + gw) / gw) * (((((u32)c->out_h + gh - 1) & -gh) + gh) / gh);
}

struct gen *gen_open(struct gen_cfg *c, int *err)
{
	struct gen *g;
	u32 n;
	int r;

	g = gen_alloc(sizeof(*g));
	if (!g) {
		*err = 0x21c;
		return NULL;
	}
	lens_load(&g->lens, c, c->path[0]);
	gen_fpu(1);
	r = gen_setup(g, c);
	gen_fpu(0);
	lens_unload(&g->lens);
	if (r != GEN_OK) {
		gen_close(g);
		*err = r;
		return NULL;
	}
	/* room for the whole output's grid too: a later view (RSC's region, a slice) may lay out more nodes than the
	 * view the generator was opened for, and the maps are not grown inside the floating-point part */
	n = (u32)(g->nx * g->ny);
	if (n < screen_nodes(c))
		n = screen_nodes(c);
	g->cap = n;
	g->mx = gen_alloc(n * 4);
	g->my = gen_alloc(n * 4);
	if (c->crop) {
		g->dmx = gen_alloc(n * 4);
		g->dmy = gen_alloc(n * 4);
	}
	g->tiles = gen_alloc(TILES_MAX * sizeof(struct tile));
	g->dx = gen_alloc(2 * ROWS * COLS * sizeof(s32));
	g->dy = g->dx ? g->dx + ROWS : NULL;
	if (!g->mx || !g->my || (c->crop && (!g->dmx || !g->dmy)) || !g->tiles || !g->dx) {
		gen_close(g);
		*err = 0x21c;
		return NULL;
	}
	*err = GEN_OK;
	return g;
}

void gen_close(struct gen *g)
{
	if (!g)
		return;
	gen_free(g->mx);
	gen_free(g->my);
	gen_free(g->dmx);
	gen_free(g->dmy);
	gen_free(g->lens.steps);
	gen_free(g->tiles);
	gen_free(g->dx);
	gen_free(g);
}

int gen_table(struct gen *g, struct gen_cfg *c, u8 **table, u32 *size)
{
	u32 n;
	u8 *t;
	int r;

	if (g->state != 2)
		return 0x218;
	g->state = 0;
	gen_fpu(1);
	r = gen_compute(g, c);
	gen_fpu(0);
	if (r != GEN_OK)
		return r;
	n = TABLE_HEAD + g->ntiles * TABLE_BLOCK;
	t = gen_alloc(n);
	if (!t)
		return 0x21c;
	r = table_write(g, t, n);
	if (r != GEN_OK) {
		gen_free(t);
		return r;
	}
	g->state = 2;
	*table = t;
	*size = n;
	return GEN_OK;
}

#ifndef __KERNEL__
#include <stdio.h>
void gen_dump_maps(struct gen *g, FILE *f)
{
	fwrite(g->mx, 4, (size_t)(g->nx * g->ny), f);
	fwrite(g->my, 4, (size_t)(g->nx * g->ny), f);
}
#endif
