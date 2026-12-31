// SPDX-License-Identifier: GPL-2.0
/*
 * ZMS RAM-backed flash device.
 *
 * Emulates either:
 *  - explicit-erase NOR-style media: writes only clear bits (1 -> 0) and
 *    must target erased (0xff) cells; erase fills with 0xff.
 *  - no-erase NVM (RRAM/MRAM): writes overwrite cells directly; erase is
 *    a no-op and ZMS relies on cycle counters.
 */

#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/vmalloc.h>
#include <linux/zms.h>

struct zms_ram_dev {
	struct zms_flash_dev flash;
	u8 *data;
	size_t size;
	bool explicit_erase;
	struct mutex lock;
};

static int zms_ram_bounds(struct zms_ram_dev *d, loff_t offset, size_t len)
{
	if (offset < 0 || len > d->size || (u64)offset > d->size - len)
		return -EINVAL;
	return 0;
}

static int zms_ram_read(struct zms_flash_dev *flash, loff_t offset,
			void *buf, size_t len)
{
	struct zms_ram_dev *d = flash->priv;
	int ret;

	ret = zms_ram_bounds(d, offset, len);
	if (ret)
		return ret;

	mutex_lock(&d->lock);
	memcpy(buf, d->data + offset, len);
	mutex_unlock(&d->lock);
	return 0;
}

static int zms_ram_write(struct zms_flash_dev *flash, loff_t offset,
			 const void *buf, size_t len)
{
	struct zms_ram_dev *d = flash->priv;
	const u8 *src = buf;
	int ret;

	ret = zms_ram_bounds(d, offset, len);
	if (ret)
		return ret;

	mutex_lock(&d->lock);
	if (d->explicit_erase) {
		size_t i;

		for (i = 0; i < len; i++) {
			/*
			 * NOR-style cells can only be programmed from 1 to 0.
			 * Reject an attempt to set a bit that is already 0;
			 * ZMS must never write outside erased regions.
			 */
			if ((d->data[offset + i] | src[i]) !=
			    d->data[offset + i]) {
				mutex_unlock(&d->lock);
				return -EIO;
			}
			d->data[offset + i] &= src[i];
		}
	} else {
		memcpy(d->data + offset, src, len);
	}
	mutex_unlock(&d->lock);
	return 0;
}

static int zms_ram_erase(struct zms_flash_dev *flash, loff_t offset,
			 size_t len)
{
	struct zms_ram_dev *d = flash->priv;
	int ret;

	if (!d->explicit_erase)
		return 0;

	ret = zms_ram_bounds(d, offset, len);
	if (ret)
		return ret;

	mutex_lock(&d->lock);
	memset(d->data + offset, flash->erase_value, len);
	mutex_unlock(&d->lock);
	return 0;
}

static const struct zms_flash_ops zms_ram_ops = {
	.read = zms_ram_read,
	.write = zms_ram_write,
	.erase = zms_ram_erase,
};

/**
 * zms_ram_create - allocate a RAM-backed flash device for ZMS
 * @name: device name for logs (may be NULL)
 * @size: total size in bytes
 * @erase_block_size: erase block size (ignored if @explicit_erase is false)
 * @write_block_size: minimum write unit in bytes
 * @explicit_erase: true to emulate NOR flash, false for direct-overwrite NVM
 *
 * Returns a &struct zms_flash_dev pointer on success or ERR_PTR() on failure.
 */
struct zms_flash_dev *zms_ram_create(const char *name, size_t size,
				     u32 erase_block_size, u32 write_block_size,
				     bool explicit_erase)
{
	struct zms_ram_dev *d;

	if (!size || !write_block_size)
		return ERR_PTR(-EINVAL);
	if (explicit_erase &&
	    (!erase_block_size || erase_block_size > size))
		return ERR_PTR(-EINVAL);

	d = kzalloc(sizeof(*d), GFP_KERNEL);
	if (!d)
		return ERR_PTR(-ENOMEM);

	d->data = vzalloc(size);
	if (!d->data) {
		kfree(d);
		return ERR_PTR(-ENOMEM);
	}
	mutex_init(&d->lock);
	d->size = size;
	d->explicit_erase = explicit_erase;

	d->flash.ops = &zms_ram_ops;
	d->flash.priv = d;
	d->flash.size = size;
	d->flash.write_block_size = write_block_size;
	d->flash.erase_block_size = explicit_erase ? erase_block_size : 0;
	d->flash.erase_value = 0xff;
	d->flash.explicit_erase = explicit_erase;
	d->flash.erase_value_readable = true;
	d->flash.name = name ? name : "zms-ram";

	return &d->flash;
}
EXPORT_SYMBOL_GPL(zms_ram_create);

/**
 * zms_ram_destroy - free a RAM-backed flash device
 * @flash: pointer returned by zms_ram_create()
 *
 * The device must no longer be mounted by any ZMS instance.
 */
void zms_ram_destroy(struct zms_flash_dev *flash)
{
	struct zms_ram_dev *d;

	if (!flash)
		return;

	d = flash->priv;
	vfree(d->data);
	mutex_destroy(&d->lock);
	kfree(d);
}
EXPORT_SYMBOL_GPL(zms_ram_destroy);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("RAM-backed flash device for ZMS");
