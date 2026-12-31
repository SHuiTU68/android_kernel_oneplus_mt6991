/* SPDX-License-Identifier: Apache-2.0 */
/*
 * ZMS private definitions (ported from Zephyr subsys/kvss/zms/zms_priv.h).
 *
 * Copyright (c) 2018 Laczen
 * Copyright (c) 2024 BayLibre SAS
 */

#ifndef _ZMS_PRIV_H
#define _ZMS_PRIV_H

#include <linux/bitfield.h>
#include <linux/bitops.h>
#include <linux/build_bug.h>
#include <linux/kernel.h>
#include <linux/stddef.h>
#include <linux/types.h>
#include <linux/zms.h>

/*
 * MASKS AND SHIFT FOR ADDRESSES.
 * An address is a u64 where:
 * - high 4 bytes represent the sector number
 * - low 4 bytes represent the offset in a sector
 */
#define ADDR_SECT_MASK		GENMASK_ULL(63, 32)
#define ADDR_SECT_SHIFT		32
#define ADDR_OFFS_MASK		GENMASK_ULL(31, 0)
#define SECTOR_NUM(x)		FIELD_GET(ADDR_SECT_MASK, (u64)(x))
#define SECTOR_OFFSET(x)	FIELD_GET(ADDR_OFFS_MASK, (u64)(x))

#ifdef CONFIG_ZMS_CUSTOMIZE_BLOCK_SIZE
#define ZMS_BLOCK_SIZE		CONFIG_ZMS_CUSTOM_BLOCK_SIZE
#else
#define ZMS_BLOCK_SIZE		32
#endif

#define ZMS_LOOKUP_CACHE_NO_ADDR	GENMASK_ULL(63, 0)

#define ZMS_VERSION_MASK	GENMASK(7, 0)
#define ZMS_GET_VERSION(x)	FIELD_GET(ZMS_VERSION_MASK, (x))
#define ZMS_DEFAULT_VERSION	1
#define ZMS_MAGIC_NUMBER	0x42 /* murmur3a hash of "ZMS" (MSB) */
#define ZMS_MAGIC_NUMBER_MASK	GENMASK(15, 8)
#define ZMS_GET_MAGIC_NUMBER(x)	FIELD_GET(ZMS_MAGIC_NUMBER_MASK, (x))
#define ZMS_ATE_FORMAT_MASK	GENMASK(19, 16)
#define ZMS_GET_ATE_FORMAT(x)	FIELD_GET(ZMS_ATE_FORMAT_MASK, (x))
#define ZMS_MIN_ATE_NUM		5

#define ZMS_INVALID_SECTOR_NUM	(-1)

#define ZMS_ATE_FORMAT_ID_32BIT	0
#define ZMS_ATE_FORMAT_ID_64BIT	1

#ifdef CONFIG_ZMS_ID_64BIT
#define ZMS_DEFAULT_ATE_FORMAT	ZMS_ATE_FORMAT_ID_64BIT
#define ZMS_HEAD_ID		GENMASK_ULL(63, 0)
#else
#define ZMS_DEFAULT_ATE_FORMAT	ZMS_ATE_FORMAT_ID_32BIT
#define ZMS_HEAD_ID		GENMASK(31, 0)
#endif /* CONFIG_ZMS_ID_64BIT */

/**
 * struct zms_ate - ZMS Allocation Table Entry (16 bytes, on-storage layout)
 *
 * @crc8: CRC-8 of the rest of the entry
 * @cycle_cnt: cycle counter for non-erasable devices
 * @len: data length, or 0xffff for an empty ATE
 * @id: entry ID, or ZMS_HEAD_ID for header ATEs
 * @data: small payload stored inline (ZMS_DATA_IN_ATE_SIZE bytes)
 * @offset: data offset inside the sector for out-of-line payloads
 * @full_cycle_cnt: full 32-bit cycle count (32-bit ID format, empty ATE)
 * @data_crc: CRC-32 of the out-of-line payload (CONFIG_ZMS_DATA_CRC)
 * @metadata: version/magic/format stored in empty ATEs
 */
struct zms_ate {
	u8 crc8;
	u8 cycle_cnt;
	u16 len;

#ifdef CONFIG_ZMS_ID_64BIT
	u64 id;
	union {
		u8 data[4];
		u32 offset;
		u32 metadata;
	};
#else
	u32 id;
	union {
		u8 data[8];
		struct {
			union {
				u32 offset;
				u32 full_cycle_cnt;
			};
			union {
				u32 data_crc;
				u32 metadata;
			};
		};
	};
#endif
} __packed;

static_assert(sizeof(struct zms_ate) == 16,
	      "ZMS ATE must be 16 bytes on storage");
static_assert(ZMS_DATA_IN_ATE_SIZE ==
		      sizeof_field(struct zms_ate, data),
	      "ZMS_DATA_IN_ATE_SIZE does not match the ATE data field");

static inline u8 *zms_ate_data(struct zms_ate *ate)
{
	return (u8 *)ate + offsetof(struct zms_ate, data);
}

static inline const u8 *zms_ate_cdata(const struct zms_ate *ate)
{
	return (const u8 *)ate + offsetof(struct zms_ate, data);
}

#endif /* _ZMS_PRIV_H */
