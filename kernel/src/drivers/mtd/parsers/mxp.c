// SPDX-License-Identifier: GPL-2.0
/*
 * The partitions of a SigmaStar flash from its MXP table, the one the boot loaders read
 * (docs/firmware/components/firmware-image.md §1.1): records of 0x88 bytes, each marked "MXPT" at its start and
 * "TPXM" at 0x7d. The table is at the first of six offsets whose first record is marked (the camera's: 0x20000). A
 * record whose kind has bit 1 set is a partition of the kernel's, named by the record; the flash past the last of them
 * is one more, "tail".
 * Selected by a "partitions" node with the compatible "sstar,mxp-partitions" under the flash.
 *
 * What may write a partition: customer always, its
 * JFFS2 being the system's one writable file system; KERNEL, rootfs and miservice only while the parameter
 * "system_writable" is set, which the one writer of the system, omc-flash, does after its gate; any other partition
 * never — the boot loaders' BOOT, MISC that U-Boot reads, the tail.
 */
#include <linux/module.h>
#include <linux/mtd/mtd.h>
#include <linux/mtd/partitions.h>
#include <linux/slab.h>
#include <linux/string.h>

#define MXP_RECORD	0x88
#define MXP_RECORDS	30
#define MXP_KERNEL	0x02

enum { MXP_SYSTEM = 1, MXP_ALWAYS };
static const struct {
	const char *name;
	int write;
} mxp_writes[] = {
	{ "customer", MXP_ALWAYS },
	{ "KERNEL", MXP_SYSTEM },
	{ "rootfs", MXP_SYSTEM },
	{ "miservice", MXP_SYSTEM },
};

static bool system_writable;

static int mxp_write_policy(const char *name)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(mxp_writes); i++)
		if (!strcmp(name, mxp_writes[i].name))
			return mxp_writes[i].write;
	return 0;
}

static bool mxp_writable(const char *name)
{
	int w = mxp_write_policy(name);

	return w == MXP_ALWAYS || (w == MXP_SYSTEM && system_writable);
}

/* the system's partitions opened or closed to writes; one opened for writing before stays open, its writes refused */
static int mxp_set_system(const char *val, const struct kernel_param *kp)
{
	int i, ret = param_set_bool(val, kp);

	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(mxp_writes); i++) {
		struct mtd_info *mtd;

		if (mxp_writes[i].write != MXP_SYSTEM)
			continue;
		mtd = get_mtd_device_nm(mxp_writes[i].name);
		if (IS_ERR(mtd))
			continue;
		if (mtd->parent && system_writable)
			mtd->flags |= MTD_WRITEABLE;
		else if (mtd->parent)
			mtd->flags &= ~MTD_WRITEABLE;
		put_mtd_device(mtd);
	}
	return 0;
}

static const struct kernel_param_ops mxp_system_ops = {
	.set = mxp_set_system,
	.get = param_get_bool,
};
module_param_cb(system_writable, &mxp_system_ops, &system_writable, 0644);
MODULE_PARM_DESC(system_writable, "let writes through to KERNEL, rootfs and miservice");

struct mxp_slot {
	char head[4];
	u8 version, kind, format, pad;
	__le64 start, size;
	__le32 block, blocks;
	char name[16];
	u8 rest[0x7d - 48];
	char tail[4];
	u8 end[MXP_RECORD - 0x7d - 4];
} __packed;

static const u32 mxp_offsets[] = { 0xa000, 0xc000, 0xf000, 0x20000, 0x40000, 0x80000 };

static bool mxp_marked(const struct mxp_slot *r)
{
	return !memcmp(r->head, "MXPT", 4) && !memcmp(r->tail, "TPXM", 4);
}

/* the table into T: 1 when found, 0 when no offset holds one */
static int mxp_find(struct mtd_info *mtd, struct mxp_slot *t)
{
	size_t len = MXP_RECORDS * sizeof(*t), got;
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(mxp_offsets) && mxp_offsets[i] + len <= mtd->size; i++) {
		ret = mtd_read(mtd, mxp_offsets[i], len, &got, (u8 *)t);
		if (ret < 0 && !mtd_is_bitflip(ret))
			return ret;
		if (got != len)
			return -EIO;
		if (mxp_marked(t))
			return 1;
	}
	return 0;
}

static int mxp_parse(struct mtd_info *mtd, const struct mtd_partition **pparts, struct mtd_part_parser_data *data)
{
	struct mtd_partition *parts;
	struct mxp_slot *t;
	u64 end = 0;
	int i, n = 0, ret;

	t = kmalloc_array(MXP_RECORDS, sizeof(*t), GFP_KERNEL);
	parts = kcalloc(MXP_RECORDS + 1, sizeof(*parts), GFP_KERNEL);
	if (!t || !parts) {
		ret = -ENOMEM;
		goto fail;
	}
	ret = mxp_find(mtd, t);
	if (ret <= 0)
		goto fail;

	for (i = 0; i < MXP_RECORDS; i++) {
		struct mxp_slot *r = &t[i];
		u64 start = le64_to_cpu(r->start), size = le64_to_cpu(r->size);

		if (!mxp_marked(r) || !r->kind)
			break;
		if (!(r->kind & MXP_KERNEL))
			continue;
		if (start >= mtd->size || size > mtd->size - start) {
			pr_warn("mxp: %.16s beyond the flash, left out\n", r->name);
			continue;
		}
		parts[n].name = kstrndup(r->name, sizeof(r->name), GFP_KERNEL);
		if (!parts[n].name) {
			ret = -ENOMEM;
			goto fail;
		}
		parts[n].offset = start;
		parts[n].size = size;
		end = max(end, start + size);
		n++;
	}
	if (n && end < mtd->size) {
		parts[n].name = kstrdup("tail", GFP_KERNEL);
		if (!parts[n].name) {
			ret = -ENOMEM;
			goto fail;
		}
		parts[n].offset = end;
		parts[n].size = mtd->size - end;
		n++;
	}
	kfree(t);
	if (!n) {
		kfree(parts);
		return 0;
	}
	for (i = 0; i < n; i++)
		if (!mxp_writable(parts[i].name))
			parts[i].mask_flags = MTD_WRITEABLE;
	*pparts = parts;
	return n;

fail:
	for (i = 0; parts && i < n; i++)
		kfree(parts[i].name);
	kfree(parts);
	kfree(t);
	return ret;
}

static void mxp_cleanup(const struct mtd_partition *parts, int n)
{
	int i;

	for (i = 0; i < n; i++)
		kfree(parts[i].name);
	kfree(parts);
}

static const struct of_device_id mxp_of_match[] = {
	{ .compatible = "sstar,mxp-partitions" },
	{ }
};
MODULE_DEVICE_TABLE(of, mxp_of_match);

static struct mtd_part_parser mxp_parser = {
	.name = "mxp",
	.parse_fn = mxp_parse,
	.cleanup = mxp_cleanup,
	.of_match_table = mxp_of_match,
};
module_mtd_part_parser(mxp_parser);

MODULE_DESCRIPTION("MTD partitions from the SigmaStar MXP table");
MODULE_LICENSE("GPL");
