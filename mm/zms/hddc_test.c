// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for HDDC alias/delta/promote logic.
 */
#include <kunit/test.h>
#include <linux/slab.h>
#include <linux/string.h>
#include "hddc.h"

#define HDDC_TEST_BLOCKS	64
#define HDDC_TEST_SLOTS		64

struct hddc_test_be {
	void *block[HDDC_TEST_BLOCKS];
	u32 commit[HDDC_TEST_BLOCKS];
};

struct hddc_test_ctx {
	struct hddc_test_be be;
	struct zms_dev zms;
	struct hddc_dev hdev;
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

static void hddc_test_fill(u8 *buf, size_t len, u32 seed)
{
	size_t i;

	for (i = 0; i < len; i++) {
		seed = seed * 1664525U + 1013904223U;
		buf[i] = (u8)(seed >> 24);
	}
}

static int hddc_test_init(struct kunit *test)
{
	struct hddc_test_ctx *ctx;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	KUNIT_ASSERT_EQ(test, zms_init(&ctx->zms, &hddc_test_ops, &ctx->be,
				       HDDC_TEST_BLOCKS, HDDC_TEST_SLOTS, 4), 0);
	KUNIT_ASSERT_EQ(test, hddc_init(&ctx->hdev, &ctx->zms,
					HDDC_TEST_SLOTS), 0);
	test->priv = ctx;
	return 0;
}

static void hddc_test_exit(struct kunit *test)
{
	struct hddc_test_ctx *ctx = test->priv;
	u32 i;

	if (!ctx)
		return;
	hddc_destroy(&ctx->hdev);
	zms_destroy(&ctx->zms);
	for (i = 0; i < HDDC_TEST_BLOCKS; i++)
		kfree(ctx->be.block[i]);
}

static void hddc_test_raw_roundtrip(struct kunit *test)
{
	struct hddc_test_ctx *ctx = test->priv;
	u8 in[512], out[512];

	hddc_test_fill(in, sizeof(in), 1);
	KUNIT_ASSERT_EQ(test, hddc_store(&ctx->hdev, 1, in, sizeof(in)), 0);
	KUNIT_ASSERT_EQ(test, hddc_load(&ctx->hdev, 1, out, sizeof(out)), 0);
	KUNIT_EXPECT_EQ(test, memcmp(in, out, sizeof(in)), 0);
}

static void hddc_test_alias(struct kunit *test)
{
	struct hddc_test_ctx *ctx = test->priv;
	u8 in[512], out[512];

	hddc_test_fill(in, sizeof(in), 2);
	KUNIT_ASSERT_EQ(test, hddc_store(&ctx->hdev, 1, in, sizeof(in)), 0);
	KUNIT_ASSERT_EQ(test, hddc_store(&ctx->hdev, 2, in, sizeof(in)), 0);
	KUNIT_EXPECT_EQ(test, atomic64_read(&ctx->hdev.stats.alias_stores), 1);
	KUNIT_ASSERT_EQ(test, hddc_load(&ctx->hdev, 2, out, sizeof(out)), 0);
	KUNIT_EXPECT_EQ(test, memcmp(in, out, sizeof(in)), 0);
}

static void hddc_test_cross_length_delta(struct kunit *test)
{
	struct hddc_test_ctx *ctx = test->priv;
	u8 base[1024], data[900], out[900], middle[100];

	hddc_test_fill(base, sizeof(base), 3);
	hddc_test_fill(middle, sizeof(middle), 4);
	memcpy(data, base, 700);
	memcpy(data + 700, middle, sizeof(middle));
	memcpy(data + 800, base + 924, 100);

	KUNIT_ASSERT_EQ(test, hddc_store(&ctx->hdev, 1, base, sizeof(base)), 0);
	KUNIT_ASSERT_EQ(test, hddc_store(&ctx->hdev, 2, data, sizeof(data)), 0);
	KUNIT_EXPECT_EQ(test, atomic64_read(&ctx->hdev.stats.delta_stores), 1);
	KUNIT_ASSERT_EQ(test, hddc_load(&ctx->hdev, 2, out, sizeof(out)), 0);
	KUNIT_EXPECT_EQ(test, memcmp(data, out, sizeof(data)), 0);
}

static void hddc_test_multi_base(struct kunit *test)
{
	struct hddc_test_ctx *ctx = test->priv;
	u8 a[1024], b[1024], data[900], out[900], middle[100];

	hddc_test_fill(a, sizeof(a), 5);
	hddc_test_fill(b, sizeof(b), 6);
	hddc_test_fill(middle, sizeof(middle), 7);
	memcpy(data, b, 700);
	memcpy(data + 700, middle, sizeof(middle));
	memcpy(data + 800, b + 924, 100);

	KUNIT_ASSERT_EQ(test, hddc_store(&ctx->hdev, 1, a, sizeof(a)), 0);
	KUNIT_ASSERT_EQ(test, hddc_store(&ctx->hdev, 2, b, sizeof(b)), 0);
	KUNIT_ASSERT_EQ(test, hddc_store(&ctx->hdev, 3, data, sizeof(data)), 0);
	KUNIT_EXPECT_EQ(test, atomic64_read(&ctx->hdev.stats.delta_stores), 1);
	KUNIT_ASSERT_EQ(test, hddc_load(&ctx->hdev, 3, out, sizeof(out)), 0);
	KUNIT_EXPECT_EQ(test, memcmp(data, out, sizeof(data)), 0);
}

static void hddc_test_promote_on_evict(struct kunit *test)
{
	struct hddc_test_ctx *ctx = test->priv;
	u8 base[512], out[512];

	hddc_test_fill(base, sizeof(base), 8);
	KUNIT_ASSERT_EQ(test, hddc_store(&ctx->hdev, 1, base, sizeof(base)), 0);
	KUNIT_ASSERT_EQ(test, hddc_store(&ctx->hdev, 2, base, sizeof(base)), 0);
	KUNIT_ASSERT_EQ(test, hddc_evict(&ctx->hdev, 1), 0);
	KUNIT_EXPECT_EQ(test, atomic64_read(&ctx->hdev.stats.promotions), 1);
	KUNIT_ASSERT_EQ(test, hddc_load(&ctx->hdev, 2, out, sizeof(out)), 0);
	KUNIT_EXPECT_EQ(test, memcmp(base, out, sizeof(base)), 0);
}

static struct kunit_case hddc_test_cases[] = {
	KUNIT_CASE(hddc_test_raw_roundtrip),
	KUNIT_CASE(hddc_test_alias),
	KUNIT_CASE(hddc_test_cross_length_delta),
	KUNIT_CASE(hddc_test_multi_base),
	KUNIT_CASE(hddc_test_promote_on_evict),
	{}
};

static struct kunit_suite hddc_test_suite = {
	.name = "zms_hddc_test",
	.init = hddc_test_init,
	.exit = hddc_test_exit,
	.test_cases = hddc_test_cases,
};

kunit_test_suite(hddc_test_suite);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("KUnit tests for HDDC alias/delta/promote");
