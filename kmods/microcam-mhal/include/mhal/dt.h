/* SPDX-License-Identifier: MIT-0 OR GPL-2.0 */
/*
 * Device-tree lookup, resource, IRQ, and clock helpers shared by mhal blocks.
 * Built on standard Linux 4.9 OF and CCF exports (no CamOs dependency).
 * Specification: docs/firmware/components/mhal-core.md §7.
 */
#ifndef MHAL_DT_H
#define MHAL_DT_H

#include <linux/types.h>
#include <linux/ioport.h>

struct device_node;
struct clk;

struct mhal_clk_set {
	struct clk **clks;
	u32 count;
};

struct device_node *mhal_dt_find(const char *compatible);
bool mhal_dt_available(const struct device_node *np);

int mhal_dt_u32(const struct device_node *np, const char *prop, u32 *out);
int mhal_dt_u32_idx(const struct device_node *np, const char *prop,
		    u32 index, u32 *out);
int mhal_dt_u32_array(const struct device_node *np, const char *prop,
		      u32 *out, size_t count);

unsigned int mhal_dt_irq(struct device_node *np, int index);
int mhal_dt_irq_res(struct device_node *np, int index, struct resource *res);
int mhal_dt_reg(struct device_node *np, int index, struct resource *res);

struct clk *mhal_dt_clk(struct device_node *np, int index);
struct clk *mhal_dt_clk_named(struct device_node *np, const char *name);
int mhal_dt_clk_parent_count(struct device_node *np);
const char *mhal_dt_clk_parent_name(struct device_node *np, int index);

int mhal_dt_clks_enable(struct device_node *np, struct mhal_clk_set *set);
void mhal_dt_clks_disable(struct mhal_clk_set *set);

#endif /* MHAL_DT_H */
