# `put(K, V)` 完整调用链

本文从 C API 的 `bitcask_put` 开始，一直讲到返回：写到哪个文件、何时能被读到、何时
算落盘、出错会怎样。代码位置用「文件 + 符号名」标注。

相关文档：盘上字节见 [`format-zh.md`](format-zh.md)，锁和线程见
[`concurrency-zh.md`](concurrency-zh.md)，模块清单见 [`cpp-arch.md`](cpp-arch.md)，总览见
[`architecture-zh.md`](architecture-zh.md)。

## 1. 总览

```
bitcask_put                                   c_api/bitcask_kv.cpp
  └─ Cask::put                                src/cask/cask.cpp
       ├─ 检查状态与长度、编码记录            锁外，各线程并行
       ├─ submit_group_commit                 入队，等结果或当 leader
       │    └─ process_gc_batch_locked        leader 持 write_mu_
       │         └─ process_one_gc_round_locked
       │              ├─ 需要时换文件         roll_active / roll_active_if_needed
       │              ├─ 分配 ord、补进记录   alloc_ord / patch_data_record_ord
       │              ├─ 一次写入多条         DataFile::write_encoded
       │              ├─ 逐条登记索引         IndexAuthority::apply_put
       │              │    └─ 被拒则重写      write_and_keydir
       │              └─ 按次数落盘           maybe_group_commit
       ├─ submit_index_task                   锁外；只有检索库有实际工作
       ├─ maybe_submit_auto_checkpoint        锁外；只有检索库
       └─ 返回
```

三个时间点要分清：

| 时间点 | 由什么决定 | 之后能保证什么 |
|---|---|---|
| 可读 | `IndexAuthority::apply_put` 成功 | 同进程的 `get` 读到新值 |
| 可搜 | 索引任务应用完 | 查询能命中；查询自己会先等，见第 7 节 |
| 落盘 | 写入时的同步标志，或之后一次成功的 sync | 掉电后仍在 |

默认配置下 `put` 返回时已可读，但**不保证已落盘**。

## 2. C API 入口

`bitcask_put(cask, key, value, tstamp, fault)` 做三件事：

1. 用 `guarded`（`c_api/internal.h`）包住整个调用，C++ 异常转成错误码，不越过 C 边界。
2. 检查参数：句柄为空，或 slice 的 `data` 为空而 `size` 非 0，返回
   `BITCASK_ERR_INVALID_OPTION`。
3. 把 slice 转成 `std::span`（不复制）后调用 `Cask::put`；失败时把 `CaskFault` 写进
   `fault`，并返回对应错误码。

要设单条过期时间用 `bitcask_put_ex`，多一个 `expiry_at`（秒，0 表示不过期）。

## 3. 锁外准备

`Cask::put` 拿写锁之前按顺序做：

1. **登记在途写**：`WriteOpGate` 计数，`close()` 会等在途写结束再拆资源。
2. **查状态**：已关闭返回 `kClosed`；只读或 `merge_only` 打开返回 `kReadOnly`。
3. **确认 key 索引可用**：`ensure_oki_for_write`。不可用时先做一次受控重建，仍不行返回
   `kIndexCorrupt`。
4. **查长度**：key 上限 65535 字节（`kKeyTooLarge`），value 上限 2^32 − 1 字节
   （`kValueTooLarge`），常量在 `format.hpp`。
5. **定时间戳**：传 0 则取当前秒。
6. **编码**：`codec::encode_doc_value` 把 value 作为 text 段，连同过期时间编成
   DocValue；`codec::encode_data_record` 再编成完整记录。

此时序号 ord 先填 0，要到写锁内才分配。编码缓冲是线程局部的，会重复使用。编码放在
锁外，多个线程可以同时做，写锁内只剩补 ord 与重算 CRC。

## 4. 组提交

`Cask::submit_group_commit` 把请求（`GcRequest`）放进 `gc_queue_`，然后循环：

- 请求已完成：取结果返回。
- 抢到 `write_mu_`：成为 **leader**，替队列里所有人写。
- 没抢到：先短暂自旋，再在条件变量上等，每次最多 100 微秒；超时后重新去抢锁。这样
  即使锁被删除、批量写等其他操作占着，也不会没人接手。

leader 在 `process_gc_batch_locked` 里一轮一轮处理，直到队列空；处理期间新到的请求
也由它写掉。争用越多，每轮合并的条数越多。没有并发时 leader 只处理自己这一条，没有
额外等待。

组提交合并的是**写入的系统调用**，并不自动落盘；落盘见第 8 节。

## 5. 一轮写入

`Cask::process_one_gc_round_locked` 取走当前队列，持 `write_mu_` 执行。

### 5.1 选文件

- 如果合并已经领走了更大的文件号，先 `roll_active` 换新文件，让新写入总在编号最大的
  文件里。
- 逐条检查：还没有活跃文件，或加上这条会超过 `max_file_size`（默认 2 GiB），就先把
  已攒的部分写掉，再换文件。

库打开后第一次写才建活跃文件。`ensure_active_writer` 取得 `bitcask.write.lock`（被别的
进程占着则返回 `kWriteLocked`），领一个新文件号，创建 `<id>.bitcask.data`，并尝试建立
只读映射供后续读取。

换文件时旧文件先同步再封口，封口的文件不再追加。

### 5.2 分配 ord 并拼接

每条记录在这里领取全局递增的 ord（`IndexAuthority::alloc_ord`），由
`codec::patch_data_record_ord` 写进记录并重算 CRC，再拼到本轮的缓冲里。正常路径下，
队列顺序、ord 顺序、文件内顺序三者一致。

### 5.3 一次写出

`DataFile::write_encoded` 把同一文件内的若干条一次写到文件末尾，返回起始偏移。
每条的偏移由起始偏移加上前面各条的长度得出。

### 5.4 逐条登记索引

写完立即记下**这批字节所在的文件号**（变量 `sub_file`），再逐条调用
`IndexAuthority::apply_put`，传入 key、文件号、长度、偏移、时间戳与 ord。它在自己的
`writer_mu_` 内：

1. 确认 OKI 可用，否则返回 `kIndexUnavailable`；
2. 如果文件号小于当前最大文件号，或该 key 已有更大的 ord，返回 `kAlreadyExists`；
3. 更新文件统计（旧版本变成死数据），并把新位置写进 memdelta。

第 3 步完成，新值就对读可见。

必须用写入时记下的文件号：同一批里前面某条撞上合并、换了活跃文件之后，后面各条的
字节仍在原文件里。如果这时改读「当前活跃文件号」，索引会指向新文件加旧偏移。
15.4.2 修的就是这个问题。

### 5.5 内存增量落段

leader 处理完队列后调用 `maybe_flush_oki`。memdelta 达到阈值（约 100 万行或 64 MiB，
见 `src/cask/cask_internal.hpp`）时请后台线程把它写成 run 文件；后台跟不上、增量达到
两倍阈值时，由写入线程自己同步写。

## 6. 撞上并发合并时重试

合并也会领文件号。它可能在「选好活跃文件」与「登记索引」之间领走一个更大的号，这时
`apply_put` 返回 `kAlreadyExists`。这不是说 key 已存在，而是这次登记被拒。

处理都在 `Cask::write_and_keydir`：

1. 先在当前活跃文件里用原 ord 重写并登记一次（同批前面的请求可能已换过新文件）。
2. 仍被拒，就循环：换新文件 → 领新 ord → 重写 → 登记，最多 `kMergeRaceRetries` 次
   （16，定义在 `src/cask/cask_internal.hpp`）。
3. 成功后，把没用上的旧 ord 标记为完成，避免索引进度停在空洞上。
4. 次数用尽才返回 `kAlreadyExists`，说明是 `put rejected by concurrent merge`。

重试从 15.4.2 起自动进行，调用方一般看不到。重试留下的多余记录没有索引指向，等以后
合并时清掉。若收到第 4 种错误，可以稍后重试整个 `put`。

## 7. 提交索引任务

拿到写入结果后，`write_mu_` 已释放，`Cask::submit_index_task` 才提交 Add 任务。纯 KV 库
没有检索索引，这一步没有实际工作。

检索库的任务进入进程内共享的 `IndexPool`（`thread_pool.hpp`）：

- 按 key 的哈希选分片，同一个 key 的任务始终由同一线程按提交顺序处理。
- 分片线程先核对这个 ord 是否仍是该 key 的当前版本，已被覆盖就跳过；否则更新文档
  映射、分词、写倒排（`index_dispatch.hpp` 的 `IndexDispatcher`）。
- `put` 不带向量；`put_doc` 带向量时，再转到串行道插入向量索引。
- 完成后记下 ord，`LsnTracker` 维护「此前全部完成」的水位。

查询会先等到所需的水位，因此写入返回后立即搜索也能看到结果。`Cask::flush_index` 可以
显式等待。

之后 `maybe_submit_auto_checkpoint` 检查自上次 checkpoint 以来的 ord 增量，达到
`auto_checkpoint_min_docs`（默认 65536）就异步保存一次索引快照，不等它完成。

## 8. 落盘策略

| 配置 | 行为 |
|---|---|
| 默认（`o_sync = false`，`sync_every_n = 0`） | `put` 只写到系统页缓存。进程崩溃不丢，掉电或系统崩溃可能丢最近的写入 |
| `sync_every_n = N` | 每成功 N 条同步一次（`Cask::maybe_group_commit`），最多丢最近不足 N 条；`N = 1` 即每条同步 |
| `o_sync = true` | 以同步写方式打开文件，写入返回即落盘；此时 `sync_every_n` 不起作用 |
| 随时调用 `Cask::sync()` | 显式同步当前活跃文件 |

换文件和正常 `close()` 也会同步。

各平台的同步原语（`src/io/posix_file.cpp`、`src/io/win32_file.cpp`）：

| 平台 | 显式同步 | `o_sync` |
|---|---|---|
| Linux / BSD | `fdatasync` | `O_DSYNC` |
| macOS | `fcntl(F_FULLFSYNC)`；文件系统不支持时退回 `fsync` | 写后补一次 `F_FULLFSYNC` |
| Windows | `FlushFileBuffers` | 直写方式打开 |

macOS 的普通 `fsync` 不保证数据离开磁盘自身的缓存，所以要用 `F_FULLFSYNC`，代价也更高。

## 9. 背压

写入在三处可能被拖慢，都是为了不让待处理的数据无限增长：

| 位置 | 条件 | 谁在等 |
|---|---|---|
| 写锁 | 其他写入正在进行 | 组提交的等待者，由 leader 代写 |
| OKI 增量 | 后台落段跟不上，或 run 数超过上限 | leader；它持有写锁，所以其他写入也要等 |
| 索引队列 | 对应分片的有界队列已满 | 仅当前写入线程，写锁已释放 |

第三种情况下，记录已经写入并可读，只是 `put` 还没返回。

## 10. 失败时的状态

| 错误 | 发生在 | 记录状态 |
|---|---|---|
| `kClosed` / `kReadOnly` / `kKeyTooLarge` / `kValueTooLarge` | 写之前 | 没有写任何字节 |
| `kWriteLocked` | 首次写取锁 | 没有写；另一个进程持有写锁 |
| `kIndexCorrupt` | 写之前，或登记时 | 登记时失败的，字节已在文件里但当前不可读 |
| `kIo`（写入失败） | 写 data 文件 | 这一段合并写入的请求全部失败；同轮还没写的请求在后续需要换文件时也会失败 |
| `kIo`（同步失败） | 登记之后 | **已写入、已可读、索引任务照常提交**，但不能认为已落盘 |
| `kAlreadyExists` | 重试 16 次后 | 索引仍指向原来的版本 |

两点要注意：

- **报错不等于一定没写**。字节可能已经到了文件里，只是没有登记；进程重开时按 data
  文件恢复，这条记录有可能重新出现。需要确定结果时，重开后读一次再决定。
- **ord 不会留下空洞**。已分配 ord 的失败请求都会调用 `complete_index_ord`，否则读屏障
  和 checkpoint 会一直等它。

写到一半时崩溃，文件末尾可能有残缺记录。下次可写打开时，恢复流程按长度和 CRC 找到
最后一条完整记录，截掉后面的部分。

## 11. 其他写接口的不同之处

| 接口 | 与 `put` 的区别 |
|---|---|
| `put_doc` | 带文本、向量、meta、字段；编码前要处理向量和字段名，目录的 meta 版本可能随之升级。写入同样走组提交 |
| `remove` | 自己持 `write_mu_` 写一条墓碑记录，登记删除，再提交 Delete 任务 |
| `put_batch` | 整批持 `write_mu_`，攒到 1 MiB 写一次；`sync_every_n` 非 0 时批末同步。**不是原子的**，中途失败时已登记的条目可见 |
| `put_batch_atomic` | 一条批头加全部成员，索引一次发布；崩溃后整批有效或整批无效。撞上合并时整批重写，同样最多 16 次；前置条件不满足返回 `kConditionFailed` |
| `TxnCask::commit` | 检查 key 不重复等条件后调用一次 `put_batch_atomic`；默认提交后再调 `Cask::sync()` |

大量导入优先用 `put_batch`；多个 key 必须同时生效用 `put_batch_atomic` 或 `TxnCask`。

## 12. 源码对照

| 步骤 | 文件 | 符号 |
|---|---|---|
| C 入口 | [`c_api/bitcask_kv.cpp`](../c_api/bitcask_kv.cpp) | `bitcask_put`、`bitcask_put_ex` |
| 参数与异常 | [`c_api/internal.h`](../c_api/internal.h) | `slice_valid`、`guarded` |
| 接口与选项 | [`include/bitcask/cask.hpp`](../include/bitcask/cask.hpp) | `Cask`、`CaskOptions`、`CaskError` |
| 写入主流程 | [`src/cask/cask.cpp`](../src/cask/cask.cpp) | `Cask::put`、`submit_group_commit`、`process_one_gc_round_locked`、`write_and_keydir` |
| 重试与落段阈值 | [`src/cask/cask_internal.hpp`](../src/cask/cask_internal.hpp) | `kMergeRaceRetries` |
| 编码 | [`src/fileops/codec.cpp`](../src/fileops/codec.cpp) | `encode_doc_value`、`encode_data_record`、`patch_data_record_ord` |
| data 文件 | [`include/bitcask/data_file.hpp`](../include/bitcask/data_file.hpp) | `DataFile::write_encoded`、`DataFile::sync` |
| 索引登记 | [`src/fileops/index_authority.cpp`](../src/fileops/index_authority.cpp) | `IndexAuthority::apply_put`、`alloc_ord` |
| 内存增量与 run | [`src/fileops/oki_state.cpp`](../src/fileops/oki_state.cpp) | `OkiState` |
| 异步索引 | [`include/bitcask/thread_pool.hpp`](../include/bitcask/thread_pool.hpp)、[`include/bitcask/index_dispatch.hpp`](../include/bitcask/index_dispatch.hpp) | `IndexPool`、`IndexDispatcher` |
