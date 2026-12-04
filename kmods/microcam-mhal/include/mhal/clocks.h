/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * mhal's border with Linux for the clocks a block sets itself in the clock generator (bank 0x1038): what differs
 * between the camera's 4.9.227 and 7.3 is written here once. On 4.9 the block writes the clock's field, its source
 * position and its stop bit, as the vendor's block does. On 7.3 the generator is the clock framework's (clk-mercury6)
 * and no block writes it: the block takes the clock by name from its DT node and sets the same source position and
 * gate through the framework; a clock the node does not give is reported absent once and left alone.
 */
#ifndef MHAL_CLOCKS_H
#define MHAL_CLOCKS_H

#include <linux/version.h>
#include <linux/types.h>
#include <linux/of.h>

#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 0, 0)

#define mhal_clks_by_block()	true

struct mhal_clk {
};

static inline void mhal_clk_get(struct mhal_clk *c, struct device_node *np, const char *name)
{
}

static inline bool mhal_clk_taken(const struct mhal_clk *c)
{
	return true;
}

static inline void mhal_clk_set(struct mhal_clk *c, u32 source, bool on)
{
}

static inline void mhal_clk_stop(struct mhal_clk *c)
{
}

static inline void mhal_clk_put(struct mhal_clk *c)
{
}

#else

#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/err.h>
#include <linux/printk.h>

#define mhal_clks_by_block()	false

/* The clock and whether this holder runs it: the framework counts each holder's start once. */
struct mhal_clk {
	struct clk *clk;
	const char *name;
	bool on;
};

static inline void mhal_clk_get(struct mhal_clk *c, struct device_node *np, const char *name)
{
	struct clk *clk = np ? of_clk_get_by_name(np, name) : ERR_PTR(-ENODEV);

	c->name = name;
	c->on = false;
	c->clk = IS_ERR(clk) ? NULL : clk;
	if (!c->clk)
		pr_warn("mhal: no clock %s in the device tree\n", name);
	else if (__clk_is_enabled(c->clk))
		/* a clock found running (the boot logo's, which the framework leaves running) is its holder's from the
		 * start, so the holder can stop it */
		c->on = !clk_prepare_enable(c->clk);
}

/* Whether the clock was looked for, found or not, since it was last put. */
static inline bool mhal_clk_taken(const struct mhal_clk *c)
{
	return c->name != NULL;
}

/* The clock from its source at that position, running or stopped. */
static inline void mhal_clk_set(struct mhal_clk *c, u32 source, bool on)
{
	struct clk_hw *src;

	if (!c->clk)
		return;
	src = clk_hw_get_parent_by_index(__clk_get_hw(c->clk), source);
	if (!src || clk_set_parent(c->clk, src->clk))
		pr_warn("mhal: clock %s has no source %u\n", c->name, source);
	if (on && !c->on)
		c->on = !clk_prepare_enable(c->clk);
	else if (!on && c->on) {
		clk_disable_unprepare(c->clk);
		c->on = false;
	}
}

/* The clock stopped, its source left as it is. */
static inline void mhal_clk_stop(struct mhal_clk *c)
{
	if (c->clk && c->on) {
		clk_disable_unprepare(c->clk);
		c->on = false;
	}
}

static inline void mhal_clk_put(struct mhal_clk *c)
{
	c->name = NULL;
	if (!c->clk)
		return;
	if (c->on)
		clk_disable_unprepare(c->clk);
	clk_put(c->clk);
	c->clk = NULL;
	c->name = NULL;
	c->on = false;
}

#endif

#endif
