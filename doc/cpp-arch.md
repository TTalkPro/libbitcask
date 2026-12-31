# C++ 架构

本文是 libbitcask 源码的地图：有哪些模块、各文件做什么、CMake target 怎样依赖，以及
打开、写、读、合并、恢复几条流程的主线。

相关文档：一页总览见 [`architecture-zh.md`](architecture-zh.md)；写入细节见
[`put-flow-zh.md`](put-flow-zh.md)；线程与锁见 [`concurrency-zh.md`](concurrency-zh.md)；
盘上字节见 [`format-zh.md`](format-zh.md)；接口用法见 [`api-cpp.md`](api-cpp.md) 与
[`api-c.md`](api-c.md)；编译见 [`build-zh.md`](build-zh.md)。

## 1. 分层与依赖

上层依赖下层，同一层尽量互不依赖：

```
c_api                       bitcask_shared
  └─ cask                   bitcask_cask
       ├─ merge             bitcask_merge
       ├─ hybrid            bitcask_hybrid
       │    ├─ text_plugin     bitcask_text_plugin ── docmap、bm25、text
       │    └─ vector_plugin   bitcask_vector_plugin ── vector
       └─ index_authority   bitcask_index_authority
            └─ fileops      bitcask_fileops
                 └─ format  bitcask_format
                      ├─ io    bitcask_io
                      └─ simd  bitcask_simd
```

`plugin_api.hpp` 是存储层与检索层之间的接口。合并模块只依赖它，不依赖任何具体插件。

目录名与内容不完全对应的一处：`src/keydir/` 是沿用下来的名字，现在放的是文档映射和
线程数设置；key 索引在 `src/fileops/` 的 `oki_*` 与 `index_authority`。

## 2. 头文件

位于 `include/bitcask/`。

### 2.1 门面

| 头文件 | 内容 |
|---|---|
| `cask.hpp` | `Cask`、`CaskOptions`、`CaskError` / `CaskFault`、`CaskIter`、`CaskRangeIter`、`DocInput`、批量与 `compact` 相关类型 |
| `txn.hpp` | `TxnCask`：多键原子提交，内部是一次 `put_batch_atomic` |
| `searcher.hpp` | `text::Searcher`、`vec::Searcher`、`search::CaskHybridSearcher` |
| `query.hpp` | 查询语法树与解析 |
| `migrate.hpp` | 旧纪元目录的离线迁移 |

### 2.2 格式与文件

| 头文件 | 内容 |
|---|---|
| `format.hpp` | 盘上格式常量：记录头、记录类型、DocValue 标志、长度上限 |
| `codec.hpp` | 记录与 DocValue 的编解码、CRC |
| `byte_order.hpp`、`vbyte.hpp` | 小端读写；变长整数 |
| `hw_crc32.hpp` | 硬件 CRC32 派发 |
| `data_file.hpp` | `DataFile`：追加写、随机读、只读映射、同步 |
| `io.hpp` | `PosixFile`、`MappedFile` 与 `IoError`；Windows 用同一接口 |
| `file_lock.hpp` | `FileLock`：锁文件的创建、陈旧判断与释放 |
| `meta_file.hpp` | `bitcask.meta`：版本门禁、向量与分析器配置 |
| `field_schema.hpp` | 字段名与 id 的对照（`field.schema`） |
| `meta_codec.hpp`、`meta_filter.hpp` | 文档 meta 的编解码；按 meta 过滤 |

### 2.3 key 索引

| 头文件 | 内容 |
|---|---|
| `index_authority.hpp` | `oki::IndexAuthority`：ord 与文件号分配、文件统计、写入登记 |
| `index_registry.hpp` | `oki::IndexRegistry`：同进程内按目录共享权威与索引线程 |
| `oki_state.hpp` | `OkiState`：memdelta、冻结段、run 集合与读视图 |
| `oki_run.hpp` | run 文件与 manifest 的读写 |
| `oki_merge_cursor.hpp` | 多个 run 与 memdelta 的有序归并，遍历与合并共用 |

### 2.4 文档映射与索引调度

| 头文件 | 内容 |
|---|---|
| `index.hpp` | 文档映射：ord 与外部 key、存活状态、meta |
| `doc_table.hpp` | 查询侧使用的只读接口 |
| `docmap_ckpt.hpp` | 文档映射的快照文件 |
| `seq_shard_table.hpp`、`epoch_reclaim.hpp`、`row_chunks.hpp` | 并发读用的哈希表、延迟回收与追加式行数组 |
| `live_checker.hpp` | 查询时滤掉已失效的 ord |
| `thread_pool.hpp` | `IndexPool`：分片线程、串行道与维护线程 |
| `index_dispatch.hpp` | `IndexDispatcher`：把任务应用到文档映射与各插件 |
| `lsn_tracker.hpp` | 连续完成水位，供读屏障使用 |
| `thread_limits.hpp` | 进程级线程数上限 |

### 2.5 插件与快照

| 头文件 | 内容 |
|---|---|
| `plugin_api.hpp` | `CaskPlugin`、写入与恢复事件、宿主接口 |
| `vector_engine_plugin.hpp` | 三种向量引擎共同的接口 |
| `text_plugin.hpp`、`text_plugin_config.hpp` | 全文插件及其配置 |
| `vector_plugin.hpp`、`vector_plugin_config.hpp` | HNSW 插件及向量配置 |
| `ivf_plugin.hpp`、`diskann_plugin.hpp` | 两种磁盘向量引擎的插件 |
| `hybrid_searcher.hpp` | 全文与向量结果的 RRF 融合 |
| `search_config.hpp`、`search_types.hpp` | 检索配置汇总；结果与错误类型 |
| `index_manifest.hpp` | `index.manifest`：各组件快照的统一提交点 |
| `component_ckpt.hpp`、`ckpt_chain.hpp`、`search_checkpoint.hpp` | 组件快照的共用类型、增量链与分段容器 |
| `vector_delta_log.hpp` | 向量插入日志，用于增量快照 |

### 2.6 全文检索

| 头文件 | 内容 |
|---|---|
| `inverted.hpp` | 内存倒排与查询 |
| `segment.hpp`、`segment_v2.hpp` | 封口段；可映射的段文件格式 |
| `segment_set.hpp`、`segment_query.hpp`、`segment_merge.hpp` | 段集合；跨段查询与归并；多段合并 |
| `term_index.hpp`、`term_snapshot_cache.hpp` | 段内单字段倒排的查询接口；查询线程的词项快照缓存 |
| `field_doc_lens.hpp` | 每段每字段的文档词数 |
| `index_ids.hpp` | 索引内部使用的编号类型 |
| `bm25_params.hpp`、`bm25_kernels.hpp` | BM25 参数；打分内核 |
| `intersect.hpp` | 升序数组求交 |
| `search_cache.hpp`、`search_arena.hpp` | 查询结果缓存；批量查询的线程域 |
| `highlighter.hpp` | 命中片段高亮 |

### 2.7 文本处理

| 头文件 | 内容 |
|---|---|
| `analyzer.hpp` | 分析器接口与工厂 |
| `ngram_analyzer.hpp`、`jieba_analyzer.hpp`、`whitespace_analyzer.hpp`、`stemming_analyzer.hpp` | 四种分析器 |
| `porter_stemmer.hpp`、`cjk_detect.hpp` | 英文词干；中日韩字符判断 |
| `synonym_map.hpp`、`fuzzy_matcher.hpp`、`myers.hpp`、`wildcard_matcher.hpp` | 同义词、模糊匹配、位并行编辑距离、通配符 |
| `text_encoding.hpp`、`text_utils.hpp` | 其他编码转 UTF-8；文本工具 |
| `string_hash.hpp` | 支持 `string_view` 查找的字符串哈希 |

### 2.8 向量

| 头文件 | 内容 |
|---|---|
| `hnsw.hpp` | HNSW 图：内存邻接、量化与向量文件 |
| `ivf_rq.hpp` | IVF-RaBitQ 段 |
| `diskann.hpp` | Vamana 磁盘图段 |

### 2.9 合并

| 头文件 | 内容 |
|---|---|
| `merge_policy.hpp` | 选哪些文件合并，只计算、不做 I/O |
| `merger.hpp` | 执行合并 |

### 2.10 `detail/`

实现细节，不属于稳定接口。

| 头文件 | 内容 |
|---|---|
| `scanner.hpp`、`committed_fold.hpp` | 扫描目录里的 data 文件；顺序读记录，只放行已提交的 |
| `chunked_reader.hpp`、`stream_cursor.hpp` | 分块读；打开库时的流式读取 |
| `file_fault.hpp`、`file_util.hpp`、`path_utf8.hpp` | 文件错误类型；文件工具；UTF-8 路径转换 |
| `oki_compaction_policy.hpp` | run 分级归并的选择规则 |
| `sealed_segment_vector_plugin.hpp`、`vector_key_loc.hpp` | 两种磁盘向量引擎的公共基类；向量 key 定位表 |
| `int8_kernels.hpp`、`cpu_features.hpp`、`cpu_relax.hpp` | int8 距离内核；CPU 特性检测；自旋提示与预取 |
| `atomic_shared_ptr.hpp`、`snapshot_cell.hpp`、`seq_gate.hpp` | 原子共享指针；不可变快照发布；序号校验读 |
| `tbb_isolate.hpp`、`thread_local_buffer.hpp` | 并行任务隔离；线程局部缓冲 |
| `icu_util.hpp`、`inert_table.hpp`、`stop_words.hpp` | ICU 接入；规范化免处理区间表（构建期生成，在构建树 `generated/include/bitcask/detail/`，源码树里没有）；默认停用词 |

## 3. 源文件

位于 `src/`。

| 目录 | 文件 | 说明 |
|---|---|---|
| `cask/` | `cask.cpp` | 打开、关闭、写入、读取、合并收尾、checkpoint、`compact` |
| | `cask_iter.cpp`、`cask_range_iter.cpp` | 全表遍历与有序区间遍历 |
| | `cask_search.cpp`、`cask_recovery.cpp` | 检索接口；恢复 |
| | `txn.cpp`、`meta_file.cpp` | 多键提交；`bitcask.meta` |
| | `legacy_ckpt.cpp`、`legacy_ckpt.hpp` | 只读旧的单文件检索快照，用于一次性迁移 |
| | `cask_internal.hpp` | 上述文件共用的内部常量与函数 |
| `fileops/` | `codec.cpp`、`data_file.cpp`、`scanner.cpp`、`committed_fold.cpp` | 编解码与 data 文件 |
| | `oki_run.cpp`、`oki_state.cpp`、`oki_merge_cursor.cpp`、`oki_compaction_policy.cpp` | 有序 key 索引 |
| | `index_authority.cpp`、`index_registry.cpp` | 索引权威与进程内共享 |
| | `migrate.cpp` | 离线迁移 |
| `io/` | `posix_file.cpp`、`win32_file.cpp` | 按平台二选一 |
| `lock/` | `file_lock.cpp` | 锁文件 |
| `keydir/` | `index.cpp`、`docmap_ckpt.cpp`、`thread_limits.cpp` | 文档映射、其快照、线程数设置 |
| `merge/` | `merge_policy.cpp`、`merger.cpp` | 策略与执行 |
| `bm25/` | `inverted.cpp`、`query_parser.cpp`、`segment_v2.cpp`、`intersect.cpp` | 倒排、查询解析、段文件、求交 |
| | `bm25_kernels_avx2.cpp`、`bm25_kernels_avx512.cpp`、`bm25_kernels_neon.cpp` | 打分内核 |
| | `intersect_kernels_avx2.cpp`、`intersect_kernels_avx512.cpp` | 求交内核 |
| | `bm25_search_impl.hpp`、`intersect_kernels.hpp` | 内部头 |
| `text/` | `analyzer.cpp`、`jieba_analyzer.cpp`、`text_encoding.cpp` | 分析器与转码 |
| `vector/` | `hnsw.cpp`、`ivf_rq.cpp`、`diskann.cpp` | 三种向量结构 |
| | `hnsw_kernels_avx2.cpp`、`hnsw_kernels_avx512.cpp`、`hnsw_kernels_neon.cpp` | 浮点距离内核 |
| | `int8_kernels_avx2.cpp`、`int8_kernels_vnni.cpp`、`int8_kernels_vnni512.cpp`、`int8_kernels_neon.cpp`、`int8_kernels_dotprod.cpp` | int8 距离内核 |
| | `hnsw_kernels.hpp`、`vec_disk_internal.hpp` | 内部头 |
| `search/` | `text_plugin.cpp`、`search_cache.cpp`、`search_arena.cpp`、`highlighter.cpp` | 全文插件及配套 |
| | `vector_plugin.cpp`、`ivf_plugin.cpp`、`diskann_plugin.cpp` | 三种向量插件 |
| | `vector_plugin_kernels_avx2.cpp`、`vector_plugin_kernels_avx512.cpp`、`vector_plugin_kernels_neon.cpp`、`vector_plugin_kernels.hpp` | 向量插件内核 |
| | `hybrid_searcher.cpp` | 结果融合 |
| `simd/` | `cpu_features.cpp`、`crc32_sse42.cpp`、`crc32_armv8.cpp` | CPU 检测与 CRC32 |

### C API

位于 `c_api/`。

| 文件 | 内容 |
|---|---|
| `bitcask_c.h` | 聚合头，包含下面三个 |
| `bitcask_kv.h`、`bitcask_kv.cpp` | 打开、读写、遍历、合并、状态 |
| `bitcask_text.h`、`bitcask_text.cpp` | 全文检索 |
| `bitcask_vec.h`、`bitcask_vec.cpp` | 向量与混合检索 |
| `internal.h` | 参数检查、错误转换、异常隔离、进程级 `IndexRegistry` |
| `bitcask_version.h.in` | 版本头模板 |

## 4. CMake target

以 [`CMakeLists.txt`](../CMakeLists.txt) 为准。表中略去各库都有的警告与 sanitizer 设置。

| target | 类型 | 源文件 | 主要依赖 |
|---|---|---|---|
| `bitcask_warnings`、`bitcask_sanitizers` | INTERFACE | 无 | 编译选项 |
| `bitcask_zlib` | 静态库 | `third_party/zlib` | 仅 `BITCASK_BUNDLED_ZLIB=ON` 时存在 |
| `bitcask_simd` | 静态库 | `simd/` | zlib |
| `bitcask_io` | 静态库 | `io/` 之一、`lock/` | 无 |
| `bitcask_format` | 静态库 | `fileops/codec.cpp` | io、simd、zlib |
| `bitcask_fileops` | 静态库 | data 文件、OKI、扫描、迁移 | format、io |
| `bitcask_index_authority` | 静态库 | `index_authority.cpp`、`index_registry.cpp`、`thread_limits.cpp` | fileops、io、unordered_dense、TBB |
| `bitcask_docmap`（别名 `bitcask_index`） | 静态库 | `keydir/index.cpp`、`docmap_ckpt.cpp` | text、format、unordered_dense |
| `bitcask_plugin_api` | INTERFACE | 仅头文件 | 无 |
| `bitcask_bm25` | 静态库 | `bm25/` | format、io、TBB |
| `bitcask_text` | 静态库 | `text/` | ICU、cppjieba、io |
| `bitcask_vector` | 静态库 | `vector/` | format、io、TBB |
| `bitcask_text_plugin` | 静态库 | 全文插件、缓存、线程域、高亮 | docmap、bm25、text、plugin_api、index_authority、TBB |
| `bitcask_vector_plugin` | 静态库 | 三种向量插件与内核 | vector、format、plugin_api |
| `bitcask_hybrid` | 静态库 | `hybrid_searcher.cpp` | text_plugin、vector_plugin |
| `bitcask_merge` | 静态库 | `merge/` | index_authority、fileops、io、format、plugin_api |
| `bitcask_cask` | 静态库 | `cask/` | index_authority、fileops、io、format、merge、hybrid、TBB |
| `bitcask_shared`（别名 `Bitcask::shared`） | 动态库 | `c_api/` 三个 `.cpp` | cask；输出名 `bitcask`，SOVERSION 为主版本号 |
| `bitcask_static` | 静态库 | 合并 `bitcask_simd` 到 `bitcask_cask` 的 14 个静态库 | 给 C++ 调用方，**不含 C API** |

可执行文件与辅助 target：

| target | 用途 |
|---|---|
| `bitcask_migrate`、`migrate_le`、`vec_engine_migrate` | 离线迁移工具；第二个是保留的旧入口 |
| `gen_inert_table`、`generate_inert_table` | 编译期生成 `detail/inert_table.hpp`（输出到 `<构建目录>/generated/include/`，经 `bitcask_text` / `bitcask_static` 的包含路径传给使用方；安装时装进 `include/bitcask/detail/`） |
| `check` | 用 ctest 并行运行测试 |
| `bitcask_bench`、`bitcask_oki_compaction_bench` | 基准测试，需 `BITCASK_BUILD_BENCHMARKS=ON` |
| `bitcask_torture` | 压力与强杀测试，手工运行 |

常用选项：

| 选项 | 默认 | 作用 |
|---|---|---|
| `BUILD_TESTING` | CTest 默认 | 编译测试 |
| `BITCASK_BUILD_BENCHMARKS` | OFF | 编译基准 |
| `BITCASK_LTO` | ON | Release 做链接期优化；sanitizer 构建自动关闭 |
| `BITCASK_NATIVE` | OFF | 按本机 CPU 编译，产物不可移植 |
| `BITCASK_WERROR` | OFF | 本项目代码的警告视为错误 |
| `BITCASK_SANITIZE` | 空 | 选择 sanitizer |
| `BITCASK_PCH` | 视平台 | 预编译头 |
| `BITCASK_BUNDLED_ZLIB` | 仅 Windows 为 ON | 使用自带 zlib |
| `BITCASK_TBB_PROVIDER` | `auto` | oneTBB 来源：`auto`、`system`、`bundled`、`prefix` |
| `BITCASK_ICU_PROVIDER` | macOS 为 `vendored`，其余 `auto` | ICU 来源：`auto`、`system`、`vendored` |

带指令集后缀的源文件由 `bitcask_simd_tu` 单独设置编译标志，运行时检测 CPU 后才调用，
因此同一个库可在没有这些指令的机器上运行。

## 5. 目录里的文件

| 文件 | 内容 | 能否重建 |
|---|---|---|
| `<id>.bitcask.data` | 全部记录 | **不能**，记录的唯一持久来源 |
| `bitcask.meta` | 格式版本与建库配置 | 不能 |
| `field.schema` | 字段名对照 | 不能 |
| `kv.oki.manifest`、`kv.oki.seg-*` | key 索引清单与 run | 能 |
| `index.manifest` | 检索组件快照的提交点 | 能 |
| `docmap.ckpt`、`bm25.ckpt`、`segments.manifest` 及段文件 | 文档映射与全文索引 | 能 |
| `vec.*`、`ivf.*`、`diskann.*` | 所选向量引擎的快照 | 能 |
| `bitcask.write.lock`、`bitcask.merge.lock` | 锁文件 | 不适用 |

新库的 meta 版本是 5；首次用原子批时升到 6，首次写字符串数组 meta 时升到 7，使不认识
新格式的旧版本拒绝打开。旧版留下的 `.hint` 文件已不再使用，可写打开时会删除。

## 6. 主要流程

### 6.1 打开

`Cask::open`（`src/cask/cask.cpp`）：

1. 建目录，读 `field.schema`。
2. 按模式取锁：`read_write` 取写锁，`merge_only` 取合并锁，只读不取锁。
3. 读 `bitcask.meta` 并核对版本与配置；新库则创建。向量维度、分析器等与建库时不符会
   报错。
4. 检索库创建文档映射、全文插件、所选向量插件和融合器。
5. 从 `IndexRegistry` 取这个目录的索引权威。进程内首次打开时执行恢复，否则共用已有的。
6. 检索库登记到共用的索引线程。后台落段线程等第一次需要时才启动。

活跃 data 文件到第一次写入才创建。C API 的所有句柄共用一个进程级 `IndexRegistry`。

### 6.2 写入

编码在锁外完成，记录交给组提交；leader 持写锁，合并写出、登记 OKI，然后各线程在锁外
提交索引任务。落盘时机由配置决定，撞上并发合并领号会自动换文件重试。完整过程、错误
含义以及批量写和原子批的差别见 [`put-flow-zh.md`](put-flow-zh.md)。

### 6.3 读取

`Cask::get` 与返回视图的变体走同一条路径：

1. `OkiState` 按从新到旧的顺序查 memdelta、冻结段、各个 run；run 有布隆过滤器和块缓存。
2. 得到文件号、偏移与 ord，从句柄缓存取文件（近似 LRU 淘汰）。
3. 能用只读映射就直接引用，否则 `pread`。
4. 核对 CRC、key 与 ord，再判断墓碑与过期。

读的过程中合并可能搬走记录：文件已不在时重新查一次位置再读。

遍历（`CaskIter`、`CaskRangeIter`）在开始时取一份读视图，之后的写入不可见。区间遍历按
key 的字节序输出，可开预取。

### 6.4 检索

1. 等已提交的索引任务应用完，保证读到自己的写入。
2. 全文：分析查询词，在内存段与封口段上查询后归并；用 WAND 跳过不可能进入前 K 的文档。
3. 向量：查所选引擎。两者都有时由 `HybridSearcher` 用 RRF 融合。
4. 用文档映射滤掉已删除或已覆盖的结果，按需做 meta 过滤与高亮。

批量查询在共享的线程域里并行。

### 6.5 合并

`Cask::needs_merge` 按文件统计选文件，`Cask::merge` 执行（`src/merge/merger.cpp`）：

1. 按 key 序走一遍索引读视图，找出选中文件里仍有效的记录。
2. 校验后复制到新文件，保留仍有必要的墓碑。
3. 新文件同步后，逐条核对并改索引指向；这期间被改写的 key 不动。
4. 检索库保存相应快照，再提交 OKI manifest。
5. manifest 提交成功后，输入文件进入待删队列，由之后的合并、checkpoint 或关闭删除。

合并期间可以继续读写。`Cask::compact` 把封口、合并、清理检索段与向量、checkpoint 和
删旧文件合成一次调用。策略与参数见 [`merge-policy-zh.md`](merge-policy-zh.md)。

### 6.6 恢复

代码在 `src/cask/cask_recovery.cpp`：

1. 扫描目录，读 OKI manifest。
2. manifest 完整时直接采用，再从各文件记录的水位之后重放。
3. manifest 缺失、损坏或与文件对不上时，扫描 data 文件重建 key 索引。
4. 可写打开时截掉未封口文件末尾的残缺记录。封口文件里的坏区只跳过，不截断。
5. 检索库载入各组件快照，把快照之后的写入重新交给索引线程；快照不可用就从 data 重建。

原子批在重放时按批头判断是否完整，不完整的整批忽略。

### 6.7 checkpoint 与关闭

`Cask::checkpoint` 保存检索组件快照与 OKI；检索库写入足够多后也会自动保存。它只影响
下次打开的速度，不影响数据是否正确。

`Cask::close` 依次等在途写结束、停止后台落段、同步活跃文件、等索引任务完成、保存
快照，最后释放锁。

## 7. 线程一览

| 线程 | 数量 | 作用 |
|---|---|---|
| 索引分片线程 | 默认取 CPU 数，至少 2 | 分词、写倒排、更新文档映射 |
| 索引串行道 | 1 | 向量插入 |
| 索引维护线程 | 1 | 检索快照、段与向量回收 |
| OKI 后台线程 | 每个索引权威至多 1，首次需要时启动 | memdelta 落段、run 归并 |
| 批量查询线程域 | 由 TBB 调度 | 批量查询 |

前三项由同一 `IndexRegistry` 下的检索库共用。锁的顺序、可见性与多进程规则见
[`concurrency-zh.md`](concurrency-zh.md)。

## 8. 错误处理

库内用 `std::expected` 返回错误，门面层的类型是 `CaskFault`：一个 `CaskError`、系统
错误号和说明文字。

| 分类 | `CaskError` |
|---|---|
| 参数与状态 | `kInvalidOption`、`kKeyTooLarge`、`kValueTooLarge`、`kReadOnly`、`kClosed` |
| 正常结果 | `kNotFound`、`kConditionFailed` |
| 冲突 | `kWriteLocked`、`kAlreadyExists` |
| 配置不符 | `kNoIndex`、`kModeMismatch`、`kAnalyzerMismatch` |
| I/O 与损坏 | `kIo`、`kBadCrc`、`kIndexCorrupt`、`kIndexRebuildFailed` |

C API 把它们转成 `bitcask_error_t`，C++ 异常也在边界处转换。

## 9. 测试、基准与工具

- `tests/`：GoogleTest 用例，每个 `*_test.cpp` 基本对应一个可执行文件；`c_api_test.c`
  用纯 C 编译，检查 C 头可用。`support/` 是共用夹具，`cmake/` 是 TBB 来源检查脚本。
- `tests/stress/bitcask_torture.cpp`：只走 C API 的并发压力与强杀重开测试，不进 ctest。
- `bench/`：缓存、查询裁剪、分析器、读写、CRC32、HNSW、索引线程池、倒排、合并、区间
  遍历、段格式、OKI 归并等基准。
- `tools/`：`bitcask_migrate` 有 `be2le`、`tstamp64`、`hintord` 三种迁移；
  `vec_engine_migrate` 切换向量引擎，下次打开时重建向量索引。迁移说明见
  [`migrate-le.md`](migrate-le.md)。
