# ZMS + HDDC kernel skeleton

这是 ZMS 的内核态骨架，以及自研的 **HDDC**（alias/delta 相似性压缩层）。结构对应 `../zms/zms.py` 的四硬问题模型。

HDDC 语义：

- 完全相同的压缩流 → `alias` slot，不新增 block；
- 不同长度也可做 `delta` slot（prefix + 字面 middle + suffix，header 记录 base_len/out_len）；
- alias/delta slot **只驻留内存**，不写 ZMS；
- alias/delta 存在时 pin 住 raw base；`hddc_evict()` 先 promote 为独立 raw，再释放 base；
- 资源不足/校验失败回退 raw；
- 重启后 HDDC 转换 slot 丢失，raw base 仍可恢复。

## 文件

| 文件 | 作用 |
| --- | --- |
| `zms.h` | wire format、handle、ops、公开 ZMS API |
| `zms.c` | block 打包/校验、journal、recover、GC、async |
| `hddc.h` | HDDC 公开 API、slot 类型、stats |
| `hddc.c` | alias/delta 构建、跨长度/多 base 选择、promote、debugfs stats |
| `zms_test.c` | KUnit：存储/读取、CRC、commit 失败、recover、GC |
| `hddc_test.c` | KUnit：raw/alias、跨长度 delta、多 base、evict promote |
| `Kconfig` / `Makefile` | `CONFIG_ZMS`、`CONFIG_ZMS_KUNIT_TEST` |

## 接入内核树

把本目录放到 `mm/zms/`，在 `mm/Kconfig` 加：

```kconfig
source "mm/zms/Kconfig"
```

在 `mm/Makefile` 加：

```make
obj-$(CONFIG_ZMS) += zms/
```

然后：

```bash
scripts/config --enable ZMS
scripts/config --enable ZMS_KUNIT_TEST
make ... kunit
```

## 四个硬问题

1. **base pinning**：HDDC 的 raw slot 有 `refs`，alias/delta 创建时 `refs++`；`hddc_evict()` 在 `refs != 0` 时先 `hddc_promote_base_locked()`，把每个依赖 slot 提升成独立 raw，再释放 base。promote 失败才返回错误并保留 base。
2. **崩溃一致性**：`zms_flush_locked()` 先 `write_block()` 再 `ops->commit()`；`zms_recover()` 用 `ops->read_commit()` 丢弃没有 commit 的块。HDDC slot 是内存态，重启后自然消失；`ops->commit` 必须真正持久化。
3. **GC**：`zms_gc()` 回收没有 live slot 的已分配 block，并 `commit(id, 0)`；**还没有** partial block 合并/重写 live 对象。
4. **I/O**：`zms_async_write()` 是有界 `WQ_UNBOUND` 队列（`ZMS_ASYNC_MAX=8`），满队列返回 `-EBUSY`；`zms_store` 仍是同步写。接 memcomp 时要改成一页一次提交 + 完成回调，不能在 direct reclaim 持 `ctx->lock` 等。

## 统计

`hddc_init()` 会创建 `debugfs/hddc/stats`（`CONFIG_DEBUG_FS`），字段：

```
raw_stores / alias_stores / delta_stores / fallbacks
promotions / alias_loads / delta_loads / delta_bytes / evict_busy
```

目前没有生产调用点实例化 `hddc_dev`，所以正常启动不会出现该节点；等 memcomp 适配层或测试实例化后才可见。

## 已知限制

- `zms_load()` 持 `dev->lock` 做 block I/O，真实内核需要改成“查表拿 handle → 放锁 → I/O → 校验 generation”；
- `zms_recover()` 重建 raw slot，但 HDDC 的 alias/delta 不落盘，重启后不会恢复；
- GC 只回收整块，不压缩 live 对象；
- 没有坏块重试、写放大预算、寿命统计；
- 单对象上限 `ZMS_DATA_CAP`（3840B）；
- HDDC 已支持跨长度、多 base delta；但仍是同步 ZMS 写、没有接 memcomp。

## 状态

- `zms3`：`mm/zms` 已编进内核，日志有 `CC mm/zms/zms.o`；
- `hddc1/hddc2`：HDDC 接入构建；hddc2 因模块 swapfile 的 swapcache 崩溃被误判，内核本身可 boot；
- `hddc4`：stats / 跨长度 / 多 base / promote / KUnit 代码已推送；
- 未接 memcomp、未注册 block device、未做真实闪存 I/O。
