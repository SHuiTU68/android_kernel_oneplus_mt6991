// SPDX-License-Identifier: GPL-2.0
/*
 * ZMS block-device backend.
 *
 * The caller opens the block device (typically a loop device created by the
 * module) and hands it to ZMS.  Reads/writes are single 4 KiB bios and never
 * go through the swap address space or the page cache, so reclaim can never
 * see a synthetic swapcache folio here.
 */
#include <linux/bio.h>
#include <linux/blkdev.h>
#include <linux/highmem.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include "zms_blkdev.h"

static struct bio *zms_bio_alloc(struct zms_blkdev *b, u32 block_id,
				 struct page *page, blk_opf_t opf)
{
	struct bio *bio;

	bio = bio_alloc(b->bdev, 1, opf, GFP_NOIO);
	if (!bio)
		return NULL;

	bio->bi_iter.bi_sector =
		(sector_t)block_id * (b->block_size >> SECTOR_SHIFT);
	if (bio_add_page(bio, page, b->block_size, 0) != b->block_size) {
		bio_put(bio);
		return NULL;
	}
	return bio;
}

int zms_blkdev_init(struct zms_blkdev *b, struct block_device *bdev,
		    u32 block_size)
{
	if (!b || !bdev || !block_size ||
	    (block_size & (block_size - 1)) ||
	    block_size < 512 || block_size > PAGE_SIZE)
		return -EINVAL;

	b->bdev = bdev;
	b->block_size = block_size;
	return 0;
}

void zms_blkdev_destroy(struct zms_blkdev *b)
{
	if (b)
		memset(b, 0, sizeof(*b));
}

int zms_blkdev_read(void *ctx, u32 block_id, void *buf)
{
	struct zms_blkdev *b = ctx;
	struct page *page;
	struct bio *bio;
	int ret = 0;

	if (!b || !b->bdev || !buf)
		return -EINVAL;

	page = alloc_page(GFP_NOIO);
	if (!page)
		return -ENOMEM;

	bio = zms_bio_alloc(b, block_id, page, REQ_OP_READ);
	if (!bio) {
		__free_page(page);
		return -ENOMEM;
	}

	submit_bio_wait(bio);
	if (bio->bi_status)
		ret = blk_status_to_errno(bio->bi_status);
	else
		memcpy(buf, page_address(page), b->block_size);

	bio_put(bio);
	__free_page(page);
	return ret;
}

int zms_blkdev_write(void *ctx, u32 block_id, const void *buf)
{
	struct zms_blkdev *b = ctx;
	struct page *page;
	struct bio *bio;
	int ret = 0;

	if (!b || !b->bdev || !buf)
		return -EINVAL;

	page = alloc_page(GFP_NOIO);
	if (!page)
		return -ENOMEM;
	memcpy(page_address(page), buf, b->block_size);

	bio = zms_bio_alloc(b, block_id, page, REQ_OP_WRITE | REQ_SYNC);
	if (!bio) {
		__free_page(page);
		return -ENOMEM;
	}

	submit_bio_wait(bio);
	if (bio->bi_status)
		ret = blk_status_to_errno(bio->bi_status);

	bio_put(bio);
	__free_page(page);
	return ret;
}

int zms_blkdev_commit(void *ctx, u32 block_id, u32 generation)
{
	struct zms_blkdev *b = ctx;

	(void)block_id;
	(void)generation;

	if (!b || !b->bdev)
		return -EINVAL;
	return blkdev_issue_flush(b->bdev);
}
