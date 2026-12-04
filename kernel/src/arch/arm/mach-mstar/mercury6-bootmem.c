// SPDX-License-Identifier: GPL-2.0
/*
 * Mercury6's boot memory, for the media blocks' core (microcam_sys): the media heaps and the boot logo the device
 * tree reserves (/reserved-memory; a heap is "sstar,mma-heap", and "no-map" keeps it out of Linux's linear map, as the
 * vendor kernel removes it from memblock), the memory the device tree gives Linux, and a reservation given back to the
 * page allocator — free_reserved_area, which the kernel does not export to modules.
 */
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/printk.h>
#include <linux/string.h>
#include <soc/mstar/mercury6-bootmem.h>

#define MAX_AREAS	8

static struct mc_bootmem_area areas[MAX_AREAS];
static unsigned int nareas;
static DEFINE_MUTEX(release_lock);

static int __init mc_bootmem_init(void)
{
	struct device_node *parent, *np;
	struct resource r;

	parent = of_find_node_by_path("/reserved-memory");
	for_each_available_child_of_node(parent, np) {
		if (of_address_to_resource(np, 0, &r))
			continue;
		if (nareas == MAX_AREAS) {
			pr_warn("mercury6-bootmem: more than %d reservations, %pOF and later ones not kept\n",
				MAX_AREAS, np);
			of_node_put(np);
			break;
		}
		areas[nareas++] = (struct mc_bootmem_area){
			.name = np->name,	/* device tree nodes are never freed */
			.start = r.start,
			.size = resource_size(&r),
			.heap = of_device_is_compatible(np, "sstar,mma-heap"),
			.nomap = of_property_read_bool(np, "no-map"),
		};
	}
	of_node_put(parent);
	return 0;
}
core_initcall(mc_bootmem_init);

/* the i-th reservation, NULL past the last */
const struct mc_bootmem_area *mc_bootmem_area(unsigned int i)
{
	return i < nareas ? &areas[i] : NULL;
}
EXPORT_SYMBOL_GPL(mc_bootmem_area);

/* the i-th range of the memory nodes, in their order; -ENOENT past the last */
int mc_bootmem_linux(unsigned int i, phys_addr_t *start, phys_addr_t *size)
{
	struct device_node *np;
	struct resource r;
	int k;

	for_each_node_by_type(np, "memory")
		for (k = 0; !of_address_to_resource(np, k, &r); k++)
			if (!i--) {
				of_node_put(np);
				*start = r.start;
				*size = resource_size(&r);
				return 0;
			}
	return -ENOENT;
}
EXPORT_SYMBOL_GPL(mc_bootmem_linux);

/* the reservation `name` back to Linux: the pages freed (0 when it went back before), -ENOENT for no such name,
 * -EINVAL for one outside the linear map */
long mc_bootmem_release(const char *name)
{
	struct mc_bootmem_area *a;
	long freed;

	for (a = areas; a < areas + nareas && strcmp(a->name, name); a++)
		;
	if (a == areas + nareas)
		return -ENOENT;
	if (a->nomap) {
		pr_warn("mercury6-bootmem: %s is outside the linear map, it stays reserved\n", name);
		return -EINVAL;
	}
	mutex_lock(&release_lock);
	freed = a->size ? free_reserved_area(phys_to_virt(a->start), phys_to_virt(a->start + a->size), -1, name) : 0;
	a->size = 0;
	mutex_unlock(&release_lock);
	return freed;
}
EXPORT_SYMBOL_GPL(mc_bootmem_release);
