# 检索库句柄打开期间，新写文档的倒排一直留在堆上：building 段只按 64K 篇 / checkpoint / close 封口，flush_index 不封口

**报的人**：Astrolabe CL 版（经 strake `strake/kv`，libbitcask 15.4.0 `f724efc`；Linux x64）。
**严重度**：🟠 不报错、不丢数据；句柄不关，内存就一直多占。首轮同步 5 万封邮件后应用多占约 400 MB，
关掉检索库句柄才回落；之后增量同步写入的文档继续累加。

## 症状

`bitcask_open`（`enable_search = 1`，n-gram 分析器）新建一个库，逐篇 `bitcask_put_doc_ex`（正文 + 3 个字段 + meta，
每篇约 300 字节输入），每 500 篇 `bitcask_flush_index` 一次。glibc 已用字节（`malloc_info`，含 mmap 大块）：

```text
opened        1.4 MB
n=10000      39.1 MB
n=20000      73.5 MB
n=50000     152.7 MB      ← 每篇约 3 KB，线性涨
flush_index 152.7 MB      ← 不回落；malloc_trim、跑检索也不回落
close         1.7 MB
重开         19.4 MB      ← 稳态（key 定位表等）
```

## 根因

- 新写的文档先进**在建（building）段**：`SealedSegment::add` 把倒排、行、key 全放在堆上
  （`src/search/text_plugin.cpp` `apply_text_in` / `apply_job_impl_in`）。
- 在建段的封口条件只有三条：攒满 `kBuildingFlushDocThreshold = 65536` 篇（`include/bitcask/text_plugin.hpp:558`）、
  `TextPlugin::flush`（checkpoint / close 路径，`flush_building()`）、或 `seal_ram_budget_bytes > 0` 时超预算。
  自动 checkpoint 也是按 `auto_checkpoint_min_docs = 65536` 篇触发（`include/bitcask/cask.hpp:104`）。
- `seal_ram_budget_bytes`（S30-P2）**缺省 0 = 关**，而且 **C API 没开放**，C 调用方只能拿 0。
- `flush_index` 只等 LSN 应用、让文档可见，不封口。
- 所以 64K 篇以内，句柄打开期间写入的每篇文档的倒排都留在堆上；n-gram 下堆占用约为输入字节的 10 倍，
  带正文的文档更大，64K 篇的上界可以到 GB 级。
- 另一处放大：S45-4 起每个索引分片一个 building 段，预算和 64K 篇阈值都是**按段**判的，
  常驻上界 ≈ 预算 × 分片数。

## 修复（S92）

1. `TextPluginConfig::seal_ram_budget_bytes` / `SearchLayerConfig::seal_ram_budget_bytes` 缺省由 0 改为
   `TextPluginConfig::kDefaultSealRamBudget = 16 MiB`（近似记账，`SealedSegment::approx_ram_bytes`）。0 仍可显式关闭。
2. 预算改为**整个插件合计**：每段封口线 = 预算 / 分片数（`TextPlugin::building_needs_seal`）。
3. C API：`bitcask_open_tuning_t` 尾部追加 `size_t seal_ram_budget_bytes`（`struct_size` 前缀纪律，
   旧调用方取缺省）；`bitcask_open_tuning_init` 填 16 MiB。

封口走既有的 `flush_building_slot`（v2 段：流式落盘 + mmap 换入，堆副本释放），与 64K 篇阈值封口是同一条路径；
段数增多由 checkpoint 静止点的 tiered merge（`merge_fan_in = 8`）收敛。

## 修后

同一负载（strake 不改代码，`bitcask_open` 拿到新缺省）：

```text
n=10000      17.6 MB
n=50000      34.0 MB      ← 152.7 → 34.0；RssAnon 171 → 63 MB
close         1.5 MB
重开         20.0 MB
```

20 万篇时 RssAnon 141 MB（重开 108 MB），在建段部分封顶在预算附近，其余是随文档数线性的常驻定位表。

## 回归测试

- `tests/checkpoint_recovery_test.cpp` `SealBudgetTest.*`：缺省开、缺省配置写 2.5 倍预算后不 checkpoint 也已封口、
  预算按插件合计（4 分片下按段计时失败：未封口 249 篇 × 2183 B > 预算）、0 = 关。
- `tests/c_api_test.c` `test_open_tuning_seal_budget`：init 缺省值、旧 `struct_size` 忽略新格、小预算 close 前就有
  `seg-*.seg`、0 = 关时 close 前没有。
- `tests/shard_segment_merge_test.cpp`：这份验的是 checkpoint 路径的分片段打包（S45-7），要求写入期不就地封口——
  缺省开预算后 `GroupsAreCappedAtSealThreshold`（8.2 万篇）在写入期就封出了一堆段，改为在 `text_opts()` 里显式设 0。
- 全量 ctest：1102 条，修 shard 用例前唯一失败就是上面那条，修后全过。
