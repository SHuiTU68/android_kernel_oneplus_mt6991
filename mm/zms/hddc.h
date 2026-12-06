/* SPDX-License-Identifier: GPL-2.0 */
/*
 * HDDC - in-memory alias/delta front-end for ZMS.
 *
 * HDDC keeps only raw streams in ZMS.  An identical stream becomes an alias
 * slot, a similar stream becomes a delta slot.  Alias/delta slots are
 * memory-only.  A base raw object is pinned while aliases/deltas reference
 * it; hddc_evict() promotes those slots to independent raw objects first, so
 * a base is never silently lost.
 */
#ifndef _LINUX_HDDC_H
#define _LINUX_HDDC_H

#include <linux/atomic.h>
#include <linux/types.h>
#include <linux/mutex.h>
#include "zms.h"

struct dentry;

enum hddc_kind {
	HDDC_RAW = 0,
	HDDC_ALIAS,
	HDDC_DELTA,
};

struct hddc_stats {
	atomic64_t	raw_stores;
	atomic64_t	alias_stores;
	atomic64_t	delta_stores;
	atomic64_t	fallbacks;
	atomic64_t	promotions;
	atomic64_t	alias_loads;
	atomic64_t	delta_loads;
	atomic64_t	delta_bytes;
	atomic64_t	evict_busy;
};

struct hddc_dev {
	struct mutex		lock;
	struct zms_dev		*zms;
	u32			max_slots;
	struct hddc_slot	*slots;
	u32			next_obj_id;
	struct hddc_stats	stats;
	struct dentry		*debugfs_dir;
};

int hddc_init(struct hddc_dev *hdev, struct zms_dev *zms, u32 max_slots);
void hddc_destroy(struct hddc_dev *hdev);

/*
 * Store a compressed stream.  Returns 0 for a raw/alias/delta slot.
 * hddc_load() returns 0 and fills the caller buffer with the original stream.
 * hddc_evict() promotes aliases/deltas of a raw base before dropping it.
 */
int hddc_store(struct hddc_dev *hdev, u32 obj_id, const void *data, size_t len);
int hddc_load(struct hddc_dev *hdev, u32 obj_id, void *buf, size_t len);
int hddc_evict(struct hddc_dev *hdev, u32 obj_id);

#endif /* _LINUX_HDDC_H */
