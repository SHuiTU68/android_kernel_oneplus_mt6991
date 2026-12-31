// SPDX-License-Identifier: GPL-2.0
/*
 * ZMS backend for Linux MTD devices.
 *
 * Attaches a ZMS instance to a contiguous region of an MTD device.  MTD
 * devices with explicit erase (NOR, NAND) are supported; the adapter takes
 * a reference on the MTD device until zms_mtd_destroy() is called.
 *
 * Caller is responsible for choosing an offset/length aligned to the MTD
 * erase block and for keeping all other users off that region while ZMS
 * is mounted.
 */

#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mtd/mtd.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <linux/zms.h>

struct zms_mtd_dev {
	struct zms_flash_dev flash;
	struct mtd_info *mtd;
	loff_t offset;
	size_t len;
};

static int zms_mtd_read(struct zms_flash_dev *flash, loff_t offset,
			void *buf, size_t len)
{
	struct zms_mtd_dev *d = flash->priv;
	size_t retlen = 0;
	int ret;

	if (offset < 0 || len > d->len || (u64)offset > d->len - len)
		return -EINVAL;

	ret = mtd_read(d->mtd, d->offset + offset, len, &retlen, buf);
	if (ret && !mtd_is_bitflip(ret))
		return ret;
	if (retlen != len)
		return -EIO;
	return 0;
}

static int zms_mtd_write(struct zms_flash_dev *flash, loff_t offset,
			 const void *buf, size_t len)
{
	struct zms_mtd_dev *d = flash->priv;
	size_t retlen = 0;
	int ret;

	if (offset < 0 || len > d->len || (u64)offset > d->len - len)
		return -EINVAL;

	ret = mtd_write(d->mtd, d->offset + offset, len, &retlen, buf);
	if (ret)
		return ret;
	if (retlen != len)
		return -EIO;
	return 0;
}

static int zms_mtd_erase(struct zms_flash_dev *flash, loff_t offset,
			 size_t len)
{
	struct zms_mtd_dev *d = flash->priv;
	struct erase_info instr;

	if (offset < 0 || len > d->len || (u64)offset > d->len - len)
		return -EINVAL;

	memset(&instr, 0, sizeof(instr));
	instr.addr = d->offset + offset;
	instr.len = len;
	return mtd_erase(d->mtd, &instr);
}

static const struct zms_flash_ops zms_mtd_ops = {
	.read = zms_mtd_read,
	.write = zms_mtd_write,
	.erase = zms_mtd_erase,
};

/**
 * zms_mtd_create - create a ZMS flash device backed by an MTD partition
 * @mtd: MTD device (must be registered)
 * @offset: byte offset of the partition inside @mtd (erase-block aligned)
 * @len: partition length in bytes
 * @write_block_size: minimum programmable unit in bytes (usually 1)
 *
 * Takes a reference on @mtd.  Returns a &struct zms_flash_dev pointer on
 * success or ERR_PTR() on failure.
 */
struct zms_flash_dev *zms_mtd_create(struct mtd_info *mtd, loff_t offset,
				     size_t len, u32 write_block_size)
{
	struct zms_mtd_dev *d;
	struct mtd_info *ref;

	if (!mtd || offset < 0 || !len || !write_block_size)
		return ERR_PTR(-EINVAL);
	if (offset > mtd->size || len > mtd->size - offset)
		return ERR_PTR(-EINVAL);
	if (!mtd->erasesize)
		return ERR_PTR(-EINVAL);
	if (offset % mtd->erasesize)
		return ERR_PTR(-EINVAL);

	ref = get_mtd_device(mtd, -1);
	if (IS_ERR(ref))
		return ERR_CAST(ref);

	d = kzalloc(sizeof(*d), GFP_KERNEL);
	if (!d) {
		put_mtd_device(ref);
		return ERR_PTR(-ENOMEM);
	}

	d->mtd = ref;
	d->offset = offset;
	d->len = len;

	d->flash.ops = &zms_mtd_ops;
	d->flash.priv = d;
	d->flash.size = len;
	d->flash.write_block_size = write_block_size;
	d->flash.erase_block_size = ref->erasesize;
	d->flash.erase_value = 0xff;
	d->flash.explicit_erase = true;
	d->flash.erase_value_readable = true;
	d->flash.name = ref->name;

	return &d->flash;
}
EXPORT_SYMBOL_GPL(zms_mtd_create);

/**
 * zms_mtd_destroy - free an MTD-backed ZMS flash device
 * @flash: pointer returned by zms_mtd_create()
 */
void zms_mtd_destroy(struct zms_flash_dev *flash)
{
	struct zms_mtd_dev *d;

	if (!flash)
		return;

	d = flash->priv;
	put_mtd_device(d->mtd);
	kfree(d);
}
EXPORT_SYMBOL_GPL(zms_mtd_destroy);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("MTD backend for ZMS");
