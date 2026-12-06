// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for HDDC alias/delta slots, cross-length deltas, multi-base
 * selection and promote-on-evict.  Backing store is a tiny memory array.
 */
#include <kunit/test.h>
#include <linux/slab.h>
#include <linux/string.h>
#include "hddc.h"

#define HDDC_TEST_BLOCKS 64

struct hddc_test_be {
	void	*block[HDDC_TEST_BLOCKS];
	u32	commit[HDDC_TEST_BLOCKS];
};

static int hddc_test_read(void *ctx, u32 id, void *buf, size_t len)
{
	struct hddc_test_be *be = ctx;

	if (id >= HDDC_TEST_BLOCKS || len != ZMS_BLOCK_SIZE || !be->block[id])
		return -ENOENT;
	memcpy(buf, be->block[id], len);
	return 0;
}

static int hddc_test_write(void *ctx, u32 id, const void *buf, size_t len)
{
	struct hddc_test_be *be = ctx;
	void *copy;

	if (id >= HDDC_TEST_BLOCKS || len != ZMS_BLOCK_SIZE)
		return -EINVAL;
	copy = kmemdup(buf, len, GFP_KERNEL);
	if (!copy)
		return -ENOMEM;
	kfree(be->block[id]);
	be->block[id] = copy;
	return 0;
}

static int hddc_test_commit(void *ctx, u32 id, u32 generation)
{
	struct hddc_test_be *be = ctx;

	if (id >= HDDC_TEST_BLOCKS)
		return -EINVAL;
	be->commit[id] = generation;
	return 0;
}

static int hddc_test_read_commit(void *ctx, u32 id, u32 *generation)
{
	struct hddc_test_be *be = ctx;

	if (id >= HDDC_TEST_BLOCKS || !be->commit[id])
		return -ENOENT;
	*generation = be->commit[id];
	return 0;
}

static const struct zms_backing_ops hddc_test_ops = {
	.read_block = hddc_test_read,
	.write_block = hddc_test_write,
	.commit = hddc_test_commit,
	.read_commit = hddc_test_read_commit,
};

static int hddc_test_setup(struct kunit *test, struct hddc_test_be **out_be,
			   struct zms_dev **out_zms, struct hddc_dev **out_hddc)
{
	struct hddc_test_be *be;
	struct zms_dev *zms;
	struct hddc_dev *hddc;
	int ret;

	be = kunit_kzalloc(test, sizeof(*be), GFP_KERNEL);
	zms = kunit_kzalloc(test, sizeof(*zms), GFP_KERNEL);
	hddc = kunit_kzalloc(test, sizeof(*hddc), GFP_KERNEL);
	if (!be || !zms || !hddc)
		return -ENOMEM;

	ret = zms_init(zms, &hddc_test_ops, be, HDDC_TEST_BLOCKS,
		       HDDC_TEST_BLOCKS, 4);
	if (ret)
		return ret;
	ret = hddc_init(hddc, zms, HDDC_TEST_BLOCKS);
	if (ret) {
		zms_destroy(zms);
		return ret;
	}

	*out_be = be;
	*out_zms = zms;
	*out_hddc = hddc;
	return 0;
}

static void hddc_test_teardown(struct zms_dev *zms, struct hddc_dev *hddc)
{
	hddc_destroy(hddc);
	zms_destroy(zms);
}

static void hddc_raw_roundtrip(struct kunit *test)
{
	struct hddc_test_be *be;
	struct zms_dev *zms;
	struct hddc_dev *hddc;
	u8 data[512], out[512];
	int i;

	KUNIT_ASSERT_EQ(test, hddc_test_setup(test, &be, &zms, &hddc), 0);
	for (i = 0; i < sizeof(data); i++)
		data[i] = i * 7 + 3;

	KUNIT_EXPECT_EQ(test, hddc_store(hddc, 1, data, sizeof(data)), 0);
	KUNIT_EXPECT_EQ(test, hddc_load(hddc, 1, out, sizeof(out)), 0);
	KUNIT_EXPECT_EQ(test, memcmp(data, out, sizeof(data)), 0);

	hddc_test_teardown(zms, hddc);
}

static void hddc_alias_dedup(struct kunit *test)
{
	struct hddc_test_be *be;
	struct zms_dev *zms;
	struct hddc_dev *hddc;
	u8 data[256], out[256];
	int i;

	KUNIT_ASSERT_EQ(test, hddc_test_setup(test, &be, &zms, &hddc), 0);
	for (i = 0; i < sizeof(data); i++)
		data[i] = i * 13 + 1;

	KUNIT_EXPECT_EQ(test, hddc_store(hddc, 1, data, sizeof(data)), 0);
	KUNIT_EXPECT_EQ(test, hddc_store(hddc, 2, data, sizeof(data)), 0);
	KUNIT_EXPECT_EQ(test, atomic64_read(&hddc->stats.alias_stores), 1);
	KUNIT_EXPECT_EQ(test, hddc_load(hddc, 2, out, sizeof(out)), 0);
	KUNIT_EXPECT_EQ(test, memcmp(data, out, sizeof(data)), 0);

	hddc_test_teardown(zms, hddc);
}

static void hddc_cross_length_delta(struct kunit *test)
{
	struct hddc_test_be *be;
	struct zms_dev *zms;
	struct hddc_dev *hddc;
	u8 base[1024], data[900], out[900];
	int i;

	KUNIT_ASSERT_EQ(test, hddc_test_setup(test, &be, &zms, &hddc), 0);
	for (i = 0; i < sizeof(base); i++)
		base[i] = i * 5 + 1;

	/* 700-byte prefix, 100-byte literal middle, 100-byte suffix. */
	memcpy(data, base, 700);
	memset(data + 700, 0x5a, 100);
	data[799] = base[923] ^ 0xff;
	memcpy(data + 800, base + 924, 100);

	KUNIT_EXPECT_EQ(test, hddc_store(hddc, 1, base, sizeof(base)), 0);
	KUNIT_EXPECT_EQ(test, hddc_store(hddc, 2, data, sizeof(data)), 0);
	KUNIT_EXPECT_EQ(test, atomic64_read(&hddc->stats.delta_stores), 1);
	KUNIT_EXPECT_EQ(test, hddc_load(hddc, 2, out, sizeof(out)), 0);
	KUNIT_EXPECT_EQ(test, memcmp(data, out, sizeof(data)), 0);

	hddc_test_teardown(zms, hddc);
}

static void hddc_multi_base_delta(struct kunit *test)
{
	struct hddc_test_be *be;
	struct zms_dev *zms;
	struct hddc_dev *hddc;
	u8 base1[512], base2[512], data[480], out[480];
	int i;

	KUNIT_ASSERT_EQ(test, hddc_test_setup(test, &be, &zms, &hddc), 0);
	for (i = 0; i < sizeof(base1); i++) {
		base1[i] = i * 3 + 7;
		base2[i] = i * 11 + 5;
	}

	memcpy(data, base2, 400);
	memcpy(data + 400, base2 + 432, 80);

	KUNIT_EXPECT_EQ(test, hddc_store(hddc, 1, base1, sizeof(base1)), 0);
	KUNIT_EXPECT_EQ(test, hddc_store(hddc, 2, base2, sizeof(base2)), 0);
	KUNIT_EXPECT_EQ(test, hddc_store(hddc, 3, data, sizeof(data)), 0);
	KUNIT_EXPECT_EQ(test, atomic64_read(&hddc->stats.delta_stores), 1);
	KUNIT_EXPECT_EQ(test, hddc_load(hddc, 3, out, sizeof(out)), 0);
	KUNIT_EXPECT_EQ(test, memcmp(data, out, sizeof(data)), 0);

	hddc_test_teardown(zms, hddc);
}

static void hddc_promote_on_evict(struct kunit *test)
{
	struct hddc_test_be *be;
	struct zms_dev *zms;
	struct hddc_dev *hddc;
	u8 data[256], out[256];
	int i;

	KUNIT_ASSERT_EQ(test, hddc_test_setup(test, &be, &zms, &hddc), 0);
	for (i = 0; i < sizeof(data); i++)
		data[i] = i * 17 + 9;

	KUNIT_EXPECT_EQ(test, hddc_store(hddc, 1, data, sizeof(data)), 0);
	KUNIT_EXPECT_EQ(test, hddc_store(hddc, 2, data, sizeof(data)), 0);
	KUNIT_EXPECT_EQ(test, hddc_evict(hddc, 1), 0);
	KUNIT_EXPECT_EQ(test, atomic64_read(&hddc->stats.promotions), 1);
	KUNIT_EXPECT_EQ(test, hddc_load(hddc, 2, out, sizeof(out)), 0);
	KUNIT_EXPECT_EQ(test, memcmp(data, out, sizeof(data)), 0);
	KUNIT_EXPECT_EQ(test, hddc_load(hddc, 1, out, sizeof(out)), -ENOENT);

	hddc_test_teardown(zms, hddc);
}

static void hddc_pin_blocks_reclaim(struct kunit *test)
{
	struct hddc_test_be *be;
	struct zms_dev *zms;
	struct hddc_dev *hddc;
	u8 data[256], out[256];
	int i;

	KUNIT_ASSERT_EQ(test, hddc_test_setup(test, &be, &zms, &hddc), 0);
	for (i = 0; i < sizeof(data); i++)
		data[i] = i * 19 + 5;

	KUNIT_EXPECT_EQ(test, hddc_store(hddc, 1, data, sizeof(data)), 0);
	KUNIT_EXPECT_EQ(test, hddc_pin(hddc, 1), 0);
	KUNIT_EXPECT_EQ(test, hddc_reclaim(hddc, 1), -EBUSY);
	KUNIT_EXPECT_EQ(test, hddc_load(hddc, 1, out, sizeof(out)), 0);
	KUNIT_EXPECT_EQ(test, memcmp(data, out, sizeof(out)), 0);
	KUNIT_EXPECT_EQ(test, hddc_unpin(hddc, 1), 0);
	KUNIT_EXPECT_EQ(test, hddc_reclaim(hddc, 1), 1);
	KUNIT_EXPECT_EQ(test, hddc_load(hddc, 1, out, sizeof(out)), -ENOENT);

	hddc_test_teardown(zms, hddc);
}

static void hddc_compress_alias_zstd(struct kunit *test)
{
	struct hddc_test_be *be;
	struct zms_dev *zms;
	struct hddc_dev *hddc;
	u8 page[PAGE_SIZE];
	size_t clen;
	int i, ret;

	KUNIT_ASSERT_EQ(test, hddc_test_setup(test, &be, &zms, &hddc), 0);
	for (i = 0; i < sizeof(page); i++)
		page[i] = (i % 251) * 3;

	ret = hddc_compress_store(hddc, 1, page, sizeof(page), "zstd", &clen);
	if (ret == -ENOENT) {
		kunit_skip(test, "zstd compressor unavailable");
		hddc_test_teardown(zms, hddc);
		return;
	}
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_LT(test, clen, sizeof(page));
	KUNIT_EXPECT_EQ(test, hddc_compress_store(hddc, 2, page, sizeof(page),
						  "zstd", &clen), 0);
	KUNIT_EXPECT_EQ(test, atomic64_read(&hddc->stats.alias_stores), 1);

	hddc_test_teardown(zms, hddc);
}

static struct kunit_case hddc_test_cases[] = {
	KUNIT_CASE(hddc_raw_roundtrip),
	KUNIT_CASE(hddc_alias_dedup),
	KUNIT_CASE(hddc_cross_length_delta),
	KUNIT_CASE(hddc_multi_base_delta),
	KUNIT_CASE(hddc_promote_on_evict),
	KUNIT_CASE(hddc_pin_blocks_reclaim),
	KUNIT_CASE(hddc_compress_alias_zstd),
	{}
};

static struct kunit_suite hddc_test_suite = {
	.name = "zms_hddc",
	.test_cases = hddc_test_cases,
};
kunit_test_suite(hddc_test_suite);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("KUnit tests for HDDC");
