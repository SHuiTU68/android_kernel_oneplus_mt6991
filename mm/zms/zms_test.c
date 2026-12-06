// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit smoke tests for the ZMS block format, journal recovery and GC.
 * The backing device is a tiny memory array; no block device is needed.
 */
#include <kunit/test.h>
#include "zms.h"
#include <linux/slab.h>
#include <linux/string.h>

#define TEST_BLOCKS 8

struct mem_be {
	void	*block[TEST_BLOCKS];
	u32	commit[TEST_BLOCKS];
	bool	fail_write;
	bool	fail_commit;
};

static int mem_read(void *ctx, u32 id, void *buf, size_t len)
{
	struct mem_be *be = ctx;

	if (id >= TEST_BLOCKS || len != ZMS_BLOCK_SIZE || !be->block[id])
		return -ENOENT;
	memcpy(buf, be->block[id], len);
	return 0;
}

static int mem_write(void *ctx, u32 id, const void *buf, size_t len)
{
	struct mem_be *be = ctx;
	void *copy;

	if (id >= TEST_BLOCKS || len != ZMS_BLOCK_SIZE)
		return -EINVAL;
	if (be->fail_write)
		return -EIO;
	copy = kmemdup(buf, len, GFP_KERNEL);
	if (!copy)
		return -ENOMEM;
	kfree(be->block[id]);
	be->block[id] = copy;
	return 0;
}

static int mem_commit(void *ctx, u32 id, u32 generation)
{
	struct mem_be *be = ctx;

	if (id >= TEST_BLOCKS)
		return -EINVAL;
	if (be->fail_commit)
		return -EIO;
	be->commit[id] = generation;
	return 0;
}

static int mem_read_commit(void *ctx, u32 id, u32 *generation)
{
	struct mem_be *be = ctx;

	if (id >= TEST_BLOCKS || !be->commit[id])
		return -ENOENT;
	*generation = be->commit[id];
	return 0;
}

static const struct zms_backing_ops mem_ops = {
	.read_block = mem_read,
	.write_block = mem_write,
	.commit = mem_commit,
	.read_commit = mem_read_commit,
};

static void mem_be_reset(struct mem_be *be)
{
	int i;

	for (i = 0; i < TEST_BLOCKS; i++) {
		kfree(be->block[i]);
		be->block[i] = NULL;
		be->commit[i] = 0;
	}
	be->fail_write = false;
	be->fail_commit = false;
}

static void zms_store_load_test(struct kunit *test)
{
	struct mem_be be = {};
	struct zms_dev dev;
	u8 a[1000], b[1000], out[1000];
	int ret;

	memset(a, 0xa5, sizeof(a));
	memset(b, 0x5a, sizeof(b));

	ret = zms_init(&dev, &mem_ops, &be, TEST_BLOCKS, 32, 2);
	KUNIT_ASSERT_EQ(test, ret, 0);

	KUNIT_EXPECT_EQ(test, zms_store(&dev, 1, a, sizeof(a)), 0);
	KUNIT_EXPECT_EQ(test, zms_store(&dev, 2, b, sizeof(b)), 0);
	KUNIT_EXPECT_EQ(test, zms_load(&dev, 1, out, sizeof(out)), 0);
	KUNIT_EXPECT_EQ(test, memcmp(out, a, sizeof(a)), 0);
	KUNIT_EXPECT_EQ(test, zms_load(&dev, 2, out, sizeof(out)), 0);
	KUNIT_EXPECT_EQ(test, memcmp(out, b, sizeof(b)), 0);

	zms_destroy(&dev);
	mem_be_reset(&be);
}

static void zms_corruption_test(struct kunit *test)
{
	struct mem_be be = {};
	struct zms_dev dev;
	u8 a[128] = {1}, out[128];

	KUNIT_ASSERT_EQ(test, zms_init(&dev, &mem_ops, &be, TEST_BLOCKS, 8, 1),
			0);
	KUNIT_ASSERT_EQ(test, zms_store(&dev, 7, a, sizeof(a)), 0);
	KUNIT_ASSERT_NOT_NULL(test, be.block[0]);
	((u8 *)be.block[0])[ZMS_DATA_OFF + 3] ^= 0x40;

	KUNIT_EXPECT_EQ(test, zms_load(&dev, 7, out, sizeof(out)), -EBADMSG);
	zms_destroy(&dev);
	mem_be_reset(&be);
}

static void zms_commit_failure_test(struct kunit *test)
{
	struct mem_be be = {};
	struct zms_dev dev;
	u8 a[128] = {2}, out[128];

	KUNIT_ASSERT_EQ(test, zms_init(&dev, &mem_ops, &be, TEST_BLOCKS, 8, 1),
			0);
	be.fail_commit = true;
	KUNIT_EXPECT_EQ(test, zms_store(&dev, 9, a, sizeof(a)), -EIO);
	KUNIT_EXPECT_EQ(test, zms_load(&dev, 9, out, sizeof(out)), -ENOENT);

	zms_destroy(&dev);
	mem_be_reset(&be);
}

static void zms_recover_test(struct kunit *test)
{
	struct mem_be be = {};
	struct zms_dev dev;
	u8 a[256], out[256];
	int ret;

	memset(a, 0x33, sizeof(a));
	KUNIT_ASSERT_EQ(test, zms_init(&dev, &mem_ops, &be, TEST_BLOCKS, 16, 1),
			0);
	KUNIT_ASSERT_EQ(test, zms_store(&dev, 42, a, sizeof(a)), 0);
	zms_destroy(&dev);

	KUNIT_ASSERT_EQ(test, zms_init(&dev, &mem_ops, &be, TEST_BLOCKS, 16, 1),
			0);
	ret = zms_recover(&dev);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, zms_load(&dev, 42, out, sizeof(out)), 0);
	KUNIT_EXPECT_EQ(test, memcmp(out, a, sizeof(a)), 0);

	zms_destroy(&dev);
	mem_be_reset(&be);
}

static void zms_gc_test(struct kunit *test)
{
	struct mem_be be = {};
	struct zms_dev dev;
	u8 a[256], b[256], out[256];

	memset(a, 0x11, sizeof(a));
	memset(b, 0x22, sizeof(b));

	KUNIT_ASSERT_EQ(test, zms_init(&dev, &mem_ops, &be, TEST_BLOCKS, 16, 1),
			0);
	KUNIT_ASSERT_EQ(test, zms_store(&dev, 1, a, sizeof(a)), 0);
	KUNIT_ASSERT_EQ(test, zms_store(&dev, 2, b, sizeof(b)), 0);
	KUNIT_ASSERT_EQ(test, zms_evict(&dev, 1), 0);

	KUNIT_EXPECT_GE(test, zms_gc(&dev), 1);
	KUNIT_EXPECT_EQ(test, zms_load(&dev, 2, out, sizeof(out)), 0);
	KUNIT_EXPECT_EQ(test, memcmp(out, b, sizeof(b)), 0);

	zms_destroy(&dev);
	mem_be_reset(&be);
}

static struct kunit_case zms_cases[] = {
	KUNIT_CASE(zms_store_load_test),
	KUNIT_CASE(zms_corruption_test),
	KUNIT_CASE(zms_commit_failure_test),
	KUNIT_CASE(zms_recover_test),
	KUNIT_CASE(zms_gc_test),
	{}
};

static struct kunit_suite zms_suite = {
	.name = "zms",
	.test_cases = zms_cases,
};

kunit_test_suite(zms_suite);
