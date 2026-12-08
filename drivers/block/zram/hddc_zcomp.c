// SPDX-License-Identifier: GPL-2.0
/*
 * hddc_zcomp - zram compression backends backed by ZMS/HDDC.
 *
 * Provides two zram compression algorithms:
 *   zstd-hddc : zstd compress, then HDDC alias/delta dedup
 *   lz4-hddc  : lz4 compress, then HDDC alias/delta dedup
 *
 * The zram device remains a normal zram device. zcomp hands us a page; we
 * compress it with the selected base algorithm, store the compressed stream
 * in HDDC (alias/delta dedup) and return a small token. zram stores that
 * token in zsmalloc. Decompression resolves the token and inflates it.
 *
 * This deliberately does not create a block device and does not touch the
 * swap path.
 */
#include <linux/atomic.h>
#include <linux/crypto.h>
#include <linux/err.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/vmalloc.h>
#include <crypto/algapi.h>

#include "../../../mm/zms/zms.h"
#include "../../../mm/zms/hddc.h"

#define HDDC_ZCOMP_MAGIC	0x48444443U /* "HDDC" */
#define HDDC_ZCOMP_BLOCKS	131072U	 /* 512 MiB of 4K blocks */
#define HDDC_ZCOMP_SLOTS	262144U
#define HDDC_ZCOMP_BATCH	8U

#define HDDC_ALGO_ZSTD		1
#define HDDC_ALGO_LZ4		2

struct hddc_zcomp_token {
	__le32	magic;
	__le32	obj_id;
	u8	algo;
	u8	pad[3];
} __packed;

static struct zms_dev hddc_zms;
static struct hddc_dev hddc_ctx;
static struct crypto_comp *hddc_zstd;
static struct crypto_comp *hddc_lz4;
static DEFINE_MUTEX(hddc_zcomp_lock);
static bool hddc_zcomp_ready;
static atomic_t hddc_obj_id = ATOMIC_INIT(1);
static void *hddc_mem;
static unsigned long *hddc_commit;

static int hddc_zcomp_read(void *ctx, u32 block_id, void *buf, size_t len)
{
	if (block_id >= HDDC_ZCOMP_BLOCKS || len != ZMS_BLOCK_SIZE)
		return -EINVAL;
	memcpy(buf, (u8 *)hddc_mem + (size_t)block_id * ZMS_BLOCK_SIZE,
	       ZMS_BLOCK_SIZE);
	return 0;
}

static int hddc_zcomp_write(void *ctx, u32 block_id, const void *buf,
			    size_t len)
{
	if (block_id >= HDDC_ZCOMP_BLOCKS || len != ZMS_BLOCK_SIZE)
		return -EINVAL;
	memcpy((u8 *)hddc_mem + (size_t)block_id * ZMS_BLOCK_SIZE,
	       buf, ZMS_BLOCK_SIZE);
	return 0;
}

static int hddc_zcomp_commit(void *ctx, u32 block_id, u32 generation)
{
	if (block_id >= HDDC_ZCOMP_BLOCKS)
		return -EINVAL;
	if (generation)
		set_bit(block_id, hddc_commit);
	else
		clear_bit(block_id, hddc_commit);
	return 0;
}

static int hddc_zcomp_read_commit(void *ctx, u32 block_id, u32 *generation)
{
	if (block_id >= HDDC_ZCOMP_BLOCKS)
		return -EINVAL;
	*generation = test_bit(block_id, hddc_commit) ? 1 : 0;
	return *generation ? 0 : -ENOENT;
}

static const struct zms_backing_ops hddc_zcomp_backing = {
	.read_block	= hddc_zcomp_read,
	.write_block	= hddc_zcomp_write,
	.commit		= hddc_zcomp_commit,
	.read_commit	= hddc_zcomp_read_commit,
};

static int hddc_zcomp_backend_init(void)
{
	int ret;

	if (hddc_zcomp_ready)
		return 0;

	mutex_lock(&hddc_zcomp_lock);
	if (hddc_zcomp_ready) {
		mutex_unlock(&hddc_zcomp_lock);
		return 0;
	}

	hddc_mem = vzalloc((size_t)HDDC_ZCOMP_BLOCKS * ZMS_BLOCK_SIZE);
	hddc_commit = kcalloc(BITS_TO_LONGS(HDDC_ZCOMP_BLOCKS), sizeof(long),
			      GFP_KERNEL);
	if (!hddc_mem || !hddc_commit) {
		ret = -ENOMEM;
		goto err;
	}

	ret = zms_init(&hddc_zms, &hddc_zcomp_backing, NULL,
		       HDDC_ZCOMP_BLOCKS, HDDC_ZCOMP_SLOTS, HDDC_ZCOMP_BATCH);
	if (ret)
		goto err;

	ret = hddc_init(&hddc_ctx, &hddc_zms, HDDC_ZCOMP_SLOTS);
	if (ret)
		goto err_zms;

	hddc_zstd = crypto_alloc_comp("zstd", 0, 0);
	if (IS_ERR(hddc_zstd)) {
		ret = PTR_ERR(hddc_zstd);
		hddc_zstd = NULL;
		goto err_hddc;
	}

	hddc_lz4 = crypto_alloc_comp("lz4", 0, 0);
	if (IS_ERR(hddc_lz4)) {
		ret = PTR_ERR(hddc_lz4);
		hddc_lz4 = NULL;
		goto err_zstd;
	}

	hddc_zcomp_ready = true;
	mutex_unlock(&hddc_zcomp_lock);
	return 0;

err_zstd:
	crypto_free_comp(hddc_zstd);
	hddc_zstd = NULL;
err_hddc:
	hddc_destroy(&hddc_ctx);
err_zms:
	zms_destroy(&hddc_zms);
err:
	vfree(hddc_mem);
	kfree(hddc_commit);
	hddc_mem = NULL;
	hddc_commit = NULL;
	mutex_unlock(&hddc_zcomp_lock);
	return ret;
}

static int hddc_zcomp_compress(struct crypto_tfm *tfm, const u8 *src,
			       unsigned int slen, u8 *dst,
			       unsigned int *dlen)
{
	struct hddc_zcomp_token tok;
	struct crypto_comp *base;
	const char *name = tfm->__crt_alg->cra_name;
	unsigned int clen = PAGE_SIZE;
	void *cbuf;
	u32 id;
	int ret;

	if (slen != PAGE_SIZE || *dlen < sizeof(tok))
		return -EINVAL;
	if (!READ_ONCE(hddc_zcomp_ready))
		return -EAGAIN;

	if (!strcmp(name, "lz4-hddc")) {
		base = hddc_lz4;
		tok.algo = HDDC_ALGO_LZ4;
	} else {
		base = hddc_zstd;
		tok.algo = HDDC_ALGO_ZSTD;
	}

	cbuf = kmalloc(PAGE_SIZE, GFP_NOFS);
	if (!cbuf)
		return -ENOMEM;

	ret = crypto_comp_compress(base, src, PAGE_SIZE, cbuf, &clen);
	if (ret)
		goto out;

	id = (u32)atomic_inc_return(&hddc_obj_id);
	if (!id)
		id = (u32)atomic_inc_return(&hddc_obj_id);

	ret = hddc_store(&hddc_ctx, id, cbuf, clen);
	if (ret)
		goto out;

	memset(&tok, 0, sizeof(tok));
	tok.magic = cpu_to_le32(HDDC_ZCOMP_MAGIC);
	tok.obj_id = cpu_to_le32(id);
	memcpy(dst, &tok, sizeof(tok));
	*dlen = sizeof(tok);
	ret = 0;

out:
	kfree(cbuf);
	return ret;
}

static int hddc_zcomp_decompress(struct crypto_tfm *tfm, const u8 *src,
				 unsigned int slen, u8 *dst,
				 unsigned int *dlen)
{
	const struct hddc_zcomp_token *tok = (const void *)src;
	struct crypto_comp *base;
	size_t clen = 0;
	unsigned int out = PAGE_SIZE;
	void *cbuf;
	u32 id;
	int ret;

	if (slen != sizeof(*tok) || *dlen < PAGE_SIZE)
		return -EINVAL;
	if (le32_to_cpu(tok->magic) != HDDC_ZCOMP_MAGIC)
		return -EINVAL;
	if (!READ_ONCE(hddc_zcomp_ready))
		return -EAGAIN;

	if (tok->algo == HDDC_ALGO_LZ4)
		base = hddc_lz4;
	else if (tok->algo == HDDC_ALGO_ZSTD)
		base = hddc_zstd;
	else
		return -EINVAL;

	id = le32_to_cpu(tok->obj_id);


	cbuf = kmalloc(PAGE_SIZE, GFP_NOFS);
	if (!cbuf)
		return -ENOMEM;

	ret = hddc_load_len(&hddc_ctx, id, cbuf, PAGE_SIZE, &clen);
	if (ret)
		goto out;

	ret = crypto_comp_decompress(base, cbuf, clen, dst, &out);
	if (!ret && out != PAGE_SIZE)
		ret = -EINVAL;
	if (!ret)
		*dlen = PAGE_SIZE;

out:
	kfree(cbuf);
	return ret;
}

static int hddc_zcomp_tfm_init(struct crypto_tfm *tfm);

static struct crypto_alg hddc_zstd_alg = {
	.cra_name		= "zstd-hddc",
	.cra_driver_name	= "hddc-zstd",
	.cra_priority		= 300,
	.cra_flags		= CRYPTO_ALG_TYPE_COMPRESS,
	.cra_compress		= {
		.coa_compress	= hddc_zcomp_compress,
		.coa_decompress	= hddc_zcomp_decompress,
	},
	.cra_module		= THIS_MODULE,
	.cra_init		= hddc_zcomp_tfm_init,
};

static struct crypto_alg hddc_lz4_alg = {
	.cra_name		= "lz4-hddc",
	.cra_driver_name	= "hddc-lz4",
	.cra_priority		= 300,
	.cra_flags		= CRYPTO_ALG_TYPE_COMPRESS,
	.cra_compress		= {
		.coa_compress	= hddc_zcomp_compress,
		.coa_decompress	= hddc_zcomp_decompress,
	},
	.cra_module		= THIS_MODULE,
	.cra_init		= hddc_zcomp_tfm_init,
};

static int hddc_zcomp_tfm_init(struct crypto_tfm *tfm)
{
	return hddc_zcomp_backend_init();
}

static int __init hddc_zcomp_init(void)
{
	int ret;

	ret = crypto_register_alg(&hddc_zstd_alg);
	if (ret)
		return ret;
	ret = crypto_register_alg(&hddc_lz4_alg);
	if (ret) {
		crypto_unregister_alg(&hddc_zstd_alg);
		return ret;
	}
	return 0;
}

static void __exit hddc_zcomp_exit(void)
{
	crypto_unregister_alg(&hddc_lz4_alg);
	crypto_unregister_alg(&hddc_zstd_alg);
	if (hddc_zcomp_ready) {
		crypto_free_comp(hddc_lz4);
		crypto_free_comp(hddc_zstd);
		hddc_destroy(&hddc_ctx);
		zms_destroy(&hddc_zms);
		vfree(hddc_mem);
		kfree(hddc_commit);
		hddc_zcomp_ready = false;
	}
}

module_init(hddc_zcomp_init);
module_exit(hddc_zcomp_exit);
MODULE_LICENSE("GPL");
