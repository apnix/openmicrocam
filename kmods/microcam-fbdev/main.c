// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * microcam_fbdev: module load and unload, fbdev.ini, the framebuffers' creation, suspend and resume.
 *
 * At load the planes [FB_DEVICE] sections describe are made and registered; nothing touches the GOPs until a plane
 * is first opened, which is also when a plane without an mmap.ini area gets its memory from the media heap.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/slab.h>
#include <linux/device.h>
#include <linux/uaccess.h>
#include <microcam_linux.h>
#include "fbdev.h"
#include "ini.h"

static char *default_config_path_file = "/config/fbdev.ini";
module_param(default_config_path_file, charp, 0444);
MODULE_PARM_DESC(default_config_path_file, "set config file path");
/* the boot logo's area of the kernel's reserved memory, given back at the first pan */
char *default_reserved_mem_name = "fb";
module_param(default_reserved_mem_name, charp, 0444);
MODULE_PARM_DESC(default_reserved_mem_name, "Set the reserved memory name.");
static char *misc_module_version = "microcam_fbdev";
module_param(misc_module_version, charp, 0444);

struct fbdev fbd;

MICROCAM_MEMZERO

static const struct file_operations node_fops;
static int major;
static struct class *cls;
static struct device *node;

static char *read_file(const char *path)
{
	struct file *f = filp_open(path, O_RDONLY, 0);
	loff_t size, pos = 0;
	char *text;

	if (IS_ERR(f))
		return NULL;
	size = f->f_op->llseek(f, 0, SEEK_END);
	text = kzalloc(size + 1, GFP_KERNEL);
	if (text && kernel_read(f, text, size, &pos) != size) {
		kfree(text);
		text = NULL;
	}
	filp_close(f, NULL);
	return text;
}

/* an mmap.ini area by name: its MIU address and size */
static bool mmap_area(const char *name, u64 *pa, u32 *size)
{
	struct mmap_item *it = NULL;

	if (!MI_SYSCFG_GetMmapInfo(name, &it) || !it)
		return false;
	*pa = it->addr;
	*size = it->size;
	return true;
}

static int read_layer_keys(const char *sec, u8 *layer, u8 *gwin, u8 *dst, u8 *fmt, u8 *out_yuv)
{
	return ini_u8(sec, "FB_HWLAYER_ID", layer) ?: ini_u8(sec, "FB_HWWIN_ID", gwin) ?:
	       ini_u8(sec, "FB_HWLAYER_DST", dst) ?: ini_u8(sec, "FB_HWWIN_FORMAT", fmt) ?:
	       ini_u8(sec, "FB_HWLAYER_OUTPUTCOLOR", out_yuv);
}

static int read_cursor(const char *text)
{
	struct cursor *c = &fbd.cur;
	const char *sec = ini_section(text, "FB_CURSOR");
	u32 size;

	if (!sec)
		return 0;
	if (read_layer_keys(sec, &c->layer, &c->gwin, &c->dst, &c->fmt, &c->out_yuv))
		return -1;
	ini_str(sec, "FB_MMAP_NAME", c->mmap_name, sizeof(c->mmap_name));
	c->gop = layer_gop(c->layer);
	c->configured = true;
	if (!mmap_area(c->mmap_name, &c->pa, &size))
		pr_info("microcam_fbdev: no mmap.ini area %s, the cursor icons go to the top of fb0's memory\n",
			c->mmap_name);
	return 0;
}

/* the plane as fbdev.ini describes it, which is what every first open starts from */
void plane_reset(struct plane *p)
{
	struct fb_var_screeninfo *v = &p->info->var;
	u32 frame;

	p->fmt = p->ini_fmt;
	p->out_yuv = p->ini_out_yuv;
	p->shown = true;
	p->premul = false;
	p->alpha = (struct ufb_alpha){ .on = 1 };
	p->key = (struct ufb_key){ .on = 0 };
	p->src = (struct gop_rect){ 0, 0, p->width, p->height };
	p->out = (struct gop_rect){ 0, 0, p->timing.w, p->timing.h };

	/* the mode: as many pages as fit, up to three; the timing fields describe the 1080p output the ini names */
	frame = p->width * p->height * (ufmt_bpp(p->fmt) >> 3);
	*v = (struct fb_var_screeninfo){
		.xres = p->width, .xres_virtual = p->width, .yres = p->height,
		.yres_virtual = p->height * (frame ? min(3u, p->size / frame) : 0),
		.height = -1, .width = -1, .pixclock = 8037,
		.left_margin = 64, .right_margin = 64, .upper_margin = 32, .lower_margin = 32,
		.hsync_len = 64, .vsync_len = 2,
	};
	var_set_fmt(v, p->fmt);
	p->info->fix.line_length = p->width * pixel_bytes(v->bits_per_pixel);
	p->info->fix.visual = depth_visual(v->bits_per_pixel);
}

static int read_plane(const char *sec, int index)
{
	struct plane *p = &fbd.planes[index];
	struct fb_info *info;
	u16 tw, th;
	u32 kib;
	int err;

	err = read_layer_keys(sec, &p->layer, &p->gwin, &p->dst, &p->ini_fmt, &p->ini_out_yuv) ?:
	      ini_u16(sec, "FB_WIDTH", &p->width) ?: ini_u16(sec, "FB_HEIGHT", &p->height) ?:
	      ini_u16(sec, "FB_TIMMING_WIDTH", &tw) ?: ini_u16(sec, "FB_TIMMING_HEIGHT", &th);
	if (err)
		return -1;
	p->width &= ~1;			/* an odd width is taken one less, as stock */
	p->timing = (struct gop_rect){ 0, 0, tw, th };
	/* a plane's missing key reads as "0", as stock: so does its area name */
	if (!ini_get(sec, "FB_MMAP_NAME", p->mmap_name, sizeof(p->mmap_name)))
		memcpy(p->mmap_name, "0", 2);
	p->index = index;
	p->gop = layer_gop(p->layer);
	p->from_mma = !mmap_area(p->mmap_name, &p->pa, &p->size);
	/* FB_BUFFER_LEN counts only for a plane without an mmap.ini area, as stock */
	if (p->from_mma) {
		if (ini_u32(sec, "FB_BUFFER_LEN", &kib))
			return -1;
		p->size = kib * 1024;
	}
	/* without an area of its own the cursor keeps its two icons above fb0's frames */
	if (index == 0 && p->from_mma && fbd.cur.configured && !fbd.cur.pa)
		p->size += 2 * ICON_BYTES;

	info = framebuffer_alloc(0, NULL);
	if (!info)
		return -ENOMEM;
	p->info = info;
	info->par = p;
	info->fbops = &plane_ops;
	info->pseudo_palette = p->pseudo;
	snprintf(info->fix.id, sizeof(info->fix.id), "SStar FB%d", index);
	info->fix.smem_start = p->from_mma ? 0 : p->pa;
	info->fix.smem_len = p->size;
	info->fix.type = FB_TYPE_PACKED_PIXELS;
	info->fix.xpanstep = info->fix.ypanstep = info->fix.ywrapstep = 1;
	info->fix.mmio_start = 0x08000000;
	info->fix.mmio_len = 0x10000000;
	plane_reset(p);
	p->shown = 0;			/* nothing on the GOP before the first open */
	return 0;
}

static void planes_free(void)
{
	int i;

	for (i = 0; i < fbd.nplanes; i++)
		framebuffer_release(fbd.planes[i].info);
	fbd.nplanes = 0;
}

/*
 * Each plane as a framebuffer, with its 256-entry colour map. A plane that fails takes the load down with it: the
 * ones registered before it are unregistered and every plane is freed.
 */
static int planes_register(void)
{
	int i, err = 0;

	for (i = 0; i < fbd.nplanes; i++) {
		struct fb_info *info = fbd.planes[i].info;

		err = fb_alloc_cmap(&info->cmap, 256, 0);
		if (err)
			break;
		err = register_framebuffer(info);
		if (err) {
			fb_dealloc_cmap(&info->cmap);
			break;
		}
	}
	if (!err)
		return 0;
	pr_err("microcam_fbdev: fb%d not registered\n", i);
	while (i--) {
		unregister_framebuffer(fbd.planes[i].info);
		fb_dealloc_cmap(&fbd.planes[i].info->cmap);
	}
	planes_free();
	return err;
}

static int read_config(void)
{
	char *text = read_file(default_config_path_file);
	const char *sec;
	int n, err = 0;

	if (!text) {
		pr_err("microcam_fbdev: cannot read %s\n", default_config_path_file);
		return -1;
	}
	if (read_cursor(text))
		err = -1;
	/*
	 * As stock: as many planes as there are [FB_DEVICE] sections, read from the first of them and the sections that
	 * follow it in the file, whatever their names.
	 */
	n = min(ini_count(text, "FB_DEVICE"), MAX_PLANES);
	for (sec = ini_section(text, "FB_DEVICE"); !err && fbd.nplanes < n; sec = ini_section(sec, NULL)) {
		err = read_plane(sec, fbd.nplanes);
		if (!err)
			fbd.nplanes++;
	}
	kfree(text);
	if (err)
		planes_free();
	return err;
}

/* the class device's power hooks: the GOPs lose their state across a suspend, so every plane is set up again */
static int node_suspend(struct device *dev)
{
	planes_suspend();
	return 0;
}

static int node_resume(struct device *dev)
{
	return planes_resume();
}

static const struct dev_pm_ops node_pm = {
	SET_SYSTEM_SLEEP_PM_OPS(node_suspend, node_resume)
};

static void node_down(void)
{
	if (node)
		device_destroy(cls, MKDEV(major, 0));
	if (cls)
		class_destroy(cls);
	unregister_chrdev(major, "sstarfb");
	node = NULL;
	cls = NULL;
}

static int __init fbdev_init(void)
{
	int i, err;

	for (i = 0; i < DISP_DEVS; i++) {
		fbd.vs[i].dev = i;
		init_waitqueue_head(&fbd.vs[i].wq);
	}
	mutex_init(&fbd.cur.lock);
	fbd.logo_kept = true;

	major = register_chrdev(0, "sstarfb", &node_fops);
	if (major < 0)
		return major;
	cls = class_create("fbdev");
	if (IS_ERR(cls)) {
		cls = NULL;
		node_down();
		return -ENODEV;
	}
	cls->pm = &node_pm;
	node = device_create(cls, NULL, MKDEV(major, 0), NULL, "sstarfb");
	if (IS_ERR(node))
		node = NULL;

	err = read_config();
	if (err) {
		node_down();
		return err;
	}
	err = planes_register();
	if (err) {
		node_down();
		return err;
	}
	/* a plane's output colour space picks its device's DISP colour engine (mhal-disp.md §6.3) */
	for (i = 0; i < fbd.nplanes; i++) {
		struct disp_cfg cfg = { .what = DISP_CFG_COLOR_ID, .color_id = fbd.planes[i].ini_out_yuv != 0 };

		MHAL_DISP_DeviceSetConfig(layer_dev(fbd.planes[i].layer), &cfg);
	}
	return 0;
}

static void __exit fbdev_exit(void)
{
	int i;

	for (i = 0; i < fbd.nplanes; i++) {
		struct plane *p = &fbd.planes[i];

		/* off the screen before its memory goes */
		gop_show(p->gop, p->gwin, false);
		if (p->from_mma && p->pa)
			mi_sys_MMA_Free(p->pa);
		unregister_framebuffer(p->info);
		fb_dealloc_cmap(&p->info->cmap);
		framebuffer_release(p->info);
	}
	fbd.nplanes = 0;
	cursor_drop();
	debug_down();
	node_down();
}

module_init(fbdev_init);
module_exit(fbdev_exit);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("framebuffer on the display GOPs");
