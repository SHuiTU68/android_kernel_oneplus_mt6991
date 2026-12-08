// SPDX-License-Identifier: GPL-2.0
/*
 * HDDC - in-memory alias/delta layer for ZMS.
 *
 * The raw representation lives in ZMS.  HDDC adds two memory-only slot
 * kinds:
 *   - alias: the compressed stream is byte-identical to a raw base;
 *   - delta: similar to a raw base, possibly with a different length.
 *
 * A raw base is pinned while aliases/deltas reference it.  hddc_evict()
 * promotes those slots to independent raw ZMS objects before dropping the
 * base, so the base is never silently lost.  HDDC never writes alias/delta
 * slots to ZMS; a crash/reboot loses them and leaves raw bases intact.
 */
#include <linux/crc32.h>
#include <linux/crypto.h>
#include <linux/debugfs.h>
#include <linux/kernel.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <crypto/algapi.h>
#include "hddc.h"
#include "kcompressd.h"

#define HDDC_DELTA_MAGIC	0x48444443	/* "HDDC" */
#define HDDC_DELTA_HDR_LEN	16
#define HDDC_MIN_PREFIX		64
#define HDDC_MIN_SUFFIX		32
#define HDDC_MIN_SAVING		64

struct hddc_delta_hdr {
	__le16	prefix;
	__le16	suffix;
	__le16	middle;
	__le16	base_len;
	__le16	out_len;
	__le16	reserved;
	__le32	crc;
} __packed;

struct hddc_slot {
	bool		live;
	u8		kind;
	u32		obj_id;
	u32		base_id;	/* raw base for alias/delta */
	u32		refs;		/* aliases/deltas pinning this raw base */
	u32		pins;		/* explicit production pins */
	u64		lru;		/* reclaim age, larger = newer */
	u32		crc;
	u32		meta_crc;
	u16		len;
	u8		*delta;		/* HDDC_DELTA only, memory-only */
	u16		delta_len;
};

static u32 hddc_crc(const void *data, size_t len)
{
	return crc32_le(~0U, data, len);
}


static void hddc_free_slot(struct hddc_slot *s);

static u32 hddc_meta_crc(const struct hddc_slot *s)
{
	u32 crc = ~0U;

	crc = crc32_le(crc, (const u8 *)&s->live, sizeof(s->live));
	crc = crc32_le(crc, (const u8 *)&s->kind, sizeof(s->kind));
	crc = crc32_le(crc, (const u8 *)&s->obj_id, sizeof(s->obj_id));
	crc = crc32_le(crc, (const u8 *)&s->base_id, sizeof(s->base_id));
	crc = crc32_le(crc, (const u8 *)&s->refs, sizeof(s->refs));
	crc = crc32_le(crc, (const u8 *)&s->pins, sizeof(s->pins));
	crc = crc32_le(crc, (const u8 *)&s->lru, sizeof(s->lru));
	crc = crc32_le(crc, (const u8 *)&s->len, sizeof(s->len));
	crc = crc32_le(crc, (const u8 *)&s->delta_len, sizeof(s->delta_len));
	return crc;
}

static void hddc_slot_seal(struct hddc_slot *s)
{
	s->meta_crc = hddc_meta_crc(s);
}

static bool hddc_slot_valid(const struct hddc_slot *s)
{
	return s->meta_crc == hddc_meta_crc(s);
}

static void hddc_seal_all(struct hddc_dev *hdev)
{
	u32 i;

	for (i = 0; i < hdev->max_slots * 2; i++)
		if (hdev->slots[i].live)
			hddc_slot_seal(&hdev->slots[i]);
}

static void hddc_demote_hot(struct hddc_dev *hdev)
{
	struct hddc_slot *oldest = NULL, *dst = NULL;
	u32 i, j;

	for (i = 0; i < hdev->max_slots; i++) {
		struct hddc_slot *s = &hdev->slots[i];

		if (!s->live)
			continue;
		if (!oldest || s->lru < oldest->lru)
			oldest = s;
	}
	if (!oldest)
		return;
	for (j = hdev->max_slots; j < hdev->max_slots * 2; j++) {
		if (!hdev->slots[j].live) {
			dst = &hdev->slots[j];
			break;
		}
	}
	if (!dst) {
		hddc_free_slot(oldest);
		return;
	}
	*dst = *oldest;
	memset(oldest, 0, sizeof(*oldest));
	hddc_slot_seal(dst);
}


static struct hddc_slot *hddc_find(struct hddc_dev *hdev, u32 obj_id)
{
	u32 i;

	for (i = 0; i < hdev->max_slots * 2; i++) {
		struct hddc_slot *s = &hdev->slots[i];

		if (!s->live || s->obj_id != obj_id)
			continue;
		if (!hddc_slot_valid(s)) {
			hddc_free_slot(s);
			continue;
		}
		return s;
	}
	return NULL;
}

static struct hddc_slot *hddc_alloc_slot(struct hddc_dev *hdev, u32 obj_id)
{
	u32 i, pass;

	for (pass = 0; pass < 2; pass++) {
		for (i = 0; i < hdev->max_slots * 2; i++) {
			struct hddc_slot *s = &hdev->slots[i];

			if (s->live)
				continue;
			kvfree(s->delta);
			memset(s, 0, sizeof(*s));
			s->live = true;
			s->obj_id = obj_id;
			s->lru = ++hdev->lru_seq;
			hddc_slot_seal(s);
			return s;
		}
		if (pass == 0)
			hddc_demote_hot(hdev);
	}
	return NULL;
}

static void hddc_touch(struct hddc_dev *hdev, struct hddc_slot *s)
{
	s->lru = ++hdev->lru_seq;
	hddc_slot_seal(s);
}

static void hddc_free_slot(struct hddc_slot *s)
{
	kvfree(s->delta);
	memset(s, 0, sizeof(*s));
}

static struct hddc_slot *hddc_find_raw_exact(struct hddc_dev *hdev, u32 len,
					     u32 crc)
{
	u32 i;

	for (i = 0; i < hdev->max_slots * 2; i++) {
		struct hddc_slot *s = &hdev->slots[i];

		if (!s->live || s->kind != HDDC_RAW)
			continue;
		if (s->len == len && s->crc == crc)
			return s;
	}
	return NULL;
}

static u32 hddc_alloc_obj_id(struct hddc_dev *hdev)
{
	u32 i;

	for (i = 0; i < hdev->max_slots * 4; i++) {
		u32 id = hdev->next_obj_id++;

		if (!id)
			continue;
		if (!hddc_find(hdev, id))
			return id;
	}
	return 0;
}

static void hddc_delta_score(const u8 *base, u16 base_len,
			     const u8 *data, u16 len,
			     u16 *out_prefix, u16 *out_suffix)
{
	u16 prefix = 0, suffix = 0;
	u16 limit = min(base_len, len);

	while (prefix < limit && base[prefix] == data[prefix])
		prefix++;
	while (suffix < limit - prefix &&
	       base[base_len - 1 - suffix] == data[len - 1 - suffix])
		suffix++;
	*out_prefix = prefix;
	*out_suffix = suffix;
}

static int hddc_build_delta(const u8 *base, u16 base_len,
			    const u8 *data, u16 len,
			    u8 **out, u16 *out_len)
{
	struct hddc_delta_hdr *dh;
	u16 prefix, suffix, middle;
	u8 *buf;
	u32 crc;

	if (len < 2 || base_len < 2)
		return -EINVAL;

	hddc_delta_score(base, base_len, data, len, &prefix, &suffix);
	if (prefix < HDDC_MIN_PREFIX || suffix < HDDC_MIN_SUFFIX)
		return -EINVAL;

	middle = len - prefix - suffix;
	if (HDDC_DELTA_HDR_LEN + middle + HDDC_MIN_SAVING >= len)
		return -EINVAL;

	buf = kmalloc(HDDC_DELTA_HDR_LEN + middle, GFP_NOFS);
	if (!buf)
		return -ENOMEM;

	dh = (struct hddc_delta_hdr *)buf;
	dh->prefix = cpu_to_le16(prefix);
	dh->suffix = cpu_to_le16(suffix);
	dh->middle = cpu_to_le16(middle);
	dh->base_len = cpu_to_le16(base_len);
	dh->out_len = cpu_to_le16(len);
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
	u16 prefix, suffix, middle, hdr_base_len, hdr_out_len;
	const u8 *mid;

	if (delta_len < HDDC_DELTA_HDR_LEN)
		return -EBADMSG;

	prefix = le16_to_cpu(dh->prefix);
	suffix = le16_to_cpu(dh->suffix);
	middle = le16_to_cpu(dh->middle);
	hdr_base_len = le16_to_cpu(dh->base_len);
	hdr_out_len = le16_to_cpu(dh->out_len);
	mid = delta + HDDC_DELTA_HDR_LEN;

	if (hdr_base_len != base_len || hdr_out_len != out_len ||
	    prefix > base_len || suffix > base_len - prefix ||
	    middle != delta_len - HDDC_DELTA_HDR_LEN ||
	    prefix + middle + suffix != out_len)
		return -EBADMSG;

	memcpy(out, base, prefix);
	memcpy(out + prefix, mid, middle);
	memcpy(out + prefix + middle, base + base_len - suffix, suffix);

	if (hddc_crc(out, out_len) != le32_to_cpu(dh->crc))
		return -EBADMSG;

	return 0;
}

static int hddc_load_locked(struct hddc_dev *hdev, u32 obj_id,
			    void *buf, size_t len)
{
	struct hddc_slot *s, *base;
	u8 *base_buf = NULL;
	int ret;

	s = hddc_find(hdev, obj_id);
	if (!s)
		return -ENOENT;
	if (len < s->len)
		return -E2BIG;

	if (s->kind == HDDC_RAW) {
		ret = zms_load(hdev->zms, obj_id, buf, len);
		if (!ret && hddc_crc(buf, s->len) != s->crc)
			ret = -EBADMSG;
		return ret;
	}

	base = hddc_find(hdev, s->base_id);
	if (!base || base->kind != HDDC_RAW)
		return -ENOENT;

	base_buf = kmalloc(ZMS_DATA_CAP, GFP_NOFS);
	if (!base_buf)
		return -ENOMEM;
	ret = zms_load(hdev->zms, base->obj_id, base_buf, base->len);
	if (ret)
		goto out;

	if (s->kind == HDDC_ALIAS) {
		if (base->len != s->len ||
		    hddc_crc(base_buf, base->len) != s->crc) {
			ret = -EBADMSG;
			goto out;
		}
		memcpy(buf, base_buf, s->len);
		atomic64_inc(&hdev->stats.alias_loads);
		ret = 0;
		goto out;
	}

	ret = hddc_apply_delta(base_buf, base->len, s->delta, s->delta_len,
			       buf, s->len);
	if (!ret)
		atomic64_inc(&hdev->stats.delta_loads);
out:
	kfree(base_buf);
	return ret;
}

/*
 * Turn every alias/delta that depends on @base into an independent raw ZMS
 * object, then drop @base if nothing references it.  Called with hdev->lock.
 */
static int hddc_promote_base_locked(struct hddc_dev *hdev,
				    struct hddc_slot *base)
{
	u8 *buf;
	u32 i;
	int ret = 0;

	buf = kmalloc(ZMS_DATA_CAP, GFP_NOFS);
	if (!buf)
		return -ENOMEM;

	for (i = 0; i < hdev->max_slots * 2; i++) {
		struct hddc_slot *s = &hdev->slots[i];

		if (!s->live || s->kind == HDDC_RAW ||
		    s->base_id != base->obj_id)
			continue;

		ret = hddc_load_locked(hdev, s->obj_id, buf, s->len);
		if (ret)
			break;

		/*
		 * Keep the HDDC object id stable.  The alias/delta slot was
		 * never stored in ZMS under this id, so we can promote it in
		 * place; changing obj_id would make the caller's handle stale.
		 */
		ret = zms_store(hdev->zms, s->obj_id, buf, s->len);
		if (ret)
			break;
		ret = zms_flush(hdev->zms);
		if (ret) {
			zms_evict(hdev->zms, s->obj_id);
			break;
		}

		s->kind = HDDC_RAW;
		s->base_id = 0;
		kvfree(s->delta);
		s->delta = NULL;
		s->delta_len = 0;
		hddc_slot_seal(s);
		base->refs--;
		hddc_slot_seal(base);
		atomic64_inc(&hdev->stats.promotions);
	}

	if (!base->refs) {
		int err = zms_evict(hdev->zms, base->obj_id);

		if (!err)
			hddc_free_slot(base);
		else if (!ret)
			ret = err;
	}

	kfree(buf);
	return ret;
}

int hddc_store(struct hddc_dev *hdev, u32 obj_id, const void *data, size_t len)
{
	struct hddc_slot *base = NULL, *best = NULL, *s;
	u8 *base_buf = NULL, *delta = NULL;
	u16 delta_len = 0, best_prefix = 0, best_suffix = 0;
	u32 crc, i;
	int ret;

	if (!hdev || !data || !len || len > ZMS_DATA_CAP)
		return -E2BIG;

	mutex_lock(&hdev->lock);

	if (hddc_find(hdev, obj_id)) {
		ret = -EEXIST;
		goto out;
	}

	crc = hddc_crc(data, len);
	base = hddc_find_raw_exact(hdev, (u16)len, crc);
	if (base) {
		base_buf = kmalloc(ZMS_DATA_CAP, GFP_NOFS);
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
			hddc_slot_seal(s);
			base->refs++;
			hddc_touch(hdev, base);
			atomic64_inc(&hdev->stats.alias_stores);
			ret = 0;
			goto out;
		}
	}

	/* Find the raw base that gives the largest prefix+suffix. */
	for (i = 0; i < hdev->max_slots * 2; i++) {
		struct hddc_slot *cand = &hdev->slots[i];
		u16 prefix, suffix;

		if (!cand->live || cand->kind != HDDC_RAW)
			continue;
		if (!base_buf) {
			base_buf = kmalloc(ZMS_DATA_CAP, GFP_NOFS);
			if (!base_buf) {
				ret = -ENOMEM;
				goto out;
			}
		}
		ret = zms_load(hdev->zms, cand->obj_id, base_buf, cand->len);
		if (ret)
			continue;
		hddc_delta_score(base_buf, cand->len, data, (u16)len,
				 &prefix, &suffix);
		if (prefix < HDDC_MIN_PREFIX || suffix < HDDC_MIN_SUFFIX)
			continue;
		if (!best || prefix + suffix > best_prefix + best_suffix) {
			best = cand;
			best_prefix = prefix;
			best_suffix = suffix;
		}
	}

	if (best) {
		ret = zms_load(hdev->zms, best->obj_id, base_buf, best->len);
		if (ret)
			goto out;
		ret = hddc_build_delta(base_buf, best->len, data, (u16)len,
				       &delta, &delta_len);
		if (!ret) {
			s = hddc_alloc_slot(hdev, obj_id);
			if (!s) {
				ret = -ENOSPC;
				goto out;
			}
			s->kind = HDDC_DELTA;
			s->base_id = best->obj_id;
			s->len = (u16)len;
			s->crc = crc;
			s->delta = delta;
			s->delta_len = delta_len;
			hddc_slot_seal(s);
			delta = NULL;
			best->refs++;
			hddc_touch(hdev, best);
			atomic64_inc(&hdev->stats.delta_stores);
			atomic64_add(delta_len, &hdev->stats.delta_bytes);
			ret = 0;
			goto out;
		}
		atomic64_inc(&hdev->stats.fallbacks);
	}

	ret = zms_store(hdev->zms, obj_id, data, len);
	if (ret)
		goto out;
	/* Make the raw base loadable before publishing the HDDC slot. */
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
	hddc_slot_seal(s);
	atomic64_inc(&hdev->stats.raw_stores);
	ret = 0;

out:
	kfree(base_buf);
	kfree(delta);
	mutex_unlock(&hdev->lock);
	return ret;
}

/*
 * Raw-only store used by zmsb swap writeback.  Skipping the alias/delta
 * scan is essential: the scan is O(live slots) per 4K page and with
 * queue_depth=32 it can pin every blk-mq tag in CPU-bound work.
 */
int hddc_store_raw(struct hddc_dev *hdev, u32 obj_id, const void *data,
		   size_t len)
{
	struct hddc_slot *s;
	u32 crc;
	int ret;

	if (!hdev || !data || !len || len > ZMS_DATA_CAP)
		return -EINVAL;

	crc = crc32(0, data, len);
	mutex_lock(&hdev->lock);
	ret = zms_store(hdev->zms, obj_id, data, len);
	if (ret)
		goto out;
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
	hddc_slot_seal(s);
	atomic64_inc(&hdev->stats.raw_stores);
	ret = 0;
out:
	mutex_unlock(&hdev->lock);
	return ret;
}

int hddc_load_len(struct hddc_dev *hdev, u32 obj_id, void *buf, size_t len,
		     size_t *out_len)
{
	struct hddc_slot *s;
	int ret;

	if (!hdev || !buf)
		return -EINVAL;
	mutex_lock(&hdev->lock);
	ret = hddc_load_locked(hdev, obj_id, buf, len);
	if (!ret) {
		s = hddc_find(hdev, obj_id);
		if (s && out_len)
			*out_len = s->len;
	}
	mutex_unlock(&hdev->lock);
	return ret;
}

int hddc_load(struct hddc_dev *hdev, u32 obj_id, void *buf, size_t len)
{
	return hddc_load_len(hdev, obj_id, buf, len, NULL);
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
		if (base && base->refs) {
			base->refs--;
			hddc_slot_seal(base);
		}
		hddc_free_slot(s);
		goto out;
	}

	if (s->pins) {
		ret = -EBUSY;
		goto out;
	}

	if (s->refs) {
		ret = hddc_promote_base_locked(hdev, s);
		if (ret)
			atomic64_inc(&hdev->stats.evict_busy);
		goto out;
	}

	ret = zms_evict(hdev->zms, obj_id);
	if (!ret)
		hddc_free_slot(s);

out:
	mutex_unlock(&hdev->lock);
	return ret;
}

int hddc_pin(struct hddc_dev *hdev, u32 obj_id)
{
	struct hddc_slot *s;
	int ret = 0;

	if (!hdev)
		return -EINVAL;
	mutex_lock(&hdev->lock);
	s = hddc_find(hdev, obj_id);
	if (!s || s->kind != HDDC_RAW) {
		ret = -EINVAL;
		goto out;
	}
	s->pins++;
	hddc_touch(hdev, s);
	atomic64_inc(&hdev->stats.pins);
out:
	mutex_unlock(&hdev->lock);
	return ret;
}

int hddc_unpin(struct hddc_dev *hdev, u32 obj_id)
{
	struct hddc_slot *s;
	int ret = 0;

	if (!hdev)
		return -EINVAL;
	mutex_lock(&hdev->lock);
	s = hddc_find(hdev, obj_id);
	if (!s || s->kind != HDDC_RAW || !s->pins) {
		ret = -EINVAL;
		goto out;
	}
	s->pins--;
	hddc_slot_seal(s);
out:
	mutex_unlock(&hdev->lock);
	return ret;
}

/*
 * Evict the oldest unpinned raw bases.  A base with aliases/deltas is
 * promoted first; this may itself drop the base, so do not touch @victim
 * after hddc_promote_base_locked() succeeds.
 */
int hddc_reclaim(struct hddc_dev *hdev, u32 max_evict)
{
	struct hddc_slot *victim;
	u32 count = 0;
	int ret = 0;

	if (!hdev || !max_evict)
		return -EINVAL;

	mutex_lock(&hdev->lock);
	while (count < max_evict) {
		u32 i;

		victim = NULL;
		for (i = 0; i < hdev->max_slots; i++) {
			struct hddc_slot *s = &hdev->slots[i];

			if (!s->live || s->kind != HDDC_RAW || s->pins)
				continue;
			if (!victim || s->lru < victim->lru)
				victim = s;
		}
		if (!victim)
			break;

		if (victim->refs) {
			ret = hddc_promote_base_locked(hdev, victim);
			if (ret)
				break;
			if (victim->live)
				break;
			count++;
			continue;
		}

		ret = zms_evict(hdev->zms, victim->obj_id);
		if (ret)
			break;
		hddc_free_slot(victim);
		count++;
	}
	mutex_unlock(&hdev->lock);

	atomic64_add(count, &hdev->stats.reclaims);
	if (!count) {
		atomic64_inc(&hdev->stats.reclaim_busy);
		return -EBUSY;
	}
	return count;
}

static int hddc_crypto_compress(const void *page, size_t page_len,
				const char *alg, void *buf, unsigned int buf_len,
				unsigned int *out_len)
{
	struct kcompressd_job job = {
		.alg = alg,
		.src = page,
		.len = page_len,
		.dst = buf,
		.dst_len = buf_len,
	};
	struct crypto_comp *tfm;
	unsigned int len = buf_len;
	int ret;

	/*
	 * Do not hand swap writeback compression to kcompressd: the
	 * kcompressd workers can themselves enter reclaim and swap back
	 * into zmsb, deadlocking all zmsb tags.  Compress synchronously in
	 * the zmsb worker (which runs under memalloc_noio).
	 */
	(void)job;
	tfm = crypto_alloc_comp(alg, 0, 0);
	if (IS_ERR(tfm))
		return PTR_ERR(tfm);

	ret = crypto_comp_compress(tfm, page, page_len, buf, &len);
	crypto_free_comp(tfm);
	if (!ret)
		*out_len = len;
	return ret;
}

int hddc_compress_store(struct hddc_dev *hdev, u32 obj_id, const void *page,
			size_t page_len, const char *alg, bool dedup,
			size_t *clen)
{
	unsigned int buf_len = ZMS_DATA_CAP + 1024;
	unsigned int out_len = 0;
	void *buf;
	int ret;

	if (!hdev || !page || !page_len || !alg)
		return -EINVAL;

	buf = kmalloc(buf_len, GFP_NOFS);
	if (!buf)
		return -ENOMEM;

	ret = hddc_crypto_compress(page, page_len, alg, buf, buf_len, &out_len);
	if (ret == -EINVAL)
		ret = -E2BIG;
	if (ret)
		goto out_buf;

	if (out_len > ZMS_DATA_CAP) {
		ret = -E2BIG;
		goto out_buf;
	}

	if (dedup)
		ret = hddc_store(hdev, obj_id, buf, out_len);
	else
		ret = hddc_store_raw(hdev, obj_id, buf, out_len);
	if (!ret && clen)
		*clen = out_len;
out_buf:
	kfree(buf);
	return ret;
}

#ifdef CONFIG_DEBUG_FS
static int hddc_stats_show(struct seq_file *m, void *v)
{
	struct hddc_dev *hdev = m->private;

	seq_printf(m, "raw_stores %lld\n", atomic64_read(&hdev->stats.raw_stores));
	seq_printf(m, "alias_stores %lld\n", atomic64_read(&hdev->stats.alias_stores));
	seq_printf(m, "delta_stores %lld\n", atomic64_read(&hdev->stats.delta_stores));
	seq_printf(m, "fallbacks %lld\n", atomic64_read(&hdev->stats.fallbacks));
	seq_printf(m, "promotions %lld\n", atomic64_read(&hdev->stats.promotions));
	seq_printf(m, "alias_loads %lld\n", atomic64_read(&hdev->stats.alias_loads));
	seq_printf(m, "delta_loads %lld\n", atomic64_read(&hdev->stats.delta_loads));
	seq_printf(m, "delta_bytes %lld\n", atomic64_read(&hdev->stats.delta_bytes));
	seq_printf(m, "evict_busy %lld\n", atomic64_read(&hdev->stats.evict_busy));
	seq_printf(m, "pins %lld\n", atomic64_read(&hdev->stats.pins));
	seq_printf(m, "reclaims %lld\n", atomic64_read(&hdev->stats.reclaims));
	seq_printf(m, "reclaim_busy %lld\n", atomic64_read(&hdev->stats.reclaim_busy));
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(hddc_stats);
#endif

int hddc_init(struct hddc_dev *hdev, struct zms_dev *zms, u32 max_slots)
{
	if (!hdev || !zms || !max_slots)
		return -EINVAL;

	mutex_init(&hdev->lock);
	hdev->zms = zms;
	hdev->max_slots = max_slots;
	hdev->next_obj_id = 1;
	hdev->slots = kvcalloc(max_slots * 2, sizeof(*hdev->slots), GFP_KERNEL);
	if (!hdev->slots)
		return -ENOMEM;

#ifdef CONFIG_DEBUG_FS
	hdev->debugfs_dir = debugfs_create_dir("hddc", NULL);
	if (!IS_ERR_OR_NULL(hdev->debugfs_dir))
		debugfs_create_file("stats", 0444, hdev->debugfs_dir, hdev,
				    &hddc_stats_fops);
#endif
	return 0;
}

void hddc_destroy(struct hddc_dev *hdev)
{
	u32 i;

	if (!hdev)
		return;
#ifdef CONFIG_DEBUG_FS
	debugfs_remove_recursive(hdev->debugfs_dir);
#endif
	for (i = 0; i < hdev->max_slots * 2; i++)
		kvfree(hdev->slots[i].delta);
	kvfree(hdev->slots);
	memset(hdev, 0, sizeof(*hdev));
}
