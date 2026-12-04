/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/* The generator's parts between themselves: the lens, the output layout, the node maps and the engine blocks. */
#ifndef MICROCAM_LDC_GEN_INT_H
#define MICROCAM_LDC_GEN_INT_H

/* the library's return codes (lib §8.3) */
#define LENS_BAD	0x203
#define MODE_BAD	0x204
#define ZOOM_ZERO	0x205
#define DONUT_ZERO	0x206
#define ERP_ZERO	0x207
#define TOO_FEW		0x208
#define SPLIT_NONE	0x21e
#define SPLIT_MANY	0x21f
#define CYL_ZERO	0x222
#define RSC_LAYOUT	0x226
#define OUT_EDGE	0x22d
#define IN_ALIGN	0x22e
#define CROP_NONE	0x23f
#define RSC_SPLIT	0x237
#define EIS_MANY	0x238
#define SPLIT_BAD	0x239
#define ZOOM_MODE	0x244
#define PIXEL_BAD	0x245

/* ---- lens (lens.c) ---- */
#define CURVE_SEGS	4
#define CURVE_TABLE	0x2801
struct curve {
	s32 n;
	s32 knots[CURVE_SEGS];
	float bounds[CURVE_SEGS + 1];
	s32 count[CURVE_SEGS];
	u16 *lut[CURVE_SEGS];
	float slope[CURVE_SEGS];
	u16 table[CURVE_TABLE];
};

struct lens {
	s32 calib_w, calib_h;
	float scale, c3, c4, c5, c6;
	struct curve curve[2];
	s32 xc, yc;		/* the centre on the calibration image */
	float inv_scale, r;
	s32 q_scale, m, q_inv_scale, q_c4, q_c5, q_r, q_c6, q_c3, q_one;
	float k;		/* the focal factor */
	float distort, fc;
	struct lens *steps;	/* calib_type 3: parsed zoom positions */
	s32 nsteps;
	u8 *file[3];		/* the calibration files, read before the floating point */
	u32 file_size[3];
};

void lens_load(struct lens *l, const struct gen_cfg *c, const char *folder);
void lens_unload(struct lens *l);
int lens_init(struct lens *l, const struct gen_cfg *c);
void lens_point(const struct lens *l, s32 qxc, s32 qyc, const s32 *ray, s32 *uv, s32 kind);
s32 lens_curve_radius(const struct lens *l, float s, bool front);

/* ---- the generator's state for one view ---- */
struct rect { s32 w, h, x, y, hw, hh; };

struct tile {
	s32 x0, y0, x1, y1, w, h;	/* node range, inclusive, and its size in nodes */
	s32 bx, by, bw, bh;		/* the input bounding box */
	s32 yshift;
};

#define TILES_MAX	650
#define COLS		42
#define ROWS		32

struct split {
	s32 out_w, out_h, nx, ny;
	s32 grid_w, grid_h;
	s32 lines;		/* the input line buffer's height: 16 << hw_mode */
	s32 xbits, ybits;
	s32 hw_mode, in_limit;	/* the box width a block may read: 2048 >> hw_mode */
	s32 in_w, in_h;
	s32 bands;		/* the first number of bands tried */
	s32 mode;
};

struct gen {
	struct gen_cfg c;	/* the configuration, its pan, tilt, rotate, zoom as clamped */
	s32 view, pan, tilt, rotate;
	float zoom, zoom_h, zoom_v, fc;
	s32 r_in, r_out, th_start, th_end;
	s32 out_rot, distort;
	float fov_h, fov_v;
	s32 fov_out;
	s32 rsc[4];
	u32 m33[9];
	struct rect s, v;	/* the screen and the view inside it */
	s32 cx, cy;		/* the view's principal point: its centre less the output offset */
	s32 in_w, in_h;
	s32 calib_w, calib_h;
	s32 rx, ry;		/* Q15 calibration-to-input factors */
	s32 grid_w, grid_h, nx, ny;
	s32 col0, row0;		/* RSC / perspective: the view's first node */
	s32 map_w, map_h, map_nx, map_ny;
	s32 rot, flip;		/* the effective output rotation and the table's flip code */
	float pf;
	struct lens lens;
	struct split sp;
	s32 *mx, *my;		/* the node maps: input positions, Q15 */
	u32 cap;		/* the nodes the maps hold */
	s32 zl_rot;		/* zoom lens: the output's turn when the generator was opened */
	s32 *dmx, *dmy;		/* RSC: the displacement maps over the map grid (float bits) */
	struct tile *tiles;
	u32 ntiles;
	s32 (*dx)[COLS], (*dy)[COLS];	/* a block's displacements while its record is written */
	u32 state;
};

/* model.c */
int model_layout(struct gen *g);
int model_params(struct gen *g, struct gen_cfg *c);
int model_maps(struct gen *g);
int gen_setup(struct gen *g, struct gen_cfg *c);
int gen_compute(struct gen *g, struct gen_cfg *c);

/* crop.c */
int crop_maps(struct gen *g);

/* tile.c */
void split_setup(struct gen *g);
int split_run(struct gen *g);
int table_write(struct gen *g, u8 *t, u32 size);

#endif
