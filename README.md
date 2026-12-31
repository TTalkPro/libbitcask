# libbitcask

[![CI](https://github.com/TTalkPro/libbitcask/actions/workflows/ci.yml/badge.svg)](https://github.com/TTalkPro/libbitcask/actions/workflows/ci.yml)
[![Version](https://img.shields.io/badge/version-15.4.5-blue)](CHANGELOG.md)
[![C++23](https://img.shields.io/badge/C%2B%2B-23-00599C)](#环境要求)
[![Docs](https://img.shields.io/badge/docs-中文-green)](doc/README.md)
[![License](https://img.shields.io/badge/license-Apache--2.0-purple)](LICENSE)

libbitcask 是一个嵌入式存储与检索引擎：以 C++23 实现 Bitcask 追加日志 KV，并在同一个目录、同一份数据上提供
**BM25 全文检索**、**向量检索**和**混合检索**。它是一个库，不是服务——链接进你的进程，打开一个目录就能用。

对外有两套接口：稳定的 **C API**（`libbitcask.so` / `.dylib` / `bitcask.dll`，适合 Python、Rust、Go、Java、Erlang 等语言绑定），
以及功能更全的 **C++23 接口**（静态库）。支持 Linux、macOS、Windows 和 BSD。

> **请使用 15.4.5 或更新版本。** 15.4.2 修复了并发写入与合并 / 压缩、崩溃恢复中的一组数据正确性缺陷（所有平台都受影响）；
> 15.4.3 把检索库「在建段」的 RAM 预算缺省打开（16 MiB），写入期间堆上的倒排不再一直涨到关句柄为止；
> 15.4.4 让检索段数收敛（写入期就合并，盘上段数不再随写入线性涨）；
> 15.4.5 修了「干净关闭的库每次开库都在 open 内回存一整份 checkpoint」与 macOS 上布尔查询把汉字从中间切开——详见[更新日志](CHANGELOG.md)。

## 目录

- [文档](#文档)
- [安装](#安装)
  - [从源码构建](#从源码构建)
  - [接入你的工程](#接入你的工程)
- [快速开始](#快速开始)
  - [C](#c)
  - [C++](#c-1)
- [键值读写](#键值读写)
  - [批量写](#批量写)
  - [原子批](#原子批)
  - [条件写](#条件写)
  - [过期时间](#过期时间)
- [遍历与范围扫描](#遍历与范围扫描)
- [检索](#检索)
  - [全文检索](#全文检索)
  - [向量检索](#向量检索)
  - [混合检索](#混合检索)
  - [按元数据过滤](#按元数据过滤)
  - [选择分析器与向量引擎](#选择分析器与向量引擎)
- [持久化](#持久化)
- [压缩与空间回收](#压缩与空间回收)
- [备份](#备份)
- [并发](#并发)
- [错误处理](#错误处理)
- [日志](#日志)
- [常用选项](#常用选项)
- [性能](#性能)
- [命令行工具](#命令行工具)
- [测试](#测试)
- [平台支持](#平台支持)
- [版本与兼容性](#版本与兼容性)
- [环境要求](#环境要求)
- [许可证](#许可证)

## 文档

- [文档索引](doc/README.md)——全部文档的入口
- [功能一览](doc/features-zh.md)——每项能力对应的接口
- [C API 参考](doc/api-c.md) · [C++ API 参考](doc/api-cpp.md)
- [构建与安装](doc/build-zh.md)——依赖、各平台说明、CMake 选项
- [并发说明](doc/concurrency-zh.md)——线程安全、文件锁、可见性
- [合并与压缩](doc/merge-policy-zh.md)——空间什么时候回收
- [架构概览](doc/architecture-zh.md) · [磁盘格式](doc/format-zh.md)
- [更新日志](CHANGELOG.md)

## 安装

### 从源码构建

需要 C++23 编译器和 CMake 3.21 以上，见[环境要求](#环境要求)。

**Linux**（以 Debian / Ubuntu 为例）：

```bash
sudo apt install g++-14 cmake ninja-build zlib1g-dev libtbb-dev libicu-dev
git clone --recurse-submodules https://github.com/TTalkPro/libbitcask.git
cd libbitcask
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=gcc-14 -DCMAKE_CXX_COMPILER=g++-14
cmake --build build
sudo cmake --install build
```

**macOS**：zlib 用系统自带的，oneTBB 和 ICU 会一起编进库里，产物可以拷到别的机器用。

```bash
git -c submodule.third_party/icu.update=checkout submodule update --init --depth 1 third_party/icu
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

**Windows**：在 VS 2022 的 x64 开发者命令行里执行。

```bat
git submodule update --init --recursive
git -c submodule.third_party/icu.update=checkout submodule update --init --depth 1 third_party/icu
cmake --preset msvc-release
cmake --build build-msvc-release
```

ICU 子模块较大（约 380 MB），`--recurse-submodules` 会跳过它，所以要像上面那样单独拉。各依赖换来源的方法见
[构建与安装](doc/build-zh.md)。

### 接入你的工程

已经安装到系统时，直接链接动态库（只含 C API）：

```bash
cc app.c -lbitcask -o app
```

作为子目录并入 CMake 工程：

```cmake
add_subdirectory(third_party/libbitcask)

target_link_libraries(my_c_app   PRIVATE Bitcask::shared)   # C API，动态库
target_link_libraries(my_cpp_app PRIVATE bitcask_static)    # C++ 接口，静态库
target_compile_features(my_cpp_app PRIVATE cxx_std_23)      # C++ 接口的头文件需要 C++23
```

C++ 接口只能经静态库使用，并且要和你的程序用同一套编译器与运行库。跨编译器、跨语言或以 DLL 分发时请用 C API，
原因见 [C API 参考 §2.1](doc/api-c.md#21-为什么跨模块只能用-c-apiwindows)。

## 快速开始

### C

```c
#include <bitcask_c.h>
#include <stdio.h>

int main(void) {
    bitcask_options_t opts;
    bitcask_options_init(&opts);
    opts.read_write = 1;

    bitcask_t* db = NULL;
    bitcask_fault_t fault;
    if (bitcask_open("/tmp/bitcask-demo", &opts, &db, &fault) != BITCASK_OK) {
        fprintf(stderr, "open: %s\n", fault.detail);
        return 1;
    }

    bitcask_slice_t key = {"hello", 5}, value = {"world", 5};
    if (bitcask_put(db, key, value, 0, &fault) != BITCASK_OK) {
        fprintf(stderr, "put: %s\n", fault.detail);
    }

    bitcask_get_result_t* r = NULL;
    if (bitcask_get(db, key, &r, &fault) == BITCASK_OK) {
        printf("%.*s\n", (int)r->value.size, (const char*)r->value.data);
        bitcask_get_result_free(r);
    }

    bitcask_close(db);
    return 0;
}
```

键和值都是任意字节，用 `bitcask_slice_t`（指针 + 长度）传入。库分配的结果用对应的 `*_free` 释放。
后面的 C 片段都沿用这里的 `db` 和 `fault`。

### C++

```cpp
#include <bitcask/cask.hpp>
#include <cstdio>
#include <string_view>

// 键和值都是字节 span
std::span<const std::byte> bytes(std::string_view s) { return std::as_bytes(std::span(s)); }

int main() {
    bitcask::oki::IndexRegistry registry;  // 每个进程一个，须比所有 Cask 活得久
    auto db = bitcask::Cask::open("/tmp/bitcask-demo", {.read_write = true}, &registry);
    if (!db) {
        std::fprintf(stderr, "open: %s\n", db.error().detail.c_str());
        return 1;
    }

    if (auto r = (*db)->put(bytes("hello"), bytes("world")); !r) {
        std::fprintf(stderr, "put: %s\n", r.error().detail.c_str());
    }
    if (auto r = (*db)->get_owned(bytes("hello"))) {
        std::printf("%.*s\n", static_cast<int>(r->value.size()),
                    reinterpret_cast<const char*>(r->value.data()));
    }
    (*db)->close();
}
```

所有可能失败的调用都返回 `std::expected<T, CaskFault>`，不抛异常。`get` 返回零拷贝视图，`get_owned` 返回拷贝。

## 键值读写

读、写、删分别是 `bitcask_get`、`bitcask_put`、`bitcask_delete`。键最长 65535 字节，值最长接近 4 GiB。
`put` 与 `delete` 的 `tstamp` 参数传 0 表示用当前时间。

### 批量写

一批合成一次写入，比逐条 `put` 快得多。成功返回时整批可见；崩溃后可能只留下前面一部分。

```c
bitcask_kv_pair_t items[] = {
    {{"user:1", 6}, {"alice", 5}},
    {{"user:2", 6}, {"bob", 3}},
};
bitcask_put_batch(db, items, 2, 0, &fault);
```

### 原子批

要么全部生效，要么全不生效，崩溃后也一样；并发的读者不会看到只写了一半的批。批内可以同时写和删。

```c
bitcask_txn_op_t ops[] = {
    {0, {"balance:a", 9}, {"90", 2}},    // 0 = 写
    {0, {"balance:b", 9}, {"110", 3}},
    {1, {"pending:42", 10}, {NULL, 0}},  // 1 = 删
};
bitcask_put_batch_atomic(db, ops, 3, &fault);
```

原子批保证的是一次性可见，不是快照隔离：两次 `get` 之间仍可能插入另一个批。首次使用原子批会把目录的元数据格式
升到 v6，5.1.0 以前的版本打不开这样的目录。原理见[多键事务](doc/multikey-txn-zh.md)。

### 条件写

`bitcask_put_batch_atomic_cond` 让批内每一项带前置条件——“键不存在”或“键仍是我读到的那一版”，任何一条不成立则
整批不写，返回 `BITCASK_ERR_CONDITION_FAILED`。可以用它实现比较并交换（CAS）。用法见
[C API 参考 §10.3](doc/api-c.md#103-原子批与多键事务s34s35bitcask_put_batch_atomic--bitcask_txn_)。

### 过期时间

单条过期用 `bitcask_put_ex` 传入绝对时刻（unix 秒）；整库统一的存活时间用打开选项 `expiry_secs`。过期的键立即读不到，
空间在压缩时回收。

```c
#include <time.h>

bitcask_slice_t session = {"session:1", 9}, token = {"t0k3n", 5};
bitcask_put_ex(db, session, token, 0, (uint64_t)time(NULL) + 3600, &fault);
```

## 遍历与范围扫描

键按字典序建有索引，范围扫描的代价只和范围大小有关。`lo` 包含、`hi` 不包含，留空表示不限。

```c
bitcask_range_options_t ro;
bitcask_range_options_init(&ro);
ro.lo = (bitcask_slice_t){"user:", 5};
ro.hi = (bitcask_slice_t){"user;", 5};  // ';' 是 ':' 的下一个字符，即前缀 "user:" 的上界

bitcask_range_iter_t* it = NULL;
if (bitcask_range_iter_start(db, &ro, &it, &fault) == BITCASK_OK) {
    bitcask_range_entry_t e;
    int rc;
    while ((rc = bitcask_range_iter_next(it, &e, &fault)) == 1) {
        printf("%.*s = %.*s\n", (int)e.key.size, (const char*)e.key.data,
               (int)e.value.size, (const char*)e.value.data);
        bitcask_range_entry_free(&e);
    }
    if (rc < 0) fprintf(stderr, "range: %s\n", fault.detail);
    bitcask_range_iter_release(it);
}
```

| 需要 | 用 |
|---|---|
| 有序、按范围 | `bitcask_range_iter_*` / `Cask::make_range_iter` |
| 全表，不要求有序 | `bitcask_iter_*` / `Cask::make_iter` |
| 扫完即用、不保留，追求零分配 | `*_next_batch_view` |
| 多线程扫全表 | `bitcask_parallel_scan` / `Cask::parallel_scan` |

迭代器读的是创建那一刻的快照。同一个迭代器不能多线程共用。

## 检索

打开时设 `enable_search = 1` 并选一种分析器，就可以用 `bitcask_put_doc` 写入带正文、向量和元数据的文档。
文档本身也是一条键值记录，照样可以 `get`、删除和遍历。

```c
#include <bitcask_c.h>
#include <stdio.h>

int main(void) {
    bitcask_options_t opts;
    bitcask_options_init(&opts);
    opts.read_write = 1;
    opts.enable_search = 1;
    opts.analyzer_type = BITCASK_ANALYZER_NGRAM;
    opts.vector_dim = 4;
    opts.vector_metric = BITCASK_VECTOR_METRIC_COSINE;

    bitcask_t* db = NULL;
    bitcask_fault_t fault;
    if (bitcask_open("/tmp/bitcask-search-demo", &opts, &db, &fault) != BITCASK_OK) {
        fprintf(stderr, "open: %s\n", fault.detail);
        return 1;
    }

    const char* text = "北京今天天气晴朗";
    const float vec[4] = {0.1f, 0.9f, 0.2f, 0.4f};
    bitcask_slice_t key = {"doc:1", 5};
    bitcask_doc_input_t doc = {0};
    doc.text = (bitcask_slice_t){text, 24};  // UTF-8 字节数
    doc.vector = vec;
    doc.vector_len = 4;
    if (bitcask_put_doc(db, key, &doc, 0, &fault) != BITCASK_OK) {
        fprintf(stderr, "put_doc: %s\n", fault.detail);
    }

    bitcask_search_result_t* r = NULL;
    if (bitcask_search_hybrid(db, "北京 天气", vec, 4, 10, &r, &fault) == BITCASK_OK) {
        for (size_t i = 0; i < r->count; ++i) {
            printf("%s  %.4f\n", r->hits[i].key, r->hits[i].score);
        }
        bitcask_search_result_free(r);
    }
    bitcask_close(db);
    return 0;
}
```

索引在后台建立，但查询会先等调用前已完成的写入进入索引，所以同一个线程写完就能搜到。文本一律用 UTF-8；其他编码
先转码，见[文本编码](doc/text-encoding-zh.md)。

### 全文检索

BM25 打分，返回得分最高的 k 条。

| 查询 | C API | 示例 |
|---|---|---|
| 词袋 | `bitcask_search_text` | `北京 天气` |
| 短语 / 近邻 | `bitcask_search_phrase` / `bitcask_search_near` | 词按顺序相邻 / 在给定距离内 |
| 布尔 | `bitcask_bool_search` | `+必须 -排除 可选 "短语"` |
| 多字段 | `bitcask_search_fields` / `bitcask_search_fields_bm25f` | `title:rust^2 body:memory` |
| 模糊 / 通配符 | `bitcask_search_fuzzy` / `bitcask_search_wildcard` | 允许拼写误差 / `inter*` |
| 带高亮片段 | `bitcask_search_text_highlight` | |

多字段且长短悬殊（如标题和正文）时，建议用 `bitcask_search_fields_bm25f`，它不会过分抬高短字段。
同义词用打开选项 `synonym_file_path` 配置。

> **内存提示（15.4.3 起）**：新写的文档先进堆上的「在建段」，`bitcask_flush_index` 只让它们可见、不落盘。
> 缺省预算 16 MiB（全部索引分片合计），超了就地封口成盘上 mmap 段、把堆内存还回来——句柄开着时堆上的常驻量因此封顶在预算附近，
> 不再随写入量一路涨。预算越小盘上段越碎（查询要归并的段变多），由段合并收敛。
> 用 `bitcask_open_tuning_t::seal_ram_budget_bytes` 调（`0` = 关，回到 15.4.2 及以前的行为）。
>
> **段数提示（15.4.4 起）**：封口碎段的合并不再只等 checkpoint——每次封口后就在维护线程上合并到收敛
> （层宽 = `merge_fan_in` 倍，收敛态段数 ≤ (`merge_fan_in` − 1) × 层数），盘上段数与目录因此不再随写入量线性涨；
> 代价是合并写放大：每篇文档每升一层重写一次，写入耗时多 20%–26%。

### 向量检索

```c
bitcask_search_result_t* nearest = NULL;
float query[4] = {0.1f, 0.8f, 0.3f, 0.4f};
if (bitcask_search_vector(db, query, 4, 10, 0, &nearest, &fault) == BITCASK_OK) {  // 0 = 默认搜索宽度
    printf("命中 %zu 条\n", nearest->count);
    bitcask_search_result_free(nearest);
}
```

候选键已知时，用 `bitcask_vector_rank` 只在这些键里精确排序，不经过近似索引。

### 混合检索

`bitcask_search_hybrid` 同时做全文和向量检索，再用 RRF（倒数排名融合）合并两边的名次，不需要手工调两种分数的权重。

### 按元数据过滤

写文档时附上结构化元数据，检索时用条件树过滤。各检索函数都有带 `_filtered` 的版本。

```c
bitcask_meta_entry_t meta[1] = {0};
meta[0].key = "year";
meta[0].value.type = BITCASK_META_VALUE_INT64;
meta[0].value.i64 = 2026;

bitcask_slice_t blob = {0};
bitcask_meta_encode(meta, 1, &blob, &fault);
bitcask_doc_input_t with_meta = {0};
with_meta.text = (bitcask_slice_t){"hello search", 12};
with_meta.meta = blob;
bitcask_slice_t key2 = {"doc:2", 5};
bitcask_put_doc(db, key2, &with_meta, 0, &fault);
bitcask_meta_blob_free(&blob);

bitcask_meta_condition_t cond = {0};
cond.key = "year";
cond.op = BITCASK_META_OP_GTE;
cond.value.type = BITCASK_META_VALUE_INT64;
cond.value.i64 = 2025;
bitcask_meta_filter_t filter = {0};
filter.conditions = &cond;
filter.conditions_count = 1;

bitcask_search_result_t* recent = NULL;
if (bitcask_search_text_filtered(db, "hello", 10, &filter, &recent, &fault) == BITCASK_OK) {
    printf("命中 %zu 条\n", recent->count);
    bitcask_search_result_free(recent);
}
```

### 选择分析器与向量引擎

| 分析器 | 适合 |
|---|---|
| `BITCASK_ANALYZER_NGRAM` | 中日韩文本，不需要词典；英文按空白切分 |
| `BITCASK_ANALYZER_JIEBA` | 中文按词切分，需要词典目录（`jieba_dict_path`） |
| `BITCASK_ANALYZER_WHITESPACE` | 已经切好词的文本 |

| 向量引擎 | 适合 |
|---|---|
| `BITCASK_VECTOR_ENGINE_HNSW`（缺省） | 内存图，延迟最低，几百万条以内 |
| `BITCASK_VECTOR_ENGINE_IVFRQ` | 磁盘段，千万到一亿条 |
| `BITCASK_VECTOR_ENGINE_DISKANN` | 磁盘图，实验性，暂不建议用于生产 |

分析器、向量维度、度量和引擎在建库时定下并写入目录，之后打开必须一致。引擎可以用 `vec_engine_migrate` 离线切换；
其余要改只能重建索引。

## 持久化

`put` 成功返回时，数据已交给操作系统：**进程崩溃不会丢，断电可能丢最近的写入**。需要抗断电时按下表选：

| 做法 | 断电时最多丢 | 代价 |
|---|---|---|
| 缺省 | 操作系统还没写盘的部分 | 最快 |
| `sync_every_n = N` | 最近不到 N 次写入 | 每 N 次同步一次 |
| 关键点调用 `bitcask_sync` | 上次调用之后的写入 | 由你控制 |
| `o_sync = 1` | 不丢已返回成功的写入 | 每次写入都等落盘 |

同步写入时，多个线程的写入会合成一次落盘，所以多线程或批量写能明显提高吞吐。macOS 上同步用 `F_FULLFSYNC`，
每次约 4 毫秒，比 Linux 常见的 SSD 慢，更应该批量写。

## 压缩与空间回收

覆盖和删除不会立刻释放空间，**库也不会自动压缩**，需要你在合适的时机调用：

```c
bitcask_compact_options_t co;
bitcask_compact_options_init(&co);
co.flags = BITCASK_COMPACT_ALL_FILES;  // 不设则只处理达到阈值的文件

bitcask_compact_report_t report;
bitcask_compact_report_init(&report);
if (bitcask_compact(db, &co, &report, &fault) == BITCASK_OK) {
    printf("%llu -> %llu 字节\n", (unsigned long long)report.data_bytes_before,
           (unsigned long long)report.data_bytes_after);
}
```

- 压缩期间可以照常读写，但会占用磁盘带宽，个别写入会变慢，适合放在空闲时段。
- **同一个目录同时只能有一个压缩或合并在跑，由调用方保证**，库不会替你排队。
- 压缩时新旧文件会短暂并存，请预留与被压缩数据相当的磁盘空间。

只想判断要不要压缩，用 `bitcask_needs_merge`。触发阈值见[合并与压缩](doc/merge-policy-zh.md)。

## 备份

C++ 接口提供不停机备份，得到的目录可以直接打开：

```cpp
if (auto r = (*db)->backup("/tmp/bitcask-demo-backup"); !r) {
    std::fprintf(stderr, "backup: %s\n", r.error().detail.c_str());
}
```

备份期间读不受影响，写会等待；不要和压缩同时进行。C API 没有备份函数，可以先关库，再复制整个目录。

## 并发

一个目录在一个进程里打开一次，把句柄交给所有线程共用即可。

| 操作 | 多线程共用一个句柄 |
|---|---|
| 读、检索 | 可以，真正并行 |
| 写、删、批量写 | 可以，内部排队；多线程不会比单线程更快（同步写入除外） |
| 读写同时进行 | 可以 |
| 压缩、合并 | 可以和读写同时进行，但自身同时只能有一个 |
| 迭代器 | 每个线程用自己的 |
| `close` | 须等其他调用都结束 |

同一进程里可以再开只读句柄，它的检索也能看到写者的新写入；但每个句柄各有一份检索索引，内存和写入的索引开销随句柄数增加。

同一目录只允许一个进程写，第二个会得到 `BITCASK_ERR_WRITE_LOCKED`；其他进程可以只读打开，但看不到打开之后的新写入。
不要放在 NFS 等网络盘上。需要更高的写吞吐时，把数据分到多个目录。完整说明见[并发说明](doc/concurrency-zh.md)。

## 错误处理

C API 返回错误码，详情写在 `bitcask_fault_t` 里：`detail` 是可读说明，`errnum` 是系统 `errno`（没有则为 0）。
不关心详情可以传 `NULL`。

| 错误码 | 含义 | 怎么办 |
|---|---|---|
| `BITCASK_ERR_NOT_FOUND` | 键不存在、已删除或已过期 | 正常情况 |
| `BITCASK_ERR_IO` | 系统读写失败 | 看 `errnum`，如磁盘满、权限不足 |
| `BITCASK_ERR_BAD_CRC` | 数据校验不通过 | 数据损坏，从备份恢复 |
| `BITCASK_ERR_WRITE_LOCKED` | 另一个进程或句柄正在写这个目录 | 检查是否重复打开 |
| `BITCASK_ERR_ALREADY_EXISTS` | 写入连续撞上合并，重试用尽 | 极少见；重写同样的内容即可 |
| `BITCASK_ERR_CONDITION_FAILED` | 条件写的前置条件不成立 | 重新读取后再试 |
| `BITCASK_ERR_MODE_MISMATCH` | 打开选项与建库时不一致 | 核对向量等配置 |
| `BITCASK_ERR_INVALID_OPTION` | 参数非法 | 看 `detail` |

完整列表见 [C API 参考 §5](doc/api-c.md#5-错误处理)。C++ 侧对应 `bitcask::CaskError`。

## 日志

库不直接输出日志。打开时设置 `log_fn` 可以收到后台任务的告警和错误；回调可能来自任意线程，里面不要再调用本库。

```c
static void on_log(int level, const char* msg, void* ctx) {
    (void)ctx;
    fprintf(stderr, "[bitcask] %s: %s\n", level ? "error" : "warn", msg);
}
```

```c
opts.log_fn = on_log;
```

## 常用选项

以下是 `bitcask_options_t` 的字段，`bitcask_options_init` 会填好缺省值。

| 选项 | 缺省 | 说明 |
|---|---|---|
| `read_write` | 0 | 1 = 可写；0 = 只读 |
| `max_file_size` | 2 GiB | 单个数据文件的上限，写满换新文件 |
| `o_sync` / `sync_every_n` | 0 / 0 | 见[持久化](#持久化) |
| `expiry_secs` | 0 | 整库存活时间，0 = 不过期 |
| `max_read_handles` | 0 | 缓存多少个已打开的数据文件；0 = 按系统上限自动决定 |
| `enable_search`、`analyzer_type` | 0、无 | 见[检索](#检索) |
| `vector_dim`、`vector_metric`、`vector_engine` | 0、无、HNSW | 见[向量检索](#向量检索) |

全部选项见 [C API 参考 §6.5](doc/api-c.md#65-bitcask_options_t打开选项)。

## 性能

Apple M4、内置 SSD、macOS 26 上用 15.4.2 的开发版本单次测得，值 100 字节，每项约 2 秒，仅供了解量级；请在自己的机器和数据上实测。

| 操作 | 结果 |
|---|---|
| 单线程写 | 约 57 万次/秒 |
| 批量写，每批 1000 条 | 约 240 万条/秒 |
| 单线程随机读，100 万键 | 约 120 万次/秒 |
| 每次写入都落盘，1 线程 / 8 线程 | 约 250 / 1080 次/秒 |
| 重新打开 100 万键的库 | 约 4 毫秒 |
| 全部压缩 100 万键 | 约 1.2 秒 |

微基准在 `bench/`，用 `-DBITCASK_BUILD_BENCHMARKS=ON` 构建。

## 命令行工具

随库一起构建，使用时请先关闭库：

- `vec_engine_migrate`——切换向量引擎，下次打开时重建向量索引
- `bitcask_migrate`——检查目录的格式版本，把旧格式目录转换到新目录，见[迁移说明](doc/migrate-le.md)

## 测试

```bash
cmake -S . -B build -DBUILD_TESTING=ON
cmake --build build
cmake --build build --target check   # 按核数并行跑全部测试
```

`bitcask_torture` 是压力和强杀测试：一边写一边压缩，随机杀掉进程，再逐键核对有没有丢数据或已删除的键复活。它不在
`check` 里，需要手工运行：

```bash
build/tests/bitcask_torture /tmp/torture                          # 约 2 分钟（Windows 在 build 目录的 bin 下）
build/tests/bitcask_torture /tmp/torture crash --rounds 200 --seed 3
```

地址、线程等 sanitizer 的用法见[构建与安装](doc/build-zh.md#sanitizers)。

## 平台支持

| 平台 | 架构 | 状态 |
|---|---|---|
| Linux | x86-64 | CI 全量测试 |
| Windows（MSVC） | x64 | CI 全量测试 |
| macOS | Apple 芯片 | CI 与真机全量测试 |
| Linux、FreeBSD、OpenBSD | AArch64 | 可构建，不在 CI 里 |
| macOS | Intel | 只在 Rosetta 2 下测过 |
| Windows | ARM64 | 按设计可构建，未验证 |

不支持 MinGW 和大端机器。x86-64 与 AArch64 有 SIMD 加速，运行时按 CPU 自动选择。

## 版本与兼容性

遵循语义化版本，当前版本 **15.4.5**，动态库 `SOVERSION` 为 **15**。

- **C API**：主版本号不变时保持二进制兼容，换动态库即可升级。
- **C++ 接口**：升级后请重新编译。
- **磁盘格式**：独立于库版本，5.1.0 以前建的目录需要先用 `bitcask_migrate` 转换。

每个版本的变化见[更新日志](CHANGELOG.md)。

## 环境要求

| 依赖 | 要求 |
|---|---|
| 编译器 | GCC 13+；Clang 19+（配 libstdc++）或 AppleClang 21；MSVC 2022 17.6+ |
| CMake | 3.21+ |
| zlib | Linux、BSD、macOS 用系统的；Windows 自带 |
| oneTBB | Linux、BSD 用系统的；macOS、Windows 自带 |
| ICU | 60+；macOS、Windows 自带，Linux、BSD 优先用系统的 |

其余依赖都是 `third_party/` 下的 git 子模块，构建时不联网下载。

## 许可证

[Apache License 2.0](LICENSE)
