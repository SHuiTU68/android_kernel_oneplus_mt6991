/* SPDX-License-Identifier: GPL-2.0 */
/*
 * ZMS - compressed backing block store, kernel skeleton.
 *
 * This is a reference skeleton only.  It deliberately does not hook into
 * memcomp or any writeback path yet.  The on-disk format is identical to the
 * userspace model in ../zms/zms.py so both can be cross-tested.
 */
#ifndef _LINUX_ZMS_H
#define _LINUX_ZMS_H

#include <linux/types.h>
#include <linux/mutex.h>
#include <linux/workqueue.h>
#include <linux/atomic.h>

#define ZMS_BLOCK_SHIFT		12
#define ZMS_BLOCK_SIZE		(1U << ZMS_BLOCK_SHIFT)
#define ZMS_MAGIC		"ZMS1"
#define ZMS_VERSION		1
#define ZMS_HDR_LEN		32
#define ZMS_MAX_OBJECTS		16
#define ZMS_ENTRY_SIZE		14
#define ZMS_DATA_OFF		(ZMS_HDR_LEN + ZMS_MAX_OBJECTS * ZMS_ENTRY_SIZE)
#define ZMS_DATA_CAP		(ZMS_BLOCK_SIZE - ZMS_DATA_OFF)

/* Flags: raw only for now.  alias/delta flags are reserved. */
#define ZMS_F_RAW		0
#define ZMS_F_ALIAS		BIT(0)
#define ZMS_F_DELTA		BIT(1)

struct zms_block_hdr {
	u8	magic[4];
	__le16	version;
	__le16	hdr_len;
	__le32	block_id;
	__le32	generation;
	__le16	count;
	__le16	used;
	__le16	flags;
	u8	reserved[6];
	__le32	crc;
} __packed;

struct zms_entry {
	__le16	offset;
	__le16	length;
	__le16	flags;
	__le32	hash;
	__le32	obj_id;
} __packed;

struct zms_handle {
	u32	block_id;
	u16	offset;
	u16	length;
	u32	generation;
	u32	obj_id;
	u32	crc;
};

/*
 * Backing operations.  read_block/write_block are exactly one 4 KiB block.
 * commit() must make (block_id, generation) durable before returning.
 * read_commit() is used by recovery; it may return -ENOENT if the record
 * does not exist or was never committed.
 */
struct zms_backing_ops {
	int (*read_block)(void *ctx, u32 block_id, void *buf, size_t len);
	int (*write_block)(void *ctx, u32 block_id, const void *buf, size_t len);
	int (*commit)(void *ctx, u32 block_id, u32 generation);
	int (*read_commit)(void *ctx, u32 block_id, u32 *generation);
};

struct zms_slot {
	struct zms_handle	h;
	bool			live;
};

struct zms_pending_obj {
	u32	obj_id;
	u16	len;
	void	*data;
};

struct zms_dev;

struct zms_journal {
	u32	*commit_gen;	/* in-memory mirror; ops->commit is authoritative */
};

struct zms_async_req {
	struct work_struct	work;
	struct zms_dev		*dev;
	u32			block_id;
	u32			generation;
	void			*buf;
};

struct zms_dev {
	struct mutex		lock;
	const struct zms_backing_ops *ops;
	void			*ops_ctx;

	u32			max_blocks;
	u32			max_slots;
	unsigned long		*free_map;
	u32			nr_free;

	u32			generation;
	struct zms_slot		*slots;
	struct zms_journal	journal;

	struct zms_pending_obj	pending[ZMS_MAX_OBJECTS];
	u32			pending_cnt;
	u32			batch_objects;

	struct workqueue_struct	*wq;
	atomic_t		async_queued;
};

#define ZMS_ASYNC_MAX		8
#define ZMS_EXTENT_MAX		8

int zms_init(struct zms_dev *dev, const struct zms_backing_ops *ops,
	     void *ops_ctx, u32 max_blocks, u32 max_slots, u32 batch_objects);
void zms_destroy(struct zms_dev *dev);

int zms_store(struct zms_dev *dev, u32 obj_id, const void *data, size_t len);
int zms_flush(struct zms_dev *dev);
int zms_load(struct zms_dev *dev, u32 obj_id, void *buf, size_t len);
int zms_evict(struct zms_dev *dev, u32 obj_id);
int zms_recover(struct zms_dev *dev);
int zms_gc(struct zms_dev *dev);

int zms_async_write(struct zms_dev *dev, const void *buf, size_t len);
u32 zms_async_pending(struct zms_dev *dev);

#endif /* _LINUX_ZMS_H */
