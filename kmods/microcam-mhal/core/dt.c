// SPDX-License-Identifier: MIT-0 OR GPL-2.0
/*
 * Device-tree lookup, resource, IRQ, and clock helpers shared by mhal blocks.
 * Uses standard Linux 4.9 OF/CCF exports verified present on Mercury6.
 * Specification: docs/firmware/components/mhal-core.md §7.
 */
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/err.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/slab.h>

#include <mhal/dt.h>

struct device_node *mhal_dt_find(const char *compatible)
{
	if (!compatible)
		return NULL;
	return of_find_compatible_node(NULL, NULL, compatible);
}

bool mhal_dt_available(const struct device_node *np)
{
	if (!np)
		return false;
	return of_device_is_available(np);
}

int mhal_dt_u32(const struct device_node *np, const char *prop, u32 *out)
{
	if (!np || !prop || !out)
		return -EINVAL;
	return of_property_read_u32(np, prop, out);
}

int mhal_dt_u32_idx(const struct device_node *np, const char *prop,
		    u32 index, u32 *out)
{
	if (!np || !prop || !out)
		return -EINVAL;
	return of_property_read_u32_index(np, prop, index, out);
}

int mhal_dt_u32_array(const struct device_node *np, const char *prop,
		      u32 *out, size_t count)
{
	if (!np || !prop || !out)
		return -EINVAL;
	return of_property_read_u32_array(np, prop, out, count);
}

unsigned int mhal_dt_irq(struct device_node *np, int index)
{
	if (!np || index < 0)
		return 0;
	return irq_of_parse_and_map(np, index);
}

int mhal_dt_irq_res(struct device_node *np, int index, struct resource *res)
{
	if (!np || !res || index < 0)
		return -EINVAL;
	return of_irq_to_resource(np, index, res);
}

int mhal_dt_reg(struct device_node *np, int index, struct resource *res)
{
	if (!np || !res || index < 0)
		return -EINVAL;
	return of_address_to_resource(np, index, res);
}

struct clk *mhal_dt_clk(struct device_node *np, int index)
{
	if (!np || index < 0)
		return ERR_PTR(-EINVAL);
	return of_clk_get(np, index);
}

struct clk *mhal_dt_clk_named(struct device_node *np, const char *name)
{
	if (!np || !name)
		return ERR_PTR(-EINVAL);
	return of_clk_get_by_name(np, name);
}

int mhal_dt_clk_parent_count(struct device_node *np)
{
	if (!np)
		return 0;
	return of_clk_get_parent_count(np);
}

const char *mhal_dt_clk_parent_name(struct device_node *np, int index)
{
	if (!np || index < 0)
		return NULL;
	return of_clk_get_parent_name(np, index);
}

int mhal_dt_clks_enable(struct device_node *np, struct mhal_clk_set *set)
{
	int count, i, ret;

	if (!np || !set)
		return -EINVAL;

	set->clks = NULL;
	set->count = 0;

	count = of_clk_get_parent_count(np);
	if (count <= 0)
		return 0;

	set->clks = kcalloc(count, sizeof(*set->clks), GFP_KERNEL);
	if (!set->clks)
		return -ENOMEM;

	for (i = 0; i < count; i++) {
		struct clk *c = of_clk_get(np, i);

		if (IS_ERR(c)) {
			ret = PTR_ERR(c);
			goto fail;
		}
		ret = clk_prepare_enable(c);
		if (ret) {
			clk_put(c);
			goto fail;
		}
		set->clks[i] = c;
		set->count = i + 1;
	}
	return 0;

fail:
	mhal_dt_clks_disable(set);
	return ret;
}

void mhal_dt_clks_disable(struct mhal_clk_set *set)
{
	u32 i;

	if (!set || !set->clks)
		return;

	for (i = set->count; i > 0; i--) {
		struct clk *c = set->clks[i - 1];

		if (c && !IS_ERR(c)) {
			clk_disable_unprepare(c);
			clk_put(c);
		}
	}
	kfree(set->clks);
	set->clks = NULL;
	set->count = 0;
}
