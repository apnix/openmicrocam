/* The generator of microcam_ldc on this computer: a view's JSON in, its table out, for ldcgencompare.py.
 * usage: ldcgen <json file> <table out> [calibration file]   (prints the result code)
 *        ldcgen blend <w> <h> <stride> <from> <to> <frame file>   (the overlap weights, then the frame mixed in
 *        place, written over the frame file: weights first)
 *        ldcgen text <text file>   (the text options read: the result and every field, in TEXT_FIELDS' order)
 *        ldcgen front <configuration file> <table prefix> [calibration file]   (the configuration's form and views,
 *        each view's table made as the module makes it, into <prefix><view>.bin: prints the form, the count and
 *        each view's result) */
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include "../../../kmods/microcam-ldc/gen/gen.h"
struct gen;
void gen_dump_maps(struct gen *g, FILE *f);

void *gen_alloc(u32 size) { return calloc(1, size ? size : 1); }
void gen_free(void *p) { free(p); }
void gen_log(const char *fmt, ...) { }
void gen_fpu(int on) { (void)on; }

static u8 *slurp(const char *path, u32 *size)
{
	FILE *f = fopen(path, "rb");
	u8 *b;
	long n;

	if (!f)
		return NULL;
	fseek(f, 0, SEEK_END);
	n = ftell(f);
	fseek(f, 0, SEEK_SET);
	b = calloc(1, n + 1);
	if (fread(b, 1, n, f) != (size_t)n)
		n = 0;
	fclose(f);
	*size = n;
	return b;
}

u8 *gen_read_file(const char *path, u32 *size)
{
	return slurp(path, size);
}

bool blend_weights(u8 *a, u32 w, u32 h);
u32 blend_weights_size(u32 w, u32 h);
void blend_frame(u8 *y, u8 *uv, u32 stride, u32 from, u32 to, u32 w, u32 h, const u8 *a);

/* the frame file: luma rows then chroma rows, `stride` bytes each */
static int blend_main(char **argv)
{
	u32 w = atoi(argv[2]), h = atoi(argv[3]), stride = atoi(argv[4]), n, ws;
	u8 *f = slurp(argv[7], &n), *a;
	FILE *o;

	ws = blend_weights_size(w, h);
	a = calloc(1, ws);
	if (!f || !blend_weights(a, w, h)) {
		printf("weights refused\n");
		return 0;
	}
	blend_frame(f, f + n / 3 * 2, stride, atoi(argv[5]), atoi(argv[6]), w, h, a);
	o = fopen(argv[7], "wb");
	fwrite(a, 1, ws - 1, o);
	fwrite(f, 1, n, o);
	fclose(o);
	printf("blend ok\n");
	return 0;
}

/* the fields the text options set, in the order ldcgencompare.py's TEXT_FIELDS lists them */
static int text_main(char **argv)
{
	static struct gen_cfg c;
	u32 n, i;
	char *t = (char *)slurp(argv[2], &n), *pad = calloc(1, n + GEN_TEXT_PAD);
	int r;

	memcpy(pad, t, n);
	r = cfg_text(pad, n, &c);
	{
		const s32 g[] = { c.mode, c.in_w, c.in_h, c.out_w, c.out_h, c.xc, c.yc, c.radius, c.grid_w, c.grid_h,
			c.pan_lo, c.pan_hi, c.tilt_lo, c.tilt_hi, c.zoom_lo, c.zoom_hi, c.rot_lo, c.rot_hi, c.rad_lo,
			c.rad_hi, c.hw_mode, c.xc_off, c.yc_off, c.frames, c.eis_split, c.table_w, c.xbits, c.ybits,
			c.fov_out, c.map_w, c.map_h, c.square[0], c.square[1], c.square[2], c.square[3], c.stereo[0],
			c.stereo[1], c.stereo[2], c.stereo[3], c.stereo[4], c.stereo[5], c.stereo[6], c.blend_pct,
			c.off_x, c.off_y, c.x_ratio, c.y_ratio, c.calib_type, c.crop };

		printf("%#x", r);
		for (i = 0; i < ARRAY_LEN(g); i++)
			printf(" %d", g[i]);
		for (i = 0; i < 9; i++)
			printf(" %u:%s", c.path_len[i], c.path[i]);
		printf("\n");
	}
	return 0;
}

/* the module's way from a configuration buffer to its tables (ldc_chn.c tables_build, view_table) */
static int front_main(int argc, char **argv)
{
	static struct gen_views v;
	u32 n, csize = 0, i, size;
	char *cfg = (char *)slurp(argv[2], &n), *pad = calloc(1, n + 1 + GEN_TEXT_PAD), name[600];
	u8 *calib = argc > 4 ? slurp(argv[4], &csize) : NULL, *t;
	struct gen *g;
	bool one;
	int r;

	u32 strips = getenv("LDC_STRIPS") ? atoi(getenv("LDC_STRIPS")) : 0;

	memcpy(pad, cfg, n);
	cfg_read(pad, n, &v);
	v.base.calib = v.kind != CFG_FILE ? calib : NULL;
	v.base.calib_size = v.kind != CFG_FILE ? csize : 0;
	/* LDC_STRIPS=S: an RSC configuration of one view as DIS lays it out, S strips (ldc_chn.c dis_views) */
	if (strips && v.kind != CFG_MULTI && v.base.mode == 9) {
		v.n = strips;
		for (i = 0; i < v.n; i++)
			cfg_view(&v, i);
		if (cfg_strips(v.v, strips))
			v.n = 0;
	} else {
		strips = 0;
	}
	printf("form %u views %u", v.kind, v.n);
	for (i = 0; i < v.n; i++) {
		one = v.kind != CFG_MULTI;
		if ((one ? v.base.mode : v.v[i].mode) < 0 || (one ? v.base.mode : v.v[i].mode) > 11) {
			printf(" | refused");
			continue;
		}
		if (!one) {
			v.v[i].calib = calib;
			v.v[i].calib_size = csize;
		}
		g = gen_open(one ? &v.base : &v.v[i], &r);
		if (!g) {
			printf(" | open %#x", r);
			continue;
		}
		if (one && !strips)
			cfg_view(&v, i);
		r = gen_table(g, &v.v[i], &t, &size);
		gen_close(g);
		if (r != GEN_OK) {
			printf(" | table %#x", r);
			continue;
		}
		if (*(s16 *)t != v.v[i].mode || *(u32 *)(t + 0x20) >= 100 || *(u16 *)(t + 0x38) != (u16)v.v[i].in_w ||
		    *(u16 *)(t + 0x3a) != (u16)v.v[i].in_h) {
			printf(" | check");
			gen_free(t);
			continue;
		}
		printf(" | %u", size);
		snprintf(name, sizeof(name), "%s%u.bin", argv[3], i);
		{
			FILE *f = fopen(name, "wb");

			fwrite(t, 1, size, f);
			fclose(f);
		}
		gen_free(t);
	}
	printf("\n");
	return 0;
}

int main(int argc, char **argv)
{
	static struct gen_cfg c;
	struct json *j;
	struct gen *g;
	u32 size, n;
	char *text;
	u8 *t;
	int r;

	if (argc == 8 && !strcmp(argv[1], "blend"))
		return blend_main(argv);
	if (argc == 3 && !strcmp(argv[1], "text"))
		return text_main(argv);
	if (argc >= 4 && !strcmp(argv[1], "front"))
		return front_main(argc, argv);
	if (argc < 3)
		return 2;
	text = (char *)slurp(argv[1], &n);
	j = json_parse(text);
	if (!j || cfg_from_json(json_item(j, 0), &c)) {
		printf("parse -1\n");
		return 0;
	}
	c.out_x = c.out_y = 0;
	if (argc > 3)
		c.calib = slurp(argv[3], &c.calib_size);
	g = gen_open(&c, &r);
	if (!g) {
		printf("open %#x\n", r);
		return 0;
	}
	r = gen_table(g, &c, &t, &size);
	if (getenv("LDC_MAPS")) {
		FILE *f = fopen(getenv("LDC_MAPS"), "wb");
		struct { int dummy; } *unused = 0;
		(void)unused;
		gen_dump_maps(g, f);
		fclose(f);
	}
	printf("table %#x %u\n", r, r == GEN_OK ? size : 0);
	if (r == GEN_OK) {
		FILE *f = fopen(argv[2], "wb");
		fwrite(t, 1, size, f);
		fclose(f);
	}
	return 0;
}
