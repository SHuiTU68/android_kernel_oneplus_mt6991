// SPDX-License-Identifier: GPL-2.0
/*
 * ZMS kernel skeleton: 4 KiB backing blocks, journaled commit, async write
 * queue.  No memcomp hook, no writeback, no block device registration.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/bitmap.h>
#include <linux/crc32.h>
#include <linux/string.h>
#include <linux/errno.h>
#include <linux/overflow.h>
#include <linux/build_bug.h>
#include <linux/debugfs.h>
#include <linux/blkdev.h>
#include <linux/seq_file.h>
#include "zms.h"
#include "zms_blkdev.h"

static_assert(sizeof(struct zms_block_hdr) == ZMS_HDR_LEN);
static_assert(sizeof(struct zms_entry) == ZMS_ENTRY_SIZE);
static_assert(ZMS_DATA_OFF == ZMS_HDR_LEN +
	      ZMS_MAX_OBJECTS * ZMS_ENTRY_SIZE);

static inline struct zms_block_hdr *zms_hdr(void *buf)
{
	return (struct zms_block_hdr *)buf;
}

static inline struct zms_entry *zms_entries(void *buf)
{
	return (struct zms_entry *)((u8 *)buf + ZMS_HDR_LEN);
}

static inline u8 *zms_data(void *buf)
{
	return (u8 *)buf + ZMS_DATA_OFF;
}

static u32 zms_block_crc(void *buf, u16 count, u16 used)
{
	struct zms_block_hdr h = *zms_hdr(buf);
	u32 crc;

	h.crc = 0;
	crc = crc32(0, (const u8 *)&h, sizeof(h));
	return crc32(crc, (const u8 *)buf + ZMS_HDR_LEN,
		     (u32)count * ZMS_ENTRY_SIZE + used);
}

static int zms_validate_block(void *buf, u32 block_id)
{
	struct zms_block_hdr *h = zms_hdr(buf);
	struct zms_entry *e = zms_entries(buf);
	u32 i, body;

	if (memcmp(h->magic, ZMS_MAGIC, 4))
		return -EBADMSG;
	if (le16_to_cpu(h->version) != ZMS_VERSION ||
	    le16_to_cpu(h->hdr_len) != ZMS_HDR_LEN)
		return -EBADMSG;
	if (le32_to_cpu(h->block_id) != block_id)
		return -EBADMSG;
	if (le16_to_cpu(h->count) > ZMS_MAX_OBJECTS)
		return -EBADMSG;
	if (le16_to_cpu(h->used) > ZMS_DATA_CAP)
		return -EBADMSG;

	body = (u32)le16_to_cpu(h->count) * ZMS_ENTRY_SIZE +
	       le16_to_cpu(h->used);
	if (body > ZMS_BLOCK_SIZE - ZMS_HDR_LEN)
		return -EBADMSG;
	if (zms_block_crc(buf, le16_to_cpu(h->count), le16_to_cpu(h->used)) !=
	    le32_to_cpu(h->crc))
		return -EBADMSG;

	for (i = 0; i < le16_to_cpu(h->count); i++) {
		if (le16_to_cpu(e[i].offset) + le16_to_cpu(e[i].length) >
		    le16_to_cpu(h->used))
			return -EBADMSG;
	}
	return 0;
}

static struct zms_slot *zms_find_slot(struct zms_dev *dev, u32 obj_id)
{
	u32 i;

	for (i = 0; i < dev->max_slots; i++)
		if (dev->slots[i].live && dev->slots[i].h.obj_id == obj_id)
			return &dev->slots[i];
	return NULL;
}

static struct zms_slot *zms_alloc_slot(struct zms_dev *dev)
{
	u32 i;

	for (i = 0; i < dev->max_slots; i++)
		if (!dev->slots[i].live)
			return &dev->slots[i];
	return NULL;
}

static int zms_alloc_block(struct zms_dev *dev, u32 *block_id)
{
	u32 id = find_first_zero_bit(dev->free_map, dev->max_blocks);

	if (id >= dev->max_blocks)
		return -ENOSPC;
	__set_bit(id, dev->free_map);
	dev->nr_free--;
	*block_id = id;
	return 0;
}

static void zms_free_block(struct zms_dev *dev, u32 block_id)
{
	if (block_id >= dev->max_blocks)
		return;
	if (test_and_clear_bit(block_id, dev->free_map))
		dev->nr_free++;
}

static bool zms_pending_contains(struct zms_dev *dev, u32 obj_id)
{
	u32 i;

	for (i = 0; i < dev->pending_cnt; i++)
		if (dev->pending[i].obj_id == obj_id)
			return true;
	return false;
}

static void zms_drop_pending(struct zms_dev *dev)
{
	u32 i;

	for (i = 0; i < dev->pending_cnt; i++)
		kfree(dev->pending[i].data);
	dev->pending_cnt = 0;
}

static int zms_commit_block(struct zms_dev *dev, u32 block_id, u32 generation)
{
	int ret;

	ret = dev->ops->commit(dev->ops_ctx, block_id, generation);
	if (ret)
		return ret;
	dev->journal.commit_gen[block_id] = generation;
	return 0;
}

static int zms_flush_locked(struct zms_dev *dev)
{
	struct zms_block_hdr *h;
	struct zms_entry *e;
	struct zms_slot *slots[ZMS_MAX_OBJECTS];
	struct zms_slot *slot;
	void *buf;
	u32 block_id, generation;
	u32 i, used = 0, reserved = 0;
	int ret;

	if (!dev->pending_cnt)
		return 0;

	if (dev->pending_cnt > ZMS_MAX_OBJECTS)
		return -EINVAL;

	/* Reserve all slots before writing, so a commit never loses its map. */
	for (i = 0; i < dev->pending_cnt; i++) {
		slot = zms_alloc_slot(dev);
		if (!slot) {
			ret = -ENOSPC;
			goto err_slots;
		}
		slot->live = true;	/* reserved */
		slots[i] = slot;
		reserved++;
	}

	for (i = 0; i < dev->pending_cnt; i++) {
		if (used + dev->pending[i].len > ZMS_DATA_CAP) {
			ret = -ENOSPC;
			goto err_slots;
		}
		used += dev->pending[i].len;
	}

	ret = zms_alloc_block(dev, &block_id);
	if (ret)
		goto err_slots;

	generation = ++dev->generation;
	buf = kzalloc(ZMS_BLOCK_SIZE, GFP_NOFS);
	if (!buf) {
		ret = -ENOMEM;
		goto err_block;
	}

	h = zms_hdr(buf);
	memcpy(h->magic, ZMS_MAGIC, 4);
	h->version = cpu_to_le16(ZMS_VERSION);
	h->hdr_len = cpu_to_le16(ZMS_HDR_LEN);
	h->block_id = cpu_to_le32(block_id);
	h->generation = cpu_to_le32(generation);
	h->count = cpu_to_le16(dev->pending_cnt);
	h->used = cpu_to_le16(used);
	h->flags = cpu_to_le16(ZMS_F_RAW);

	e = zms_entries(buf);
	used = 0;
	for (i = 0; i < dev->pending_cnt; i++) {
		struct zms_pending_obj *p = &dev->pending[i];

		e[i].offset = cpu_to_le16(used);
		e[i].length = cpu_to_le16(p->len);
		e[i].flags = cpu_to_le16(ZMS_F_RAW);
		e[i].hash = cpu_to_le32(crc32(0, p->data, p->len));
		e[i].obj_id = cpu_to_le32(p->obj_id);
		memcpy(zms_data(buf) + used, p->data, p->len);
		used += p->len;
	}
	h->crc = cpu_to_le32(zms_block_crc(buf, dev->pending_cnt, used));

	ret = dev->ops->write_block(dev->ops_ctx, block_id, buf, ZMS_BLOCK_SIZE);
	if (ret)
		goto err_buf;

	ret = zms_commit_block(dev, block_id, generation);
	if (ret)
		goto err_buf;

	for (i = 0; i < dev->pending_cnt; i++) {
		struct zms_pending_obj *p = &dev->pending[i];

		slots[i]->h.block_id = block_id;
		slots[i]->h.offset = le16_to_cpu(e[i].offset);
		slots[i]->h.length = p->len;
		slots[i]->h.generation = generation;
		slots[i]->h.obj_id = p->obj_id;
		slots[i]->h.crc = le32_to_cpu(e[i].hash);
		kfree(p->data);
	}
	dev->pending_cnt = 0;
	kfree(buf);
	return 0;

err_buf:
	kfree(buf);
err_block:
	zms_free_block(dev, block_id);
err_slots:
	for (i = 0; i < reserved; i++)
		slots[i]->live = false;
	return ret;
}

int zms_store(struct zms_dev *dev, u32 obj_id, const void *data, size_t len)
{
	struct zms_pending_obj *p;
	int ret;

	if (!dev || !data || !len || len > ZMS_DATA_CAP)
		return -E2BIG;

	mutex_lock(&dev->lock);

	if (zms_find_slot(dev, obj_id) || zms_pending_contains(dev, obj_id)) {
		ret = -EEXIST;
		goto out;
	}

	if (dev->pending_cnt == ZMS_MAX_OBJECTS) {
		ret = zms_flush_locked(dev);
		if (ret)
			goto out;
	}

	p = &dev->pending[dev->pending_cnt];
	p->data = kmemdup(data, len, GFP_NOFS);
	if (!p->data) {
		ret = -ENOMEM;
		goto out;
	}
	p->obj_id = obj_id;
	p->len = len;
	dev->pending_cnt++;

	if (dev->pending_cnt >= dev->batch_objects) {
		ret = zms_flush_locked(dev);
		if (ret)
			goto out;
	}

	ret = 0;
out:
	mutex_unlock(&dev->lock);
	return ret;
}

int zms_flush(struct zms_dev *dev)
{
	int ret;

	if (!dev)
		return -EINVAL;
	mutex_lock(&dev->lock);
	ret = zms_flush_locked(dev);
	mutex_unlock(&dev->lock);
	return ret;
}

static int zms_read_block(struct zms_dev *dev, u32 block_id, void **out)
{
	void *buf;
	int ret;

	buf = kmalloc(ZMS_BLOCK_SIZE, GFP_NOFS);
	if (!buf)
		return -ENOMEM;

	ret = dev->ops->read_block(dev->ops_ctx, block_id, buf, ZMS_BLOCK_SIZE);
	if (ret) {
		kfree(buf);
		return ret;
	}
	ret = zms_validate_block(buf, block_id);
	if (ret) {
		kfree(buf);
		return ret;
	}
	*out = buf;
	return 0;
}

int zms_load(struct zms_dev *dev, u32 obj_id, void *buf, size_t len)
{
	struct zms_slot *slot;
	struct zms_block_hdr *h;
	struct zms_entry *e;
	void *block = NULL;
	u32 i;
	int ret;

	if (!dev || !buf)
		return -EINVAL;

	mutex_lock(&dev->lock);
	slot = zms_find_slot(dev, obj_id);
	if (!slot) {
		ret = -ENOENT;
		goto out;
	}

	ret = zms_read_block(dev, slot->h.block_id, &block);
	if (ret)
		goto out;

	h = zms_hdr(block);
	e = zms_entries(block);
	if (le32_to_cpu(h->generation) != slot->h.generation ||
	    len < slot->h.length) {
		ret = -EBADMSG;
		goto out_block;
	}

	ret = -ENOENT;
	for (i = 0; i < le16_to_cpu(h->count); i++) {
		if (le32_to_cpu(e[i].obj_id) != obj_id)
			continue;
		if (le16_to_cpu(e[i].offset) != slot->h.offset ||
		    le16_to_cpu(e[i].length) != slot->h.length ||
		    le32_to_cpu(e[i].hash) != slot->h.crc) {
			ret = -EBADMSG;
			break;
		}
		/*
		 * The entry hash is covered by the block CRC, but the payload
		 * itself is not: detect bit rot / partial writes before handing
		 * corrupted bytes back to the caller.
		 */
		if (crc32(0, zms_data(block) + slot->h.offset,
			  slot->h.length) != slot->h.crc) {
			ret = -EBADMSG;
			break;
		}
		memcpy(buf, zms_data(block) + slot->h.offset, slot->h.length);
		ret = 0;
		break;
	}

out_block:
	kfree(block);
out:
	mutex_unlock(&dev->lock);
	return ret;
}

int zms_evict(struct zms_dev *dev, u32 obj_id)
{
	struct zms_slot *slot;

	if (!dev)
		return -EINVAL;
	mutex_lock(&dev->lock);
	slot = zms_find_slot(dev, obj_id);
	if (!slot) {
		mutex_unlock(&dev->lock);
		return -ENOENT;
	}
	/*
	 * Skeleton: alias/delta promotion is not implemented yet.  A raw slot
	 * is simply marked dead; GC reclaims blocks with no live slots.
	 */
	slot->live = false;
	mutex_unlock(&dev->lock);
	return 0;
}

int zms_recover(struct zms_dev *dev)
{
	u32 id;
	int ret = 0;

	if (!dev || !dev->ops->read_commit)
		return -EOPNOTSUPP;

	mutex_lock(&dev->lock);
	memset(dev->slots, 0, array_size(dev->max_slots, sizeof(*dev->slots)));
	bitmap_zero(dev->free_map, dev->max_blocks);
	dev->nr_free = dev->max_blocks;

	for (id = 0; id < dev->max_blocks; id++) {
		struct zms_block_hdr *h;
		struct zms_entry *e;
		void *block = NULL;
		u32 committed = 0, i;

		if (dev->ops->read_commit(dev->ops_ctx, id, &committed))
			continue;
		if (!committed) {
			zms_free_block(dev, id);
			continue;
		}

		if (zms_read_block(dev, id, &block)) {
			zms_free_block(dev, id);
			continue;
		}

		h = zms_hdr(block);
		e = zms_entries(block);
		if (le32_to_cpu(h->generation) != committed) {
			kfree(block);
			zms_free_block(dev, id);
			continue;
		}

		if (!test_and_set_bit(id, dev->free_map))
			dev->nr_free--;

		for (i = 0; i < le16_to_cpu(h->count); i++) {
			struct zms_slot *slot = zms_alloc_slot(dev);

			if (!slot) {
				ret = -ENOSPC;
				kfree(block);
				goto out;
			}
			slot->live = true;
			slot->h.block_id = id;
			slot->h.offset = le16_to_cpu(e[i].offset);
			slot->h.length = le16_to_cpu(e[i].length);
			slot->h.generation = committed;
			slot->h.obj_id = le32_to_cpu(e[i].obj_id);
			slot->h.crc = le32_to_cpu(e[i].hash);
		}
		kfree(block);
	}

out:
	mutex_unlock(&dev->lock);
	return ret;
}

int zms_gc(struct zms_dev *dev)
{
	unsigned long *used;
	u32 id;
	int reclaimed = 0;

	if (!dev)
		return -EINVAL;

	used = bitmap_zalloc(dev->max_blocks, GFP_KERNEL);
	if (!used)
		return -ENOMEM;

	mutex_lock(&dev->lock);
	for (id = 0; id < dev->max_slots; id++) {
		if (!dev->slots[id].live)
			continue;
		if (dev->slots[id].h.block_id >= dev->max_blocks)
			continue;
		__set_bit(dev->slots[id].h.block_id, used);
	}

	for (id = 0; id < dev->max_blocks; id++) {
		if (!test_bit(id, dev->free_map) || test_bit(id, used))
			continue;
		/*
		 * No live slot points at this block.  Invalidate the durable
		 * commit record first, then release the block.
		 */
		if (dev->ops->commit(dev->ops_ctx, id, 0))
			continue;
		dev->journal.commit_gen[id] = 0;
		zms_free_block(dev, id);
		reclaimed++;
	}
	mutex_unlock(&dev->lock);
	bitmap_free(used);
	return reclaimed;
}

static void zms_async_worker(struct work_struct *work)
{
	struct zms_async_req *req = container_of(work, struct zms_async_req, work);
	struct zms_dev *dev = req->dev;
	int ret;

	ret = dev->ops->write_block(dev->ops_ctx, req->block_id, req->buf,
				    ZMS_BLOCK_SIZE);
	if (!ret)
		ret = dev->ops->commit(dev->ops_ctx, req->block_id,
				       req->generation);
	mutex_lock(&dev->lock);
	if (!ret)
		dev->journal.commit_gen[req->block_id] = req->generation;
	else
		zms_free_block(dev, req->block_id);
	mutex_unlock(&dev->lock);

	kfree(req->buf);
	kfree(req);
	atomic_dec(&dev->async_queued);
}

int zms_async_write(struct zms_dev *dev, const void *buf, size_t len)
{
	struct zms_async_req *req;
	u32 block_id;
	int ret;

	if (!dev || !buf || len != ZMS_BLOCK_SIZE)
		return -EINVAL;

	if (atomic_read(&dev->async_queued) >= ZMS_ASYNC_MAX)
		return -EBUSY;

	req = kzalloc(sizeof(*req), GFP_NOFS);
	if (!req)
		return -ENOMEM;
	req->buf = kmemdup(buf, len, GFP_NOFS);
	if (!req->buf) {
		kfree(req);
		return -ENOMEM;
	}

	mutex_lock(&dev->lock);
	ret = zms_alloc_block(dev, &block_id);
	if (ret) {
		mutex_unlock(&dev->lock);
		kfree(req->buf);
		kfree(req);
		return ret;
	}
	req->block_id = block_id;
	req->generation = ++dev->generation;
	req->dev = dev;
	mutex_unlock(&dev->lock);

	INIT_WORK(&req->work, zms_async_worker);
	atomic_inc(&dev->async_queued);
	if (!queue_work(dev->wq, &req->work)) {
		mutex_lock(&dev->lock);
		zms_free_block(dev, block_id);
		mutex_unlock(&dev->lock);
		atomic_dec(&dev->async_queued);
		kfree(req->buf);
		kfree(req);
		return -EBUSY;
	}
	return 0;
}

u32 zms_async_pending(struct zms_dev *dev)
{
	return dev ? atomic_read(&dev->async_queued) : 0;
}

int zms_init(struct zms_dev *dev, const struct zms_backing_ops *ops,
	     void *ops_ctx, u32 max_blocks, u32 max_slots, u32 batch_objects)
{
	if (!dev || !ops || !ops->read_block || !ops->write_block ||
	    !ops->commit || !max_blocks || !max_slots)
		return -EINVAL;

	memset(dev, 0, sizeof(*dev));
	mutex_init(&dev->lock);
	dev->ops = ops;
	dev->ops_ctx = ops_ctx;
	dev->max_blocks = max_blocks;
	dev->max_slots = max_slots;
	dev->batch_objects = clamp_t(u32, batch_objects, 1, ZMS_MAX_OBJECTS);

	dev->slots = kvcalloc(max_slots, sizeof(*dev->slots), GFP_KERNEL);
	dev->free_map = bitmap_zalloc(max_blocks, GFP_KERNEL);
	dev->journal.commit_gen = kvcalloc(max_blocks, sizeof(u32), GFP_KERNEL);
	if (!dev->slots || !dev->free_map || !dev->journal.commit_gen)
		goto err;

	dev->nr_free = max_blocks;
	dev->wq = alloc_workqueue("zms", WQ_UNBOUND | WQ_MEM_RECLAIM, 1);
	if (!dev->wq)
		goto err;

	return 0;

err:
	zms_destroy(dev);
	return -ENOMEM;
}

void zms_destroy(struct zms_dev *dev)
{
	if (!dev)
		return;
	if (dev->wq)
		destroy_workqueue(dev->wq);
	zms_drop_pending(dev);
	kvfree(dev->slots);
	bitmap_free(dev->free_map);
	kvfree(dev->journal.commit_gen);
	memset(dev, 0, sizeof(*dev));
}

/*
 * Debugfs backend attachment.  The module prepares a loop device and writes
 * its path here; ZMS can then exercise zms_blkdev without going through swap.
 */
static struct dentry *zms_debugfs_dir;
static struct bdev_handle *zms_bdev_handle;
static struct block_device *zms_bdev;
static char zms_bdev_path[128];

static ssize_t zms_backend_show(struct file *f, char __user *ubuf,
				size_t count, loff_t *ppos)
{
	char buf[256];
	int len;

	if (!zms_bdev)
		len = scnprintf(buf, sizeof(buf), "none\n");
	else
		len = scnprintf(buf, sizeof(buf), "%s %llu %u\n",
				zms_bdev_path,
				(unsigned long long)bdev_nr_bytes(zms_bdev),
				bdev_logical_block_size(zms_bdev));
	return simple_read_from_buffer(ubuf, count, ppos, buf, len);
}

static ssize_t zms_backend_store(struct file *f, const char __user *ubuf,
				 size_t count, loff_t *ppos)
{
	char path[128];
	struct bdev_handle *h;
	size_t n = min(count, sizeof(path) - 1);

	if (copy_from_user(path, ubuf, n))
		return -EFAULT;
	path[n] = '\0';
	strim(path);

	if (zms_bdev_handle) {
		bdev_release(zms_bdev_handle);
		zms_bdev_handle = NULL;
		zms_bdev = NULL;
		zms_bdev_path[0] = '\0';
	}
	if (!path[0] || !strcmp(path, "none"))
		return count;

	h = bdev_open_by_path(path, BLK_OPEN_READ | BLK_OPEN_WRITE, NULL, NULL);
	if (IS_ERR(h))
		return PTR_ERR(h);

	zms_bdev_handle = h;
	zms_bdev = h->bdev;
	strscpy(zms_bdev_path, path, sizeof(zms_bdev_path));
	pr_info("zms: backend %s (%llu bytes)\n", zms_bdev_path,
		(unsigned long long)bdev_nr_bytes(zms_bdev));
	return count;
}

static const struct file_operations zms_backend_fops = {
	.owner = THIS_MODULE,
	.read = zms_backend_show,
	.write = zms_backend_store,
};

static int zms_backend_test_show(struct seq_file *m, void *unused)
{
	struct zms_blkdev b;
	u8 *buf;
	int ret;

	if (!zms_bdev) {
		seq_puts(m, "backend: none\n");
		return 0;
	}

	buf = kmalloc(4096, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	ret = zms_blkdev_init(&b, zms_bdev, 4096);
	if (ret) {
		kfree(buf);
		seq_printf(m, "backend: init %d\n", ret);
		return 0;
	}
	ret = zms_blkdev_read(&b, 0, buf);
	seq_printf(m, "backend: read block0 ret=%d first=%*phN\n",
		   ret, ret ? 0 : 16, buf);
	kfree(buf);
	return 0;
}

static int zms_backend_test_open(struct inode *inode, struct file *file)
{
	return single_open(file, zms_backend_test_show, NULL);
}

static const struct file_operations zms_backend_test_fops = {
	.owner = THIS_MODULE,
	.open = zms_backend_test_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

static int __init zms_debugfs_init(void)
{
	zms_debugfs_dir = debugfs_create_dir("zms", NULL);
	if (!zms_debugfs_dir)
		return 0;

	debugfs_create_file("backend", 0600, zms_debugfs_dir, NULL,
			    &zms_backend_fops);
	debugfs_create_file("backend_test", 0400, zms_debugfs_dir, NULL,
			    &zms_backend_test_fops);
	return 0;
}
late_initcall(zms_debugfs_init);

static void __exit zms_debugfs_exit(void)
{
	if (zms_bdev_handle) {
		bdev_release(zms_bdev_handle);
		zms_bdev_handle = NULL;
		zms_bdev = NULL;
	}
	debugfs_remove_recursive(zms_debugfs_dir);
}
module_exit(zms_debugfs_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("ZMS compressed backing block skeleton");
