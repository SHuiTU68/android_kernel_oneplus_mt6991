/* SPDX-License-Identifier: GPL-2.0 */
/*
 * lz4kds.h - zram 的 LZ4KDS（SDDC 跨页去重/差分）后端公共定义
 *
 * 与用户态原型（/workspace/lz4kds）保持同一套线格式：
 *   - 普通单页流：1B 流头(0x00) + 24-bit Tag(6b lit | 6b match | 12b offset)
 *   - 差分流    ：1B 流头(0x01) + 24-bit Tag(5b lit | 6b match | 13b offset)
 *   - 差分窗    ：[Reference(4KiB) | Target(4KiB)] = 8KiB
 *   - Delta Wire：24B Header + 差分流
 *
 * 仅支持 4 KiB 页、小端序（与 zram 逻辑块 4 KiB 对齐）。
 */
#ifndef _ZRAM_LZ4KDS_H
#define _ZRAM_LZ4KDS_H

#include <linux/types.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/cache.h>

#if PAGE_SIZE != 4096
#error "ZRAM_LZ4KDS requires a 4 KiB page size"
#endif

#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__)
#error "ZRAM_LZ4KDS wire format is little-endian only"
#endif

#define KDS_PAGE_SIZE		4096
#define KDS_MIN_MATCH		4
#define KDS_MAX_OFFSET		4095	/* 12-bit offset，覆盖 4KiB 单页 */
#define KDS_STREAM_NORMAL	0x00
#define KDS_STREAM_DELTA	0x01
#define KDS_STREAM_MAX		4608	/* 最坏编码输出上限的保守值 */

#define KDS_WIRE_HDR_SIZE	24
#define KDS_WIRE_MAGIC		0x53444B4Cu	/* "LKDS" */
#define KDS_WIRE_VERSION	1
#define KDS_WIRE_MODE_DELTA	1

#define KDS_Q_MAX		4	/* 每个目标位置最多探测的参考候选数 */
#define KDS_MATCH_MAX		KDS_PAGE_SIZE	/* 单次匹配可覆盖整页，长匹配用扩展长度编码 */

#define KDS_DELTA_TARGET_OFF	4096
#define KDS_DELTA_WINDOW	8192
#define KDS_DELTA_HASH_LOG	13
#define KDS_DELTA_HASH_SIZE	(1U << KDS_DELTA_HASH_LOG)
#define KDS_DELTA_MAX_OFFSET	(KDS_DELTA_WINDOW - 1)

#define KDS_HASH_LOG		12
#define KDS_HASH_SIZE		(1U << KDS_HASH_LOG)

/* 差分流上限与 Wire 载荷上限（Wire = 24B 头 + 差分流） */
#define KDS_DELTA_STREAM_MAX	1024
#define KDS_BLOB_MAX		(KDS_WIRE_HDR_SIZE + KDS_DELTA_STREAM_MAX)

struct kds_wire_hdr {
	u32 magic;
	u8  version;
	u8  mode;
	u16 target_len;
	u32 ref_id;		/* 参考源槽位下标 */
	u32 ref_gen;		/* 参考源代号 */
	u16 ref_len;		/* 参考压缩流长度 */
	u16 target_stream_len;	/* 目标压缩流长度（差分还原后的字节数） */
	u16 delta_len;		/* 差分流长度（含 1B 流头） */
	u16 checksum;		/* 前 22 字节的 16-bit 校验 */
} __packed;

/* ---------------- 基础工具 ---------------- */

static inline u32 kds_read32(const u8 *p)
{
	u32 v;

	memcpy(&v, p, sizeof(v));
	return v;
}

static inline u64 kds_read64(const u8 *p)
{
	u64 v;

	memcpy(&v, p, sizeof(v));
	return v;
}

/* hash64_5b 风格：4 字节输入 + 64-bit 乘法取高位 */
static inline u32 kds_hash4(const u8 *p, int bits)
{
	u64 v = (u64)kds_read32(p) * 889523592379ULL;

	return (u32)(v >> (64 - bits));
}

/* 全流 jhash（one-at-a-time，带长度种子） */
static inline u32 kds_jhash(const u8 *k, size_t len)
{
	u32 h = 0x9e3779b9U ^ (u32)len;
	size_t i;

	for (i = 0; i < len; i++) {
		h += k[i];
		h += h << 10;
		h ^= h >> 6;
	}
	h += h << 3;
	h ^= h >> 11;
	h += h << 15;
	return h;
}

static inline u32 kds_zs_class(u32 n)
{
	return (n + 15U) & ~15U;
}

/* ---------------- 编解码器 ---------------- */

/*
 * 每 CPU 暂存区：单页编码只需要 16KiB 哈希表，差分还原只需要 8KiB 窗口，
 * 二者互斥使用，做成 union 以节省每 CPU 常驻内存。
 */
struct lz4kds_cpu_scratch {
	union {
		u16 ht[KDS_HASH_SIZE];			/* 8 KiB 单页编码哈希表 */
		u8  win[KDS_DELTA_WINDOW];		/* 8 KiB 差分解码窗口 */
	} u;
} ____cacheline_aligned_in_smp;

/*
 * 普通单页编码：src(PAGE_SIZE) -> dst(流)，最多 dst_cap 字节。
 * 内部使用本 CPU 暂存区；可在抢占关闭上下文调用，不睡眠。
 * 返回流长；失败返回负值。
 */
int lz4kds_encode_page(const u8 *src, int src_len, u8 *dst, int dst_cap);

/*
 * 普通单页解码：流/原页(len==PAGE_SIZE) -> dst(PAGE_SIZE)。
 * 不睡眠、不使用暂存区；返回明文长度或负值。
 */
int lz4kds_decode_page(const u8 *stream, u32 len, u8 *dst, int dst_cap);

/*
 * 差分流编码：ref(参考流) + tgt(目标流) -> dst(差分流，不含 Wire 头)。
 * win 为 8KiB 差分窗，ht 为 8192 项哈希表，prev 为 8192 项前驱链（均由调用者提供，
 * 供后台 worker 在锁外使用，避免占用每 CPU 暂存区）。
 */
int lz4kds_encode_delta(u8 *win, u16 *ht, u16 *prev,
			const u8 *ref, int ref_len,
			const u8 *tgt, int tgt_len,
			u8 *dst, int dst_cap);

/*
 * 差分流解码：ref(参考流) + src(差分流) -> 目标流写入 win + KDS_DELTA_TARGET_OFF。
 * win 为 8KiB 窗口（前 4KiB 放参考流，后 4KiB 还原目标流）。返回目标流长度或负值；
 * 成功后目标流位于 win + KDS_DELTA_TARGET_OFF，长度不超过 out_cap。
 */
int lz4kds_decode_delta(u8 *win, const u8 *ref, int ref_len,
			const u8 *src, int src_len, int out_cap);

/*
 * 读路径专用：差分还原 + 第二次单页解码一步完成（使用本 CPU 暂存区，
 * 不睡眠、不分配内存，可在槽位自旋锁内调用）。
 * 返回 0 表示成功；stream_len_out 回传还原出的目标流长度。
 */
int lz4kds_decode_delta_to_page(const u8 *ref, int ref_len,
				const u8 *src, int src_len,
				u8 *dst, int dst_cap, int *stream_len_out);

u16 lz4kds_wire_checksum(const u8 *hdr, int len);

/* 24B Wire Header 组装（不含校验字段的校验计算由本函数完成） */
void lz4kds_wire_fill(u8 *wire, u32 ref_id, u32 ref_gen, u32 ref_len,
		      u32 target_stream_len, u32 delta_len);

/* 24B Wire Header 校验：magic/version/mode/长度/checksum。成功返回 0 */
int lz4kds_wire_parse(const u8 *wire, u32 wire_len, struct kds_wire_hdr *h);

/* ---------------- SDDC 层 ---------------- */

struct lz4kds_dev;
struct zram;

enum lz4kds_state {
	KDS_FREE = 0,
	KDS_NONE,
	KDS_REF,
	KDS_ALIAS,
	KDS_DELTA,
};

/* 每槽位元数据（12 字节/页） */
struct lz4kds_meta {
	u32 a;		/* [2:0]state [3]raw [4]prob [5]excluded [21:6]gen [29:22]child */
	u32 src;	/* ALIAS/DELTA: 源槽位下标 */
	u32 src_gen;	/* ALIAS/DELTA: 源代号 */
};

/* 初始化/退出（在 zram 模块 init/exit 中调用，管理全局工作队列） */
int  lz4kds_init(void);
void lz4kds_exit(void);

/* 向 crypto API 注册/注销 "lz4kds" 压缩算法 */
int  lz4kds_codec_register(void);
void lz4kds_codec_unregister(void);

/* 每个 zram 设备一个 SDDC 实例 */
struct lz4kds_dev *lz4kds_create(struct zram *zram, u32 nr_slots);
void lz4kds_stop(struct lz4kds_dev *d);
void lz4kds_destroy(struct lz4kds_dev *d, struct zram *zram);

/*
 * 读回路径（zram 槽位锁已持有）：
 * 返回 0 表示成功；返回 -ENOENT 表示该槽位不归 KDS 管理（走原有 zcomp 路径）。
 */
int lz4kds_read_page(struct zram *zram, u32 index, unsigned long handle,
		     u32 size, void *dst);

/* 同步写入路径：槽位锁内调用，登记 NONE 槽位并置 observe_pending 位。
 * 返回 true 表示需要调用者解锁后执行 lz4kds_schedule()。
 */
bool lz4kds_slot_store(struct zram *zram, u32 index, u32 len, bool raw);

/* 槽位释放路径：槽位锁内调用，释放引用、生成孤儿或回收载荷并更新统计 */
void lz4kds_slot_free(struct zram *zram, u32 index, unsigned long handle,
		      u32 len);

/* 调度后台 worker（不得在自旋锁内调用；本函数自身只做原子位操作） */
void lz4kds_schedule(struct zram *zram);

/* sysfs 统计输出 */
ssize_t lz4kds_stat_show(struct zram *zram, char *buf);

/* 由 zram_drv.c 提供的表访问包装（调用方需持有对应槽位锁或 KDS 锁） */
unsigned long zram_kds_get_handle(struct zram *zram, u32 index);
u32 zram_kds_get_obj_size(struct zram *zram, u32 index);
void zram_kds_set_payload(struct zram *zram, u32 index, unsigned long handle,
			  u32 len);
void zram_kds_slot_lock(struct zram *zram, u32 index);
void zram_kds_slot_unlock(struct zram *zram, u32 index);

#endif /* _ZRAM_LZ4KDS_H */
