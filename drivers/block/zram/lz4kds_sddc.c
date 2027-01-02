// SPDX-License-Identifier: GPL-2.0
/*
 * lz4kds_sddc.c - zram 驻留态 SDDC 跨页去重/差分压缩层（内核态实现）
 *
 * 四态槽位：NONE / REF / ALIAS / DELTA
 *   - 同步换出只做 LZ4KD 单页压缩并登记 NONE 槽位；流长在 (256, 4096] 时置
 *     observe_pending 位
 *   - 后台 worker 每轮最多处理 64 个槽位后 cond_resched 让出，再接力下一轮
 *   - 只有 NONE / REF 可被选为参考源；ALIAS / DELTA 永远不会被升级为源
 *   - 参考源带 16-bit generation Cookie；源槽位被覆写时其负载句柄转交“孤儿引用”，
 *     直到最后一个 ALIAS/DELTA 子槽位释放才 zs_free()
 *   - 双索引 exact_index / sample_index 各 131072 桶 x 8 路 x 32-bit cell
 *     = [31]valid [30:25]tag [24]头/尾标志 [23:0]槽位下标，单张 4 MiB
 *   - 差分提交门禁：目标流长 > 512B、Wire 头 24B + 8B 净收益、wire 必须落到
 *     严格更小的 zsmalloc 16B size class、设备 mem_limit
 *   - 连续两次差分失败的源槽位进入 excluded，直到该槽位下次覆写清零
 *
 * 锁序：zram 槽位 bit_spinlock  ->  kds->lock（spinlock）  ->  zsmalloc 内部锁
 * 任何路径都不同时持有两个槽位锁；zsmalloc 映射总是在同一 CPU 上串行进行，
 * 每次映射都在调用下一次映射前解除。
 */
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/mm.h>
#include <linux/string.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>
#include <linux/mempool.h>
#include <linux/list.h>
#include <linux/bitmap.h>
#include <linux/find.h>
#include <linux/sched.h>
#include <linux/zsmalloc.h>
#include <linux/errno.h>
#ifdef CONFIG_ZRAM_LZ4KDS_ZS_OBJ_API
#include <linux/scatterlist.h>
#include <linux/numa.h>
#include <linux/percpu.h>
#endif

#include "zram_drv.h"
#include "lz4kds.h"

#define KDS_MAX_SLOTS		(1U << 24)	/* cell 的 24-bit 槽位下标上限 */
#define KDS_IDX_BUCKETS		(1U << 17)
#define KDS_IDX_WAYS		8
#define KDS_IDX_CELLS		((size_t)KDS_IDX_BUCKETS * KDS_IDX_WAYS)
#define KDS_OBSERVE_MIN		256
#define KDS_TARGET_MIN		512
#define KDS_BUDGET		64
#define KDS_WIRE_GAIN_MIN	8
#define KDS_MAX_CAND		16
#define KDS_ORPHAN_BUCKETS	(1U << 14)
#define KDS_NO_SLOT		0xFFFFFFFFU
#define KDS_ORPHAN_MIN		128

#define KDS_CELL_VALID		0x80000000U

/* 元数据位域 */
#define KDS_STATE_MASK		7U
#define KDS_M_RAW		(1U << 3)
#define KDS_M_PROB		(1U << 4)
#define KDS_M_EXCL		(1U << 5)
#define KDS_GEN_SHIFT		6
#define KDS_GEN_MASK		0xFFFFU
#define KDS_CHILD_SHIFT		22
#define KDS_CHILD_MASK		0xFFU

struct lz4kds_stats {
	u64 sync_writes;
	u64 sync_stream_bytes;
	u64 observe_marked;
	u64 observe_coalesced;
	u64 observe_skipped_small;
	u64 observe_skipped_big;
	u64 worker_rounds;
	u64 worker_yields;
	u64 worker_processed;
	u64 worker_skipped_non_none;
	u64 worker_max_round_slots;
	u64 exact_lookups;
	u64 exact_hits;
	u64 sample_lookups;
	u64 sample_candidates;
	u64 delta_attempts;
	u64 delta_ok;
	u64 delta_fail_enc;
	u64 delta_fail_gain;
	u64 delta_fail_class;
	u64 delta_fail_mem;
	u64 delta_commit_abort;
	u64 alias_created;
	u64 delta_created;
	u64 refs_promoted;
	u64 refs_orphaned;
	u64 async_frees;
	u64 probation_marks;
	u64 excluded_marks;
};

/* 孤儿引用：源槽位被覆写后，其压缩流句柄的“接力持有者” */
struct lz4kds_orphan {
	struct hlist_node node;
	u32 src;
	u32 gen;
	unsigned long handle;
	u32 len;
	u32 refcount;
};

struct lz4kds_dev {
	struct zram *zram;
	u32 nr_slots;
	u64 mem_limit;

	struct lz4kds_meta *meta;
	u32 *exact_index;
	u32 *sample_index;
	unsigned long *pending;
	u32 pending_total;
	u32 scan_cursor;

	struct hlist_head *orphan_hash;
	mempool_t *orphan_pool;

	struct work_struct work;
	unsigned long flags;
#define KDS_F_QUEUED	0
#define KDS_F_STOPPED	1

	spinlock_t lock;
	u64 payload_bytes;
	u64 orphan_refs;
	u64 orphan_bytes;
	struct lz4kds_stats st;

	/*
	 * 读路径统计单独用原子计数：读回时调用者已持有 zram 槽位锁，
	 * NONE/REF 快速路径无需再获取全局 kds->lock，避免多核换入时的
	 * 单锁争用。ALIAS/DELTA 仍需 d->lock 解析源/孤儿引用。
	 */
	atomic64_t read_calls;
	atomic64_t read_none;
	atomic64_t read_ref;
	atomic64_t read_alias;
	atomic64_t read_delta;
	atomic64_t read_errors;
	atomic64_t bad_header;
	atomic64_t bad_cookie;
};

/* 后台 worker 的私有暂存区（只在该 worker 内使用，kvzalloc） */
struct lz4kds_workbuf {
	u8  win[KDS_DELTA_WINDOW];
	u16 ht[KDS_DELTA_HASH_SIZE];
	u16 prev[KDS_DELTA_WINDOW];
	u8  target[KDS_STREAM_MAX];
	u8  wire[KDS_BLOB_MAX];
	u32 cand_idx[KDS_MAX_CAND];
	u32 cand_gen[KDS_MAX_CAND];
	u32 cand_len[KDS_MAX_CAND];
	u8  cand_stream[KDS_MAX_CAND][KDS_PAGE_SIZE];
};

/*
 * zsmalloc API 兼容层：
 *  - 主线 6.6 使用 zs_map_object()/zs_unmap_object() 和 3 参数 zs_malloc()；
 *  - 回移新版 zsmalloc（如 zsmalloc-6.6.118 补丁）后改为
 *    zs_obj_read_sg_begin()/zs_obj_read_sg_end()/zs_obj_write()，
 *    且 zs_malloc() 增加 NUMA 节点参数。
 * 是否使用新 API 由 CONFIG_ZRAM_LZ4KDS_ZS_OBJ_API 选择。
 */
#ifdef CONFIG_ZRAM_LZ4KDS_ZS_OBJ_API

struct kds_zs_scratch {
	u8 buf[KDS_PAGE_SIZE];
};
static DEFINE_PER_CPU(struct kds_zs_scratch, kds_zs_scratch);

static inline unsigned long kds_zs_malloc(struct zs_pool *pool, size_t size,
					  gfp_t gfp)
{
	return zs_malloc(pool, size, gfp, NUMA_NO_NODE);
}

static inline u8 *kds_zs_map_page(struct zs_pool *pool, unsigned long handle,
				  size_t len)
{
	struct kds_zs_scratch *sc = get_cpu_ptr(&kds_zs_scratch);
	struct scatterlist sg[2];

	zs_obj_read_sg_begin(pool, handle, sg, len);
	sg_copy_to_buffer(sg, sg_nents(sg), sc->buf, len);
	zs_obj_read_sg_end(pool, handle);
	return sc->buf;
}

static inline void kds_zs_unmap_page(struct zs_pool *pool,
				     unsigned long handle)
{
	(void)pool;
	(void)handle;
	put_cpu_ptr(&kds_zs_scratch);
}

static inline void kds_zs_write(struct zs_pool *pool, unsigned long handle,
				const void *src, size_t len)
{
	zs_obj_write(pool, handle, (void *)src, len);
}

#else /* !CONFIG_ZRAM_LZ4KDS_ZS_OBJ_API */

static inline unsigned long kds_zs_malloc(struct zs_pool *pool, size_t size,
					  gfp_t gfp)
{
	return zs_malloc(pool, size, gfp);
}

static inline u8 *kds_zs_map_page(struct zs_pool *pool, unsigned long handle,
				  size_t len)
{
	(void)len;
	return zs_map_object(pool, handle, ZS_MM_RO);
}

static inline void kds_zs_unmap_page(struct zs_pool *pool,
				     unsigned long handle)
{
	zs_unmap_object(pool, handle);
}

static inline void kds_zs_write(struct zs_pool *pool, unsigned long handle,
				const void *src, size_t len)
{
	void *dst = zs_map_object(pool, handle, ZS_MM_WO);

	memcpy(dst, src, len);
	zs_unmap_object(pool, handle);
}

#endif /* CONFIG_ZRAM_LZ4KDS_ZS_OBJ_API */

static struct workqueue_struct *lz4kds_wq;
static struct kmem_cache *lz4kds_orphan_cache;

/* ---------------- 元数据位域辅助 ---------------- */

static inline u32 meta_state(const struct lz4kds_meta *m)
{
	return m->a & KDS_STATE_MASK;
}

static inline void meta_set_state(struct lz4kds_meta *m, u32 st)
{
	m->a = (m->a & ~KDS_STATE_MASK) | (st & KDS_STATE_MASK);
}

static inline u32 meta_gen(const struct lz4kds_meta *m)
{
	return (m->a >> KDS_GEN_SHIFT) & KDS_GEN_MASK;
}

static inline void meta_set_gen(struct lz4kds_meta *m, u32 gen)
{
	m->a = (m->a & ~(KDS_GEN_MASK << KDS_GEN_SHIFT)) |
	       ((gen & KDS_GEN_MASK) << KDS_GEN_SHIFT);
}

static inline u32 meta_child(const struct lz4kds_meta *m)
{
	return (m->a >> KDS_CHILD_SHIFT) & KDS_CHILD_MASK;
}

static inline void meta_set_child(struct lz4kds_meta *m, u32 c)
{
	m->a = (m->a & ~(KDS_CHILD_MASK << KDS_CHILD_SHIFT)) |
	       ((c & KDS_CHILD_MASK) << KDS_CHILD_SHIFT);
}

/* 槽位内容换代：代号 +1，清空其余状态 */
static inline void meta_clear(struct lz4kds_meta *m)
{
	u32 gen = (meta_gen(m) + 1) & KDS_GEN_MASK;

	m->a = gen << KDS_GEN_SHIFT;
	m->src = 0;
	m->src_gen = 0;
}

static inline u32 cell_slot(u32 cell)
{
	return cell & 0xFFFFFFU;
}

static inline u32 cell_pack(u32 slot, u32 flag, u32 tag)
{
	return (slot & 0xFFFFFFU) | ((flag & 1U) << 24) |
	       ((tag & 0x3FU) << 25) | KDS_CELL_VALID;
}

static inline u32 cell_tag(u32 cell)
{
	return (cell >> 25) & 0x3FU;
}

static inline u32 orphan_bucket(u32 src, u32 gen)
{
	return (src * 2654435761U ^ gen * 40503U) & (KDS_ORPHAN_BUCKETS - 1);
}

/* ---------------- 句柄载荷 / 引用 ---------------- */

/* 释放一段 zsmalloc 载荷并同步 zram 与 KDS 的字节账目（持 kds->lock） */
static void kds_free_payload_locked(struct lz4kds_dev *d, unsigned long handle,
				    u32 len)
{
	struct zram *zram = d->zram;

	if (handle)
		zs_free(zram->mem_pool, handle);
	atomic64_sub(len, &zram->stats.compr_data_size);
	d->payload_bytes -= len;
}

/* 持 kds->lock 复制 zsmalloc 对象内容（一次只映射一个对象） */
static bool kds_copy_handle_locked(struct lz4kds_dev *d, unsigned long handle,
				   u32 len, u8 *dst)
{
	struct zram *zram = d->zram;
	u8 *src;

	if (!handle || len == 0 || len > KDS_PAGE_SIZE)
		return false;
	src = kds_zs_map_page(zram->mem_pool, handle, len);
	memcpy(dst, src, len);
	kds_zs_unmap_page(zram->mem_pool, handle);
	return true;
}

/*
 * 持 kds->lock：解析引用目标，返回其负载句柄与长度。
 * 优先匹配活跃槽位（NONE/REF 且代号一致），否则查孤儿表。
 */
static bool kds_resolve_locked(struct lz4kds_dev *d, u32 src, u32 gen,
			       unsigned long *handle, u32 *len)
{
	struct lz4kds_meta *m;
	struct lz4kds_orphan *o;
	u32 st;

	if (src >= d->nr_slots)
		return false;
	m = &d->meta[src];
	st = meta_state(m);
	if ((st == KDS_NONE || st == KDS_REF) && meta_gen(m) == gen) {
		unsigned long h = zram_kds_get_handle(d->zram, src);
		u32 l = zram_kds_get_obj_size(d->zram, src);

		if (h && l) {
			*handle = h;
			*len = l;
			return true;
		}
		return false;
	}
	hlist_for_each_entry(o, &d->orphan_hash[orphan_bucket(src, gen)], node) {
		if (o->src == src && o->gen == gen) {
			*handle = o->handle;
			*len = o->len;
			return true;
		}
	}
	return false;
}

/* 持 kds->lock：子槽位释放一个源引用；孤儿引用归零则回收载荷与对象 */
static void kds_child_put_locked(struct lz4kds_dev *d, u32 src, u32 gen)
{
	struct lz4kds_meta *m;
	struct lz4kds_orphan *o;
	struct hlist_node *tmp;
	struct hlist_head *head;
	u32 st;

	if (src < d->nr_slots) {
		m = &d->meta[src];
		st = meta_state(m);
		if (st == KDS_REF && meta_gen(m) == gen) {
			u32 c = meta_child(m);

			if (c > 0)
				meta_set_child(m, c - 1);
			return;
		}
	}

	head = &d->orphan_hash[orphan_bucket(src, gen)];
	hlist_for_each_entry_safe(o, tmp, head, node) {
		if (o->src != src || o->gen != gen)
			continue;
		if (o->refcount > 1) {
			o->refcount--;
			return;
		}
		hlist_del(&o->node);
		d->orphan_refs--;
		d->orphan_bytes -= o->len;
		kds_free_payload_locked(d, o->handle, o->len);
		d->st.async_frees++;
		mempool_free(o, d->orphan_pool);
		return;
	}
}

/* 持 kds->lock：取得/增加子引用，必要时把 NONE 源升格为 REF */
static bool kds_source_get_ref_locked(struct lz4kds_dev *d, u32 sid, u32 gen)
{
	struct lz4kds_meta *m;
	u32 st, c;

	if (sid >= d->nr_slots)
		return false;
	m = &d->meta[sid];
	if (meta_gen(m) != gen)
		return false;
	st = meta_state(m);
	if (st == KDS_NONE) {
		meta_set_state(m, KDS_REF);
		meta_set_child(m, 1);
		d->st.refs_promoted++;
		return true;
	}
	if (st != KDS_REF)
		return false;
	c = meta_child(m);
	if (c >= KDS_CHILD_MASK)
		return false;
	meta_set_child(m, c + 1);
	return true;
}

/* ---------------- 双索引 ---------------- */

/* 持 kds->lock：源槽位驱逐评分，分高者先被淘汰 */
static long kds_evict_score_locked(struct lz4kds_dev *d, u32 sid)
{
	const struct lz4kds_meta *m;
	u32 st, len;
	long rc, score = 0;

	if (sid >= d->nr_slots)
		return 0x7FFFFFFFL;
	m = &d->meta[sid];
	st = meta_state(m);
	if (st == KDS_NONE) {
		rc = 0;
	} else if (st == KDS_REF) {
		rc = meta_child(m);
	} else {
		return 0x7FFFFFFFL;	/* 非源槽位（陈旧 cell），最优先驱逐 */
	}
	if (rc == 0)
		score += 40000;
	else
		score -= rc * 100;
	if (m->a & KDS_M_EXCL)
		score += 8000;
	len = zram_kds_get_obj_size(d->zram, sid);
	score += (long)(KDS_PAGE_SIZE - len) / 8;
	return score;
}

/* 持 kds->lock */
static void kds_idx_insert_locked(struct lz4kds_dev *d, u32 *table, u32 hash,
				  u32 flag, u32 sid)
{
	u32 bucket = hash & (KDS_IDX_BUCKETS - 1);
	u32 tag = (hash >> 17) & 0x3FU;
	u32 *ways = table + (size_t)bucket * KDS_IDX_WAYS;
	int victim = -1, w;
	long worst = -1;

	for (w = 0; w < KDS_IDX_WAYS; w++) {
		if (!(ways[w] & KDS_CELL_VALID)) {
			ways[w] = cell_pack(sid, flag, tag);
			return;
		}
	}
	for (w = 0; w < KDS_IDX_WAYS; w++) {
		u32 vsid = cell_slot(ways[w]);
		long score = kds_evict_score_locked(d, vsid);

		if (score > worst) {
			worst = score;
			victim = w;
		}
	}
	if (victim >= 0)
		ways[victim] = cell_pack(sid, flag, tag);
}

/* 持 kds->lock：整页精确身份检索（全流比对，过滤陈旧 cell） */
static u32 kds_lookup_exact_locked(struct lz4kds_dev *d, const u8 *q, u32 qlen,
				   u32 hash, u32 self, u32 *out_gen)
{
	u32 bucket = hash & (KDS_IDX_BUCKETS - 1);
	u32 tag = (hash >> 17) & 0x3FU;
	u32 *ways = d->exact_index + (size_t)bucket * KDS_IDX_WAYS;
	int w;

	d->st.exact_lookups++;
	for (w = 0; w < KDS_IDX_WAYS; w++) {
		u32 cell = ways[w], sid, clen;
		struct lz4kds_meta *sm;
		unsigned long h;
		u8 *src;

		if (!(cell & KDS_CELL_VALID) || cell_tag(cell) != tag)
			continue;
		sid = cell_slot(cell);
		if (sid >= d->nr_slots || sid == self)
			continue;
		sm = &d->meta[sid];
		if (meta_state(sm) != KDS_NONE && meta_state(sm) != KDS_REF)
			continue;
		clen = zram_kds_get_obj_size(d->zram, sid);
		if (clen != qlen)
			continue;
		h = zram_kds_get_handle(d->zram, sid);
		if (!h)
			continue;
		src = kds_zs_map_page(d->zram->mem_pool, h, qlen);
		if (memcmp(src, q, qlen) == 0) {
			kds_zs_unmap_page(d->zram->mem_pool, h);
			*out_gen = meta_gen(sm);
			return sid;
		}
		kds_zs_unmap_page(d->zram->mem_pool, h);
	}
	return KDS_NO_SLOT;
}

/*
 * 持 kds->lock：采样候选收集（头 16B / 尾 16B 两个哈希桶），去重，最多 max 个；
 * 同时把候选流整段快照到 worker 暂存区，供锁外差分编码使用。
 */
static int kds_collect_sample_locked(struct lz4kds_dev *d,
				     struct lz4kds_workbuf *ws,
				     const u8 *q, u32 qlen, u32 self)
{
	int n = 0, side, w;

	for (side = 0; side < 2; side++) {
		const u8 *q16 = side == 0 ? q : q + qlen - 16;
		u32 hash = kds_jhash(q16, 16);
		u32 bucket = hash & (KDS_IDX_BUCKETS - 1);
		u32 tag = (hash >> 17) & 0x3FU;
		u32 *ways = d->sample_index + (size_t)bucket * KDS_IDX_WAYS;

		for (w = 0; w < KDS_IDX_WAYS && n < KDS_MAX_CAND; w++) {
			u32 cell = ways[w], sid, clen, k;
			struct lz4kds_meta *sm;
			unsigned long h;
			u8 *src;
			int dup = 0;

			if (!(cell & KDS_CELL_VALID) || cell_tag(cell) != tag)
				continue;
			if (((cell >> 24) & 1U) != (u32)side)
				continue;
			sid = cell_slot(cell);
			if (sid >= d->nr_slots || sid == self)
				continue;
			sm = &d->meta[sid];
			if (meta_state(sm) != KDS_NONE &&
			    meta_state(sm) != KDS_REF)
				continue;
			if (sm->a & KDS_M_EXCL)	/* 已移出采样检索 */
				continue;
			clen = zram_kds_get_obj_size(d->zram, sid);
			if (clen <= KDS_TARGET_MIN || clen > KDS_PAGE_SIZE)
				continue;
			h = zram_kds_get_handle(d->zram, sid);
			if (!h)
				continue;
			src = kds_zs_map_page(d->zram->mem_pool, h, clen);
			if ((side == 0 && memcmp(src, q16, 16) != 0) ||
			    (side == 1 && memcmp(src + clen - 16, q16, 16) != 0)) {
				kds_zs_unmap_page(d->zram->mem_pool, h);
				continue;
			}
			for (k = 0; k < (u32)n; k++) {
				if (ws->cand_idx[k] == sid) {
					dup = 1;
					break;
				}
			}
			if (dup) {
				kds_zs_unmap_page(d->zram->mem_pool, h);
				continue;
			}
			memcpy(ws->cand_stream[n], src, clen);
			kds_zs_unmap_page(d->zram->mem_pool, h);
			ws->cand_idx[n] = sid;
			ws->cand_gen[n] = meta_gen(sm);
			ws->cand_len[n] = clen;
			n++;
		}
	}
	return n;
}

/* 持 kds->lock：登记新候选源到双索引 */
static void kds_index_publish_locked(struct lz4kds_dev *d, u32 sid,
				     const u8 *stream, u32 len, u32 xh)
{
	kds_idx_insert_locked(d, d->exact_index, xh, 0, sid);
	if (len > KDS_TARGET_MIN && len >= 16) {
		u32 hh = kds_jhash(stream, 16);
		u32 ht = kds_jhash(stream + len - 16, 16);

		kds_idx_insert_locked(d, d->sample_index, hh, 0, sid);
		kds_idx_insert_locked(d, d->sample_index, ht, 1, sid);
	}
}

/* 持 kds->lock：连续两次差分失败/无收益 -> probation -> excluded */
static void kds_note_fail_locked(struct lz4kds_dev *d, u32 sid, u32 gen)
{
	struct lz4kds_meta *m;
	u32 st;

	if (sid >= d->nr_slots)
		return;
	m = &d->meta[sid];
	st = meta_state(m);
	if ((st != KDS_NONE && st != KDS_REF) || meta_gen(m) != gen)
		return;		/* 已被覆写/转换，不污染新内容 */
	if (!(m->a & KDS_M_PROB)) {
		m->a |= KDS_M_PROB;
		d->st.probation_marks++;
	} else if (!(m->a & KDS_M_EXCL)) {
		m->a |= KDS_M_EXCL;
		d->st.excluded_marks++;
	}
}

/* ---------------- 读回路径 ---------------- */

static int kds_decode_payload(struct zram *zram, unsigned long handle, u32 len,
			      void *dst)
{
	int ret;
	u8 *src;

	if (!handle)
		return -EIO;
	src = kds_zs_map_page(zram->mem_pool, handle, len);
	ret = lz4kds_decode_page(src, len, dst, KDS_PAGE_SIZE);
	kds_zs_unmap_page(zram->mem_pool, handle);
	if (ret < 0)
		return -EIO;
	return 0;
}

int lz4kds_read_page(struct zram *zram, u32 index, unsigned long handle,
		     u32 size, void *dst)
{
	struct lz4kds_dev *d = zram->kds;
	struct lz4kds_meta m;
	unsigned long sh = 0;
	u32 slen = 0, st;
	int ret;

	if (!d || index >= d->nr_slots)
		return -ENOENT;

	/*
	 * 调用者持有对应 zram 槽位锁，所有对该槽位 d->meta[index] 的写入
	 * （slot_store/slot_free/worker 提交）也都持有同一槽位锁，因此这里
	 * 可以无锁读取槽位元数据。
	 */
	m = d->meta[index];
	st = meta_state(&m);
	atomic64_inc(&d->read_calls);
	if (st == KDS_FREE)
		return -ENOENT;

	switch (st) {
	case KDS_NONE:
		atomic64_inc(&d->read_none);
		return kds_decode_payload(zram, handle, size, dst);
	case KDS_REF:
		atomic64_inc(&d->read_ref);
		return kds_decode_payload(zram, handle, size, dst);
	case KDS_ALIAS:
		atomic64_inc(&d->read_alias);
		spin_lock(&d->lock);
		if (!kds_resolve_locked(d, m.src, m.src_gen, &sh, &slen)) {
			spin_unlock(&d->lock);
			atomic64_inc(&d->read_errors);
			return -EIO;
		}
		spin_unlock(&d->lock);
		return kds_decode_payload(zram, sh, slen, dst);
	case KDS_DELTA: {
		u8 wire[KDS_BLOB_MAX];
		struct kds_wire_hdr h;
		u8 *blob, *ref;
		int tl = 0;

		atomic64_inc(&d->read_delta);
		spin_lock(&d->lock);
		if (!kds_resolve_locked(d, m.src, m.src_gen, &sh, &slen)) {
			spin_unlock(&d->lock);
			atomic64_inc(&d->read_errors);
			return -EIO;
		}
		spin_unlock(&d->lock);

		if (!handle || size < KDS_WIRE_HDR_SIZE + 4 ||
		    size > KDS_BLOB_MAX)
			goto bad_header;
		blob = kds_zs_map_page(zram->mem_pool, handle, size);
		memcpy(wire, blob, size);
		kds_zs_unmap_page(zram->mem_pool, handle);

		if (lz4kds_wire_parse(wire, size, &h))
			goto bad_header;
		if (h.ref_id != m.src || h.ref_gen != m.src_gen)
			goto bad_cookie;
		if (h.ref_len != slen)
			goto bad_header;

		/* 子引用保证参考句柄在解锁后仍然有效（源覆写只会转为孤儿） */
		ref = kds_zs_map_page(zram->mem_pool, sh, slen);
		ret = lz4kds_decode_delta_to_page(ref, (int)slen,
						  wire + KDS_WIRE_HDR_SIZE,
						  (int)h.delta_len, dst,
						  KDS_PAGE_SIZE, &tl);
		kds_zs_unmap_page(zram->mem_pool, sh);
		if (ret < 0 || tl != (int)h.target_stream_len)
			goto bad_header;
		return 0;
	}
	default:
		atomic64_inc(&d->read_errors);
		return -EIO;
	}

bad_header:
	atomic64_inc(&d->bad_header);
	atomic64_inc(&d->read_errors);
	return -EIO;
bad_cookie:
	atomic64_inc(&d->bad_cookie);
	atomic64_inc(&d->read_errors);
	return -EIO;
}

/* ---------------- 写入 / 释放路径 ---------------- */

bool lz4kds_slot_store(struct zram *zram, u32 index, u32 len, bool raw)
{
	struct lz4kds_dev *d = zram->kds;
	struct lz4kds_meta *m = &d->meta[index];
	bool need_work = false;

	spin_lock(&d->lock);
	/* 释放路径已把代号 +1；这里保留代号，填充新状态 */
	m->a &= (KDS_GEN_MASK << KDS_GEN_SHIFT);
	if (raw)
		m->a |= KDS_M_RAW;
	m->src = 0;
	m->src_gen = 0;
	meta_set_state(m, KDS_NONE);

	d->payload_bytes += len;
	d->st.sync_writes++;
	d->st.sync_stream_bytes += len;

	if (len > KDS_OBSERVE_MIN && len <= KDS_PAGE_SIZE) {
		if (!test_and_set_bit(index, d->pending)) {
			d->pending_total++;
			d->st.observe_marked++;
			need_work = true;
		} else {
			/* 热点页反复换出：重复置位自动合并 */
			d->st.observe_coalesced++;
		}
	} else if (len <= KDS_OBSERVE_MIN) {
		d->st.observe_skipped_small++;
	} else {
		d->st.observe_skipped_big++;
	}
	spin_unlock(&d->lock);
	return need_work;
}

void lz4kds_slot_free(struct zram *zram, u32 index, unsigned long handle,
		      u32 len)
{
	struct lz4kds_dev *d = zram->kds;
	struct lz4kds_meta m;
	u32 st;

	spin_lock(&d->lock);
	m = d->meta[index];
	st = meta_state(&m);

	switch (st) {
	case KDS_NONE:
		kds_free_payload_locked(d, handle, len);
		meta_clear(&d->meta[index]);
		break;
	case KDS_REF: {
		u32 c = meta_child(&m);

		if (c > 0) {
			struct lz4kds_orphan *o;

			o = mempool_alloc(d->orphan_pool, GFP_ATOMIC);
			if (o) {
				o->src = index;
				o->gen = meta_gen(&m);
				o->handle = handle;
				o->len = len;
				o->refcount = c;
				hlist_add_head(&o->node,
					       &d->orphan_hash[orphan_bucket(index,
									     o->gen)]);
				d->orphan_refs++;
				d->orphan_bytes += len;
				d->st.refs_orphaned++;
				meta_clear(&d->meta[index]);
				break;
			}
		}
		/* 无子引用（或极端内存压力下无法建孤儿）：直接回收 */
		kds_free_payload_locked(d, handle, len);
		meta_clear(&d->meta[index]);
		break;
	}
	case KDS_ALIAS:
	case KDS_DELTA:
		kds_free_payload_locked(d, handle, len);
		kds_child_put_locked(d, m.src, m.src_gen);
		meta_clear(&d->meta[index]);
		break;
	default:
		/* 元数据异常：按普通槽位释放，保证句柄不泄漏 */
		kds_free_payload_locked(d, handle, len);
		meta_clear(&d->meta[index]);
		break;
	}
	spin_unlock(&d->lock);
}

/* ---------------- 后台 worker ---------------- */

/* 持 kds->lock：取下一个 pending 槽位（游标环形扫描，尾部回绕） */
static u32 kds_next_pending_locked(struct lz4kds_dev *d)
{
	u32 n = d->nr_slots;
	int pass;

	for (pass = 0; pass < 2; pass++) {
		u32 start = pass == 0 ? d->scan_cursor : 0;
		u32 end = pass == 0 ? n : d->scan_cursor;

		if (start < end) {
			u32 i = find_next_bit(d->pending, end, start);

			if (i < end) {
				d->scan_cursor = (i + 1 >= n) ? 0 : i + 1;
				return i;
			}
		}
		if (pass == 0)
			d->scan_cursor = 0;
	}
	return KDS_NO_SLOT;
}

/* 提交 ALIAS：目标槽位载荷从整页流替换为 1B 占位，引用升格后的源 */
static void kds_commit_alias(struct lz4kds_dev *d, u32 tidx, u32 tgen,
			     u32 sid, u32 sgen)
{
	struct zram *zram = d->zram;
	struct lz4kds_meta *tm;
	unsigned long h, oldh;
	u32 tlen;
	u8 dummy = 0;
	bool ok = false;

	if (sid == tidx)
		return;

	/* 占位载荷：zsmalloc 最小档，持有一份句柄以维持 zram 表不变量 */
	h = kds_zs_malloc(zram->mem_pool, 1, GFP_NOIO);
	if (IS_ERR_VALUE(h))
		return;
	kds_zs_write(zram->mem_pool, h, &dummy, 1);

	zram_kds_slot_lock(zram, tidx);
	spin_lock(&d->lock);
	tm = &d->meta[tidx];
	if (meta_state(tm) == KDS_NONE && meta_gen(tm) == tgen &&
	    kds_source_get_ref_locked(d, sid, sgen)) {
		tlen = zram_kds_get_obj_size(zram, tidx);
		oldh = zram_kds_get_handle(zram, tidx);
		kds_free_payload_locked(d, oldh, tlen);
		zram_kds_set_payload(zram, tidx, h, 1);
		atomic64_add(1, &zram->stats.compr_data_size);
		d->payload_bytes += 1;
		tm->src = sid;
		tm->src_gen = sgen;
		tm->a &= ~(KDS_M_RAW | KDS_M_PROB | KDS_M_EXCL |
			   (KDS_CHILD_MASK << KDS_CHILD_SHIFT));
		meta_set_state(tm, KDS_ALIAS);
		d->st.alias_created++;
		ok = true;
	}
	spin_unlock(&d->lock);
	zram_kds_slot_unlock(zram, tidx);
	if (!ok) {
		zs_free(zram->mem_pool, h);
		spin_lock(&d->lock);
		d->st.delta_commit_abort++;
		spin_unlock(&d->lock);
	}
}

/* 提交 DELTA：目标槽位载荷替换为 24B Wire + 差分流 */
static void kds_commit_delta(struct lz4kds_dev *d, struct lz4kds_workbuf *ws,
			     u32 tidx, u32 tgen, u32 sid, u32 sgen,
			     u32 ref_len, u32 tlen, int dl, u32 wire_len)
{
	struct zram *zram = d->zram;
	struct lz4kds_meta *tm;
	unsigned long h, oldh;
	bool ok = false;
	int fail_mem = 0;

	if (sid == tidx)
		return;

	lz4kds_wire_fill(ws->wire, sid, sgen, ref_len, tlen, (u32)dl);

	h = kds_zs_malloc(zram->mem_pool, wire_len, GFP_NOIO);
	if (IS_ERR_VALUE(h))
		return;
	kds_zs_write(zram->mem_pool, h, ws->wire, wire_len);

	zram_kds_slot_lock(zram, tidx);
	spin_lock(&d->lock);
	tm = &d->meta[tidx];
	if (d->mem_limit && d->payload_bytes + wire_len > d->mem_limit) {
		fail_mem = 1;
		goto out;
	}
	if (meta_state(tm) == KDS_NONE && meta_gen(tm) == tgen &&
	    kds_source_get_ref_locked(d, sid, sgen)) {
		oldh = zram_kds_get_handle(zram, tidx);
		kds_free_payload_locked(d, oldh, tlen);
		zram_kds_set_payload(zram, tidx, h, wire_len);
		atomic64_add(wire_len, &zram->stats.compr_data_size);
		d->payload_bytes += wire_len;
		tm->src = sid;
		tm->src_gen = sgen;
		tm->a &= ~(KDS_M_RAW | KDS_M_PROB | KDS_M_EXCL |
			   (KDS_CHILD_MASK << KDS_CHILD_SHIFT));
		meta_set_state(tm, KDS_DELTA);
		d->st.delta_ok++;
		d->st.delta_created++;
		ok = true;
	}
out:
	if (fail_mem)
		d->st.delta_fail_mem++;
	else if (!ok)
		d->st.delta_commit_abort++;
	spin_unlock(&d->lock);
	zram_kds_slot_unlock(zram, tidx);
	if (!ok)
		zs_free(zram->mem_pool, h);
}

/*
 * 处理单个待观测槽位：
 *   阶段 1（持 KDS 锁）：快照目标流、精确检索、收集采样候选及其流快照
 *   阶段 2（锁外）    ：差分编码与门禁判断
 *   阶段 3（持槽位锁 + KDS 锁）：源升格 + 目标提交
 * 源槽位与目标槽位的锁从不同时持有。
 */
static void kds_process_slot(struct lz4kds_dev *d, struct lz4kds_workbuf *ws,
			     u32 tidx)
{
	struct zram *zram = d->zram;
	struct lz4kds_meta m;
	u32 tlen, tgen, xh, exact_sid = KDS_NO_SLOT, exact_gen = 0;
	unsigned long th;
	int nc = 0, i, chosen = -1, chosen_dl = 0;
	u32 chosen_wire = 0, chosen_ref_len = 0;
	u64 attempts = 0, fail_enc = 0, fail_gain = 0, fail_class = 0;
	bool committed = false;

	/* ---------- 阶段 1：快照 ---------- */
	spin_lock(&d->lock);
	m = d->meta[tidx];
	if (meta_state(&m) != KDS_NONE) {
		d->st.worker_skipped_non_none++;
		spin_unlock(&d->lock);
		return;
	}
	tlen = zram_kds_get_obj_size(zram, tidx);
	if (tlen <= KDS_OBSERVE_MIN || tlen > KDS_PAGE_SIZE) {
		spin_unlock(&d->lock);
		return;
	}
	tgen = meta_gen(&m);
	th = zram_kds_get_handle(zram, tidx);
	if (!kds_copy_handle_locked(d, th, tlen, ws->target)) {
		spin_unlock(&d->lock);
		return;
	}
	d->st.worker_processed++;
	xh = kds_jhash(ws->target, tlen);

	exact_sid = kds_lookup_exact_locked(d, ws->target, tlen, xh, tidx,
					    &exact_gen);
	if (exact_sid != KDS_NO_SLOT) {
		d->st.exact_hits++;
	} else if (tlen > KDS_TARGET_MIN) {
		nc = kds_collect_sample_locked(d, ws, ws->target, tlen,
					       tidx);
		d->st.sample_lookups++;
	}
	spin_unlock(&d->lock);

	/* ---------- 阶段 2：锁外编码 ---------- */
	if (exact_sid != KDS_NO_SLOT) {
		kds_commit_alias(d, tidx, tgen, exact_sid, exact_gen);
		return;
	}
	if (nc > 0) {
		for (i = 0; i < nc; i++) {
			int dlr;

			attempts++;
			dlr = lz4kds_encode_delta(ws->win, ws->ht, ws->prev,
						  ws->cand_stream[i],
						  (int)ws->cand_len[i],
						  ws->target, (int)tlen,
						  ws->wire + KDS_WIRE_HDR_SIZE,
						  KDS_DELTA_STREAM_MAX);
			if (dlr <= 0) {
				fail_enc++;
				continue;
			}
			chosen_wire = KDS_WIRE_HDR_SIZE + (u32)dlr;
			if (chosen_wire + KDS_WIRE_GAIN_MIN > tlen) {
				fail_gain++;
				continue;
			}
			if (kds_zs_class(chosen_wire) >= kds_zs_class(tlen)) {
				fail_class++;
				continue;
			}
			chosen = i;
			chosen_dl = dlr;
			chosen_ref_len = ws->cand_len[i];
			break;
		}

		/* 统计与候选降级（持锁，确保只作用于同一代内容） */
		spin_lock(&d->lock);
		d->st.sample_candidates += attempts;
		d->st.delta_attempts += attempts;
		d->st.delta_fail_enc += fail_enc;
		d->st.delta_fail_gain += fail_gain;
		d->st.delta_fail_class += fail_class;
		for (i = 0; i < nc; i++) {
			if (i == chosen)
				break;
			kds_note_fail_locked(d, ws->cand_idx[i],
					     ws->cand_gen[i]);
		}
		spin_unlock(&d->lock);

		if (chosen >= 0) {
			kds_commit_delta(d, ws, tidx, tgen,
					 ws->cand_idx[chosen],
					 ws->cand_gen[chosen],
					 chosen_ref_len, tlen, chosen_dl,
					 chosen_wire);
			committed = true;
		}
	}

	if (!committed) {
		/* 未能被压缩：作为新的潜在参考源登记进双索引 */
		spin_lock(&d->lock);
		if (meta_state(&d->meta[tidx]) == KDS_NONE &&
		    meta_gen(&d->meta[tidx]) == tgen)
			kds_index_publish_locked(d, tidx, ws->target, tlen, xh);
		spin_unlock(&d->lock);
	}
}

static int kds_worker_round(struct lz4kds_dev *d, struct lz4kds_workbuf *ws)
{
	int budget = KDS_BUDGET, done = 0;

	while (budget > 0) {
		u32 idx;

		spin_lock(&d->lock);
		if (!d->pending_total) {
			spin_unlock(&d->lock);
			break;
		}
		idx = kds_next_pending_locked(d);
		if (idx == KDS_NO_SLOT) {
			spin_unlock(&d->lock);
			break;
		}
		clear_bit(idx, d->pending);
		d->pending_total--;
		spin_unlock(&d->lock);

		kds_process_slot(d, ws, idx);
		budget--;
		done++;
	}

	if (done) {
		spin_lock(&d->lock);
		if ((u64)done > d->st.worker_max_round_slots)
			d->st.worker_max_round_slots = (u64)done;
		d->st.worker_yields++;	/* cond_resched() 让出执行权 */
		spin_unlock(&d->lock);
		cond_resched();
	}
	return done;
}

static void lz4kds_work_fn(struct work_struct *w)
{
	struct lz4kds_dev *d = container_of(w, struct lz4kds_dev, work);
	struct lz4kds_workbuf *ws;
	bool more;

	ws = kvzalloc(sizeof(*ws), GFP_KERNEL);
	if (!ws) {
		/* 内存不足：释放调度位，等下一次写入重新触发 */
		clear_bit(KDS_F_QUEUED, &d->flags);
		return;
	}

	for (;;) {
		int n;

		if (test_bit(KDS_F_STOPPED, &d->flags))
			break;
		spin_lock(&d->lock);
		d->st.worker_rounds++;
		spin_unlock(&d->lock);
		n = kds_worker_round(d, ws);
		if (!n)
			break;
	}
	kvfree(ws);

	clear_bit(KDS_F_QUEUED, &d->flags);
	spin_lock(&d->lock);
	more = d->pending_total != 0;
	spin_unlock(&d->lock);
	if (more && !test_bit(KDS_F_STOPPED, &d->flags))
		lz4kds_schedule(d->zram);
}

void lz4kds_schedule(struct zram *zram)
{
	struct lz4kds_dev *d = zram->kds;

	if (!d)
		return;
	if (test_bit(KDS_F_STOPPED, &d->flags))
		return;
	if (test_and_set_bit(KDS_F_QUEUED, &d->flags))
		return;
	queue_work(lz4kds_wq, &d->work);
}

/* ---------------- 生命周期 ---------------- */

static void *kds_orphan_alloc(gfp_t gfp, void *pool_data)
{
	return kmem_cache_alloc(lz4kds_orphan_cache, gfp);
}

static void kds_orphan_free(void *element, void *pool_data)
{
	kmem_cache_free(lz4kds_orphan_cache, element);
}

int lz4kds_init(void)
{
	int ret;

	lz4kds_orphan_cache = kmem_cache_create("lz4kds_orphan",
						sizeof(struct lz4kds_orphan), 0,
						SLAB_HWCACHE_ALIGN, NULL);
	if (!lz4kds_orphan_cache)
		return -ENOMEM;
	lz4kds_wq = alloc_workqueue("lz4kds", WQ_UNBOUND | WQ_MEM_RECLAIM, 0);
	if (!lz4kds_wq) {
		kmem_cache_destroy(lz4kds_orphan_cache);
		lz4kds_orphan_cache = NULL;
		return -ENOMEM;
	}
	ret = lz4kds_codec_register();
	if (ret) {
		destroy_workqueue(lz4kds_wq);
		lz4kds_wq = NULL;
		kmem_cache_destroy(lz4kds_orphan_cache);
		lz4kds_orphan_cache = NULL;
	}
	return ret;
}

void lz4kds_exit(void)
{
	lz4kds_codec_unregister();
	if (lz4kds_wq) {
		destroy_workqueue(lz4kds_wq);
		lz4kds_wq = NULL;
	}
	if (lz4kds_orphan_cache) {
		kmem_cache_destroy(lz4kds_orphan_cache);
		lz4kds_orphan_cache = NULL;
	}
}

struct lz4kds_dev *lz4kds_create(struct zram *zram, u32 nr_slots)
{
	struct lz4kds_dev *d;

	if (nr_slots == 0 || nr_slots > KDS_MAX_SLOTS)
		return NULL;

	d = kzalloc(sizeof(*d), GFP_KERNEL);
	if (!d)
		return NULL;
	d->zram = zram;
	d->nr_slots = nr_slots;
	spin_lock_init(&d->lock);
	INIT_WORK(&d->work, lz4kds_work_fn);

	d->meta = vzalloc(array_size((size_t)nr_slots, sizeof(*d->meta)));
	d->exact_index = vzalloc(array_size(KDS_IDX_CELLS, sizeof(u32)));
	d->sample_index = vzalloc(array_size(KDS_IDX_CELLS, sizeof(u32)));
	d->pending = bitmap_zalloc(nr_slots, GFP_KERNEL);
	d->orphan_hash = vzalloc(array_size(KDS_ORPHAN_BUCKETS,
					    sizeof(struct hlist_head)));
	if (!d->meta || !d->exact_index || !d->sample_index ||
	    !d->pending || !d->orphan_hash)
		goto fail;

	d->orphan_pool = mempool_create(KDS_ORPHAN_MIN, kds_orphan_alloc,
					kds_orphan_free, NULL);
	if (!d->orphan_pool)
		goto fail;

	/* 索引表清零后 cell 全无效；pending 位图清零；meta 全 FREE */
	return d;

fail:
	vfree(d->meta);
	vfree(d->exact_index);
	vfree(d->sample_index);
	bitmap_free(d->pending);
	vfree(d->orphan_hash);
	if (d->orphan_pool)
		mempool_destroy(d->orphan_pool);
	kfree(d);
	return NULL;
}

/* 停止后台 worker（在 zram_meta_free 逐槽释放之前调用，此后不再有并发访问） */
void lz4kds_stop(struct lz4kds_dev *d)
{
	if (!d)
		return;
	set_bit(KDS_F_STOPPED, &d->flags);
	cancel_work_sync(&d->work);
}

void lz4kds_destroy(struct lz4kds_dev *d, struct zram *zram)
{
	u32 b;

	if (!d)
		return;
	/* 兜底：释放仍挂在孤儿表上的句柄（正常路径下逐槽释放已清空） */
	for (b = 0; b < KDS_ORPHAN_BUCKETS; b++) {
		struct lz4kds_orphan *o;
		struct hlist_node *tmp;

		hlist_for_each_entry_safe(o, tmp, &d->orphan_hash[b], node) {
			hlist_del(&o->node);
			if (o->handle) {
				zs_free(zram->mem_pool, o->handle);
				atomic64_sub(o->len,
					     &zram->stats.compr_data_size);
			}
			mempool_free(o, d->orphan_pool);
		}
	}
	if (d->orphan_pool)
		mempool_destroy(d->orphan_pool);
	vfree(d->orphan_hash);
	bitmap_free(d->pending);
	vfree(d->sample_index);
	vfree(d->exact_index);
	vfree(d->meta);
	kfree(d);
}

/* ---------------- sysfs 统计 ---------------- */

ssize_t lz4kds_stat_show(struct zram *zram, char *buf)
{
	struct lz4kds_dev *d = zram->kds;
	struct lz4kds_stats s;
	u64 cnt[8] = {0};
	u64 payload, orph_refs, orph_bytes;
	u32 i;
	int sz = 0;

	if (!d)
		return -ENODEV;

	spin_lock(&d->lock);
	for (i = 0; i < d->nr_slots; i++) {
		u32 st = meta_state(&d->meta[i]);

		if (st < ARRAY_SIZE(cnt))
			cnt[st]++;
	}
	s = d->st;
	payload = d->payload_bytes;
	orph_refs = d->orphan_refs;
	orph_bytes = d->orphan_bytes;
	spin_unlock(&d->lock);

	sz += scnprintf(buf + sz, PAGE_SIZE - sz, "states: none=%llu ref=%llu alias=%llu delta=%llu free=%llu\n",
			 cnt[KDS_NONE], cnt[KDS_REF], cnt[KDS_ALIAS],
			 cnt[KDS_DELTA], cnt[KDS_FREE]);
	sz += scnprintf(buf + sz, PAGE_SIZE - sz, "payload_bytes: %llu orphan_refs: %llu orphan_bytes: %llu\n",
			 payload, orph_refs, orph_bytes);
	sz += scnprintf(buf + sz, PAGE_SIZE - sz, "sync_writes: %llu sync_stream_bytes: %llu\n",
			 s.sync_writes, s.sync_stream_bytes);
	sz += scnprintf(buf + sz, PAGE_SIZE - sz, "observe: marked=%llu coalesced=%llu skip_small=%llu skip_big=%llu pending=%u\n",
			 s.observe_marked, s.observe_coalesced,
			 s.observe_skipped_small, s.observe_skipped_big,
			 READ_ONCE(d->pending_total));
	sz += scnprintf(buf + sz, PAGE_SIZE - sz, "worker: rounds=%llu processed=%llu yields=%llu skip_non_none=%llu max_round_slots=%llu\n",
			 s.worker_rounds, s.worker_processed, s.worker_yields,
			 s.worker_skipped_non_none, s.worker_max_round_slots);
	sz += scnprintf(buf + sz, PAGE_SIZE - sz, "index: exact_lookups=%llu exact_hits=%llu sample_lookups=%llu sample_candidates=%llu\n",
			 s.exact_lookups, s.exact_hits, s.sample_lookups,
			 s.sample_candidates);
	sz += scnprintf(buf + sz, PAGE_SIZE - sz, "delta: attempts=%llu ok=%llu fail_enc=%llu fail_gain=%llu fail_class=%llu fail_mem=%llu commit_abort=%llu\n",
			 s.delta_attempts, s.delta_ok, s.delta_fail_enc,
			 s.delta_fail_gain, s.delta_fail_class, s.delta_fail_mem,
			 s.delta_commit_abort);
	sz += scnprintf(buf + sz, PAGE_SIZE - sz, "refs: promoted=%llu orphaned=%llu async_frees=%llu alias_created=%llu delta_created=%llu\n",
			 s.refs_promoted, s.refs_orphaned, s.async_frees,
			 s.alias_created, s.delta_created);
	sz += scnprintf(buf + sz, PAGE_SIZE - sz, "probation_marks: %llu excluded_marks: %llu\n",
			 s.probation_marks, s.excluded_marks);
	sz += scnprintf(buf + sz, PAGE_SIZE - sz, "read: calls=%llu none=%llu ref=%llu alias=%llu delta=%llu errors=%llu bad_header=%llu bad_cookie=%llu\n",
			 (u64)atomic64_read(&d->read_calls),
			 (u64)atomic64_read(&d->read_none),
			 (u64)atomic64_read(&d->read_ref),
			 (u64)atomic64_read(&d->read_alias),
			 (u64)atomic64_read(&d->read_delta),
			 (u64)atomic64_read(&d->read_errors),
			 (u64)atomic64_read(&d->bad_header),
			 (u64)atomic64_read(&d->bad_cookie));
	return sz;
}
