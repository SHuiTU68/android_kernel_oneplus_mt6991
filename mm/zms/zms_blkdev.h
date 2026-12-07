/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_ZMS_BLKDEV_H
#define _LINUX_ZMS_BLKDEV_H

#include <linux/blkdev.h>
#include <linux/types.h>

struct zms_blkdev {
	struct block_device *bdev;
	u32 block_size;
};

int zms_blkdev_init(struct zms_blkdev *b, struct block_device *bdev,
		    u32 block_size);
void zms_blkdev_destroy(struct zms_blkdev *b);

int zms_blkdev_read(void *ctx, u32 block_id, void *buf);
int zms_blkdev_write(void *ctx, u32 block_id, const void *buf);
int zms_blkdev_commit(void *ctx, u32 block_id, u32 generation);

#endif /* _LINUX_ZMS_BLKDEV_H */
