// SPDX-License-Identifier: GPL-2.0
/*
 * zmsb - a small block device whose 4 KiB blocks are compressed and
 * deduplicated by HDDC/ZMS.
 *
 * The device is a normal block device: swap (or any other user) submits
 * bios to it.  Unlike the memcomp synthetic swap-cache path, the swap
 * address_space here contains ordinary swapcache folios owned by the swap
 * code, so reclaim never sees a folio whose PG_swapcache was cleared by
 * memcomp.  The compressed payload lives in ZMS/HDDC instead.
 */
#include <linux/bio.h>
#include <linux/blk-mq.h>
#include <linux/sched/mm.h>
#include <linux/blkdev.h>
#include <linux/crypto.h>
#include <linux/debugfs.h>
#include <linux/highmem.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include "hddc.h"
#include "zms.h"
#include <linux/swap.h>

#define ZMSB_NAME	"zram0"
#define ZMSB_BLOCK_SIZE	4096U
#define ZMSB_SECTORS	(ZMSB_BLOCK_SIZE >> SECTOR_SHIFT)

struct zmsb_dev {
	struct zms_dev		zms;
	struct hddc_dev		hddc;
	struct blk_mq_tag_set	tag_set;
	struct gendisk		*disk;
	u8			*store;
	unsigned long		*committed;
	u32			*map;
	u8			**raw;
	u32			next_id;
	struct mutex		lock;
	u32			max_blocks;
	int			major;
};

static unsigned int zmsb_mb = 2048;
module_param(zmsb_mb, uint, 0444);
MODULE_PARM_DESC(zmsb_mb, "capacity in MiB (0 disables the device)");

static bool zmsb_auto = false;
module_param(zmsb_auto, bool, 0644);
MODULE_PARM_DESC(zmsb_auto, "register the block device at boot");

static struct dentry *zmsb_dir;

static int zmsb_read_block(void *ctx, u32 block_id, void *buf, size_t len)
{
	struct zmsb_dev *dev = ctx;

	if (!dev || block_id >= dev->max_blocks || len != ZMSB_BLOCK_SIZE)
		return -EINVAL;
	memcpy(buf, dev->store + (size_t)block_id * ZMSB_BLOCK_SIZE, len);
	return 0;
}

static int zmsb_write_block(void *ctx, u32 block_id, const void *buf, size_t len)
{
	struct zmsb_dev *dev = ctx;

	if (!dev || block_id >= dev->max_blocks || len != ZMSB_BLOCK_SIZE)
		return -EINVAL;
	memcpy(dev->store + (size_t)block_id * ZMSB_BLOCK_SIZE, buf, len);
	return 0;
}

static int zmsb_commit(void *ctx, u32 block_id, u32 generation)
{
	struct zmsb_dev *dev = ctx;

	(void)generation;
	if (!dev || block_id >= dev->max_blocks)
		return -EINVAL;
	__set_bit(block_id, dev->committed);
	return 0;
}

static int zmsb_read_commit(void *ctx, u32 block_id, u32 *generation)
{
	struct zmsb_dev *dev = ctx;

	if (!dev || block_id >= dev->max_blocks || !generation)
		return -EINVAL;
	if (!test_bit(block_id, dev->committed))
		return -ENOENT;
	*generation = 1;
	return 0;
}

static const struct zms_backing_ops zmsb_backing_ops = {
	.read_block	= zmsb_read_block,
	.write_block	= zmsb_write_block,
	.commit		= zmsb_commit,
	.read_commit	= zmsb_read_commit,
};

static int zmsb_store_block(struct zmsb_dev *dev, u32 block_id,
			    const void *src)
{
	size_t clen = 0;
	u32 new_id, old_id;
	int ret;

	if (block_id >= dev->max_blocks)
		return -EINVAL;

	mutex_lock(&dev->lock);
	new_id = dev->next_id++;
	ret = hddc_compress_store(&dev->hddc, new_id, src,
				  ZMSB_BLOCK_SIZE, "zstd", &clen);
	if (ret && ret != -ENOMEM) {
		u8 *raw = kmalloc(ZMSB_BLOCK_SIZE, GFP_NOIO);

		pr_err_ratelimited("zmsb: store block %u failed %d, raw fallback\n", block_id, ret);
		if (!raw) {
			ret = -ENOMEM;
			goto out;
		}
		memcpy(raw, src, ZMSB_BLOCK_SIZE);
		old_id = dev->map[block_id];
		dev->map[block_id] = 0;
		if (old_id)
			hddc_evict(&dev->hddc, old_id);
		kvfree(dev->raw[block_id]);
		dev->raw[block_id] = raw;
		ret = 0;
		goto out;
	}
	if (ret)
		goto out;

	old_id = dev->map[block_id];
	dev->map[block_id] = new_id;
	kvfree(dev->raw[block_id]);
	dev->raw[block_id] = NULL;
	if (old_id)
		hddc_evict(&dev->hddc, old_id);
	ret = 0;
out:
	mutex_unlock(&dev->lock);
	return ret;
}

static int zmsb_load_block(struct zmsb_dev *dev, u32 block_id, void *dst)
{
	struct crypto_comp *tfm;
	void *cbuf = NULL;
	size_t clen = 0;
	unsigned int dlen = ZMSB_BLOCK_SIZE;
	u32 obj_id;
	int ret = 0;

	if (block_id >= dev->max_blocks)
		return -EINVAL;

	mutex_lock(&dev->lock);
	if (dev->raw[block_id]) {
		memcpy(dst, dev->raw[block_id], ZMSB_BLOCK_SIZE);
		goto out;
	}

	obj_id = dev->map[block_id];
	if (!obj_id) {
		memset(dst, 0, ZMSB_BLOCK_SIZE);
		goto out;
	}

	cbuf = kmalloc(ZMS_DATA_CAP, GFP_NOIO);
	if (!cbuf) {
		ret = -ENOMEM;
		goto out;
	}

	ret = hddc_load_len(&dev->hddc, obj_id, cbuf, ZMS_DATA_CAP, &clen);
	if (ret)
		goto out;

	tfm = crypto_alloc_comp("zstd", 0, 0);
	if (IS_ERR(tfm)) {
		ret = PTR_ERR(tfm);
		goto out;
	}
	ret = crypto_comp_decompress(tfm, cbuf, clen, dst, &dlen);
	crypto_free_comp(tfm);
	if (!ret && dlen != ZMSB_BLOCK_SIZE)
		ret = -EIO;
out:
	kfree(cbuf);
	mutex_unlock(&dev->lock);
	return ret;
}

static void zmsb_do_rq(struct request *rq, struct zmsb_dev *dev)
{
	struct bio *bio;
	blk_status_t status = BLK_STS_OK;

	if (!dev) {
		blk_mq_end_request(rq, BLK_STS_IOERR);
		return BLK_STS_OK;
	}

	unsigned int noio_flags = memalloc_noio_save();

	for (bio = rq->bio; bio; bio = bio->bi_next) {
		struct bio_vec bv;
		struct bvec_iter iter;

		bio_for_each_segment(bv, bio, iter) {
			u32 done = 0;

			while (done < bv.bv_len) {
				sector_t sec = iter.bi_sector + (done >> SECTOR_SHIFT);
				u32 block_id = (u32)(sec >> 3);
				u32 boff = (sec & (ZMSB_SECTORS - 1)) << SECTOR_SHIFT;
				u32 chunk = min_t(u32, bv.bv_len - done,
						  ZMSB_BLOCK_SIZE - boff);
				struct page *page = nth_page(bv.bv_page, done >> PAGE_SHIFT);
				unsigned int poff = (bv.bv_offset + done) & ~PAGE_MASK;
				bool write = op_is_write(req_op(rq));
				void *p;
				int ret;

				if (block_id >= dev->max_blocks) {
					status = BLK_STS_IOERR;
					break;
				}

				p = kmap_local_page(page) + poff;
				if (boff == 0 && chunk == ZMSB_BLOCK_SIZE) {
					if (write)
						ret = zmsb_store_block(dev, block_id, p);
					else
						ret = zmsb_load_block(dev, block_id, p);
				} else {
					/* loop/partition code may submit 512-byte units */
					u8 *tmp = kmalloc(ZMSB_BLOCK_SIZE, GFP_NOIO);

					ret = tmp ? zmsb_load_block(dev, block_id, tmp)
						  : -ENOMEM;
					if (!ret && write) {
						memcpy(tmp + boff, p, chunk);
						ret = zmsb_store_block(dev, block_id, tmp);
					} else if (!ret) {
						memcpy(p, tmp + boff, chunk);
					}
					kfree(tmp);
				}
				kunmap_local(p);

				if (ret) {
					status = errno_to_blk_status(ret);
					break;
				}
				done += chunk;
			}
			if (status != BLK_STS_OK)
				break;
		}
		if (status != BLK_STS_OK)
			break;
	}

	memalloc_noio_restore(noio_flags);
	blk_mq_end_request(rq, status);
}

struct zmsb_work { struct work_struct work; struct request *rq; };
static struct workqueue_struct *zmsb_wq;

static void zmsb_work_fn(struct work_struct *work)
{
	struct zmsb_work *w = container_of(work, struct zmsb_work, work);
	struct request *rq = w->rq;
	struct zmsb_dev *dev = rq->q->queuedata;

	kfree(w);
	if (!dev) {
		blk_mq_end_request(rq, BLK_STS_IOERR);
		return;
	}
	zmsb_do_rq(rq, dev);
}

static blk_status_t zmsb_queue_rq(struct blk_mq_hw_ctx *hctx,
				  const struct blk_mq_queue_data *bd)
{
	struct request *rq = bd->rq;
	struct zmsb_work *w = kmalloc(sizeof(*w), GFP_ATOMIC);

	if (!w) {
		blk_mq_end_request(rq, BLK_STS_RESOURCE);
		return BLK_STS_OK;
	}
	w->rq = rq;
	INIT_WORK(&w->work, zmsb_work_fn);
	blk_mq_start_request(rq);
	queue_work(zmsb_wq, &w->work);
	return BLK_STS_OK;
}

static const struct blk_mq_ops zmsb_mq_ops = {
	.queue_rq	= zmsb_queue_rq,
};

static const struct block_device_operations zmsb_fops = {
	.owner		= THIS_MODULE,
};

static struct zmsb_dev *zmsb;

static ssize_t disksize_show(struct device *d, struct device_attribute *a, char *buf)
{
	struct zmsb_dev *dev = dev_get_drvdata(d);
	if (!dev)
		return -ENODEV;
	return sysfs_emit(buf, "%llu\n", (u64)get_capacity(dev->disk) << SECTOR_SHIFT);
}

static ssize_t disksize_store(struct device *d, struct device_attribute *a,
			      const char *buf, size_t len)
{
	struct zmsb_dev *dev = dev_get_drvdata(d);
	u64 bytes;
	int ret;

	if (!dev)
		return -ENODEV;
	ret = kstrtoull(buf, 10, &bytes);
	if (ret)
		return ret;
	if (bytes > (u64)dev->max_blocks * ZMSB_BLOCK_SIZE)
		return -EINVAL;
	set_capacity(dev->disk, bytes >> SECTOR_SHIFT);
	return len;
}
static DEVICE_ATTR_RW(disksize);

static ssize_t comp_algorithm_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sysfs_emit(buf, "zstd\n");
}
static ssize_t comp_algorithm_store(struct device *d, struct device_attribute *a,
				    const char *buf, size_t len)
{
	if (sysfs_streq(buf, "zstd") || sysfs_streq(buf, "lz4") || sysfs_streq(buf, "lzo"))
		return len;
	return -EINVAL;
}
static DEVICE_ATTR_RW(comp_algorithm);

static ssize_t reset_store(struct device *d, struct device_attribute *a,
			   const char *buf, size_t len)
{
	struct zmsb_dev *dev = dev_get_drvdata(d);
	u32 i;

	if (!dev)
		return -ENODEV;
	mutex_lock(&dev->lock);
	for (i = 0; i < dev->max_blocks; i++) {
		kvfree(dev->raw[i]);
		dev->raw[i] = NULL;
	}
	memset(dev->map, 0, (size_t)dev->max_blocks * sizeof(*dev->map));
	memset(dev->store, 0, (size_t)dev->max_blocks * ZMSB_BLOCK_SIZE);
	bitmap_zero(dev->committed, dev->max_blocks);
	dev->next_id = dev->max_blocks + 1;
	set_capacity(dev->disk, 0);
	mutex_unlock(&dev->lock);
	return len;
}
static DEVICE_ATTR_WO(reset);

static ssize_t mem_used_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sysfs_emit(buf, "0\n");
}
static DEVICE_ATTR_RO(mem_used);
static ssize_t orig_data_size_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sysfs_emit(buf, "0\n");
}
static DEVICE_ATTR_RO(orig_data_size);
static ssize_t compr_data_size_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sysfs_emit(buf, "0\n");
}
static DEVICE_ATTR_RO(compr_data_size);

static struct attribute *zram_zms_attrs[] = {
	&dev_attr_disksize.attr,
	&dev_attr_comp_algorithm.attr,
	&dev_attr_reset.attr,
	&dev_attr_mem_used.attr,
	&dev_attr_orig_data_size.attr,
	&dev_attr_compr_data_size.attr,
	NULL,
};
static const struct attribute_group zram_zms_attr_group = {
	.attrs = zram_zms_attrs,
};

static struct class *zram_control_class;
static ssize_t hot_add_show(const struct class *c, const struct class_attribute *a, char *buf)
{
	return sysfs_emit(buf, "0\n");
}
static ssize_t hot_add_store(const struct class *c, const struct class_attribute *a,
			     const char *buf, size_t len)
{
	return len;
}
static CLASS_ATTR_RW(hot_add);
static ssize_t hot_remove_store(const struct class *c, const struct class_attribute *a,
				const char *buf, size_t len)
{
	return -EINVAL;
}
static CLASS_ATTR_WO(hot_remove);

static int zram_sysfs_add(struct zmsb_dev *dev)
{
	int ret;

	dev_set_drvdata(&dev->disk->part0->bd_device, dev);
	ret = sysfs_create_group(&dev->disk->part0->bd_device.kobj,
				 &zram_zms_attr_group);
	if (ret)
		return ret;
	return 0;
}

static int zmsb_probe(void)
{
	struct zmsb_dev *dev;
	u32 max_blocks;
	int ret;

	if (zmsb)
		return -EBUSY;
	if (!zmsb_mb)
		return 0;

	max_blocks = (zmsb_mb << 20) / ZMSB_BLOCK_SIZE;
	if (!max_blocks)
		return -EINVAL;

	dev = kzalloc(sizeof(*dev), GFP_KERNEL);
	mutex_init(&dev->lock);
	if (!dev)
		return -ENOMEM;
	dev->max_blocks = max_blocks;

	dev->store = vzalloc((size_t)max_blocks * ZMSB_BLOCK_SIZE);
	dev->committed = bitmap_zalloc(max_blocks, GFP_KERNEL);
	dev->map = vzalloc((size_t)max_blocks * sizeof(*dev->map));
	dev->raw = kvcalloc(max_blocks, sizeof(*dev->raw), GFP_KERNEL);
	dev->next_id = max_blocks + 1;
	if (!dev->store || !dev->committed || !dev->map || !dev->raw) {
		ret = -ENOMEM;
		goto err_free;
	}

	ret = zms_init(&dev->zms, &zmsb_backing_ops, dev, max_blocks,
		       max_blocks, 16);
	if (ret)
		goto err_free;
	ret = hddc_init(&dev->hddc, &dev->zms, max_blocks);
	if (ret)
		goto err_zms;

	dev->tag_set.ops = &zmsb_mq_ops;
	dev->tag_set.nr_hw_queues = 1;
	dev->tag_set.queue_depth = 128;
	dev->tag_set.numa_node = NUMA_NO_NODE;
	dev->tag_set.flags = BLK_MQ_F_SHOULD_MERGE | BLK_MQ_F_BLOCKING;
	dev->tag_set.driver_data = dev;
	ret = blk_mq_alloc_tag_set(&dev->tag_set);
	if (ret)
		goto err_hddc;

	dev->disk = blk_mq_alloc_disk(&dev->tag_set, dev);
	if (IS_ERR(dev->disk)) {
		ret = PTR_ERR(dev->disk);
		goto err_tags;
	}
	dev->major = register_blkdev(0, "zram");
	if (dev->major <= 0) {
		ret = dev->major ? dev->major : -EBUSY;
		goto err_disk;
	}
	dev->disk->major = dev->major;
	dev->disk->first_minor = 0;
	dev->disk->minors = 1;
	dev->disk->fops = &zmsb_fops;
	dev->disk->private_data = dev;
	/* 4 KiB logical blocks: mkswap/swap will submit full-block bios. */
	/* loop and partition scanners submit 512-byte units; the driver
	 * coalesces them into 4K blocks internally. */
	blk_queue_logical_block_size(dev->disk->queue, 512);
	blk_queue_physical_block_size(dev->disk->queue, ZMSB_BLOCK_SIZE);
	blk_queue_io_min(dev->disk->queue, ZMSB_BLOCK_SIZE);
	blk_queue_flag_set(QUEUE_FLAG_NONROT, dev->disk->queue);
	strscpy(dev->disk->disk_name, ZMSB_NAME, DISK_NAME_LEN);
	set_capacity(dev->disk, (sector_t)max_blocks * ZMSB_SECTORS);
	ret = add_disk(dev->disk);
	if (ret)
		goto err_disk;
	ret = zram_sysfs_add(dev);
	if (ret) {
		pr_err("zram_zms: sysfs add failed %d\n", ret);
		del_gendisk(dev->disk);
		goto err_disk;
	}

	zmsb = dev;
	pr_info("zram_zms: %u MiB, %u blocks, zstd+HDDC\n", zmsb_mb, max_blocks);
	return 0;

err_disk:
	put_disk(dev->disk);
	if (dev->major > 0)
		unregister_blkdev(dev->major, "zram");
err_tags:
	blk_mq_free_tag_set(&dev->tag_set);
err_hddc:
	hddc_destroy(&dev->hddc);
err_zms:
	zms_destroy(&dev->zms);
err_free:
	bitmap_free(dev->committed);
	vfree(dev->map);
	if (dev->raw) {
		u32 i;
		for (i = 0; i < dev->max_blocks; i++)
			kvfree(dev->raw[i]);
		kvfree(dev->raw);
	}
	vfree(dev->store);
	kfree(dev);
	return ret;
}

static void __exit zmsb_exit(void)
{
	struct zmsb_dev *dev = zmsb;

	if (zmsb_wq) {
		destroy_workqueue(zmsb_wq);
		zmsb_wq = NULL;
	}
	if (zmsb_dir)
		debugfs_remove_recursive(zmsb_dir);
	if (zram_control_class) {
		class_remove_file(zram_control_class, &class_attr_hot_add);
		class_remove_file(zram_control_class, &class_attr_hot_remove);
		class_destroy(zram_control_class);
		zram_control_class = NULL;
	}
	if (!dev)
		return;
	del_gendisk(dev->disk);
	unregister_blkdev(dev->major, "zmsb");
	put_disk(dev->disk);
	blk_mq_free_tag_set(&dev->tag_set);
	hddc_destroy(&dev->hddc);
	zms_destroy(&dev->zms);
	bitmap_free(dev->committed);
	vfree(dev->map);
	if (dev->raw) {
		u32 i;
		for (i = 0; i < dev->max_blocks; i++)
			kvfree(dev->raw[i]);
		kvfree(dev->raw);
	}
	vfree(dev->store);
	kfree(dev);
	zmsb = NULL;
}


static int zmsb_format(void)
{
	struct zmsb_dev *dev = zmsb;
	union swap_header *h;
	u64 pages;
	u8 *buf;
	int ret;

	if (!dev)
		return -ENODEV;
	buf = kzalloc(ZMSB_BLOCK_SIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	h = (union swap_header *)buf;
	pages = (u64)dev->max_blocks * ZMSB_BLOCK_SIZE / PAGE_SIZE;
	h->info.version = 1;
	h->info.last_page = pages - 1;
	memcpy(h->magic.magic, "SWAPSPACE2", 10);
	memcpy(h->info.sws_volume, "zram", 4);
	ret = zmsb_store_block(dev, 0, buf);
	kfree(buf);
	return ret;
}

static ssize_t zmsb_format_write(struct file *file, const char __user *buf,
				 size_t len, loff_t *off)
{
	int ret = zmsb_format();

	return ret ? ret : len;
}

static const struct file_operations zmsb_format_fops = {
	.write = zmsb_format_write,
	.llseek = no_llseek,
};

static ssize_t zmsb_start_write(struct file *file, const char __user *buf,
				  size_t len, loff_t *off)
{
	int ret;

	if (zmsb)
		return -EBUSY;
	ret = zmsb_probe();
	return ret ? ret : len;
}

static const struct file_operations zmsb_start_fops = {
	.write = zmsb_start_write,
	.llseek = no_llseek,
};

static int __init zmsb_init(void)
{
	zmsb_dir = debugfs_create_dir("zmsb", NULL);
	zram_control_class = class_create("zram-control");
	if (IS_ERR(zram_control_class))
		return PTR_ERR(zram_control_class);
	class_create_file(zram_control_class, &class_attr_hot_add);
	class_create_file(zram_control_class, &class_attr_hot_remove);
	zmsb_wq = alloc_workqueue("zram_zms", WQ_UNBOUND | WQ_MEM_RECLAIM, 0);
	if (!zmsb_wq)
		return -ENOMEM;
	if (!zmsb_auto) {
		debugfs_create_file("start", 0200, zmsb_dir, NULL,
				    &zmsb_start_fops);
	debugfs_create_file("format", 0200, zmsb_dir, NULL,
			    &zmsb_format_fops);
		pr_info("zmsb: auto=0, write 1 to /sys/kernel/debug/zmsb/start\n");
		return 0;
	}
	return zmsb_probe();
}

module_init(zmsb_init);
module_exit(zmsb_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("ZMS/HDDC compressed block device");
