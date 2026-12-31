// SPDX-License-Identifier: GPL-2.0
/*
 * Boot-time selftest for the ZMS kernel port.
 *
 * Runs the same core test suite on three RAM-backed devices:
 *  - NOR-style, 4 KiB sectors, write block 1
 *  - NOR-style, 1 KiB sectors, write block 16
 *  - RRAM-style (no erase), 1 KiB sectors, write block 16
 *
 * Enabled only with CONFIG_ZMS_SELFTEST; results are printed to the kernel
 * log with "ZMS selftest:" prefixes.
 */

#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/vmalloc.h>
#include <linux/zms.h>

#define ZMS_TEST_KEYS 16

struct test_ctx {
	const char *name;
	struct zms_flash_dev *flash;
	u32 sector_size;
	u32 sector_count;
	size_t large_len;
	zms_id_t base_id;
	int checks;
	int fails;
	u64 cache[128];
};

#define CHECK(t, cond)							\
	do {								\
		(t)->checks++;						\
		if (!(cond)) {						\
			(t)->fails++;					\
			pr_err("ZMS selftest [%s] line %d: CHECK failed: %s\n",\
			       (t)->name, __LINE__, #cond);		\
		}							\
	} while (0)

#define CHECK_EQ(t, got, want)						\
	do {								\
		long long __g = (long long)(got);			\
		long long __w = (long long)(want);			\
		(t)->checks++;						\
		if (__g != __w) {					\
			(t)->fails++;					\
			pr_err("ZMS selftest [%s] line %d: %s = %lld, want %lld\n",\
			       (t)->name, __LINE__, #got, __g, __w);	\
		}							\
	} while (0)

static void fill_pattern(u8 *p, size_t len, u32 seed)
{
	size_t i;

	for (i = 0; i < len; i++)
		p[i] = (u8)((seed * 31u) + (i * 17u) + (i >> 3));
}

static bool zms_test_predicate(zms_id_t id);
static zms_id_t zms_test_pred_exclude;

static bool zms_test_predicate(zms_id_t id)
{
	return id != zms_test_pred_exclude;
}

static struct zms_fs *mount_fs(struct test_ctx *t, u32 flags, int *rcp)
{
	struct zms_fs *fs = kzalloc(sizeof(*fs), GFP_KERNEL);

	if (!fs) {
		*rcp = -ENOMEM;
		return NULL;
	}
	fs->offset = 0;
	fs->sector_size = t->sector_size;
	fs->sector_count = t->sector_count;
	fs->mount_flags = flags;
	fs->flash = t->flash;
#ifdef CONFIG_ZMS_LOOKUP_CACHE_MANUAL
	zms_set_lookup_cache(fs, t->cache, ARRAY_SIZE(t->cache));
#endif
	*rcp = zms_mount(fs);
	return fs;
}

static void suite_basic(struct test_ctx *t)
{
	struct zms_fs *fs;
	int rc;
	const size_t n = ZMS_DATA_IN_ATE_SIZE;
	u8 small[16], rbuf[64];
	u8 *large = NULL, *rbuf_big = NULL;

	CHECK_EQ(t, zms_mount(NULL), -EINVAL);

	/* 未格式化且带 NO_FORMAT 的介质必须拒绝挂载 */
	fs = mount_fs(t, ZMS_MOUNT_FLAG_NO_FORMAT, &rc);
	CHECK_EQ(t, rc, -EOPNOTSUPP);
	CHECK(t, fs && !fs->ready);
	kfree(fs);

	fs = mount_fs(t, 0, &rc);
	CHECK_EQ(t, rc, 0);
	CHECK(t, fs && fs->ready);
	if (!fs || rc)
		goto out;

	CHECK(t, zms_active_sector_free_space(fs) >= 0);
	CHECK(t, zms_calc_free_space(fs) > 0);
	CHECK_EQ(t, zms_read(fs, t->base_id + 1, rbuf, sizeof(rbuf)),
		 -ENOENT);

	/* 参数校验 */
	CHECK_EQ(t, zms_write(fs, t->base_id + 1, NULL, 1), -EINVAL);
	CHECK_EQ(t, zms_write(fs, t->base_id + 1, small, 65536), -EINVAL);
	CHECK_EQ(t, zms_write(fs, t->base_id + 1, small,
			      t->sector_size - 5 * fs->ate_size + 1),
		 -EINVAL);

	/* 小数据：存在 ATE 内 */
	fill_pattern(small, n, 1);
	CHECK_EQ(t, zms_write(fs, t->base_id + 1, small, n), n);
	memset(rbuf, 0, sizeof(rbuf));
	CHECK_EQ(t, zms_read(fs, t->base_id + 1, rbuf, sizeof(rbuf)), n);
	CHECK(t, memcmp(rbuf, small, n) == 0);
	CHECK_EQ(t, zms_get_data_length(fs, t->base_id + 1), n);

	/* 大数据：存在扇区顶部数据区 */
	large = kzalloc(t->large_len, GFP_KERNEL);
	rbuf_big = kzalloc(t->large_len + 64, GFP_KERNEL);
	if (!large || !rbuf_big)
		goto out;
	fill_pattern(large, t->large_len, 2);
	CHECK_EQ(t, zms_write(fs, t->base_id + 2, large, t->large_len),
		 t->large_len);
	memset(rbuf_big, 0, t->large_len + 64);
	CHECK_EQ(t, zms_read(fs, t->base_id + 2, rbuf_big,
			     t->large_len + 64),
		 t->large_len);
	CHECK(t, memcmp(rbuf_big, large, t->large_len) == 0);
	CHECK_EQ(t, zms_get_data_length(fs, t->base_id + 2), t->large_len);
	/* 部分读取只返回请求长度 */
	memset(rbuf, 0, sizeof(rbuf));
	CHECK_EQ(t, zms_read(fs, t->base_id + 2, rbuf, 37), 37);
	CHECK(t, memcmp(rbuf, large, 37) == 0);
	/* read_hist 返回整个条目长度 */
	CHECK_EQ(t, zms_read_hist(fs, t->base_id + 2, rbuf_big,
				  t->large_len + 64, 0), t->large_len);

	/* 重复写入相同内容：NO_DOUBLE_WRITE 时返回 0 */
	rc = zms_write(fs, t->base_id + 2, large, t->large_len);
#ifdef CONFIG_ZMS_NO_DOUBLE_WRITE
	CHECK_EQ(t, rc, 0);
#else
	CHECK_EQ(t, rc, t->large_len);
#endif

	/* 覆盖写 + 历史 */
	fill_pattern(large, t->large_len, 3);
	CHECK_EQ(t, zms_write(fs, t->base_id + 2, large, t->large_len),
		 t->large_len);
	memset(rbuf_big, 0, t->large_len + 64);
	CHECK_EQ(t, zms_read(fs, t->base_id + 2, rbuf_big, t->large_len),
		 t->large_len);
	CHECK(t, memcmp(rbuf_big, large, t->large_len) == 0);

	/* 小数据历史与删除 */
	fill_pattern(small, n, 10);
	CHECK_EQ(t, zms_write(fs, t->base_id + 3, small, n), n);
	fill_pattern(small, n, 11);
	CHECK_EQ(t, zms_write(fs, t->base_id + 3, small, n), n);
	memset(rbuf, 0, sizeof(rbuf));
	CHECK_EQ(t, zms_read_hist(fs, t->base_id + 3, rbuf, sizeof(rbuf), 0),
		 n);
	CHECK_EQ(t, zms_write(fs, t->base_id + 3, NULL, 0), 0);
	CHECK_EQ(t, zms_read(fs, t->base_id + 3, rbuf, sizeof(rbuf)),
		 -ENOENT);
	CHECK_EQ(t, zms_get_data_length(fs, t->base_id + 3), -ENOENT);
	CHECK_EQ(t, zms_read_hist(fs, t->base_id + 3, rbuf, sizeof(rbuf), 0),
		 -ENOENT);
	CHECK_EQ(t, zms_read_hist(fs, t->base_id + 3, rbuf, sizeof(rbuf), 1),
		 n);
	CHECK_EQ(t, zms_read_hist(fs, t->base_id + 3, rbuf, sizeof(rbuf), 2),
		 n);
	CHECK_EQ(t, zms_read_hist(fs, t->base_id + 3, rbuf, sizeof(rbuf), 3),
		 -ENOENT);
	CHECK_EQ(t, zms_delete(fs, t->base_id + 3), 0);
	CHECK_EQ(t, zms_delete(fs, t->base_id + 1234), 0);

	/* clear 后必须重新挂载 */
	CHECK_EQ(t, zms_clear(fs), 0);
	CHECK(t, !fs->ready);
	CHECK_EQ(t, zms_clear(fs), -EACCES);
	CHECK_EQ(t, zms_write(fs, t->base_id + 1, small, n), -EACCES);
	CHECK_EQ(t, zms_read(fs, t->base_id + 1, rbuf, sizeof(rbuf)),
		 -EACCES);
	fs->mount_flags = 0;
	CHECK_EQ(t, zms_mount(fs), 0);
	CHECK(t, fs->ready);
	CHECK_EQ(t, zms_read(fs, t->base_id + 1, rbuf, sizeof(rbuf)),
		 -ENOENT);

out:
	kvfree(large);
	kvfree(rbuf_big);
	kfree(fs);
}

static void suite_iterator(struct test_ctx *t)
{
	struct zms_fs *fs;
	struct zms_iter iter;
	struct zms_iter_config cfg;
	u8 vals[10][104];
	u8 v7new[100];
	u8 dbuf[16];
	u8 *tmp;
	size_t lens[10];
	zms_id_t id;
	size_t len;
	int rc, k, cnt, delcnt, id7cnt, predcnt;
	bool seen[11];
	bool content_ok = true;
	bool filter_ok = true;

	fs = mount_fs(t, 0, &rc);
	CHECK_EQ(t, rc, 0);
	if (!fs || rc) {
		kfree(fs);
		return;
	}

	/* 上一轮 clear 后分区为空 */
	CHECK_EQ(t, zms_read(fs, t->base_id + 1, dbuf, sizeof(dbuf)),
		 -ENOENT);

	for (k = 1; k <= 10; k++) {
		size_t l = (k <= 6) ? ZMS_DATA_IN_ATE_SIZE : 100;

		lens[k - 1] = l;
		fill_pattern(vals[k - 1], l, 100 + k);
		CHECK_EQ(t, zms_write(fs, t->base_id + k, vals[k - 1], l), l);
	}
	fill_pattern(v7new, 100, 707);
	lens[6] = 100;
	CHECK_EQ(t, zms_write(fs, t->base_id + 7, v7new, 100), 100);
	CHECK_EQ(t, zms_delete(fs, t->base_id + 3), 0);
	CHECK_EQ(t, zms_delete(fs, t->base_id + 9), 0);

	/* 唯一活动条目 */
	memset(seen, 0, sizeof(seen));
	cnt = 0;
	CHECK_EQ(t, zms_iter_init(fs, &iter), 0);
	while ((rc = zms_iter_next(fs, &iter, &id, &len, dbuf, sizeof(dbuf))) == 1) {
		if (id < t->base_id + 1 || id > t->base_id + 10) {
			content_ok = false;
			continue;
		}
		k = (int)(id - t->base_id);
		if (k < 1 || k > 10 || seen[k]) {
			content_ok = false;
			continue;
		}
		seen[k] = true;
		cnt++;
		if (k == 7) {
			if (len != 100) {
				content_ok = false;
			} else {
				tmp = kzalloc(100, GFP_KERNEL);
				if (!tmp || zms_read(fs, id, tmp, 100) != 100 ||
				    memcmp(tmp, v7new, 100) != 0)
					content_ok = false;
				kfree(tmp);
			}
		} else if (len != lens[k - 1]) {
			content_ok = false;
		} else if (len <= ZMS_DATA_IN_ATE_SIZE) {
			if (memcmp(dbuf, vals[k - 1], len) != 0)
				content_ok = false;
		} else {
			tmp = kzalloc(len, GFP_KERNEL);
			if (!tmp || zms_read(fs, id, tmp, len) != (ssize_t)len ||
			    memcmp(tmp, vals[k - 1], len) != 0)
				content_ok = false;
			kfree(tmp);
		}
	}
	CHECK_EQ(t, rc, 0);
	CHECK_EQ(t, cnt, 8);
	CHECK(t, content_ok);
	for (k = 1; k <= 10; k++) {
		if (k == 3 || k == 9)
			CHECK(t, !seen[k]);
		else
			CHECK(t, seen[k]);
	}

	/* 完整历史：10 条初写 + 1 条覆盖 + 2 条删除标记 = 13 */
	cnt = 0;
	delcnt = 0;
	id7cnt = 0;
	CHECK_EQ(t, zms_iter_init(fs, &iter), 0);
	while ((rc = zms_iter_next_all(fs, &iter, &id, &len, dbuf,
				       sizeof(dbuf))) == 1) {
		cnt++;
		if (len == 0)
			delcnt++;
		if (id == t->base_id + 7)
			id7cnt++;
		if (id == t->base_id + 1 && len == ZMS_DATA_IN_ATE_SIZE &&
		    memcmp(dbuf, vals[0], len) != 0)
			content_ok = false;
	}
	CHECK_EQ(t, rc, 0);
	CHECK_EQ(t, cnt, 13);
	CHECK_EQ(t, delcnt, 2);
	CHECK_EQ(t, id7cnt, 2);
	CHECK(t, content_ok);

	/* 过滤：mask + range + predicate，期望只剩 4、6、7、8 */
	memset(&cfg, 0, sizeof(cfg));
	cfg.use_mask = true;
	cfg.mask_id = t->base_id | 0xf;
	cfg.use_range = true;
	cfg.min_id = t->base_id + 4;
	cfg.max_id = t->base_id + 8;
	cfg.use_predicate = true;
	cfg.predicate_func = zms_test_predicate;
	zms_test_pred_exclude = t->base_id + 5;
	CHECK_EQ(t, zms_iter_init_with_config(fs, &iter, &cfg), 0);
	predcnt = 0;
	while ((rc = zms_iter_next(fs, &iter, &id, &len, NULL, 0)) == 1) {
		predcnt++;
		if (id != t->base_id + 4 && id != t->base_id + 6 &&
		    id != t->base_id + 7 && id != t->base_id + 8)
			filter_ok = false;
	}
	CHECK_EQ(t, rc, 0);
	CHECK_EQ(t, predcnt, 4);
	CHECK(t, filter_ok);

	/* 非法配置 */
	memset(&cfg, 0, sizeof(cfg));
	cfg.use_range = true;
	cfg.min_id = t->base_id + 8;
	cfg.max_id = t->base_id + 4;
	CHECK_EQ(t, zms_iter_init_with_config(fs, &iter, &cfg), -EINVAL);
	cfg.use_predicate = true;
	cfg.predicate_func = NULL;
	CHECK_EQ(t, zms_iter_init_with_config(fs, &iter, &cfg), -EINVAL);

	kfree(fs);
}

static void suite_persistence(struct test_ctx *t)
{
	struct zms_fs *fs;
	int rc, k;
	u8 vals[10][104];
	u8 v7new[100];
	u8 dbuf[104];
	size_t lens[10];
	size_t l;
	bool ok = true;

	for (k = 1; k <= 10; k++) {
		l = (k <= 6) ? ZMS_DATA_IN_ATE_SIZE : 100;

		lens[k - 1] = l;
		fill_pattern(vals[k - 1], l, 100 + k);
	}
	fill_pattern(v7new, 100, 707);
	lens[6] = 100;

	fs = mount_fs(t, 0, &rc);
	CHECK_EQ(t, rc, 0);
	if (!fs || rc) {
		kfree(fs);
		return;
	}
	for (k = 1; k <= 10; k++) {
		if (k == 3 || k == 9) {
			CHECK_EQ(t, zms_read(fs, t->base_id + k, dbuf,
					     sizeof(dbuf)), -ENOENT);
			continue;
		}
		l = lens[k - 1];
		memset(dbuf, 0, sizeof(dbuf));
		if (zms_read(fs, t->base_id + k, dbuf, l) != (ssize_t)l)
			ok = false;
		else if (k == 7) {
			if (memcmp(dbuf, v7new, 100) != 0)
				ok = false;
		} else if (memcmp(dbuf, vals[k - 1], l) != 0) {
			ok = false;
		}
	}
	CHECK(t, ok);
	CHECK_EQ(t, zms_clear(fs), 0);
	fs->mount_flags = 0;
	CHECK_EQ(t, zms_mount(fs), 0);
	kfree(fs);
}

static void suite_gc(struct test_ctx *t)
{
	const size_t vlen = (t->sector_size <= 1024) ? 48 : 180;
	struct zms_fs *fs;
	u8 *expected, *tmp;
	int rc, i, k;
	bool ok = true;
	u32 cycles = 0, sec_cycles = 0;

	expected = kzalloc(ZMS_TEST_KEYS * vlen, GFP_KERNEL);
	tmp = kzalloc(vlen, GFP_KERNEL);
	if (!expected || !tmp)
		goto out;

	fs = mount_fs(t, 0, &rc);
	CHECK_EQ(t, rc, 0);
	if (!fs || rc) {
		kfree(fs);
		goto out;
	}

	for (i = 0; i < 240; i++) {
		k = i % ZMS_TEST_KEYS;
		fill_pattern(tmp, vlen, 1000 + i * 13);
		memcpy(expected + k * vlen, tmp, vlen);
		CHECK_EQ(t, zms_write(fs, t->base_id + 1 + k, tmp, vlen),
			 vlen);
	}
	for (k = 0; k < ZMS_TEST_KEYS; k++) {
		memset(tmp, 0, vlen);
		if (zms_read(fs, t->base_id + 1 + k, tmp, vlen) !=
		    (ssize_t)vlen ||
		    memcmp(tmp, expected + k * vlen, vlen) != 0)
			ok = false;
	}
	CHECK(t, ok);
	CHECK_EQ(t, zms_get_num_cycles(fs, &cycles), 0);
	CHECK(t, cycles >= 1);
	CHECK_EQ(t, zms_get_sector_num_cycles(fs, 0, &sec_cycles), 0);
	CHECK_EQ(t, zms_get_sector_num_cycles(fs, t->sector_count, &sec_cycles),
		 -EINVAL);
	CHECK(t, zms_calc_free_space(fs) >= 0);
	kfree(fs);

	/* 重新挂载后内容必须一致（验证 GC 与恢复路径） */
	fs = mount_fs(t, 0, &rc);
	CHECK_EQ(t, rc, 0);
	if (fs && !rc) {
		ok = true;
		for (k = 0; k < ZMS_TEST_KEYS; k++) {
			memset(tmp, 0, vlen);
			if (zms_read(fs, t->base_id + 1 + k, tmp, vlen) !=
			    (ssize_t)vlen ||
			    memcmp(tmp, expected + k * vlen, vlen) != 0)
				ok = false;
		}
		CHECK(t, ok);

		/* 主动换扇区后写入、再校验 */
		CHECK(t, zms_active_sector_free_space(fs) >= 0);
		CHECK_EQ(t, zms_sector_use_next(fs), 0);
		CHECK_EQ(t, zms_sector_use_next(fs), 0);
		fill_pattern(tmp, vlen, 4242);
		CHECK_EQ(t, zms_write(fs, t->base_id + 100, tmp, vlen), vlen);
		memset(expected, 0, vlen);
		CHECK_EQ(t, zms_read(fs, t->base_id + 100, expected, vlen),
			 vlen);
		CHECK(t, memcmp(expected, tmp, vlen) == 0);
	}
	kfree(fs);

out:
	kfree(expected);
	kfree(tmp);
}

static void suite_crc_and_force(struct test_ctx *t)
{
	struct zms_fs *fs;
	u8 zero = 0;
	int rc, i;
#ifdef CONFIG_ZMS_DATA_CRC
	u8 *data = NULL, *img = NULL, *rbuf = NULL;
	size_t j, found = 0;
	bool have_found = false;
#endif

	fs = mount_fs(t, 0, &rc);
	CHECK_EQ(t, rc, 0);
	if (!fs || rc)
		goto out;
	CHECK_EQ(t, zms_clear(fs), 0);
	fs->mount_flags = 0;
	CHECK_EQ(t, zms_mount(fs), 0);

#ifdef CONFIG_ZMS_DATA_CRC
	data = kzalloc(128, GFP_KERNEL);
	rbuf = kzalloc(128, GFP_KERNEL);
	img = vmalloc(t->flash->size);
	if (data && rbuf && img) {
		memset(data, 0xa5, 128);
		CHECK_EQ(t, zms_write(fs, t->base_id + 1, data, 128), 128);
		CHECK_EQ(t, zms_read(fs, t->base_id + 1, rbuf, 128), 128);
		CHECK(t, memcmp(rbuf, data, 128) == 0);

		rc = t->flash->ops->read(t->flash, 0, img, t->flash->size);
		CHECK_EQ(t, rc, 0);
		if (!rc) {
			for (i = 0; i + 128 <= (int)t->flash->size; i++) {
				for (j = 0; j < 128; j++)
					if (img[i + j] != 0xa5)
						break;
				if (j == 128) {
					found = i;
					have_found = true;
					break;
				}
			}
		}
		CHECK(t, have_found);
		if (have_found) {
			/* 破坏数据区一个字节：完整读取应报 CRC 错误 */
			rc = t->flash->ops->write(t->flash, found + 16,
						  &zero, 1);
			CHECK_EQ(t, rc, 0);
			memset(rbuf, 0, 128);
			CHECK_EQ(t, zms_read(fs, t->base_id + 1, rbuf, 128),
				 -EIO);
			/* 部分读取不检查 CRC */
			memset(rbuf, 0, 128);
			CHECK_EQ(t, zms_read(fs, t->base_id + 1, rbuf, 64),
				 64);
			/* data length 仍可读取 */
			CHECK_EQ(t, zms_get_data_length(fs, t->base_id + 1),
				 128);
		}
	}
	kfree(data);
	kfree(rbuf);
	rbuf = NULL;
	vfree(img);
	img = NULL;
#endif

	/* 破坏整个分区，mount_force 必须恢复为空文件系统 */
	{
		u8 *junk = kzalloc(t->sector_size, GFP_KERNEL);

		if (junk) {
			memset(junk, 0x5a, t->sector_size);
			for (i = 0; i < (int)t->sector_count; i++) {
				loff_t off = (loff_t)i * t->sector_size;

				CHECK_EQ(t, t->flash->ops->erase(t->flash, off,
								t->sector_size), 0);
				CHECK_EQ(t, t->flash->ops->write(t->flash, off,
								junk,
								t->sector_size), 0);
			}
			kfree(junk);
		}
	}
	kfree(fs);
	fs = mount_fs(t, ZMS_MOUNT_FLAG_NO_FORMAT, &rc);
	CHECK_EQ(t, rc, -EOPNOTSUPP);
	kfree(fs);

	fs = mount_fs(t, 0, &rc);
	CHECK_EQ(t, rc, 0);
	if (fs && !rc) {
		CHECK(t, fs->ready);
		CHECK_EQ(t, zms_read(fs, t->base_id + 1, &zero, 1),
			 -ENOENT);
		/* force 路径 */
		CHECK_EQ(t, zms_clear(fs), 0);
		fs->mount_flags = ZMS_MOUNT_FLAG_NO_FORMAT;
		rc = zms_mount_force(fs);
		CHECK_EQ(t, rc, 0);
		CHECK(t, fs->ready);
	}
out:
	kfree(fs);
}

static int run_suite(const char *name, size_t size, u32 erase_block,
		     u32 sector_size, u32 sector_count, u32 write_block,
		     bool explicit_erase, size_t large_len)
{
	struct test_ctx t = {
		.name = name,
		.sector_size = sector_size,
		.sector_count = sector_count,
		.large_len = large_len,
		.base_id = 0x1000,
	};
#ifdef CONFIG_ZMS_ID_64BIT
	t.base_id = 0x1234567800001000ULL;
#endif

	t.flash = zms_ram_create(name, size, erase_block, write_block,
				  explicit_erase);
	if (IS_ERR(t.flash)) {
		pr_err("ZMS selftest [%s]: cannot create RAM device: %ld\n",
		       name, PTR_ERR(t.flash));
		return 1;
	}

	suite_basic(&t);
	suite_iterator(&t);
	suite_persistence(&t);
	suite_gc(&t);
	suite_crc_and_force(&t);

	zms_ram_destroy(t.flash);

	pr_info("ZMS selftest [%s]: %d checks, %d failures\n",
		name, t.checks, t.fails);
	return t.fails;
}

static int __init zms_selftest_init(void)
{
	int fail = 0;

	pr_info("ZMS selftest: starting\n");
	fail += run_suite("nor-4k-wbs1", 4 * 4096, 4096, 4096, 4, 1, true,
			  1000);
	fail += run_suite("nor-1k-wbs16", 4 * 1024, 1024, 1024, 4, 16, true,
			  600);
	fail += run_suite("nvm-1k-wbs16", 4 * 1024, 0, 1024, 4, 16, false,
			  600);
	if (fail == 0)
		pr_info("ZMS selftest: PASS\n");
	else
		pr_err("ZMS selftest: FAIL (%d failures)\n", fail);
	return 0;
}
late_initcall(zms_selftest_init);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("ZMS boot-time selftest");
