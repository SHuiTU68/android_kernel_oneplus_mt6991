// SPDX-License-Identifier: GPL-2.0
/*
 * HDDC - in-memory alias/delta layer for ZMS.
 *
 * The raw representation lives in ZMS.  HDDC adds two memory-only slot
 * kinds:
 *   - alias: the compressed stream is byte-identical to a raw base;
 *   - delta: same length, large common prefix/suffix, literal middle.
 *
 * A raw base is pinned while aliases/deltas reference it.  HDDC never writes
 * alias/delta slots to ZMS, so a crash/reboot simply loses them and leaves
 * the raw bases intact.  That matches the design rule "converted slots are
 * memory-only".
 */
#include <linux/crc32.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/string.h>
#include "hddc.h"

#define HDDC_DELTA_MAGIC	0x48444443	/* "HDDC" */
#define HDDC_DELTA_HDR_LEN	12
#define HDDC_MIN_PREFIX		64
#define HDDC_MIN_SUFFIX		32
#define HDDC_MIN_SAVING		64

struct hddc_delta_hdr {
	__le16	prefix;
	__le16	suffix;
	__le16	middle;
	__le16	reserved;
	__le32	crc;
} __packed;

struct hddc_slot {
	bool		live;
	u8		kind;
	u32		obj_id;
	u32		base_id;	/* raw base for alias/delta */
	u32		refs;		/* aliases/deltas pinning this raw base */
	u32		crc;
	u16		len;
	u8		*delta;		/* HDDC_DELTA only, memory-only */
	u16		delta_len;
};

static u32 hddc_crc(const void *data, size_t len)
{
	return crc32_le(~0U, data, len);
}

static struct hddc_slot *hddc_find(struct hddc_dev *hdev, u32 obj_id)
{
	u32 i;

	for (i = 0; i < hdev->max_slots; i++) {
		struct hddc_slot *s = &hdev->slots[i];

		if (s->live && s->obj_id == obj_id)
			return s;
	}
	return NULL;
}

static struct hddc_slot *hddc_alloc_slot(struct hddc_dev *hdev, u32 obj_id)
{
	u32 i;

	for (i = 0; i < hdev->max_slots; i++) {
		struct hddc_slot *s = &hdev->slots[i];

		if (s->live)
			continue;
		kvfree(s->delta);
		memset(s, 0, sizeof(*s));
		s->live = true;
		s->obj_id = obj_id;
		return s;
	}
	return NULL;
}

static void hddc_free_slot(struct hddc_slot *s)
{
	kvfree(s->delta);
	memset(s, 0, sizeof(*s));
}

static struct hddc_slot *hddc_find_raw(struct hddc_dev *hdev, u32 len, u32 crc)
{
	u32 i;

	for (i = 0; i < hdev->max_slots; i++) {
		struct hddc_slot *s = &hdev->slots[i];

		if (!s->live || s->kind != HDDC_RAW)
			continue;
		if (s->len == len && s->crc == crc)
			return s;
	}
	return NULL;
}

static int hddc_build_delta(const u8 *base, const u8 *data, u16 len,
			    u8 **out, u16 *out_len)
{
	struct hddc_delta_hdr *dh;
	u16 prefix = 0, suffix = 0, middle;
	u8 *buf;
	u32 crc;

	if (len < HDDC_MIN_PREFIX + HDDC_MIN_SUFFIX + 1)
		return -EINVAL;

	while (prefix < len && base[prefix] == data[prefix])
		prefix++;
	while (suffix < len - prefix &&
	       base[len - 1 - suffix] == data[len - 1 - suffix])
		suffix++;

	if (prefix < HDDC_MIN_PREFIX || suffix < HDDC_MIN_SUFFIX)
		return -EINVAL;

	middle = len - prefix - suffix;
	if (middle > len ||
	    HDDC_DELTA_HDR_LEN + middle + HDDC_MIN_SAVING >= len)
		return -EINVAL;

	buf = kmalloc(HDDC_DELTA_HDR_LEN + middle, GFP_NOFS);
	if (!buf)
		return -ENOMEM;

	dh = (struct hddc_delta_hdr *)buf;
	dh->prefix = cpu_to_le16(prefix);
	dh->suffix = cpu_to_le16(suffix);
	dh->middle = cpu_to_le16(middle);
	dh->reserved = 0;
	crc = hddc_crc(data, len);
	dh->crc = cpu_to_le32(crc);
	memcpy(buf + HDDC_DELTA_HDR_LEN, data + prefix, middle);

	*out = buf;
	*out_len = HDDC_DELTA_HDR_LEN + middle;
	return 0;
}

static int hddc_apply_delta(const u8 *base, u16 base_len,
			    const u8 *delta, u16 delta_len,
			    u8 *out, u16 out_len)
{
	struct hddc_delta_hdr *dh = (struct hddc_delta_hdr *)delta;
	u16 prefix, suffix, middle;
	const u8 *mid;

	if (delta_len < HDDC_DELTA_HDR_LEN)
		return -EBADMSG;

	prefix = le16_to_cpu(dh->prefix);
	suffix = le16_to_cpu(dh->suffix);
	middle = le16_to_cpu(dh->middle);
	mid = delta + HDDC_DELTA_HDR_LEN;

	if (prefix > base_len || suffix > base_len - prefix ||
	    middle != delta_len - HDDC_DELTA_HDR_LEN ||
	    prefix + middle + suffix != out_len ||
	    out_len != base_len)
		return -EBADMSG;

	memcpy(out, base, prefix);
	memcpy(out + prefix, mid, middle);
	memcpy(out + prefix + middle, base + base_len - suffix, suffix);

	if (hddc_crc(out, out_len) != le32_to_cpu(dh->crc))
		return -EBADMSG;

	return 0;
}

int hddc_store(struct hddc_dev *hdev, u32 obj_id, const void *data, size_t len)
{
	struct hddc_slot *base, *s;
	u8 *base_buf = NULL;
	u8 *delta = NULL;
	u16 delta_len = 0;
	u32 crc;
	int ret;

	if (!hdev || !data || !len || len > ZMS_DATA_CAP)
		return -E2BIG;

	mutex_lock(&hdev->lock);

	if (hddc_find(hdev, obj_id)) {
		ret = -EEXIST;
		goto out;
	}

	crc = hddc_crc(data, len);
	base = hddc_find_raw(hdev, (u16)len, crc);
	if (base) {
		base_buf = kmalloc(base->len, GFP_NOFS);
		if (!base_buf) {
			ret = -ENOMEM;
			goto out;
		}
		ret = zms_load(hdev->zms, base->obj_id, base_buf, base->len);
		if (ret)
			goto out;
		if (!memcmp(base_buf, data, len)) {
			s = hddc_alloc_slot(hdev, obj_id);
			if (!s) {
				ret = -ENOSPC;
				goto out;
			}
			s->kind = HDDC_ALIAS;
			s->base_id = base->obj_id;
			s->len = (u16)len;
			s->crc = crc;
			base->refs++;
			ret = 0;
			goto out;
		}
	}

	if (base && base->len == len) {
		ret = hddc_build_delta(base_buf, data, (u16)len,
				       &delta, &delta_len);
		if (!ret) {
			s = hddc_alloc_slot(hdev, obj_id);
			if (!s) {
				ret = -ENOSPC;
				goto out;
			}
			s->kind = HDDC_DELTA;
			s->base_id = base->obj_id;
			s->len = (u16)len;
			s->crc = crc;
			s->delta = delta;
			s->delta_len = delta_len;
			delta = NULL;	/* owned by slot */
			base->refs++;
			ret = 0;
			goto out;
		}
	}

	ret = zms_store(hdev->zms, obj_id, data, len);
	if (ret)
		goto out;
	/*
	 * Make the raw base loadable before publishing a slot for it.  ZMS may
	 * otherwise keep it in the pending batch, and an immediate alias/delta
	 * load would see -ENOENT.
	 */
	ret = zms_flush(hdev->zms);
	if (ret) {
		zms_evict(hdev->zms, obj_id);
		goto out;
	}

	s = hddc_alloc_slot(hdev, obj_id);
	if (!s) {
		zms_evict(hdev->zms, obj_id);
		ret = -ENOSPC;
		goto out;
	}
	s->kind = HDDC_RAW;
	s->len = (u16)len;
	s->crc = crc;
	ret = 0;

out:
	kfree(base_buf);
	kfree(delta);
	mutex_unlock(&hdev->lock);
	return ret;
}

int hddc_load(struct hddc_dev *hdev, u32 obj_id, void *buf, size_t len)
{
	struct hddc_slot *s, *base;
	u8 *base_buf = NULL;
	u8 *delta = NULL;
	int ret;

	if (!hdev || !buf)
		return -EINVAL;

	mutex_lock(&hdev->lock);
	s = hddc_find(hdev, obj_id);
	if (!s) {
		ret = -ENOENT;
		goto out;
	}
	if (len < s->len) {
		ret = -E2BIG;
		goto out;
	}

	if (s->kind == HDDC_RAW) {
		ret = zms_load(hdev->zms, obj_id, buf, len);
		if (!ret && hddc_crc(buf, s->len) != s->crc)
			ret = -EBADMSG;
		goto out;
	}

	base = hddc_find(hdev, s->base_id);
	if (!base || base->kind != HDDC_RAW) {
		ret = -ENOENT;
		goto out;
	}
	base_buf = kmalloc(base->len, GFP_NOFS);
	if (!base_buf) {
		ret = -ENOMEM;
		goto out;
	}
	ret = zms_load(hdev->zms, base->obj_id, base_buf, base->len);
	if (ret)
		goto out;

	if (s->kind == HDDC_ALIAS) {
		if (base->len != s->len || hddc_crc(base_buf, base->len) != s->crc) {
			ret = -EBADMSG;
			goto out;
		}
		memcpy(buf, base_buf, s->len);
		ret = 0;
		goto out;
	}

	delta = s->delta;
	ret = hddc_apply_delta(base_buf, base->len, delta, s->delta_len,
			       buf, s->len);

out:
	kfree(base_buf);
	mutex_unlock(&hdev->lock);
	return ret;
}

int hddc_evict(struct hddc_dev *hdev, u32 obj_id)
{
	struct hddc_slot *s, *base;
	int ret = 0;

	if (!hdev)
		return -EINVAL;

	mutex_lock(&hdev->lock);
	s = hddc_find(hdev, obj_id);
	if (!s) {
		ret = -ENOENT;
		goto out;
	}

	if (s->kind != HDDC_RAW) {
		base = hddc_find(hdev, s->base_id);
		if (base && base->refs)
			base->refs--;
		hddc_free_slot(s);
		goto out;
	}

	if (s->refs) {
		/* Base pinning: never drop a base that still has HDDC users. */
		ret = -EBUSY;
		goto out;
	}

	ret = zms_evict(hdev->zms, obj_id);
	if (!ret)
		hddc_free_slot(s);

out:
	mutex_unlock(&hdev->lock);
	return ret;
}

int hddc_init(struct hddc_dev *hdev, struct zms_dev *zms, u32 max_slots)
{
	if (!hdev || !zms || !max_slots)
		return -EINVAL;

	mutex_init(&hdev->lock);
	hdev->zms = zms;
	hdev->max_slots = max_slots;
	hdev->slots = kvcalloc(max_slots, sizeof(*hdev->slots), GFP_KERNEL);
	if (!hdev->slots)
		return -ENOMEM;
	return 0;
}

void hddc_destroy(struct hddc_dev *hdev)
{
	u32 i;

	if (!hdev)
		return;
	for (i = 0; i < hdev->max_slots; i++)
		kvfree(hdev->slots[i].delta);
	kvfree(hdev->slots);
	memset(hdev, 0, sizeof(*hdev));
}
