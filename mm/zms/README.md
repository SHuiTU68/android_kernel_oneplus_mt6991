# ZMS kernel skeleton

这是 ZMS 的**内核态骨架**，对应 `../zms/zms.py` 的四硬问题模型。它只实现：

- 4 KiB block 格式（与用户态模型相同的 header/entry/CRC）；
- `zms_store` / `zms_flush` / `zms_load`；
- `ops->commit` + `zms_recover` 的 journal 语义；
- `zms_gc` 回收无 live slot 的 block；
- `zms_async_write` 的有界 workqueue 队列。

它**没有**接 memcomp、没有注册 block device、没有 writeback、没有真实闪存 I/O；也尚未在 6.6 内核树里编译过。

## 文件

| 文件 | 作用 |
| --- | --- |
| `zms.h` | wire format、handle、ops、公开 API |
| `zms.c` | block 打包/校验、journal、recover、GC、async |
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

注意：`zms_test.c` 依赖 KUnit；正式内核可以只开 `CONFIG_ZMS`。

## 四个硬问题在这份骨架里的位置

1. **base pinning**：C 骨架目前只支持 raw；`ZMS_F_ALIAS`/`ZMS_F_DELTA` 是保留位。用户态模型的 `evict→promote` 还没搬过来；下一步是在 `zms_evict` 里按 `refs` 提升。
2. **崩溃一致性**：`zms_flush_locked()` 先 `write_block()` 再 `ops->commit()`；`zms_recover()` 用 `ops->read_commit()` 丢弃没有 commit 的块。`ops->commit` 必须真正持久化（barrier/fsync/journal），骨架只定义接口。
3. **GC**：`zms_gc()` 回收没有 live slot 的已分配 block，并 `commit(id, 0)` 使恢复时不再复活；**还没有**在原 block 内做 partial 合并/重写 live 对象。
4. **I/O**：`zms_async_write()` 是 `WQ_UNBOUND` 有界队列（`ZMS_ASYNC_MAX=8`），满队列返回 `-EBUSY`；但 `zms_store` 仍是同步写。接 memcomp 时要改成一页一次提交 + 完成回调，不能在 direct reclaim 持 `ctx->lock` 等。

## 已知限制

- `zms_load()` 持 `dev->lock` 做 block I/O，真实内核需要改成“查表拿 handle → 放锁 → I/O → 校验 generation”；
- `zms_recover()` 会重建 slot 表，但真实 memcomp 的 obj_id 映射需要和 memcomp token 对齐；
- GC 只回收整块，不压缩 live 对象；
- 没有坏块重试、写放大预算、寿命统计；
- 没有 extent，单对象上限 `ZMS_DATA_CAP`（3840B）。

## 下一步

1. 在 6.6 树里编译 KUnit，确认 `struct zms_block_hdr` 32B、`zms_entry` 14B、`ZMS_DATA_OFF` 256；
2. 把用户态 `evict→promote` 和 `journal commit` 语义逐条对照；
3. 接 `memcomp_backing_ops` 的显式测试入口，不自动回写；
4. 最后才讨论 kswapd/writeback 接入。
