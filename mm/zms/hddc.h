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
	atomic64_t	pins;
	atomic64_t	reclaims;
	atomic64_t	reclaim_busy;
};

struct hddc_dev {
	struct mutex		lock;
	struct zms_dev		*zms;
	u32			max_slots;
	struct hddc_slot	*slots;
	u32			next_obj_id;
	u64			lru_seq;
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
int hddc_load_len(struct hddc_dev *hdev, u32 obj_id, void *buf, size_t len,
		  size_t *out_len);
int hddc_evict(struct hddc_dev *hdev, u32 obj_id);

/*
 * Pin a raw base so reclaim cannot evict it.  Pins are not persistent and
 * must be dropped by the caller before the slot can be reclaimed.
 */
int hddc_pin(struct hddc_dev *hdev, u32 obj_id);
int hddc_unpin(struct hddc_dev *hdev, u32 obj_id);

/*
 * Production reclaim: evict up to @max_evict unpinned raw bases, oldest
 * first.  Aliases/deltas on a base are promoted before the base is dropped.
 * Returns the number reclaimed, 0 if nothing was reclaimable, or -EBUSY if
 * every candidate is pinned.
 */
int hddc_reclaim(struct hddc_dev *hdev, u32 max_evict);

/*
 * Compress @page with @alg (e.g. "zstd", "lz4"), then store the compressed
 * stream in HDDC.  This is the compressor/HDDC join used by the memcomp
 * integration path: identical compressed streams become aliases, similar
 * ones become deltas, and only raw streams reach ZMS.
 */
int hddc_compress_store(struct hddc_dev *hdev, u32 obj_id, const void *page,
			size_t page_len, const char *alg, bool dedup,
			size_t *clen);
int hddc_store_raw(struct hddc_dev *hdev, u32 obj_id, const void *data, size_t len);

#endif /* _LINUX_HDDC_H */
