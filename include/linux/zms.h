/* SPDX-License-Identifier: Apache-2.0 */
/*
 * ZMS (Zephyr Memory Storage) kernel API.
 *
 * Ported from Zephyr's subsys/kvss/zms to the Linux kernel.
 * Original copyright:
 *   Copyright (c) 2018 Laczen
 *   Copyright (c) 2024 BayLibre SAS
 *
 * ZMS is a key-value storage system designed for non-volatile memories:
 * classic NOR flash with explicit erase (erase value 0xff) as well as
 * technologies that can be overwritten directly without an erase cycle
 * (RRAM, MRAM, ...).  It stores entries in sectors using ATEs (allocation
 * table entries) growing from the bottom of a sector and data growing from
 * the top.  Garbage collection moves live entries into the next sector and
 * uses a cycle counter instead of erase for no-erase media.
 *
 * Flash backends implement struct zms_flash_ops and can be attached by
 * filling a struct zms_fs.  Callers must serialize the lifetime of the
 * backing device with the mounted file system.
 */

#ifndef _LINUX_ZMS_H
#define _LINUX_ZMS_H

#include <linux/mutex.h>
#include <linux/types.h>

/**
 * enum zms_mount_flags - Mount options for zms_mount() and zms_mount_force()
 * @ZMS_MOUNT_FLAG_NO_FORMAT: Do not format erased media during mount.  When
 * the backing area has no valid ZMS header, mount fails with -EOPNOTSUPP
 * instead of creating a new ZMS header.
 */
enum zms_mount_flags {
	ZMS_MOUNT_FLAG_NO_FORMAT = BIT(0),
};

/**
 * typedef zms_id_t - Key type used by the ZMS API
 *
 * The width depends on CONFIG_ZMS_ID_64BIT.  Changing it changes the on-flash
 * ATE format, so an existing filesystem written with the other format cannot
 * be mounted.
 */
#ifdef CONFIG_ZMS_ID_64BIT
typedef u64 zms_id_t;
#else
typedef u32 zms_id_t;
#endif

/**
 * ZMS_DATA_IN_ATE_SIZE - Maximum data length stored directly inside an ATE
 *
 * Entries whose payload does not exceed this size are stored in the ATE
 * itself; larger payloads live in the sector data area.
 */
#ifdef CONFIG_ZMS_ID_64BIT
#define ZMS_DATA_IN_ATE_SIZE 4
#else
#define ZMS_DATA_IN_ATE_SIZE 8
#endif

/** @ZMS_ITER_ID_MIN: Default minimum ID accepted by iterator range filtering */
#define ZMS_ITER_ID_MIN ((zms_id_t)0)
/** @ZMS_ITER_ID_MAX: Default maximum ID accepted by iterator range filtering */
#define ZMS_ITER_ID_MAX ((zms_id_t)~(zms_id_t)0)
/** @ZMS_ITER_MASK_ALL: Default mask accepting all IDs during filtering */
#define ZMS_ITER_MASK_ALL ZMS_ITER_ID_MAX

/**
 * typedef zms_iter_predicate_t - Iterator predicate callback type
 */
typedef bool (*zms_iter_predicate_t)(zms_id_t id);

struct zms_flash_dev;
struct mtd_info;

/**
 * struct zms_flash_ops - Raw storage operations used by the ZMS core
 * @read: read @len bytes at @offset; return 0 or negative errno
 * @write: write @len bytes at @offset; return 0 or negative errno
 * @erase: erase @len bytes at @offset (only called for explicit erase)
 *
 * The core already serializes accesses through zms_fs.zms_lock and aligns
 * writes to write_block_size, so the backend only has to perform the raw
 * operation.  @write must reject (or at least not corrupt) writing over
 * non-erased cells on NOR-style media; the RAM test backend enforces this.
 */
struct zms_flash_ops {
	int (*read)(struct zms_flash_dev *dev, loff_t offset, void *buf,
		    size_t len);
	int (*write)(struct zms_flash_dev *dev, loff_t offset, const void *buf,
		     size_t len);
	int (*erase)(struct zms_flash_dev *dev, loff_t offset, size_t len);
};

/**
 * struct zms_flash_dev - Flash/NVM device descriptor consumed by ZMS
 * @ops: raw storage operations
 * @priv: backend private pointer
 * @size: total size of the device in bytes
 * @write_block_size: minimum programmable unit in bytes (power of two, <= 32
 *                    unless CONFIG_ZMS_CUSTOMIZE_BLOCK_SIZE is used)
 * @erase_block_size: erase block size; 0 when @explicit_erase is false
 * @erase_value: value read back after erase (typically 0xff)
 * @explicit_erase: true for NOR/NAND style media that need an erase before
 *                  cells can be written again; false for RRAM/MRAM style
 * @erase_value_readable: true when erased bytes read back as @erase_value
 * @name: optional device name for logging
 */
struct zms_flash_dev {
	const struct zms_flash_ops *ops;
	void *priv;
	loff_t size;
	u32 write_block_size;
	u32 erase_block_size;
	u8 erase_value;
	bool explicit_erase;
	bool erase_value_readable;
	const char *name;
};

/**
 * struct zms_fs - Mounted ZMS instance
 * @offset: offset of the ZMS partition inside the flash device
 * @ate_wra: address of the next ATE write slot (high 32 bits sector number,
 *           low 32 bits byte offset inside the sector)
 * @data_wra: address of the next data write slot
 * @sector_size: size of a sector; must be a multiple of the erase block size
 *                 when the device requires erases
 * @sector_count: number of sectors (at least 2)
 * @mount_flags: enum zms_mount_flags
 * @sector_cycle: cycle counter of the currently active sector
 * @ready: true once zms_mount() succeeded
 * @lock_initialized: internal flag; zms_mount() initializes @zms_lock once
 * @zms_lock: serializes all ZMS operations on this instance; callers doing
 *            multi-step operations (for example an iterator walk) may hold
 *            it to block concurrent writes
 * @flash: backing flash device; must remain valid while mounted
 * @ate_size: size of one ATE rounded up to write_block_size
 * @lookup_cache: optional cache of recent ATE addresses
 * @lookup_cache_size: number of entries in @lookup_cache
 */
struct zms_fs {
	loff_t offset;
	u64 ate_wra;
	u64 data_wra;
	u32 sector_size;
	u32 sector_count;
	u32 mount_flags;
	u8 sector_cycle;
	bool ready;
	bool lock_initialized;
	struct mutex zms_lock;
	struct zms_flash_dev *flash;
	size_t ate_size;
#if IS_ENABLED(CONFIG_ZMS_LOOKUP_CACHE)
#if IS_ENABLED(CONFIG_ZMS_LOOKUP_CACHE_MANUAL)
	u64 *lookup_cache;
	size_t lookup_cache_size;
#else
	u64 lookup_cache[CONFIG_ZMS_LOOKUP_CACHE_SIZE];
#endif
#endif
};

/**
 * struct zms_iter_config - Filter configuration for zms_iter_init_with_config()
 * @mask_id: mask applied when @use_mask is true
 * @min_id: minimum accepted ID when @use_range is true
 * @max_id: maximum accepted ID when @use_range is true
 * @use_mask: enable mask filtering ((id & mask_id) == id)
 * @use_range: enable inclusive range filtering
 * @use_predicate: enable callback filtering
 * @predicate_func: callback invoked when @use_predicate is true
 */
struct zms_iter_config {
	zms_id_t mask_id;
	zms_id_t min_id;
	zms_id_t max_id;
	bool use_mask;
	bool use_range;
	bool use_predicate;
	zms_iter_predicate_t predicate_func;
};

/** ZMS_ITER_CONFIG_DEFAULT - Default iterator configuration (accept all IDs) */
#define ZMS_ITER_CONFIG_DEFAULT \
	{ \
		.mask_id = ZMS_ITER_MASK_ALL, \
		.min_id = ZMS_ITER_ID_MIN, \
		.max_id = ZMS_ITER_ID_MAX, \
		.use_mask = false, \
		.use_range = false, \
		.use_predicate = false, \
		.predicate_func = NULL, \
	}

/**
 * struct zms_iter - Opaque iterator state
 *
 * Must be initialized with zms_iter_init() or zms_iter_init_with_config()
 * before use; do not access fields directly.
 */
struct zms_iter {
	u64 walk_addr;
	u64 end_addr;
	zms_id_t mask_id;
	zms_id_t min_id;
	zms_id_t max_id;
	zms_iter_predicate_t predicate_func;
	bool exhausted;
	int previous_sector_num;
	u8 current_cycle;
};

int zms_mount(struct zms_fs *fs);
int zms_mount_force(struct zms_fs *fs);
int zms_clear(struct zms_fs *fs);
ssize_t zms_write(struct zms_fs *fs, zms_id_t id, const void *data, size_t len);
int zms_delete(struct zms_fs *fs, zms_id_t id);
ssize_t zms_read(struct zms_fs *fs, zms_id_t id, void *data, size_t len);
ssize_t zms_read_hist(struct zms_fs *fs, zms_id_t id, void *data, size_t len,
		      u32 cnt);
ssize_t zms_get_data_length(struct zms_fs *fs, zms_id_t id);
ssize_t zms_calc_free_space(struct zms_fs *fs);
ssize_t zms_active_sector_free_space(struct zms_fs *fs);
int zms_sector_use_next(struct zms_fs *fs);
#if IS_ENABLED(CONFIG_ZMS_LOOKUP_CACHE_MANUAL)
int zms_set_lookup_cache(struct zms_fs *fs, u64 *buffer, size_t size);
#endif
int zms_get_num_cycles(struct zms_fs *fs, u32 *cycles);
int zms_get_sector_num_cycles(struct zms_fs *fs, u32 sector, u32 *cycles);
int zms_iter_init_with_config(const struct zms_fs *fs, struct zms_iter *iter,
			      const struct zms_iter_config *config);
int zms_iter_init(const struct zms_fs *fs, struct zms_iter *iter);
int zms_iter_next(struct zms_fs *fs, struct zms_iter *iter, zms_id_t *id,
		  size_t *len, void *data, size_t data_len);
int zms_iter_next_all(struct zms_fs *fs, struct zms_iter *iter, zms_id_t *id,
		      size_t *len, void *data, size_t data_len);

/* Built-in backends */
struct zms_flash_dev *zms_ram_create(const char *name, size_t size,
				     u32 erase_block_size, u32 write_block_size,
				     bool explicit_erase);
void zms_ram_destroy(struct zms_flash_dev *flash);
struct zms_flash_dev *zms_mtd_create(struct mtd_info *mtd, loff_t offset,
				     size_t len, u32 write_block_size);
void zms_mtd_destroy(struct zms_flash_dev *flash);

#endif /* _LINUX_ZMS_H */
