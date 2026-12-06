# ZMS + HDDC kernel skeleton

这是 ZMS 的内核态骨架，以及自研的 **HDDC**（alias/delta 相似性压缩层）。结构对应 `../zms/zms.py` 的四硬问题模型。

HDDC 语义：

- 完全相同的压缩流 → `alias` slot，不新增 block；
- 相同长度、足够长公共前后缀的流 → `delta` slot（prefix + 字面 middle + suffix）；
- alias/delta slot **只驻留内存**，不写 ZMS；
- alias/delta 存在时 pin 住 raw base，base 不能 evict；
- 资源不足/校验失败回退 raw；
- 重启后 HDDC 转换 slot 丢失，raw base 仍可恢复。

## 文件

| 文件 | 作用 |
| --- | --- |
| `zms.h` | wire format、handle、ops、公开 ZMS API |
| `zms.c` | block 打包/校验、journal、recover、GC、async |
| `hddc.h` | HDDC 公开 API、slot 类型 |
| `hddc.c` | alias/delta 构建、pin、重建、回退 |
| `zms_test.c` | KUnit：存储/读取、CRC、commit 失败、recover、GC |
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

1. **base pinning**：HDDC 的 raw slot 有 `refs`，alias/delta 创建时 `refs++`；`hddc_evict()` 在 `refs != 0` 时返回 `-EBUSY`，不静默丢 base。没有做“promote 后 evict”，当前策略是 pin 住。
2. **崩溃一致性**：`zms_flush_locked()` 先 `write_block()` 再 `ops->commit()`；`zms_recover()` 用 `ops->read_commit()` 丢弃没有 commit 的块。HDDC slot 是内存态，重启后自然消失；`ops->commit` 必须真正持久化。
3. **GC**：`zms_gc()` 回收没有 live slot 的已分配 block，并 `commit(id, 0)`；**还没有** partial block 合并/重写 live 对象。
4. **I/O**：`zms_async_write()` 是有界 `WQ_UNBOUND` 队列（`ZMS_ASYNC_MAX=8`），满队列返回 `-EBUSY`；`zms_store` 仍是同步写。接 memcomp 时要改成一页一次提交 + 完成回调，不能在 direct reclaim 持 `ctx->lock` 等。

## 已知限制

- `zms_load()` 持 `dev->lock` 做 block I/O，真实内核需要改成“查表拿 handle → 放锁 → I/O → 校验 generation”；
- `zms_recover()` 重建 raw slot，但 HDDC 的 alias/delta 不落盘，重启后不会恢复；
- GC 只回收整块，不压缩 live 对象；
- 没有坏块重试、写放大预算、寿命统计；
- 单对象上限 `ZMS_DATA_CAP`（3840B）；
- HDDC 只支持“同长度” delta，不做跨长度/多 base delta。

## 状态

- `zms3`：`mm/zms` 已编进内核，日志有 `CC mm/zms/zms.o`；
- `hddc1/hddc2`：HDDC 接入构建，待编译结果；
- 未接 memcomp、未注册 block device、未做真实闪存 I/O。
