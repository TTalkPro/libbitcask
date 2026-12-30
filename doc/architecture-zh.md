# 架构概览

> 从 README 拆出。[← 返回 README](../README.md)

本文只讲分层、关键设计点和目录结构。逐文件清单、CMake target 表和各条流程见
[`cpp-arch.md`](cpp-arch.md)；一次写入的完整路径见 [`put-flow-zh.md`](put-flow-zh.md)；
线程、锁和多进程语义见 [`concurrency-zh.md`](concurrency-zh.md)；盘上字节见
[`format-zh.md`](format-zh.md)。

## 分层

```
┌──────────────────────────────────────────────────────────────────┐
│ C API            c_api/：bitcask_kv / bitcask_text / bitcask_vec │
│                  不透明句柄 + slice + fault，异常不出边界        │
└───────────────────────────────┬──────────────────────────────────┘
┌───────────────────────────────▼──────────────────────────────────┐
│ 查询门面         searcher.hpp：text::Searcher / vec::Searcher /  │
│                  search::CaskHybridSearcher（C++ 调用方可直接用）│
└───────────────────────────────┬──────────────────────────────────┘
┌───────────────────────────────▼──────────────────────────────────┐
│ Cask             cask.hpp：读写、遍历、merge、checkpoint、恢复   │
│                  txn.hpp：TxnCask（多键原子提交）                │
└───────┬───────────────────────┬──────────────────────────┬───────┘
┌───────▼────────┐  ┌───────────▼───────────┐  ┌───────────▼───────┐
│ 索引权威       │  │ 检索插件              │  │ 合并              │
│ IndexAuthority │  │ TextPlugin（bm25）    │  │ 选文件策略        │
│ OkiState       │  │ VectorPlugin（HNSW /  │  │ Merger            │
│ IndexRegistry  │  │  IVF-RaBitQ / DiskANN)│  │                   │
│                │  │ HybridSearcher        │  │                   │
│                │  │ DocMap、IndexPool     │  │                   │
└───────┬────────┘  └───────────┬───────────┘  └───────────┬───────┘
┌───────▼───────────────────────▼──────────────────────────▼───────┐
│ 存储与平台       codec / DataFile / OKI run / FileLock /         │
│                  PosixFile（POSIX 与 Win32 各一份实现）/ SIMD    │
└──────────────────────────────────────────────────────────────────┘
```

## 关键设计点

- **data 文件是唯一的持久真相**。`<id>.bitcask.data` 只追加；key 索引、
  全文、向量、文档映射都是派生数据，丢了或坏了可以从 data 文件重建。另有两个小文件
  `bitcask.meta`（版本与建库配置）和 `field.schema`（字段名对照）也必须保留。
- **有序 key 索引（OKI）是查找权威**。最近的写入在内存增量 memdelta 里，攒够后落成
  有序的 run 文件，由 manifest 记录当前有哪些 run；run 在后台分级归并。全部 key 不必
  常驻内存。
- **一把写锁，写入合并**。同一个 `Cask` 的写入按序进行；并发 `put` 由其中一个线程
  代写，一次系统调用写多条。
- **落盘由调用方选**。默认只写到页缓存；`o_sync`、`sync_every_n` 或 `Cask::sync()`
  决定何时真正落盘。macOS 上用 `F_FULLFSYNC`。
- **两种锁文件**。`bitcask.write.lock` 保证一个目录只有一个写进程，
  `bitcask.merge.lock` 保证只有一个 `merge_only` 旁车进程；两者互不排斥，合并可以和
  写入同时进行。
- **异步索引，按 key 分片**。检索库的写入在 data 与 OKI 登记完成后，把索引任务交给
  `IndexPool`：同一个 key 固定进同一分片、按序应用，不同分片并行；向量插入走单独的
  串行道。队列有界，满了写入方等待。查询前先等已提交的任务应用完，所以能读到自己
  的写入。纯 KV 库没有这一步。
- **线程数与库数无关**。打开的库通过 `IndexRegistry` 共用一组索引线程；
  `bitcask_set_thread_limits` 可以限制进程级线程数。
- **检索是插件**。`plugin_api.hpp` 的 `CaskPlugin` 是存储层与索引层之间的接口，写入、
  恢复、合并、checkpoint 都经它通知；内建全文与向量两个插件。
- **向量引擎建库时选定**，记在 `bitcask.meta`：`hnsw`（内存图）、`ivfrq`（IVF-RaBitQ
  磁盘段）、`diskann`（Vamana 磁盘图）。换引擎用离线工具 `vec_engine_migrate`，选型见
  [`vector-dual-engine-selection-zh.md`](vector-dual-engine-selection-zh.md)。
- **原子批**。`put_batch_atomic` 的一批记录要么全部生效、要么全部不生效，崩溃重开后
  也是如此，还可带前置条件；`TxnCask` 是它的薄封装。
- **合并是逐条搬迁**。先写好新文件并落盘，再按条核对后改索引指向；搬迁期间被改写或
  删除的 key 保持新状态。旧文件延后删除。
- **崩溃后重开**。截掉未封口文件的残尾，从索引水位之后重放；快照不可用时扫描全部
  data 文件重建。
- **格式只用小端、64 位时间戳**。旧纪元的目录会被拒绝打开并提示用 `bitcask_migrate`
  离线迁移，见 [`migrate-le.md`](migrate-le.md)。
- **SIMD 运行时派发**。x86（AVX2 / AVX-512 / VNNI）与 ARM（NEON / dotprod）内核各自
  单独编译，运行时按 CPU 选择，没有时走标量实现。

## 目录结构

```
.
├── include/bitcask/   # C++ 头文件；detail/ 是实现细节
├── c_api/             # C ABI：kv / text / vec 三组，bitcask_c.h 是聚合头
├── src/               # 实现：cask fileops io lock keydir merge
│                      #       bm25 search text vector simd
├── tests/             # GoogleTest 单元与集成测试（约 90 个可执行文件）+ C API 冒烟测试
│   └── stress/        # bitcask_torture：并发压力 + 强杀重开，手工运行，不进 ctest
├── bench/             # Google Benchmark：读写、合并、倒排、向量、OKI 归并等
├── tools/             # bitcask_migrate、migrate_le、vec_engine_migrate、gen_inert_table
├── cmake/             # ICU 与 sanitizer 模块、导出符号表、tsan.supp
├── scripts/           # 源码检查脚本、Windows 编译环境脚本
├── doc/               # 架构、格式、API 参考与专题文档（索引见 doc/README.md）
├── designs/           # 较新的设计稿：ARM64 SIMD、原子批读可见性、索引管线去顺序化、
│                      #   meta 多值、OKI 分级归并、掉电故障注入、TBB 来源
├── docs/design/       # 早期设计稿与审查记录，内容可能与现状不符
├── feedbacks/         # 使用方反馈
└── third_party/       # 第三方依赖（git submodule，见 build-zh.md）
```

压力测试在编译测试时一并生成，用法：
`bitcask_torture <目录> [all|stress|crash] [--seconds N] [--rounds N] [--seed N]`。

编译方法见 [`build-zh.md`](build-zh.md)，全部文档的索引见 [`README.md`](README.md)。
