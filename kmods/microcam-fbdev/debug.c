// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * The mi_sys debug device "fb" (rgn-gop.md §5.9): a state dump of every plane and the cursor, and six commands, set
 * up at the first open of any plane.
 */
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/fb.h>
#include <linux/proc_fs.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <microcam_linux.h>
#include "fbdev.h"

/* the dump's H start: 192 whatever the output runs (rgn-gop.md §5.9) */
#define DUMP_HSTART	192

#define MOD_FB		10
#define SYS_INFO_WORDS	(0x298 / 4)

static struct proc_dir_entry *proc_dir;	/* /proc/mi_modules/fb */

/* the dump in the stock driver's text, which the tools that read the dump expect */
#define OSD_RULE	"############################OnDumpOSDAttr####################################\n"
#define CURSOR_RULE	"############################OnDumpHwcursorAttr####################################\n"
#define END_RULE	"##################################end#######################################\n"
#define LEVELS_LINE	"Support Set pixel alha val for ARGB1555=%d\n"

static const char *fmt_name(u32 ufmt)
{
	switch (ufmt) {
	case UF_RGB565:		return "RGB565";
	case UF_ARGB4444:	return "ARGB4444";
	case UF_I8:		return "I8";
	case UF_ARGB8888:	return "ARGB8888";
	case UF_ARGB1555:	return "ARGB1555";
	case UF_YUV422:		return "YUV422";
	default:		return "COLORFORMAT_UNKNOW";
	}
}

static const char *space_name(u8 out_yuv)
{
	return out_yuv == 0 ? "RGB" : out_yuv == 1 ? "YUV" : "COLORSPACE_UNKNOW";
}

static void dump_plane(struct dbg h, struct plane *p)
{
	struct fb_info *info = p->info;
	struct fb_var_screeninfo *v = &info->var;
	const struct ufb_alpha *a = &p->alpha;

	h.print(h, "Framebuffer id = %s \n", info->fix.id);
	h.print(h, "xres=%d, yres=%d\nxres_virtual=%d, yres_virtual=%d\nxoffset=%d,yoffset=%d\n", v->xres, v->yres,
		v->xres_virtual, v->yres_virtual, v->xoffset, v->yoffset);
	h.print(h, "fix.line_length=0x%x Bytes\nfix.smem_start=0x%lx\nMemory Size=0x%x Bytes\n",
		info->fix.line_length, info->fix.smem_start, info->fix.smem_len);
	h.print(h, "Gop ID=%u\nGwin ID=%u\nOpen Count=%d\nVisible State=%d\nMIU Sel=%d\n", p->layer, p->gwin,
		p->users, p->shown, info->fix.smem_start > 0x80000000);
	h.print(h, "ColorSpace=%s\nColorFomrmat=%s\n", space_name(p->out_yuv), fmt_name(p->fmt));
	h.print(h, "StretchWindow Pos[%d,%d]\nStretchWindow Src[%d,%d],StretchWindow Dst[%d,%d]\n", p->out.x,
		p->out.y, p->src.w, p->src.h, p->out.w, p->out.h);
	/* before its first open a plane shows the size fbdev.ini gives it and an H start of 0, as stock */
	h.print(h, "Gwin Pos[0,0]\nGwin Size[%d,%d]\nGwin PhyAddr=0x%x\n", p->set_up ? p->scanned.w : p->width,
		p->set_up ? p->scanned.h : p->height, (u32)p->scanned.addr);
	h.print(h, "ColorKey Enable=%d\nColorKey Val=[%x,%x,%x]\n", p->key.on, p->key.r, p->key.g, p->key.b);
	h.print(h, "Enable Alpha Blend=%d\nEnalbe Multi Alpha=%d\nGlobal Alpha Val=0x%x\n", a->on, a->per_pixel,
		a->global);
	h.print(h, "Alpha0=0x%x,Alpha1=0x%x,(Only for ARGB1555)\n" LEVELS_LINE, a->alpha0, a->alpha1,
		layer_has_1555_alpha(p->layer));
	h.print(h, "GOP Hstart=%d\n", p->set_up ? DUMP_HSTART : 0);
	if (p->users) {
		struct gop_rect t = screen_timing(p->layer);

		h.print(h, "Current TimingWidth=%d,TimingWidth=%d,hstar=%d\n", t.w, t.h, DUMP_HSTART);
	}
}

/* the cursor's part, its rules alone until the cursor is set up */
static void dump_cursor(struct dbg h)
{
	struct cursor *c = &fbd.cur;
	struct ufb_cursor *n = &c->now;
	const struct ufb_alpha *a = &n->alpha;

	h.print(h, CURSOR_RULE);
	if (!c->ready) {
		h.print(h, CURSOR_RULE);
		return;
	}
	h.print(h, "Cursor Gop ID=%d\nCursor Gwin ID=%d\nCursor MIU Sel=%d\nCursor PhyAddr=0x%x\n", c->layer, c->gwin,
		c->pa > 0x80000000, (u32)c->icon_addr);
	h.print(h, "Cursor ColorFmt=%s\nCursor Icon Width=%d,Height=%d\n", fmt_name(n->fmt), n->w, n->h);
	h.print(h, "Cursor HotSpot[%d,%d]\nCursor request pos[%d,%d]\nCursor Visible=%d\n", n->hot_x, n->hot_y,
		n->x, n->y, n->shown);
	h.print(h, "Cursor Gwin Pos[%d,%d]\nCursor Gwin Size[%d,%d]\nCursor Gwin Pitch=0x%x Bytes\n", c->vis_x,
		c->vis_y, c->vis_w, c->vis_h, ICON_MAX * 4);
	h.print(h, "Curosr StretchWindow pos[%d,%d]\nCursor StretchWin Src[%d,%d],Dst[%d,%d]\n", c->out.x, c->out.y,
		c->src.w, c->src.h, c->out.w, c->out.h);
	h.print(h, "Cursor ColorKey Enable=%d\nCursor ColorKey Value=[0x%x,0x%x,0x%x]\n", n->key.on, n->key.r,
		n->key.g, n->key.b);
	h.print(h, "Cursor AlphaBlend Enable=%d\nCursor MultiAlpha Enable=%d\nCursor Global Alpha Val=0x%x\n", a->on,
		a->per_pixel, a->global);
	h.print(h, "Cursor Alpha0=0x%x,Alpha1=0x%x,(Only for ARGB1555)\n" LEVELS_LINE CURSOR_RULE, a->alpha0, a->alpha1,
		layer_has_1555_alpha(c->layer));
}

static int on_dump(struct dbg h, u32 dev, void *usr)
{
	int i;

	/* one pair of rules around all the planes */
	h.print(h, OSD_RULE);
	for (i = 0; i < fbd.nplanes; i++)
		dump_plane(h, &fbd.planes[i]);
	h.print(h, END_RULE);
	dump_cursor(h);
	return 0;
}

static int on_help(struct dbg h, u32 dev, void *usr)
{
	return 0;
}

/* "on" / "off"; anything else is ignored */
static int switch_arg(const char *s)
{
	return !strcmp(s, "on") ? 1 : !strcmp(s, "off") ? 0 : -1;
}

/* the plane behind a framebuffer number given to a command */
static int plane_arg(const char *s, struct plane **p)
{
	int first = fbd.nplanes ? fbd.planes[0].info->node : 0, i;
	u8 node;

	*p = NULL;
	if (kstrtou8(s, 10, &node) || node < first || node >= first + fbd.nplanes)
		return -EINVAL;
	for (i = 0; i < fbd.nplanes; i++)
		if (fbd.planes[i].info->node == node)
			*p = &fbd.planes[i];
	return 0;
}

static int cmd_gui_show(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	int on = switch_arg(argv[2]);
	struct plane *p;

	if (plane_arg(argv[1], &p))
		return -EINVAL;
	if (on < 0 || !p)
		return 0;
	gop_show(p->gop, p->gwin, on);
	wait_frame(p->layer);
	return 0;
}

static int cmd_cursor_show(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct cursor *c = &fbd.cur;
	int on = switch_arg(argv[1]);

	if (!c->ready || on < 0)
		return 0;
	gop_show(c->gop, c->gwin, on);
	wait_frame(c->layer);
	return 0;
}

static int cmd_set_key(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct ufb_key k = { .on = 1 };
	u8 *rgb[] = { &k.r, &k.g, &k.b };
	struct plane *p;
	int i;

	if (plane_arg(argv[1], &p))
		return -EINVAL;
	for (i = 0; i < 3; i++)
		if (kstrtou8(argv[2 + i], 16, rgb[i]))
			return -EINVAL;
	if (!p)
		return 0;
	gop_key(p->gop, &k);
	wait_frame(p->layer);
	return 0;
}

static int cmd_no_key(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	struct ufb_key k = { .on = 0 };
	struct plane *p;

	if (plane_arg(argv[1], &p))
		return -EINVAL;
	if (!p)
		return 0;
	gop_key(p->gop, &k);
	wait_frame(p->layer);
	return 0;
}

static int cmd_set_1555(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	return 0;
}

/* what stock's command gives back when the file cannot be made or written whole */
#define DUMP_FAILED	0x1f

/* an icon buffer into <dir>/CursorData.raw (cursor_icon) */
static int cmd_dump_cursor(struct dbg h, u32 dev, u32 argc, char **argv, void *usr)
{
	u32 bytes;
	const void *icon = cursor_icon(&bytes);
	char *path;
	size_t len;
	struct file *f;
	loff_t pos = 0;
	int err = 0;

	if (!icon)
		return 0;
	len = strlen(argv[1]) + sizeof("/CursorData.raw");
	path = kmalloc(len, GFP_KERNEL);
	if (!path)
		return -ENOMEM;
	snprintf(path, len, "%s/CursorData.raw", argv[1]);
	f = filp_open(path, O_WRONLY | O_CREAT | O_TRUNC, 0777);
	kfree(path);
	if (IS_ERR(f))
		return DUMP_FAILED;
	if (bytes && kernel_write(f, icon, bytes, &pos) != bytes)
		err = DUMP_FAILED;
	filp_close(f, NULL);
	return err;
}

/* the commands written to the device's proc file, with the number of arguments each takes */
static const struct {
	const char *name;
	u32 args;
	cmd_fn run;
} commands[] = {
	{ "CURSOR_SHOW", 1, cmd_cursor_show },
	{ "CURSOR_DUMP", 1, cmd_dump_cursor },
	{ "GUI_SHOW", 2, cmd_gui_show },
	{ "GUI_SET_CLRKEY", 4, cmd_set_key },
	{ "GUI_DISABLE_CLRKEY", 1, cmd_no_key },
	{ "GUI_SETALPHA_ARGB1555", 3, cmd_set_1555 },
};

void debug_up(void)
{
	static struct dumps dumps = { .dev = on_dump, .help = on_help };
	static u32 info[SYS_INFO_WORDS] = { MOD_FB };
	int i;

	if (fbd.sysdev)
		return;
	proc_dir = proc_mkdir("fb", MI_DEVICE_GetProcModuleDir());
	fbd.sysdev = mi_sys_RegisterDev(info, NULL, &dumps, proc_dir);
	for (i = 0; fbd.sysdev && i < ARRAY_SIZE(commands); i++)
		mi_sys_RegistCommand(commands[i].name, commands[i].args, commands[i].run, fbd.sysdev);
}

void debug_down(void)
{
	if (fbd.sysdev)
		mi_sys_UnRegisterDev(fbd.sysdev);
	fbd.sysdev = NULL;
	proc_remove(proc_dir);
	proc_dir = NULL;
}
