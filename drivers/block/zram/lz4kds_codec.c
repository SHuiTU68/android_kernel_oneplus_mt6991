// SPDX-License-Identifier: GPL-2.0
/*
 * lz4kds_codec.c - LZ4KD 普通流 / 差分流编解码器（内核态移植）
 *
 * 位域与线格式与用户态原型完全一致，解码器做严格边界检查，防止损坏流写穿缓冲区。
 * 所有可能占用大量栈空间的表（哈希表、前驱链、8KiB 差分窗）均由调用者或每 CPU
 * 暂存区提供，内核栈占用保持在 KB 级以下。单页编码哈希表使用
 * 16-bit 页内偏移，每 CPU 暂存区仅占 8KiB。
 */
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/percpu.h>
#include <linux/errno.h>
#include <linux/module.h>
#include <linux/crypto.h>
#include <crypto/algapi.h>
#include <crypto/internal/scompress.h>

#include "lz4kds.h"

static int kds_match_len(const u8 *a, const u8 *b, int maxlen);

/* 每 CPU 暂存区：单页编码的 8KiB 哈希表 / 差分解码的 8KiB 窗口复用 */
static DEFINE_PER_CPU(struct lz4kds_cpu_scratch, lz4kds_pcpu_scratch);

/* ---------------- 普通单页流 ---------------- */

static int kds_put_ext(u8 *dst, int op, int cap, u32 v)
{
	while (v >= 255) {
		if (op >= cap)
			return -1;
		dst[op++] = 255;
		v -= 255;
	}
	if (op >= cap)
		return -1;
	dst[op++] = (u8)v;
	return op;
}

static int kds_encode_impl(const u8 *src, int src_len, u8 *dst, int dst_cap,
			   u16 *ht)
{
	int op = 0, anchor = 0, pos = 0, limit;

	if (src_len <= 0 || src_len > KDS_PAGE_SIZE || dst_cap < 8)
		return -EINVAL;

	dst[op++] = KDS_STREAM_NORMAL;
	/* 页内偏移只需 16 bit，哈希表减半到 8 KiB，单页清零开销随之减半 */
	memset(ht, 0xFF, sizeof(u16) * KDS_HASH_SIZE);

	limit = src_len - KDS_MIN_MATCH;
	while (pos <= limit) {
		u32 h = kds_hash4(src + pos, KDS_HASH_LOG);
		u32 ref = ht[h];
		int mlen, maxlen, off;
		u32 lit, lf, mf, tok;

		ht[h] = (u16)pos;

		if (ref == 0xFFFFU || pos - (int)ref > KDS_MAX_OFFSET ||
		    kds_read32(src + ref) != kds_read32(src + pos)) {
			/* 步进跳跃：字面量越长，跳跃越大，减少无效查找 */
			pos += 1 + ((pos - anchor) >> 7);
			continue;
		}

		maxlen = src_len - pos;
		mlen = kds_match_len(src + ref, src + pos, maxlen);

		/*
		 * 短匹配先看一眼下一字节：若下一位置能匹配得更长，就把当前
		 * 字节留作字面量，等下一轮以更长匹配输出（懒匹配）。
		 */
		if (mlen < 64 && pos + 1 <= limit) {
			u32 h2 = kds_hash4(src + pos + 1, KDS_HASH_LOG);
			u32 ref2 = ht[h2];

			if (ref2 != 0xFFFFU && ref2 < (u32)(pos + 1) &&
			    (u32)(pos + 1) - ref2 <= KDS_MAX_OFFSET &&
			    kds_read32(src + ref2) == kds_read32(src + pos + 1)) {
				int ml2 = kds_match_len(src + ref2, src + pos + 1,
							src_len - pos - 1);

				if (ml2 > mlen) {
					pos++;
					continue;
				}
			}
		}

		off = pos - ref;
		lit = (u32)(pos - anchor);
		lf = lit < 63 ? lit : 63;
		mf = (u32)(mlen - 4) < 63 ? (u32)(mlen - 4) : 63;
		tok = (lf & 0x3FU) | ((mf & 0x3FU) << 6) |
		      (((u32)off & 0xFFFU) << 12);

		if (op + 3 > dst_cap)
			return -ENOSPC;
		dst[op++] = (u8)tok;
		dst[op++] = (u8)(tok >> 8);
		dst[op++] = (u8)(tok >> 16);

		if (lf == 63) {
			op = kds_put_ext(dst, op, dst_cap, lit - 63);
			if (op < 0)
				return op;
		}
		if (op + (int)lit > dst_cap)
			return -ENOSPC;
		memcpy(dst + op, src + anchor, lit);
		op += (int)lit;

		if (mf == 63) {
			op = kds_put_ext(dst, op, dst_cap, (u32)(mlen - 4) - 63);
			if (op < 0)
				return op;
		}

		pos += mlen;
		anchor = pos;
		/* 在匹配尾部补一个哈希采样，加速连续匹配的命中 */
		if (pos <= limit)
			ht[kds_hash4(src + pos - 2, KDS_HASH_LOG)] = (u16)(pos - 2);
	}

	{
		u32 lit = (u32)(src_len - anchor);
		u32 lf = lit < 63 ? lit : 63;
		u32 tok = lf & 0x3FU; /* match_field = 0, offset = 0 -> 终止 */

		if (op + 3 > dst_cap)
			return -ENOSPC;
		dst[op++] = (u8)tok;
		dst[op++] = (u8)(tok >> 8);
		dst[op++] = (u8)(tok >> 16);
		if (lf == 63) {
			op = kds_put_ext(dst, op, dst_cap, lit - 63);
			if (op < 0)
				return op;
		}
		if (op + (int)lit > dst_cap)
			return -ENOSPC;
		memcpy(dst + op, src + anchor, lit);
		op += (int)lit;
	}
	return op;
}

int lz4kds_encode_page(const u8 *src, int src_len, u8 *dst, int dst_cap)
{
	struct lz4kds_cpu_scratch *cs = get_cpu_ptr(&lz4kds_pcpu_scratch);
	int ret;

	ret = kds_encode_impl(src, src_len, dst, dst_cap, cs->u.ht);
	put_cpu_ptr(&lz4kds_pcpu_scratch);
	return ret;
}

static int kds_get_ext(const u8 *src, int src_len, int ip, u32 *out)
{
	u32 v;
	int added = 0;

	do {
		if (ip >= src_len)
			return -1;
		v = src[ip++];
		added += (int)v;
	} while (v == 255);
	*out = (u32)added;
	return ip;
}

static int kds_decode_impl(const u8 *src, int src_len, u8 *dst, int dst_cap)
{
	int ip, op = 0;

	if (src_len < 4 || dst_cap <= 0)
		return -EINVAL;
	if (src[0] != KDS_STREAM_NORMAL)
		return -EINVAL;
	ip = 1;

	for (;;) {
		u32 tok, lit, mf, off, mlen;

		if (ip + 3 > src_len)
			return -EINVAL;
		tok = (u32)src[ip] | ((u32)src[ip + 1] << 8) |
		      ((u32)src[ip + 2] << 16);
		ip += 3;

		lit = tok & 0x3FU;
		mf = (tok >> 6) & 0x3FU;
		off = (tok >> 12) & 0xFFFU;

		if (lit == 63) {
			u32 ext;
			int nip = kds_get_ext(src, src_len, ip, &ext);

			if (nip < 0)
				return -EINVAL;
			ip = nip;
			lit = 63 + ext;
		}
		if (lit > (u32)(src_len - ip) || lit > (u32)(dst_cap - op))
			return -EINVAL;
		memcpy(dst + op, src + ip, lit);
		ip += (int)lit;
		op += (int)lit;

		if (off == 0) {
			/* 终止 tag：此时不得再带匹配长度 */
			if (mf != 0)
				return -EINVAL;
			break;
		}
		if (off > (u32)op)
			return -EINVAL;

		mlen = 4 + mf;
		if (mf == 63) {
			u32 ext;
			int nip = kds_get_ext(src, src_len, ip, &ext);

			if (nip < 0)
				return -EINVAL;
			ip = nip;
			mlen += ext;
		}
		if (mlen > (u32)(dst_cap - op))
			return -EINVAL;

		/* 非重叠匹配走 memcpy；重叠匹配（含 RLE 式回填）逐字节展开 */
		if (off >= mlen) {
			memcpy(dst + op, dst + op - (int)off, mlen);
		} else if (off == 1) {
			memset(dst + op, dst[op - 1], mlen);
		} else {
			u32 i;

			for (i = 0; i < mlen; i++)
				dst[op + (int)i] = dst[op + (int)i - (int)off];
		}
		op += (int)mlen;

		if (ip == src_len)
			break;
	}

	if (ip != src_len)
		return -EINVAL;
	return op;
}

int lz4kds_decode_page(const u8 *stream, u32 len, u8 *dst, int dst_cap)
{
	if (dst_cap < KDS_PAGE_SIZE)
		return -EINVAL;
	if (len == KDS_PAGE_SIZE) {
		/* 不可压缩 4KiB 原页：直接 memcpy */
		memcpy(dst, stream, KDS_PAGE_SIZE);
		return KDS_PAGE_SIZE;
	}
	if (len > KDS_PAGE_SIZE)
		return -EINVAL;
	return kds_decode_impl(stream, (int)len, dst, dst_cap);
}

/* ---------------- 差分流 ---------------- */

static int kds_match_len(const u8 *a, const u8 *b, int maxlen)
{
	int ml = 4;

	while (ml + 8 <= maxlen) {
		if (kds_read64(a + ml) != kds_read64(b + ml))
			break;
		ml += 8;
	}
	while (ml < maxlen && a[ml] == b[ml])
		ml++;
	return ml;
}

int lz4kds_encode_delta(u8 *win, u16 *ht, u16 *prev,
			const u8 *ref, int ref_len,
			const u8 *tgt, int tgt_len,
			u8 *dst, int dst_cap)
{
	int op = 0, anchor = 0, pos = 0, limit, ref_limit, i;

	if (ref_len < KDS_MIN_MATCH || ref_len > KDS_PAGE_SIZE)
		return -EINVAL;
	if (tgt_len <= 0 || tgt_len > KDS_PAGE_SIZE || dst_cap < 8)
		return -EINVAL;

	/*
	 * 参考区与目标区都会立即被覆盖；编码器只会读取这两段
	 * 有效数据，无需清零整个 8 KiB 窗口。
	 */
	memcpy(win, ref, (size_t)ref_len);
	memcpy(win + KDS_DELTA_TARGET_OFF, tgt, (size_t)tgt_len);

	memset(ht, 0xFF, sizeof(u16) * KDS_DELTA_HASH_SIZE);
	ref_limit = ref_len - KDS_MIN_MATCH;
	for (i = 0; i <= ref_limit; i++) {
		u32 h = kds_hash4(win + i, KDS_DELTA_HASH_LOG);

		prev[i] = ht[h];
		ht[h] = (u16)i;
	}

	dst[op++] = KDS_STREAM_DELTA;

	limit = tgt_len - KDS_MIN_MATCH;
	while (pos <= limit) {
		const u8 *tp = win + KDS_DELTA_TARGET_OFF + pos;
		u32 h = kds_hash4(tp, KDS_DELTA_HASH_LOG);
		u16 cand = ht[h];
		int best_len = 0, best_off = 0, q;

		for (q = 0; q < KDS_Q_MAX && cand != 0xFFFF; q++) {
			int c = (int)cand;
			int maxl, off, ml;

			if (c > ref_limit)
				break;
			if (kds_read32(win + c) != kds_read32(tp)) {
				cand = prev[c];
				continue;
			}
			maxl = ref_len - c;
			off = KDS_DELTA_TARGET_OFF + pos - c;
			if (maxl > tgt_len - pos)
				maxl = tgt_len - pos;
			if (maxl > KDS_MATCH_MAX)
				maxl = KDS_MATCH_MAX;
			ml = kds_match_len(win + c, tp, maxl);
			if (ml > best_len) {
				best_len = ml;
				best_off = off;
				if (ml >= KDS_MATCH_MAX)
					break; /* 已达上限，提前收手 */
			}
			cand = prev[c];
		}

		if (best_len >= KDS_MIN_MATCH) {
			u32 lit = (u32)(pos - anchor);
			u32 lf = lit < 31 ? lit : 31;
			u32 mf = (best_len - 4) < 63 ? (u32)(best_len - 4) : 63;
			u32 tok = (lf & 0x1FU) | ((mf & 0x3FU) << 5) |
				  (((u32)best_off & 0x1FFFU) << 11);

			if (op + 3 > dst_cap)
				return -ENOSPC;
			dst[op++] = (u8)tok;
			dst[op++] = (u8)(tok >> 8);
			dst[op++] = (u8)(tok >> 16);

			if (lf == 31) {
				op = kds_put_ext(dst, op, dst_cap, lit - 31);
				if (op < 0)
					return op;
			}
			if (op + (int)lit > dst_cap)
				return -ENOSPC;
			memcpy(dst + op, win + KDS_DELTA_TARGET_OFF + anchor, lit);
			op += (int)lit;

			if (mf == 63) {
				op = kds_put_ext(dst, op, dst_cap,
						 (u32)(best_len - 4) - 63);
				if (op < 0)
					return op;
			}

			pos += best_len;
			anchor = pos;
		} else {
			pos += 1 + ((pos - anchor) >> 6);
		}
	}

	{
		u32 lit = (u32)(tgt_len - anchor);
		u32 lf = lit < 31 ? lit : 31;
		u32 tok = lf & 0x1FU; /* 终止：mf=0, off=0 */

		if (op + 3 > dst_cap)
			return -ENOSPC;
		dst[op++] = (u8)tok;
		dst[op++] = (u8)(tok >> 8);
		dst[op++] = (u8)(tok >> 16);
		if (lf == 31) {
			op = kds_put_ext(dst, op, dst_cap, lit - 31);
			if (op < 0)
				return op;
		}
		if (op + (int)lit > dst_cap)
			return -ENOSPC;
		memcpy(dst + op, win + KDS_DELTA_TARGET_OFF + anchor, lit);
		op += (int)lit;
	}

	return op;
}

int lz4kds_decode_delta(u8 *win, const u8 *ref, int ref_len,
			const u8 *src, int src_len, int out_cap)
{
	int ip = 1, op = 0;

	if (ref_len < 0 || ref_len > KDS_PAGE_SIZE)
		return -EINVAL;
	if (out_cap < 0)
		return -EINVAL;
	if (out_cap > KDS_PAGE_SIZE)
		out_cap = KDS_PAGE_SIZE;
	if (src_len < 4 || src[0] != KDS_STREAM_DELTA)
		return -EINVAL;

	if (ref_len > 0)
		memcpy(win, ref, (size_t)ref_len);

	while (ip < src_len) {
		u32 tok, lit, mf, off, mlen;
		u8 *tgt = win + KDS_DELTA_TARGET_OFF;

		if (ip + 3 > src_len)
			return -EINVAL;
		tok = (u32)src[ip] | ((u32)src[ip + 1] << 8) |
		      ((u32)src[ip + 2] << 16);
		ip += 3;

		lit = tok & 0x1FU;
		mf = (tok >> 5) & 0x3FU;
		off = (tok >> 11) & 0x1FFFU;

		if (lit == 31) {
			u32 v;

			do {
				if (ip >= src_len)
					return -EINVAL;
				v = src[ip++];
				lit += v;
			} while (v == 255);
		}
		if (lit > (u32)(src_len - ip) || lit > (u32)(out_cap - op))
			return -EINVAL;
		memcpy(tgt + op, src + ip, lit);
		ip += (int)lit;
		op += (int)lit;

		if (off == 0) {
			if (mf != 0)
				return -EINVAL;
			break;
		}

		mlen = 4 + mf;
		if (mf == 63) {
			u32 v;

			do {
				if (ip >= src_len)
					return -EINVAL;
				v = src[ip++];
				mlen += v;
			} while (v == 255);
		}
		if (mlen > (u32)(out_cap - op))
			return -EINVAL;

		{
			int si = KDS_DELTA_TARGET_OFF + op - (int)off;

			if (si < 0)
				return -EINVAL;
			if (si < KDS_DELTA_TARGET_OFF) {
				/*
				 * 参考区匹配必须完整落在参考流内。
				 * 窗口不再整体清零，这里同时防止损坏流
				 * 读取未初始化的间隙或窗口尾部。
				 */
				if ((u32)si + mlen > (u32)ref_len)
					return -EINVAL;
				memcpy(tgt + op, win + si, mlen);
			} else {
				u32 i;

				/* 目标区自引用（off <= op）：逐字节展开 */
				for (i = 0; i < mlen; i++)
					tgt[op + (int)i] = win[si + (int)i];
			}
		}
		op += (int)mlen;

		if (ip == src_len)
			break;
	}

	if (ip != src_len)
		return -EINVAL;
	/* 目标流位于 win + KDS_DELTA_TARGET_OFF，长度为 op */
	return op;
}

int lz4kds_decode_delta_to_page(const u8 *ref, int ref_len,
				const u8 *src, int src_len,
				u8 *dst, int dst_cap, int *stream_len_out)
{
	struct lz4kds_cpu_scratch *cs = get_cpu_ptr(&lz4kds_pcpu_scratch);
	int tl, ret = -EINVAL;

	tl = lz4kds_decode_delta(cs->u.win, ref, ref_len, src, src_len,
				 KDS_PAGE_SIZE);
	if (tl > 0) {
		if (stream_len_out)
			*stream_len_out = tl;
		ret = lz4kds_decode_page(cs->u.win + KDS_DELTA_TARGET_OFF,
					 (u32)tl, dst, dst_cap);
	}
	put_cpu_ptr(&lz4kds_pcpu_scratch);
	return ret;
}

/* ---------------- Wire Header ---------------- */

/* 16-bit 折叠校验：对 Wire Header 前 22 字节做加权旋转累加 */
u16 lz4kds_wire_checksum(const u8 *hdr, int len)
{
	u32 acc = 0x1F35u;
	int i;

	for (i = 0; i < len; i++) {
		acc += hdr[i];
		acc = (acc << 5) | (acc >> 27);
		acc ^= ((u32)i * 2654435761u) >> 24;
	}
	return (u16)((acc ^ (acc >> 16)) & 0xFFFFu);
}

void lz4kds_wire_fill(u8 *wire, u32 ref_id, u32 ref_gen, u32 ref_len,
		      u32 target_stream_len, u32 delta_len)
{
	struct kds_wire_hdr h;

	memset(&h, 0, sizeof(h));
	h.magic = KDS_WIRE_MAGIC;
	h.version = KDS_WIRE_VERSION;
	h.mode = KDS_WIRE_MODE_DELTA;
	h.target_len = KDS_PAGE_SIZE;
	h.ref_id = ref_id;
	h.ref_gen = ref_gen;
	h.ref_len = (u16)ref_len;
	h.target_stream_len = (u16)target_stream_len;
	h.delta_len = (u16)delta_len;
	h.checksum = lz4kds_wire_checksum((const u8 *)&h,
					  KDS_WIRE_HDR_SIZE - 2);
	memcpy(wire, &h, KDS_WIRE_HDR_SIZE);
}

int lz4kds_wire_parse(const u8 *wire, u32 wire_len, struct kds_wire_hdr *h)
{
	if (wire_len < KDS_WIRE_HDR_SIZE + 4 || wire_len > KDS_BLOB_MAX)
		return -EINVAL;
	memcpy(h, wire, sizeof(*h));
	if (h->magic != KDS_WIRE_MAGIC || h->version != KDS_WIRE_VERSION ||
	    h->mode != KDS_WIRE_MODE_DELTA || h->target_len != KDS_PAGE_SIZE)
		return -EINVAL;
	if (h->delta_len != wire_len - KDS_WIRE_HDR_SIZE)
		return -EINVAL;
	if (h->ref_len == 0 || h->ref_len > KDS_PAGE_SIZE)
		return -EINVAL;
	if (h->target_stream_len == 0 || h->target_stream_len > KDS_PAGE_SIZE)
		return -EINVAL;
	if (h->checksum != lz4kds_wire_checksum(wire, KDS_WIRE_HDR_SIZE - 2))
		return -EINVAL;
	return 0;
}

/* ---------------- crypto API 注册 ---------------- */

/*
 * 把 LZ4KD 单页编解码器注册为内核标准压缩算法 "lz4kds"（同时注册
 * comp 与 scomp 接口），这样 /proc/crypto 能识别、zram 的 comp_algorithm
 * 也像其他算法一样可枚举与切换。跨页去重/差分状态由
 * zram 的 SDDC 层提供。
 *
 * 注意：压缩流长度不允许恰好等于 PAGE_SIZE，因为 zram 用流长等于
 * PAGE_SIZE 表示“原页直存”，crypto 接口保持同样的约定。
 */
static int lz4kds_crypto_compress(const u8 *src, unsigned int slen,
				  u8 *dst, unsigned int *dlen)
{
	unsigned int cap;
	int n;

	if (!slen || slen > KDS_PAGE_SIZE || !src || !dst || !dlen ||
	    *dlen < 8)
		return -EINVAL;
	cap = *dlen;
	if (cap > KDS_PAGE_SIZE - 1)
		cap = KDS_PAGE_SIZE - 1;
	n = lz4kds_encode_page(src, (int)slen, dst, (int)cap);
	if (n < 0)
		return n;
	*dlen = (unsigned int)n;
	return 0;
}

static int lz4kds_crypto_decompress(const u8 *src, unsigned int slen,
				    u8 *dst, unsigned int *dlen)
{
	unsigned int cap;
	int n;

	if (!slen || slen > KDS_PAGE_SIZE || !src || !dst || !dlen)
		return -EINVAL;
	if (slen == KDS_PAGE_SIZE) {
		if (*dlen < KDS_PAGE_SIZE)
			return -ENOSPC;
		memcpy(dst, src, KDS_PAGE_SIZE);
		*dlen = KDS_PAGE_SIZE;
		return 0;
	}
	cap = *dlen > KDS_PAGE_SIZE ? KDS_PAGE_SIZE : *dlen;
	n = kds_decode_impl(src, (int)slen, dst, (int)cap);
	if (n < 0)
		return -EINVAL;
	*dlen = (unsigned int)n;
	return 0;
}

static int lz4kds_comp_compress(struct crypto_tfm *tfm, const u8 *src,
				unsigned int slen, u8 *dst, unsigned int *dlen)
{
	return lz4kds_crypto_compress(src, slen, dst, dlen);
}

static int lz4kds_comp_decompress(struct crypto_tfm *tfm, const u8 *src,
				  unsigned int slen, u8 *dst,
				  unsigned int *dlen)
{
	return lz4kds_crypto_decompress(src, slen, dst, dlen);
}

static void *lz4kds_scomp_alloc_ctx(struct crypto_scomp *tfm)
{
	return NULL;
}

static void lz4kds_scomp_free_ctx(struct crypto_scomp *tfm, void *ctx)
{
}

static int lz4kds_scomp_compress(struct crypto_scomp *tfm, const u8 *src,
				 unsigned int slen, u8 *dst, unsigned int *dlen,
				 void *ctx)
{
	return lz4kds_crypto_compress(src, slen, dst, dlen);
}

static int lz4kds_scomp_decompress(struct crypto_scomp *tfm, const u8 *src,
				   unsigned int slen, u8 *dst,
				   unsigned int *dlen, void *ctx)
{
	return lz4kds_crypto_decompress(src, slen, dst, dlen);
}

static struct crypto_alg lz4kds_alg = {
	.cra_name		= "lz4kds",
	.cra_driver_name	= "lz4kds-generic",
	.cra_flags		= CRYPTO_ALG_TYPE_COMPRESS,
	.cra_module		= THIS_MODULE,
	.cra_u			= { .compress = {
		.coa_compress	= lz4kds_comp_compress,
		.coa_decompress	= lz4kds_comp_decompress,
	} },
};

static struct scomp_alg lz4kds_scomp_alg = {
	.alloc_ctx		= lz4kds_scomp_alloc_ctx,
	.free_ctx		= lz4kds_scomp_free_ctx,
	.compress		= lz4kds_scomp_compress,
	.decompress		= lz4kds_scomp_decompress,
	.base			= {
		.cra_name	= "lz4kds",
		.cra_driver_name = "lz4kds-scomp",
		.cra_module	= THIS_MODULE,
	},
};

int lz4kds_codec_register(void)
{
	int ret;

	ret = crypto_register_alg(&lz4kds_alg);
	if (ret)
		return ret;
	ret = crypto_register_scomp(&lz4kds_scomp_alg);
	if (ret) {
		crypto_unregister_alg(&lz4kds_alg);
		return ret;
	}
	return 0;
}

void lz4kds_codec_unregister(void)
{
	crypto_unregister_scomp(&lz4kds_scomp_alg);
	crypto_unregister_alg(&lz4kds_alg);
}

MODULE_ALIAS_CRYPTO("lz4kds");
