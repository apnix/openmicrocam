// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_ldc: channels — their attribute and configuration, the tables built from it, the two table slots frames
 * pick from (spec §4, §5). Unlike the vendor's module a channel keeps its configuration and calibration in kernel
 * memory and its generators' maps in vmalloc memory, not in the media heap: of that heap it takes only the tables
 * the engine reads (the vendor's takes about 7 MB more per channel, `ldc-lib-workbuf`).
 */
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/uaccess.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <asm/neon.h>
#include "ldc.h"

/* ---- the generator's host (gen/gen.h) ---- */

void *gen_alloc(u32 size)
{
	return vzalloc(size ? size : 1);
}

void gen_free(void *p)
{
	vfree(p);
}

void gen_fpu(int on)
{
	if (on)
		kernel_neon_begin();
	else
		kernel_neon_end();
}

void gen_log(const char *fmt, ...)
{
}

/* a calibration or map file the text configuration names, read from the kernel */
u8 *gen_read_file(const char *path, u32 *size)
{
	struct file *f = filp_open(path, O_RDONLY, 0);
	loff_t n;
	u8 *b;

	if (IS_ERR(f))
		return NULL;
	n = i_size_read(file_inode(f));
	b = n > 0 && n < (64 << 20) ? vzalloc(n + 1) : NULL;
	if (b && kernel_read(f, b, n, &(loff_t){ 0 }) != n) {
		vfree(b);
		b = NULL;
	}
	filp_close(f, NULL);
	if (b)
		*size = (u32)n;
	return b;
}

/* ---- the channel's media-heap buffers ---- */

int mem_alloc(struct ldc_chn *c, const char *name, u32 size, struct mem *m)
{
	if (mi_sys_PrivateDevChnHeapAlloc(dev0.sys, c->id, NULL, name, size, &m->pa, 0))
		return E_NOMEM;
	m->va = mi_sys_Vmap(m->pa, size, 1);
	if (!m->va) {
		mi_sys_PrivateDevChnHeapFree(dev0.sys, c->id, m->pa);
		m->pa = 0;
		return E_NOMEM;
	}
	m->size = size;
	return 0;
}

void mem_free(struct ldc_chn *c, struct mem *m)
{
	if (m->va)
		mi_sys_UnVmap(m->va);
	if (m->pa)
		mi_sys_PrivateDevChnHeapFree(dev0.sys, c->id, m->pa);
	memset(m, 0, sizeof(*m));
}

static void kmem_free(struct mem *m)
{
	vfree(m->va);
	memset(m, 0, sizeof(*m));
}

/* a buffer the caller gave by pointer: user memory from the ioctls, kernel memory from the exports */
static int copy_in(struct mem *m, u32 ptr, u32 size, bool user, u32 extra)
{
	m->va = vzalloc(size + extra);
	if (!m->va)
		return E_NOMEM;
	m->size = size;
	if (user) {
		if (copy_from_user(m->va, (const void __user *)(uintptr_t)ptr, size)) {
			kmem_free(m);
			return E_PARAM;
		}
	} else {
		memcpy(m->va, (const void *)(uintptr_t)ptr, size);
	}
	return 0;
}

/* ---- the slots (spec §5.4) ---- */

void slot_release(struct ldc_chn *c, struct slot *s)
{
	u32 v;

	for (v = 0; v < VIEWS; v++)
		mem_free(c, &s->view[v]);
	memset(s, 0, sizeof(*s));
}

struct slot *slot_newest(struct ldc_chn *c)
{
	if (c->slot[1].state)
		return &c->slot[1];
	return c->slot[0].state ? &c->slot[0] : NULL;
}

/* each table into the slot entry of its view id; a table without a physical address is copied into the heap */
static int slot_fill(struct ldc_chn *c, struct slot *s, struct mem *t, u32 n)
{
	struct mem m;
	u32 i, view;
	int r;

	for (i = 0; i < n; i++) {
		if (!t[i].va || !t[i].size) {
			r = E_PARAM;
			goto fail;
		}
		if (!t[i].pa) {
			r = mem_alloc(c, "ldc-loadbin", t[i].size, &m);
			if (r)
				goto fail;
			memcpy(m.va, t[i].va, t[i].size);
		} else {
			m = t[i];
			memset(&t[i], 0, sizeof(t[i]));
		}
		mi_sys_VFlushInvCache(m.va, m.size);
		view = *(u8 *)((u8 *)m.va + 0x20);
		if (view >= VIEWS) {
			mem_free(c, &m);
			r = E_PARAM;
			goto fail;
		}
		mem_free(c, &s->view[view]);
		s->view[view] = m;
	}
	for (i = 0, s->count = 0; i < n; i++)
		if (s->view[i].pa)
			s->count++;
	return 0;
fail:
	slot_release(c, s);
	return r;
}

/* the tables as the channel's next set: into a free slot (B first), or, for the per-frame DIS tables, over the
 * newest set in place; BUSY while frames still hold the slots (spec §5.4) */
int views_install(struct ldc_chn *c, struct mem *t, u32 n, bool in_place)
{
	struct slot *a = &c->slot[0], *b = &c->slot[1], *target = NULL, *old = NULL, *cand;
	int r;

	mutex_lock(&c->slot_lock);
	if (!in_place) {
		if (!b->state)
			target = b;
		else if (!a->state)
			target = a;
		if (!target) {
			r = E_BUSY;
			goto out;
		}
		old = target == b ? (a->state == 2 ? a : NULL) : (b->state == 2 ? b : NULL);
		if (target->refs) {
			slot_release(c, target);
			r = E_BUSY;
			goto out;
		}
		if (old && !old->refs) {
			slot_release(c, old);
			slot_release(c, target);
			r = E_BUSY;
			goto out;
		}
		r = slot_fill(c, target, t, n);
		if (!r)
			target->state = 2;
		goto out;
	}
	cand = b->state == 0 || b->state == 1 ? b : a->state == 0 || a->state == 1 ? a : NULL;
	old = b->state == 2 ? b : a->state == 2 ? a : NULL;
	if (old && (!cand || cand->state == 0)) {
		target = old;
	} else if (cand && cand->state == 0) {
		target = cand;
	} else if (cand && (!old || old->refs)) {
		target = cand;
	} else if (cand) {
		slot_release(c, old);
		slot_release(c, cand);
		r = E_BUSY;
		goto out;
	} else {
		r = E_BUSY;
		goto out;
	}
	r = slot_fill(c, target, t, n);
	if (!r && target->state == 0)
		target->state = 2;
out:
	mutex_unlock(&c->slot_lock);
	return r;
}

static int install_retry(struct ldc_chn *c, struct mem *t, u32 n)
{
	int r, i;

	for (i = 0; i < 100; i++) {
		r = views_install(c, t, n, false);
		if (r != E_BUSY)
			return r;
		msleep(2);
	}
	return r;
}

/* ---- the tables from the configuration (spec §5.3) ---- */

/* a container of ready tables: records {magic 0x66666666, type, size, count, index} + one view table each */
static int dbin_tables(struct ldc_chn *c, const u8 *buf, u32 size, struct mem *t, u32 *n)
{
	u32 off = 0, k, count, len, v;
	const u8 *rec;

	if (size < 0x10 || *(const u32 *)buf != 0x66666666)
		return E_FAILED;
	count = *(const u16 *)(buf + 0xc);
	if (count > VIEWS)
		return E_FAILED;
	for (k = 0; k < count; k++) {
		if (off + 0x10 > size || *(const u32 *)(buf + off) != 0x66666666 || *(const u16 *)(buf + off + 0xc) > VIEWS)
			return E_FAILED;
		off += 0x10 + *(const u32 *)(buf + off + 8);
	}
	/* the stock module sizes its copy one byte past the caller's buffer: it takes the records ending there too */
	if (off != size && off != size + 1)
		return E_FAILED;
	for (v = 0; v < count; v++) {
		for (k = 0, off = 0; k < count; k++, off += 0x10 + len) {
			rec = buf + off;
			len = *(const u32 *)(rec + 8);
			if (*(const u32 *)(rec + 4) == 0 && len && len > 0x20 && *(const u32 *)(rec + 0x30) == v)
				break;
		}
		if (k == count)
			return E_FAILED;
		if (mem_alloc(c, "ldc-loadbin", len, &t[v]))
			return E_NOMEM;
		memcpy(t[v].va, rec + 0x10, len);
	}
	*n = count;
	return 0;
}

/* the fields a view's next table may change without its generator being built again: all but the view's own
 * position (pan, tilt, rotate, zoom, ring, turn, region and matrix), which the configuration keeps after them */
static bool same_setup(const struct gen_cfg *a, const struct gen_cfg *b)
{
	return !memcmp(a, b, offsetof(struct gen_cfg, view)) && !memcmp(a->path, b->path, sizeof(a->path)) &&
	       a->calib_size == b->calib_size &&
	       (!a->calib_size || (a->calib && b->calib && !memcmp(a->calib, b->calib, a->calib_size)));
}

static void gens_close(struct ldc_chn *c)
{
	u32 v;

	for (v = 0; v < GEN_VIEWS; v++) {
		gen_close(c->gen[v]);
		c->gen[v] = NULL;
	}
}

/* a view's table: the generator built (or kept), the table made and checked, then copied into the media heap.
 * A view of a one-view configuration (`one`) has its generator built from the configuration's base, then is made
 * from the base as the set-up left it (stack §5.3). */
static int view_table(struct ldc_chn *c, struct gen_views *one, struct gen_cfg *cfg, u32 v, bool keep, struct mem *t)
{
	u8 *tab;
	u32 size;
	int r, e;

	if ((one ? one->base.mode : cfg->mode) > 11 || (one ? one->base.mode : cfg->mode) < 0)
		return E_FAILED;
	if (!keep || !c->gen[v]) {
		gen_close(c->gen[v]);
		c->gen[v] = gen_open(one ? &one->base : cfg, &e);
		if (!c->gen[v])
			return E_FAILED;
	}
	if (one)
		cfg_view(one, v);
	r = gen_table(c->gen[v], cfg, &tab, &size);
	if (r != GEN_OK)
		return E_FAILED;
	if (*(s16 *)tab != cfg->mode || *(u32 *)(tab + 0x20) >= VIEWS ||
	    *(u16 *)(tab + 0x38) != (u16)cfg->in_w || *(u16 *)(tab + 0x3a) != (u16)cfg->in_h) {
		gen_free(tab);
		return E_FAILED;
	}
	r = mem_alloc(c, "ldc-loadbin", size, t);
	if (!r)
		memcpy(t->va, tab, size);
	gen_free(tab);
	return r;
}

/* DIS uses the first configuration's raster and makes one RSC view per user slice. Its matrix changes only through
 * the channel setters, so the tables are rebuilt here with the attribute. */
static int dis_views(struct ldc_chn *c, struct gen_views *v)
{
	struct gen_cfg *base;
	u32 i;
	int r = 0;

	if (c->attr.mode != MODE_DIS)
		return 0;
	if (!v->n || c->attr.slices < 1 || c->attr.slices > GEN_VIEWS)
		return E_PARAM;
	base = gen_alloc(sizeof(*base));
	if (!base)
		return E_NOMEM;
	*base = v->v[0];
	for (i = 0; i < c->attr.slices; i++) {
		v->v[i] = *base;
		v->v[i].mode = 9;
		v->v[i].view = i;
		v->v[i].zoom = 135.0f;
		v->v[i].eis_split = 0;
		v->v[i].map_w = base->map_w ? base->map_w : base->out_w;
		v->v[i].map_h = base->map_h ? base->map_h : base->out_h;
		if (c->attr.matrix_on) {
			memcpy(v->v[i].m33, c->attr.matrix, sizeof(c->attr.matrix));
		} else {
			memset(v->v[i].m33, 0, sizeof(v->v[i].m33));
			v->v[i].m33[0] = v->v[i].m33[4] = 1 << 14;
		}
	}
	if (cfg_strips(v->v, c->attr.slices))
		r = E_PARAM;	/* more strips than the output has rows for */
	v->n = c->attr.slices;
	v->kind = CFG_MULTI;
	gen_free(base);
	return r;
}

/* the configuration in c->config (with its NUL) and the calibration in c->calib to tables, installed */
static int tables_build(struct ldc_chn *c)
{
	struct gen_views *nv;
	struct mem *t;
	u32 n = 0, v;
	bool keep, one;
	int r;

	if (!c->config.va)
		return E_FAILED;
	nv = vzalloc(sizeof(*nv));
	t = vzalloc(VIEWS * sizeof(*t));
	if (!nv || !t) {
		vfree(nv);
		vfree(t);
		return E_NOMEM;
	}
	cfg_read(c->config.va, c->config.size, nv);
	r = nv->kind != CFG_NONE ? dis_views(c, nv) : 0;
	if (r)
		goto done;
	if (nv->kind != CFG_NONE && c->attr.info == 0 && c->mapx.va) {
		pr_err("ldc: channel %u: a displacement map needs map type 1, the map left unused\n", c->id);
		nv->kind = CFG_NONE;
	}
	/* a mode that counts no view: map2bin and perspective pass the stock module's set-up, so the channel is made
	 * with no table (map2bin seen on the camera 2026-11-22; perspective inferred from the same view count); the
	 * stitch modes and unknown ones fail its set-up */
	if (nv->kind != CFG_NONE && nv->kind != CFG_MULTI && !nv->n && nv->v[0].mode != 13 && nv->v[0].mode != 15) {
		r = E_FAILED;
		goto done;
	}
	if (nv->kind != CFG_NONE && nv->kind != CFG_MULTI && !nv->n) {
		gens_close(c);
		vfree(c->views);
		c->views = nv;
		c->dbin = false;
		vfree(t);
		return 0;
	}
	if (nv->kind != CFG_NONE) {
		/* a text file's views get no calibration: the stock parser clears the field that would hold it */
		for (v = 0; v < nv->n && nv->kind != CFG_FILE; v++) {
			nv->v[v].calib = c->calib.va;
			nv->v[v].calib_size = c->calib.size;
		}
		one = nv->kind == CFG_JSON || nv->kind == CFG_TEXT || nv->kind == CFG_FILE;
		if (one) {
			nv->base.calib = nv->kind != CFG_FILE ? c->calib.va : NULL;
			nv->base.calib_size = nv->kind != CFG_FILE ? c->calib.size : 0;
		}
		for (v = 0, r = 0; v < nv->n && !r; v++) {
			if (one)
				keep = !c->dbin && c->views && v < c->views->n && c->views->kind == nv->kind &&
				       same_setup(&c->views->base, &nv->base);
			else
				keep = !c->dbin && c->views && v < c->views->n &&
				       same_setup(&c->views->v[v], &nv->v[v]);
			if (keep && c->views->kind == CFG_MULTI && nv->kind == CFG_MULTI && !nv->update[v])
				nv->v[v] = c->views->v[v];
			r = view_table(c, one ? nv : NULL, &nv->v[v], v, keep, &t[v]);
		}
		n = nv->n;
		if (!r) {
			for (v = n; v < GEN_VIEWS; v++) {
				gen_close(c->gen[v]);
				c->gen[v] = NULL;
			}
			vfree(c->views);
			c->views = nv;
			nv = NULL;
			c->dbin = false;
		}
	} else {
		gens_close(c);
		vfree(c->views);
		c->views = NULL;
		r = dbin_tables(c, c->config.va, c->config.size, t, &n);
		c->dbin = !r;
	}
	if (!r)
		r = install_retry(c, t, n);
done:
	for (v = 0; v < VIEWS; v++)
		if (t[v].va)
			mem_free(c, &t[v]);
	vfree(t);
	vfree(nv);
	return r;
}

/* the configuration and map data of an attribute or a parameter (spec §4.1 steps 3–5) */
static int config_take(struct ldc_chn *c, u32 config, u32 csize, u32 info, const u32 *map, bool user)
{
	struct mem cfg = { }, cal = { }, mx = { }, my = { };
	struct mem old_cfg, old_cal, old_mx, old_my;
	int r = 0;

	if (config && csize)
		r = copy_in(&cfg, config, csize, user, 1 + GEN_TEXT_PAD);
	if (!r && info == 1 && map[0] && map[1])
		r = copy_in(&cal, map[0], map[1], user, 0);
	if (!r && info == 0 && map[0] && map[2])
		r = copy_in(&mx, map[0], map[2], user, 0);
	if (!r && info == 0 && map[1] && map[3])
		r = copy_in(&my, map[1], map[3], user, 0);
	if (r)
		goto fail;
	old_cfg = c->config;
	old_cal = c->calib;
	old_mx = c->mapx;
	old_my = c->mapy;
	c->config = cfg;
	c->calib = cal;
	c->mapx = mx;
	c->mapy = my;
	c->t_init = now_us();
	r = tables_build(c);
	c->t_init = now_us() - c->t_init;
	if (!r) {
		kmem_free(&old_cfg);
		kmem_free(&old_cal);
		kmem_free(&old_mx);
		kmem_free(&old_my);
	} else {
		kmem_free(&c->config);
		kmem_free(&c->calib);
		kmem_free(&c->mapx);
		kmem_free(&c->mapy);
		c->config = old_cfg;
		c->calib = old_cal;
		c->mapx = old_mx;
		c->mapy = old_my;
	}
	return r;
fail:
	kmem_free(&cfg);
	kmem_free(&cal);
	kmem_free(&mx);
	kmem_free(&my);
	return r;
}

/* ---- the calls ---- */

static struct ldc_chn *find(u32 dev, u32 chn, int *err)
{
	if (dev != 0 || !dev0.created) {
		*err = E_DEV;
		return NULL;
	}
	if (chn >= CHNS || !dev0.chns[chn]) {
		*err = E_PARAM;
		return NULL;
	}
	return dev0.chns[chn];
}

static int set_attr(struct ldc_chn *c, struct u_attr *a, bool user)
{
	struct u_attr old = c->attr;
	int r;

	c->eis_hard = false;
	if (a->info > 1) {
		pr_err("ldc: channel %u: map type %u unknown\n", c->id, a->info);
		return E_PARAM;
	}
	if (a->mode == MODE_DIS && (a->slices < 1 || a->slices > 100))
		return E_PARAM;
	if (a->mode == MODE_LUT) {
		c->attr = *a;
		return 0;
	}
	c->attr = *a;
	r = config_take(c, a->config, a->config_size, a->info, a->map, user);
	if (r) {
		c->attr = old;
		return r;
	}
	c->attr.config = c->attr.config_size = 0;
	memset(c->attr.map, 0, sizeof(c->attr.map));
	return 0;
}

int chn_create(u32 dev, u32 chn, struct u_attr *a, bool user)
{
	struct ldc_chn *c;
	int r;

	if (dev != 0 || !dev0.created)
		return E_DEV;
	if (chn >= CHNS)
		return E_PARAM;
	c = dev0.chns[chn];
	if (!c) {
		c = kzalloc(sizeof(*c), GFP_KERNEL);
		if (!c)
			return E_NOMEM;
		c->id = chn;
		init_rwsem(&c->lock);
		mutex_init(&c->slot_lock);
		atomic_set(&c->in_flight, 0);
		if (MHAL_LDC_CreateInstance(dev0.hal, &c->inst)) {
			kfree(c);
			return E_FAILED;
		}
		dev0.chns[chn] = c;
	} else {
		pr_warn("ldc: channel %u exists already\n", chn);
	}
	down_write(&c->lock);
	r = set_attr(c, a, user);
	up_write(&c->lock);
	if (r)
		chn_destroy(dev, chn);
	return r;
}

int chn_destroy(u32 dev, u32 chn)
{
	struct ldc_chn *c;
	int r, i;

	c = find(dev, chn, &r);
	if (!c)
		return r;
	if (c->status == 1)
		chn_stop(dev, chn);
	for (i = 0; i < 600 && atomic_read(&c->in_flight); i++)
		msleep(5);
	if (MHAL_LDC_DestroyInstance(c->inst))
		pr_err("ldc: channel %u: mhal kept its instance\n", chn);
	gens_close(c);
	vfree(c->views);
	slot_release(c, &c->slot[0]);
	slot_release(c, &c->slot[1]);
	kmem_free(&c->config);
	kmem_free(&c->calib);
	kmem_free(&c->mapx);
	kmem_free(&c->mapy);
	mem_free(c, &c->loop_frame);
	vfree(c->weights);
	dev0.chns[chn] = NULL;
	kfree(c);
	return 0;
}

int chn_start(u32 dev, u32 chn)
{
	/* the buffers the engine reads and writes: rows aligned to 32 (input) and 16 (output) bytes, luma 2, chroma 1 */
	struct ext_conf in = { 0x20, 2, 1, 0 }, out = { 0x10, 2, 1, 1 };
	struct ldc_chn *c;

	if (dev != 0 || !dev0.created)
		return E_DEV;
	c = chn < CHNS ? dev0.chns[chn] : NULL;
	if (!c)
		return E_PARAM;
	if (c->status == 1) {
		pr_warn("ldc: channel %u runs already\n", chn);
		return 0;
	}
	down_write(&c->lock);
	c->status = 1;
	up_write(&c->lock);
	mi_sys_EnableInputPort(dev0.sys, chn, 0, 0);
	mi_sys_EnableOutputPort(dev0.sys, chn, 0, 0);
	mi_sys_EnableChannel(dev0.sys, chn);
	mi_sys_SetInputPortBufExtConf(dev0.sys, chn, 0, 0, &in);
	mi_sys_SetOutputPortBufExtConf(dev0.sys, chn, 0, 0, &out);
	mi_sys_SetOutputPortBufClearConf(dev0.sys, chn, 0, 0, 1);
	return 0;
}

int chn_stop(u32 dev, u32 chn)
{
	struct ldc_chn *c;
	int r, i;

	c = find(dev, chn, &r);
	if (!c)
		return r;
	if (c->status != 1) {
		pr_warn("ldc: channel %u is not running\n", chn);
		return 0;
	}
	down_write(&c->lock);
	c->status = 2;
	up_write(&c->lock);
	for (i = 0; i < 50 && atomic_read(&c->in_flight); i++)
		msleep(5);
	if (atomic_read(&c->in_flight))
		pr_warn("ldc: channel %u stopped with frames still in the engine\n", chn);
	mi_sys_DisableInputPort(dev0.sys, chn, 0, 0);
	mi_sys_DisableOutputPort(dev0.sys, chn, 0, 0);
	mi_sys_DisableChannel(dev0.sys, chn);
	down_write(&c->lock);
	c->status = 0;
	up_write(&c->lock);
	return 0;
}

int chn_set_param(u32 dev, u32 chn, struct u_param *p, bool user)
{
	struct ldc_chn *c;
	int r;

	c = find(dev, chn, &r);
	if (!c)
		return r;
	down_write(&c->lock);
	if (c->attr.mode == MODE_DIS) {
		c->attr.bypass = p->bypass;
		c->attr.matrix_on = p->matrix_on;
		memcpy(c->attr.matrix, p->matrix, sizeof(p->matrix));
		c->attr.focal_x = p->focal_x;
		c->attr.focal_y = p->focal_y;
	}
	r = c->attr.mode == MODE_LUT ? 0 : config_take(c, p->config, p->config_size, c->attr.info, p->map, user);
	up_write(&c->lock);
	return r;
}

int chn_get_attr(u32 dev, u32 chn, struct u_attr *a)
{
	struct ldc_chn *c;
	int r;

	c = find(dev, chn, &r);
	if (!c)
		return E_FAILED;
	down_read(&c->lock);
	memset(a, 0, sizeof(*a));
	a->mode = c->attr.mode;
	a->bypass = c->attr.bypass;
	a->matrix_on = c->attr.matrix_on;
	memcpy(a->matrix, c->attr.matrix, sizeof(a->matrix));
	a->slices = c->attr.slices;
	a->focal_x = c->attr.focal_x;
	a->focal_y = c->attr.focal_y;
	a->info = c->attr.info;
	up_read(&c->lock);
	return 0;
}

/* only NV12 out; the size is the table's (spec §5.5) */
int port_set(u32 dev, u32 chn, struct u_port *p)
{
	struct ldc_chn *c;
	int r;

	c = find(dev, chn, &r);
	if (!c)
		return r;
	if (c->attr.mode == MODE_LUT)
		return 0;
	if (p->fmt != F_NV12) {
		pr_err("ldc: channel %u: output format %u is not NV12\n", chn, p->fmt);
		return E_PARAM;
	}
	c->out_fmt = p->fmt;
	return 0;
}

int port_get(u32 dev, u32 chn, struct u_port *p)
{
	struct ldc_chn *c;
	struct slot *s;
	int r;

	c = find(dev, chn, &r);
	if (!c)
		return r;
	if (c->attr.mode == MODE_LUT)
		return 0;
	mutex_lock(&c->slot_lock);
	s = slot_newest(c);
	if (!s || !s->view[0].va) {
		mutex_unlock(&c->slot_lock);
		pr_err("ldc: channel %u has no table yet, so no output size\n", chn);
		return E_FAILED;
	}
	p->w = *(u16 *)((u8 *)s->view[0].va + 0x48);
	p->h = *(u16 *)((u8 *)s->view[0].va + 0x4a);
	p->fmt = c->out_fmt;
	mutex_unlock(&c->slot_lock);
	return 0;
}
