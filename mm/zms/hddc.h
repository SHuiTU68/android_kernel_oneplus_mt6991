/* SPDX-License-Identifier: GPL-2.0 */
/*
 * HDDC - in-memory alias/delta front-end for ZMS.
 *
 * HDDC keeps only raw streams in ZMS.  An identical stream becomes an alias
 * slot, a sufficiently similar stream becomes a delta slot.  Alias/delta
 * slots are memory-only and pin their base raw object while they exist.
 */
#ifndef _LINUX_HDDC_H
#define _LINUX_HDDC_H

#include <linux/types.h>
#include <linux/mutex.h>
#include "zms.h"

enum hddc_kind {
	HDDC_RAW = 0,
	HDDC_ALIAS,
	HDDC_DELTA,
};

struct hddc_dev {
	struct mutex lock;
	struct zms_dev *zms;
	u32 max_slots;
	struct hddc_slot *slots;
};

int hddc_init(struct hddc_dev *hdev, struct zms_dev *zms, u32 max_slots);
void hddc_destroy(struct hddc_dev *hdev);

/*
 * Store a compressed stream.  Returns 0 for a raw/alias/delta slot.
 * hddc_load() returns 0 and fills the caller buffer with the original stream.
 * Base raw objects cannot be evicted while alias/delta slots reference them.
 */
int hddc_store(struct hddc_dev *hdev, u32 obj_id, const void *data, size_t len);
int hddc_load(struct hddc_dev *hdev, u32 obj_id, void *buf, size_t len);
int hddc_evict(struct hddc_dev *hdev, u32 obj_id);

#endif /* _LINUX_HDDC_H */
