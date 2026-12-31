# libbitcask C API 参考

本文档是 libbitcask C ABI 的权威参考，面向跨语言 FFI 绑定作者（Python / Rust / Go / Node 等）。所有符号以 `c_api/bitcask_kv.h`、`c_api/bitcask_text.h`、`c_api/bitcask_vec.h` 为准；C 实现位于 `c_api/bitcask_kv.cpp`、`bitcask_text.cpp`、`bitcask_vec.cpp`。被包装的 C++ 接口见 [`api-cpp.md`](api-cpp.md)，架构见 [`cpp-arch.md`](cpp-arch.md)。

C API 是 C++ `bitcask::Cask` 的薄 `extern "C"` 包装，编译产物：

| 产物 | 说明 |
|------|------|
| `libbitcask.so` | 共享库，导出全部 C API（`SOVERSION=15`，`VERSION=15.4.5`，由 `CMakeLists.txt` 的 `project(libbitcask VERSION 15.4.5)` 单一真源派生）|
| `libbitcask.a` | 合并全部静态归档的单一 `.a`（定义 `BITCASK_STATIC_LIB` 去掉导出修饰）|

符号导出由 `BITCASK_API` 宏控制（`bitcask_kv.h` §符号导出宏），Windows 下退化为 `__declspec(dllimport/dllexport)`，其它平台默认 `__attribute__((visibility("default")))`。

---

## 目录

1. [设计原则](#1-设计原则)
2. [头文件与链接](#2-头文件与链接)
   - [2.1 为什么跨模块只能用 C API（Windows）](#21-为什么跨模块只能用-c-apiwindows)
3. [版本信息](#3-版本信息)
4. [基础类型](#4-基础类型)
5. [错误处理](#5-错误处理)
6. [配置与打开选项](#6-配置与打开选项)
7. [结果类型](#7-结果类型)
8. [生命周期：打开与关闭](#8-生命周期打开与关闭)
9. [KV 操作](#9-kv-操作)
10. [结构化文档与批量写](#10-结构化文档与批量写)
11. [迭代与并行扫描](#11-迭代与并行扫描)
12. [状态与合并管理](#12-状态与合并管理)
13. [BM25 文本检索](#13-bm25-文本检索)
14. [向量检索（HNSW / IVF-RaBitQ / DiskANN）与 RRF 混合检索](#14-向量检索hnsw--ivf-rabitq--diskann与-rrf-混合检索)
15. [内存管理：ownership 配对](#15-内存管理ownership-配对)
16. [线程安全模型](#16-线程安全模型)
17. [完整 C 示例](#17-完整-c-示例)

---

## 1. 设计原则

| 原则 | 说明 |
|------|------|
| **不透明句柄** | `bitcask_t*` / `bitcask_iter_t*` 不暴露内部布局，C 侧仅作为指针持有 |
| **显式内存管理** | 每个返回堆内存的函数配对一个 `*_free` 函数，由 C 侧负责释放（详见 [§15](#15-内存管理ownership-配对)）|
| **错误码 + out-param** | 函数返回 `bitcask_error_t` 枚举码，详情经 `bitcask_fault_t*` out-param 传出（固定 512B 栈缓冲，无堆）|
| **二进制安全** | 用 `{data, size}` 切片 `bitcask_slice_t`，不依赖 NUL 结尾 |
| **extern "C" 异常隔离** | 所有入口包在 `guarded()` 中，C++ 异常穿越 C 栈帧被翻译为 `BITCASK_ERR_IO` + `ENOMEM`/异常消息（详见 `c_api/internal.h` §`fault_from_exception`）|

---

## 2. 头文件与链接

`bitcask_c.h` 是聚合头（S19-5 起按域拆分；include 它获得全量 API，既有代码零改动）：

| 头文件 | 内容 |
|--------|------|
| `bitcask_kv.h` | 基础类型 / 配置 / 生命周期 / KV 读写 / 迭代 / Meta 过滤 / 管理 |
| `bitcask_text.h` | BM25 文本搜索（`search_text/phrase/bool/fields/near/fuzzy/wildcard` + 批量 + `_filtered`）|
| `bitcask_vec.h` | HNSW 向量与 RRF 混合检索（`search_vector/hybrid` + 批量 + `_filtered`）|
| `bitcask_c.h` | 聚合头：`#include` 三者，用户零改动 |

```c
#include "bitcask_c.h"   // 或按域只 include bitcask_kv.h 等
```

链接：

```bash
gcc app.c -I<c_api 头目录> -L<lib 目录> -lbitcask -o app
# 静态链接（libbitcask.a）需先定义 BITCASK_STATIC_LIB
gcc -DBITCASK_STATIC_LIB app.c -I<c_api 头目录> libbitcask.a -o app
```

Windows（MSVC）：

```bat
cl app.c /I<c_api 头目录> bitcask.lib          :: 动态：链导入库，运行时需 bitcask.dll 同目录
cl /DBITCASK_STATIC_LIB app.c /I<c_api 头目录> bitcask_static.lib   :: 静态
```

### 2.1 为什么跨模块只能用 C API（Windows）

**C API 是本库唯一的模块边界。C++ 头（`include/bitcask/*.hpp`）不是** ——
它要求调用方与库**在同一模块内、或至少共用同一份 CRT**。

原因是 Windows 的 CRT 模型：`/MT`（静态 CRT）下**每个模块各带一份自己的 CRT，
各有一份自己的堆和自己的 fd 表**。而 C++ 头有若干处让 CRT 拥有的对象跨过
调用方与库的边界：

| 出处 | 谁分配 | 谁释放 / 使用 |
|---|---|---|
| `io::File::pread` 返回 `ReadOk{std::vector<std::byte>}` | 库 | 调用方析构 → 跨堆 free |

> 曾经还有两处 `std::FILE*` 跨界（`io::open_stream` 返回、`io::flush_and_sync_stream` 收），
> **已在 W5 消除**：`io.hpp` 现在只交换**内核句柄**，`FILE*` 的生成与拆解一律由
> `detail/file_util.hpp` 里的 `adopt_stream` / `stream_handle` 完成——两者都是
> `inline`，在调用方模块内展开，于是 `FILE*` 从头到尾只属于一份 CRT。
> 代价是 Windows 上 `detail/file_util.hpp` 会引入 `<io.h>` / `<fcntl.h>`
> 两个 CRT 小头（不引 `windows.h`，不带 `min`/`max` 宏）。
>
> 剩下的 `std::vector` 那条是常规 C++ ABI 约束（任何按值返回 STL 容器的 C++ 库
> 都有），不值得为它改 API——按下面的规则用即可。

在 `/MD`（动态 CRT，**CMake 的默认，也是本项目的
构建方式**）下，全进程只有一份 CRT，上述三处都成立。只有当有人把它改成 `/MT`
并跨模块使用 C++ 头时才会出事。

> ⚠️ **失败形态是静默的，值得单独记住。** CRT 的 invalid-parameter handler 直接
> `__fastfail`：进程当场消失，退出码 `0xC0000409`，**`terminate` 与 `abort` 两个
> 钩子都不触发**，现场只剩一个退出码。该状态码名为 `STACK_BUFFER_OVERRUN`，
> **与栈毫无关系** —— 它只是 CRT 致命退出的统一出口，照字面查会往完全错的方向走。
>
> 这不是推演：姊妹项目 coxswain 在 `/MT` + 多 DLL 下踩过同一形态（一个 `FILE*`
> 在两个 DLL 之间穿过），表现为「所有模型文件都加载不了、进程无声消失」，
> 最后靠 `cdb` 取栈才定位。**上游不会碰到，因为默认动态 CRT；`/MT` 才是没人
> 测过的那个组合。**

因此：

- **同一模块内**（直接把本库编进你的可执行文件）——C++ 头随便用，不受此限；
- **跨模块**（用 `bitcask.dll`，或把本库放进另一个 DLL）——**只用 C API**。
  C API 的边界上只有不透明句柄、POD 结构和 `bitcask_*_free()` 配对的所有权，
  没有任何 CRT 对象穿过。

`CMakeLists.txt` 在配置期检查 CRT 选择：选了静态 CRT 会给出指名道姓的告警。
给告警而非硬错，是因为「单模块静态链接」与「跨模块但只用 C API」两种 `/MT`
用法本身成立。

---

## 3. 版本信息

版本号由 `CMakeLists.txt` 的 `project(libbitcask VERSION 15.4.5)` 单一真源派生，configure 时通过 `c_api/bitcask_version.h.in` 生成 `bitcask_version.h`。

```c
BITCASK_API int          bitcask_version_major(void);
BITCASK_API int          bitcask_version_minor(void);
BITCASK_API int          bitcask_version_patch(void);
BITCASK_API const char*  bitcask_version_string(void);   // "major.minor.patch"，NUL 结尾
```

- `bitcask_version_string()` 返回的是库内静态字符串（指向 `BITCASK_VERSION_STRING` 宏展开的字符串字面量），**不需要 free**。
- 运行时返回值与 `libbitcask.so.15.4.5` 文件名完全对应；SOVERSION 是 `15`（大版本号），反映 ABI 兼容性。
- 15.4.5 是 **PATCH**：C API 零增删改，类布局与盘上格式不变，SOVERSION 保持 15。
  修了「干净关闭的检索库每次开库都在 open 内回存一整份 checkpoint」（回存阈值改为只数各组件 ckpt 水位之上的文档）
  与 macOS 上布尔查询的空白判定（只认 ASCII 空白，不再把含 `0xA0` 续字节的汉字从中间切开）。
- 15.4.4 是 **PATCH**：C API 零增删改，类布局与盘上格式不变，SOVERSION 保持 15。
  **缺省行为有变**：检索库的 BM25 段合并不再只等 checkpoint——写入期封口后就合并到收敛，
  盘上段数不再随写入量线性涨（同一负载 5 万篇 68 → 5 段），代价是合并写放大
  （每篇文档每升一层重写一次，写入耗时多 20%–26%）。
- 15.4.3 是 **PATCH**：C API 只在 `bitcask_open_tuning_t` **尾部追加** `seal_ram_budget_bytes` 一格（`struct_size` 前缀纪律，旧调用方不受影响），
  类布局与盘上格式不变 ⇒ SOVERSION 保持 15。**缺省行为有变**：检索库在建段 RAM 预算缺省开（16 MiB），要旧行为显式设 0。
- 15.4.2 是 **PATCH**：无 ABI 破坏（C API 零增删改，类布局与盘上格式不变），SOVERSION 保持 15。
  修复并发写入与合并 / 压缩、崩溃恢复的一组数据正确性缺陷，建议升级。
- 15.4.1 是 **PATCH**：无 ABI 破坏（库代码零改动，C API 零增删改；类布局与盘上格式不变），SOVERSION 保持 15。
  本版只改 CI 与测试构建配置（新增 macOS / Apple 芯片构建列、工具链与构建期超时放宽）。
- 15.4.0 是 **MINOR**：无 ABI 破坏（C API 只追加：`bitcask_runtime_configure` / `bitcask_runtime_info` / `bitcask_shutdown_ex`
  及其结构体与 `_init`、枚举 `bitcask_tbb_owner_t` / `bitcask_tbb_state_t`、错误码 `BITCASK_ERR_TBB_TOO_OLD = 19`；既有符号与结构零增删改），
  SOVERSION 保持 15。oneTBB 来源可选、TBB 所有权约定见 §8.1f；本版起支持 macOS（Apple 芯片）。
- 15.3.0 是 **MINOR**：无 ABI 破坏（C API 零增删改；C++ 侧只在内部 detail 头追加枚举值与特征位，
  类布局与盘上格式不变），SOVERSION 保持 15。本版起库可构建于 AArch64（arm64）。
- 15.2.0 是 **MINOR**：无 ABI 破坏（C API 只追加，既有符号与结构零增删改；类布局与盘上格式不变），SOVERSION 保持 15。
- 15.1.0 是 **minor**：无 ABI 破坏（C++ 侧新增的 `FileLock::acquire_published` / `io::rename_no_replace` 不导出，
  类布局不变；C ABI 零增删改），SOVERSION 保持 15。
- 15.0.0 的 major bump 由 **C++ 公共头 ABI 变化**驱动（`bm25::TermIndex` 加纯虚函数 `term_postings`，vtable 变）；
  C ABI 只追加 `bitcask_search_fields_bm25f` 与 `bitcask_field_weight_t`，既有函数签名与 POD 布局零增删改。
- 7.0.0 的 major bump 由 **C++ 公共头 ABI 变化**驱动（`StatusInfo` / `OkiState` /
  `OkiMergeCursor` 布局变化）。C API 函数签名与既有 C POD 布局保持零增删改；
  跨语言绑定仍需针对 `.so.7` 重新链接加载。

---

## 4. 基础类型

### 4.1 不透明句柄

```c
typedef struct bitcask_t            bitcask_t;             // 包装 bitcask::Cask
typedef struct bitcask_iter_t       bitcask_iter_t;        // 包装 bitcask::CaskIter
typedef struct bitcask_range_iter_t bitcask_range_iter_t;  // 包装 bitcask::CaskRangeIter（S33-6）
```

句柄由 `bitcask_open` / `bitcask_iter_start` / `bitcask_range_iter_start` 分配并返回，**调用方负责在生命周期结束时调用配对的 `*_free` 释放**。已释放的句柄不可再使用（后置调用返回 `BITCASK_ERR_CLOSED`，不会崩溃）。

### 4.2 `bitcask_slice_t`：二进制安全切片

```c
typedef struct {
    const void* data;
    size_t      size;
} bitcask_slice_t;
```

输入参数语义：`data` 在调用期间必须有效，函数返回后不再引用（即栈/静态缓冲可；临时 buffer 也可——只要跨调用边界存活）。

### 4.3 句柄与全局 registry

C API 是进程级 host：所有经 `bitcask_open` 打开的句柄**共享同一个进程级
`oki::IndexRegistry`**（`c_api/internal.h::c_api_registry()`）。同目录多次 open
共享同一 `IndexAuthority`（引用计数），但不再共享全量内存 key 哈希索引；与既有
NIF host 语义一致。

---

## 5. 错误处理

### 5.1 `bitcask_error_t`：错误码枚举

数值固定不变，对应 C++ `bitcask::CaskError`，ABI 稳定（`15` 例外：仅 C 侧，无 `CaskError` 对应）：

| 值 | 名称 | 含义 |
|----|------|------|
| `0`  | `BITCASK_OK`                | 成功 |
| `1`  | `BITCASK_ERR_IO`            | 底层 IO 错误（`fault.errnum` 为 errno）|
| `2`  | `BITCASK_ERR_BAD_CRC`       | CRC 校验失败 |
| `3`  | `BITCASK_ERR_NOT_FOUND`     | key 不存在 |
| `4`  | `BITCASK_ERR_KEY_TOO_LARGE` | key 超长 |
| `5`  | `BITCASK_ERR_VALUE_TOO_LARGE` | value 超长 |
| `6`  | `BITCASK_ERR_ALREADY_EXISTS`  | 写入连续撞上合并领取的文件号，自动重试 16 次仍不成功；该条字节可能已在数据文件里，重写同样内容即可 |
| `7`  | `BITCASK_ERR_READ_ONLY`       | 对只读 cask 写 |
| `8`  | `BITCASK_ERR_WRITE_LOCKED`    | 锁被占 |
| `9`  | `BITCASK_ERR_INVALID_OPTION`  | 选项非法 / 迭代器快照过期（见下注）|
| `10` | `BITCASK_ERR_NO_INDEX`        | 索引在本句柄上本就不存在：KV 模式调搜索；RO/merge-only 打开无 OKI 的目录调 range（重开读写可建）|
| `11` | `BITCASK_ERR_MODE_MISMATCH`   | 模式不匹配 |
| `12` | `BITCASK_ERR_ANALYZER_MISMATCH` | 分析器类型不匹配 |
| `13` | `BITCASK_ERR_CLOSED`          | 对已 `bitcask_close` 的 handle 发起调用 |
| `14` | `BITCASK_ERR_INDEX_REBUILD_FAILED` | OKI 试建而败——可写打开时重建失败（IO/环境问题，见日志）；修复后重开可重试 |
| `15` | `BITCASK_ERR_BUSY`            | `bitcask_shutdown` 时运行时仍被占用（仍有库打开 / TBB 仍被其它线程引用），**不可卸载**；见 §8.3 |
| `18` | `BITCASK_ERR_UNSUPPORTED_FORMAT` | S55，仅 C 侧：`bitcask_meta_read` 遇到纪元门禁拒开的旧格式 / 未知 meta 版本（detail 写明迁移还是重建）；见 §8.1e |
| `19` | `BITCASK_ERR_TBB_TOO_OLD` | S90，仅 C 侧：`bitcask_open*` 时进程里实际装上的 oneTBB 比编译本库时的头旧（预装失败退到发行版旧库、宿主先装了别人的 `tbb12.dll` 等）；detail 带两边接口版本。见 §8.1f |

> **快照过期**：迭代器快照过期时 `bitcask_iter_start` 返回 `BITCASK_ERR_INVALID_OPTION`（头文件中无独立的 `BITCASK_ERR_OUT_OF_DATE`），调用方应捕获并重试。

### 5.2 `bitcask_fault_t`：错误详情

```c
#define BITCASK_DETAIL_MAX 512

typedef struct {
    bitcask_error_t code;
    int             errnum;                       // errno（IO 错误时有效，否则 0）
    char            detail[BITCASK_DETAIL_MAX];   // 固定 512B 栈缓冲
} bitcask_fault_t;
```

**所有权契约**：

- `detail` 是 `bitcask_fault_t` 结构体内嵌的**固定 512 字节数组**（栈/嵌入即合法），由实现端通过 `snprintf(detail, BITCASK_DETAIL_MAX, ...)` 写入。
- **库负责写入，调用方不需要（也不应该）free**——它随 `bitcask_fault_t` 实例的栈/堆生命周期自动消亡。
- `detail[0] = '\0'` 表示无详情。`errnum` 仅在 `code == BITCASK_ERR_IO` 时携带 errno（如 `EIO` / `ENOSPC` / `ENOENT`），其它错误码时为 `0`。
- 多数函数允许 `fault == NULL`（跳过详情回填）。

### 5.3 异常隔离（S13-M2）

所有 C API 入口都包在 `guarded(fault, lambda)` 中：

- `std::bad_alloc` → `BITCASK_ERR_IO` + `errnum = ENOMEM`，`detail = "out of memory"`
- 其它 `std::exception` → `BITCASK_ERR_IO` + `errnum = 0`，`detail = "unexpected exception: <what>"`
- 未知异常 → `BITCASK_ERR_IO` + `detail = "unexpected exception"`

C++ 异常**永远不会**穿越 `extern "C"` 边界，避免 terminate。

---

## 6. 配置与打开选项

### 6.1 分析器类型 `bitcask_analyzer_type_t`

```c
typedef enum {
    BITCASK_ANALYZER_NONE       = 0,  // 纯 KV 模式，不建索引
    BITCASK_ANALYZER_NGRAM      = 1,  // CJK n-gram + 拉丁空白切分
    BITCASK_ANALYZER_WHITESPACE = 2,  // 纯空白切分
    BITCASK_ANALYZER_JIEBA      = 3,  // jieba 中文分词
    BITCASK_ANALYZER_STORED     = 4,  // S55：按库里记的分析器配置打开
} bitcask_analyzer_type_t;
```

> **`BITCASK_ANALYZER_STORED`**（S55）：用 `bitcask.meta` 里记的分析器配置（类型、n、停用词、token 长度、词干）打开，
> `analyzer_min_n` 等字段被忽略；`jieba_dict_path` 仍取选项（路径机器相关、不入 meta——记录是 jieba 时照常要给有效词典）。
> 给不知道建库配置的只读查看 / 诊断工具。9.2.0 之前建的库没有记录：C1 指纹恰是某个缺省配置（ngram / whitespace /
> jieba × 停用词 × 词干，其余字段缺省）就按它开，否则 `BITCASK_ERR_INVALID_OPTION`；这类库被**可写**打开一次
> （配置与指纹相符）后就补上记录。新建目录按缺省 ngram 建。先用 `bitcask_meta_read`（§8.1e）看记录是什么。
> 分析器与指纹不符仍只经 `log_fn` 告警、不拒开（C1 既定取舍）；要严格就先 `bitcask_meta_read` 自己比对。

> `BITCASK_ANALYZER_NONE` 在 C 端语义为"不建索引"；若选项中同时设了 `enable_search = 1`，C++ 内部会把 `NONE` 映射为 `Ngram` 以让索引能跑（实现见 `c_api/internal.h::to_cpp_analyzer_type`）。若**确实**不想要索引，应让 `enable_search = 0`。

### 6.2 向量度量 `bitcask_vector_metric_t`

```c
typedef enum {
    BITCASK_VECTOR_METRIC_NONE   = 0,  // 无向量
    BITCASK_VECTOR_METRIC_COSINE = 1,  // 归一化余弦（写入时归一，查询用内积）
    BITCASK_VECTOR_METRIC_L2     = 2,  // 欧氏距离
    BITCASK_VECTOR_METRIC_DOT    = 3,  // 内积
} bitcask_vector_metric_t;
```

### 6.3 Meta 操作符 `bitcask_meta_op_t`

```c
typedef enum {
    BITCASK_META_OP_EQ     = 0,
    BITCASK_META_OP_NEQ    = 1,
    BITCASK_META_OP_GT     = 2,
    BITCASK_META_OP_GTE    = 3,
    BITCASK_META_OP_LT     = 4,
    BITCASK_META_OP_LTE    = 5,
    BITCASK_META_OP_IN     = 6,
    BITCASK_META_OP_EXISTS = 7
} bitcask_meta_op_t;
```

- `Eq/Neq` 同型比较；`Gt/Gte/Lt/Lte` 仅 `int64` / `float64`；`In` 用 `values` 数组（Eq 语义逐项）；`Exists` 只看 key 是否存在。

### 6.4 Meta 值类型 `bitcask_meta_value_type_t`

```c
typedef enum {
    BITCASK_META_VALUE_NULL    = 0,
    BITCASK_META_VALUE_BOOL    = 1,
    BITCASK_META_VALUE_INT64   = 2,
    BITCASK_META_VALUE_FLOAT64 = 3,
    BITCASK_META_VALUE_STRING  = 4
} bitcask_meta_value_type_t;
```

### 6.5 `bitcask_options_t`：打开选项

调用方先 `bitcask_options_init()` 拿到默认值，再按需修改字段：

```c
BITCASK_API void bitcask_options_init(bitcask_options_t* opts);
```

完整字段：

**KV 基础**

| 字段 | 类型 | 默认 | 含义 |
|------|------|------|------|
| `read_write`        | `int`      | `0`      | `0`=只读，`1`=读写 |
| `max_file_size`     | `uint64_t` | `2 GiB`  | 单 data 文件上限（决定 data 文件个数，见 §6.5.1）|
| `max_read_handles`  | `size_t`   | `0`      | read 句柄缓存上限（**一个句柄 = 1 fd + 1 sealed mmap**）；`0`=自动（`RLIMIT_NOFILE` 一半，夹在 **[64, 1024]**，同进程多个自动档的库平分）；`SIZE_MAX`=不限；其它 N=显式上限。见 §6.5.1 |
| `o_sync`            | `int`      | `0`      | 每条写 durable（O_SYNC）|
| `sync_every_n`      | `uint32_t` | `0`      | 每 N 次写 group-commit 一次（`0`=关闭）|
| `expiry_secs`       | `uint32_t` | `0`      | TTL 秒数（`0`=禁用）|
| `merge_only`        | `int`      | `0`      | merge-only 模式 |
| `tombstone_version` | `uint8_t`  | `0`      | 墓碑格式版本（`0` 或 `2`）|
| `keydir_cache_entries` | `size_t` | `0` | **OKI Level B 意图**（字段名为 ABI 兼容保留）：`>0` 开启组合视图运行形态，点查走 active memdelta + frozen 段 + BCOK v3 磁盘 run；首次对旧目录开启可能全量重建 OKI。merge_only 旁车对 Level B 目录 open 返回 `BITCASK_ERR_IO`。语义详见 api-cpp.md §11.3。⚠ 结构体 5.0.0 后新增字段（布局变更，见 CHANGELOG） |

**搜索 / 索引**

| 字段 | 类型 | 默认 | 含义 |
|------|------|------|------|
| `enable_search`      | `int`      | `0`     | 启用索引模式 |
| `analyzer_type`      | `bitcask_analyzer_type_t` | `NONE` | 分析器类型 |
| `analyzer_min_n`     | `uint32_t` | `2`     | Ngram 最小 n |
| `analyzer_max_n`     | `uint32_t` | `3`     | Ngram 最大 n |
| `jieba_dict_path`    | `const char*` | `NULL` | Jieba 词典目录（`NULL`=库内默认）|
| `enable_stop_words`  | `int`      | `0`     | 启用停用词过滤 |
| `stop_words`         | `const char* const*` | `NULL` | 自定义停用词表（`NULL` 结尾数组，`NULL`=默认）|
| `min_token_length`   | `uint32_t` | `1`     | 拉丁整词最小 codepoint 长度 |
| `enable_stemming`    | `int`      | `0`     | 启用 Porter 词干提取 |
| `synonym_file_path`  | `const char*` | `NULL` | 同义词词典文件路径（`NULL`=不启用）|

**向量**

| 字段 | 类型 | 默认 | 含义 |
|------|------|------|------|
| `vector_dim`         | `uint16_t`            | `0`     | 向量维度（`0`=无向量）|
| `vector_metric`      | `bitcask_vector_metric_t` | `NONE` | 距离度量 |
| `vector_quantized`   | `int`                 | `0`     | 落盘 int8 量化 |
| `vector_inmem_int8`  | `int`                 | `0`     | HNSW int8-only 内存模式（仅 hnsw 引擎） |
| `vector_engine`      | `bitcask_vector_engine_t` | `HNSW` | **S32：向量引擎**。`HNSW`（默认，≤2-4M 向量内存档）/ `IVFRQ`（磁盘档推荐，10M-100M）/ `DISKANN`（实验性）。建库时一次性选定、持久化进 `bitcask.meta`；重开不一致 → `BITCASK_ERR_MODE_MISMATCH`；运行期切换用离线工具 `vec_engine_migrate`。磁盘档引擎要求 COSINE/DOT 度量（L2 → `INVALID_OPTION`） |

**HNSW 建图（S13-D11）**

| 字段 | 类型 | 默认 | 含义 |
|------|------|------|------|
| `hnsw_m`              | `uint32_t` | `0` | `M`（`0`=默认 16）|
| `hnsw_ef_construction` | `uint32_t` | `0` | `ef_construction`（`0`=默认 200）|
| `hnsw_build_nav_int8`  | `int`      | `1` | S29-11-②：建图导航 int8 混合精度（入选邻居 f32 精选，召回零损失实测；`0`=全 f32 回退闸）|

**向量引擎调优（S32）**

| 字段 | 类型 | 默认 | 含义 |
|------|------|------|------|
| `vector_rebase_min_docs` | `uint32_t` | `262144` | 向量组件 base rebase 窗口门（崩溃恢复重放上界；全引擎；`0`=关，仅链长门） |
| `vector_ivf_nlist`   | `uint32_t` | `0` | IVFRQ：簇数（`0`=自动 4·√N） |
| `vector_ivf_nprobe`  | `uint32_t` | `0` | IVFRQ：查询探簇数（`0`=自动；`bitcask_search_vector` 的 `ef` 参数非 0 时按 nprobe 解释） |
| `vector_diskann_r`   | `uint32_t` | `0` | DISKANN：邻接容量（`0`=32） |
| `vector_diskann_l_build` | `uint32_t` | `0` | DISKANN：建图 beam 宽（`0`=max(64, 2r)；查询 beam 宽走 `ef` 参数） |

**日志回调（S13-D7）**

| 字段 | 类型 | 含义 |
|------|------|------|
| `log_fn` | `void (*)(int level, const char* msg, void* ctx)` | open-time 不可变回调。库内 best-effort 静默失败点（checkpoint 保存失败、索引 worker 异常、merge 收尾异常等）经此上报。`level`：`0`=warn，`1`=error。`msg` 为 NUL 结尾单行文本，仅回调期间有效。可能从任意内部线程调用——**回调须线程安全、不得回调进本 cask**。`NULL`=不上报（默认零开销）。|
| `log_ctx` | `void*` | 透传给 `log_fn` |

### 6.5.1 fd / mmap 预算：怎么降"打开文件数"

一个句柄实例常驻 fd 的主要构成：封口 data 文件的 read 句柄（**大头**，每句柄 1 fd +
1 sealed mmap）、active data 写句柄（1）、OKI run reader（通常约 6；默认背压阈值 12，
短时可更高）、`write.lock` + `field.schema`（2）。S43 新库不再写 hint；旧目录中的历史 hint
会在可写打开时惰性清理。

实测（1500 key、`max_file_size` 压到 4096 逼出 89 个 data 文件）：

| 配置 | 盘上 data 文件 | 本库 fd | mmap |
|---|---|---|---|
| 默认 | 89 | 96 | 88 |
| `max_read_handles = 16` | 89 | **24** | 16 |
| `max_file_size = 1 MiB` | **1** | **8** | 0 |

调优顺序：

1. **先量** `ulimit -n` 和目录里的 data 文件数。自动档取 `RLIMIT_NOFILE` 的一半——容器/systemd 下 rlimit 常见 5×10⁵，该值形同虚设（已夹到 1024 封顶，但仍建议按业务显式给值）。macOS 缺省软上限只有 256，文件多时建议启动时调高（`setrlimit` / `ulimit -n`）；读路径撞上限会先回收空闲句柄再试，但反复重开文件会变慢。
2. **`opts.max_read_handles = N`**：立即生效，超额近似 LRU 淘汰**空闲**句柄（在途读者不受影响）。代价是淘汰后再读要重开 fd + 重建 mmap。
3. **`opts.max_file_size`**（默认 2 GiB）：从源头决定文件个数；线上若被调小过，那是文件数暴涨的根因。
4. **`bitcask_merge` 不是降 fd 的手段**：它按碎片率/死字节触发，纯追加负载下 `bitcask_needs_merge` 恒为 `needs=0`（实测 merge 前后都是 89 个文件）。merge 解决空间放大。

### 6.6 同义词词典

通过 `bitcask_options_t::synonym_file_path` 在 **open-time** 配置（运行期 `bitcask_set_synonym_map` 已移除）：

- 每行一组、逗号分隔（如 `"番茄, 西红柿, tomato"`）。
- open 时一次性加载；构造后不可变 → 并发查询安全。
- 文件无法打开 → `bitcask_open` 返回 `BITCASK_ERR_INVALID_OPTION`（不静默忽略）。
- 运行期更换请重开库。

---

## 7. 结果类型

### 7.1 `bitcask_get_result_t`

```c
typedef struct {
    bitcask_slice_t value;       // text 段（DocValue 解码后）
    bitcask_slice_t meta;        // meta 段（可为空：data=NULL, size=0）
    const float*    vector;      // 向量段（可为 NULL）
    size_t          vector_len;  // 向量元素数（vector_dim 或 0）
    uint64_t        tstamp;      // 时间戳
    uint64_t        ord;         // 写入序号
} bitcask_get_result_t;
```

**所有权**：由 `bitcask_get` malloc 分配；`value.data` / `meta.data` / `vector` 是 malloc 缓冲。调用方负责 `bitcask_get_result_free()`。

### 7.1b `bitcask_get_doc_result_t`（S41：命名字段读回）

```c
typedef struct {
    char*           name;    // field.schema 翻译后的字段名，NUL 结尾
    bitcask_slice_t value;   // 字段原值（写入时的 UTF-8 载荷）
} bitcask_doc_field_result_t;

typedef struct {
    bitcask_slice_t             value;       // text 段（DocValue 解码后）
    bitcask_slice_t             meta;        // meta 段（可为空）
    const float*                vector;      // 向量段（可为 NULL）
    size_t                      vector_len;  // 0 = 无向量
    bitcask_doc_field_result_t* fields;      // fields_count == 0 时可为 NULL
    size_t                      fields_count;
    uint64_t                    tstamp;
    uint64_t                    ord;
} bitcask_get_doc_result_t;
```

**所有权**：由 `bitcask_get_doc` malloc 分配。`value` / `meta` / `vector` 与每个
字段的 `name` / `value` 都是独立缓冲；调用方负责 `bitcask_get_doc_result_free()`。

### 7.2 `bitcask_search_hit_t` / `bitcask_search_result_t`

```c
typedef struct {
    char*     key;    // NUL 结尾，strdup 分配，由 bitcask_search_result_free 释放
    uint64_t  ord;    // 文档写入序号
    double    score;  // 相关性分数
} bitcask_search_hit_t;

typedef struct {
    bitcask_search_hit_t* hits;
    size_t                count;
} bitcask_search_result_t;
```

**所有权**：每个 `hit.key` 是 strdup 的；整个 `hits[]` 数组与 `result` 结构本身是 malloc 的。`bitcask_search_result_free()` 逐条 free key，再 free hits 数组，最后 free result。批量变体见 [§7.6](#76-批量搜索结果数组所有权)。

### 7.2b 高亮结果类型（S39）

`bitcask_search_text_highlight` 的结果——普通 hit 加一层片段数组：

```c
typedef struct {
    char*  text;   // NUL 结尾，malloc；已含 pre_tag/post_tag 包裹的高亮标记
    double score;  // 片段相关性（挑最优片段用，非 BM25 文档分）
} bitcask_snippet_t;

typedef struct {
    char*              key;
    uint64_t           ord;
    double             score;             // BM25 文档分
    bitcask_snippet_t* highlights;        // 可能为 NULL/空，见下
    size_t             highlights_count;
} bitcask_search_hit_ex_t;

typedef struct {
    bitcask_search_hit_ex_t* hits;
    size_t                   count;
} bitcask_search_result_ex_t;

typedef struct {
    const char* pre_tag;        // NULL = "<em>"
    const char* post_tag;       // NULL = "</em>"
    size_t      fragment_size;  // 0 = 120（片段目标字节数：归一化正文的字节、不含标签；S84 起以命中为中心、前后带正文）
    size_t      max_fragments;  // 0 = 3
} bitcask_highlight_options_t;
```

**片段口径（S84）**：`fragment_size` 是**片段的目标长度，单位为字节**（被切的正文的字节，即 NFKC 归一化后的文本，
不含 `pre_tag` / `post_tag`）。片段**以命中为中心**：核心（命中及后面还装得下的命中）前面留约 1/3 余量、后面留其余，
一侧不够（正文开头 / 结尾）就让给另一侧；两端吸附到 UTF-8 字符边界（不截出半个字），并尽量吸附到空白 / 标点，
所以实际长度通常略短于 `fragment_size`。正文比 `fragment_size` 短 ⇒ 片段就是整段正文；单个命中本身比
`fragment_size` 长 ⇒ 片段就是这个命中、不带上下文。片段互不重叠，选哪段、片段顺序与插标签规则不变。

**片段可能为空。** 高亮需要文档原文，原文来自「原文 LRU」
（C++ 侧 `SearchLayerConfig::doc_text_cache_max`，默认 1024 条，C 侧暂不可配）。
**LRU 未命中的冷文档降级为 `highlights_count == 0` 的 hit，而不是整条丢弃**——
结果集不会因缓存容量而缩水，但也不保证每条命中都有片段。`highlights_count == 0`
时 `highlights` 为 `NULL`。LRU **只在写入 / 建索引时**填（读文档不填）⇒ 新开进程 / 只读快照里
每条命中都是冷的；要片段用 `bitcask_search_text_highlight_ex` 带 `BITCASK_HIGHLIGHT_LOAD_COLD`
（S53，[§13.13b](#1313b-bitcask_search_text_highlight_ex冷文档也给片段s53)）。

**配置的 0/NULL 即默认**：`bitcask_highlight_options_t` 各字段留 0/NULL 就取 C++ 侧
默认值，所以 `memset(&opts, 0, sizeof opts)` 后只填想改的那项即可；`opts` 整个传
`NULL` 则全默认。

**所有权**：`bitcask_search_result_ex_free` ↔ `bitcask_search_text_highlight`，逐 hit
free `key` 与每个片段的 `text`，再 free 片段数组、hits 数组、result。
**不能**用 `bitcask_search_result_free` 释放（结构不同，会漏掉片段并越界读）。

### 7.3 `bitcask_doc_input_t` / `bitcask_doc_input_ex_t`

```c
typedef struct {
    bitcask_slice_t text;        // 必需（多字段时可空，作默认字段）
    bitcask_slice_t meta;        // 可选（data=NULL 跳过）
    const float*    vector;      // 可选（NULL=无向量）
    size_t          vector_len;  // 向量元素数
    uint64_t        expiry_at;   // S13-D5：per-key 过期时刻（绝对 unix 秒；0=永不）
} bitcask_doc_input_t;
```

S39 起补上命名字段（`fields`）。既有结构与 `bitcask_put_doc` **布局语义零改动**，
新能力走 additive 新结构 + 新函数（同 `bitcask_status_ex_t` 的先例），`SOVERSION`
不变，既有调用方无需重新编译：

```c
typedef struct {
    bitcask_slice_t name;   // 字段名（UTF-8；空切片 = 默认字段）
    bitcask_slice_t value;  // 字段值（UTF-8 文本，会被分词）
} bitcask_doc_field_t;

typedef struct {
    bitcask_slice_t            text;
    bitcask_slice_t            meta;
    const float*               vector;
    size_t                     vector_len;
    uint64_t                   expiry_at;
    const bitcask_doc_field_t* fields;        // 可选（NULL = 无命名字段）
    size_t                     fields_count;
} bitcask_doc_input_ex_t;
```

`fields` 与 `meta` 正交，别混：

| | `fields` | `meta` |
|---|---|---|
| 用途 | 进倒排索引的**命名文本** | **结构化属性**，只用于过滤 |
| 是否分词 | 是 | 否 |
| 查询入口 | `bitcask_search_fields` 的 `field:term^boost`，参与 BM25 打分 | `bitcask_meta_filter_t` 传给 `*_filtered` 搜索，纯布尔过滤 |
| 能否读回 | 能，`bitcask_get_doc_result_t.fields`（S41；field id 翻译回原名） | 能，`bitcask_get_result_t.meta` |
| 盘上 | 名字经 `<dir>/field.schema` intern 成整数 id | 一整块 key 升序 KV blob |

`text` 与 `fields` 的关系——**不冲突，但会重复计数**：

- `text` 进「默认字段」；命名字段各自进各自的倒排；
- 命名字段的词项**默认还会被并进默认字段**（catch-all，对应 C++ 的
  `SearchLayerConfig::index_catch_all`，默认 `true`，C 侧暂不可配）。所以
  `bitcask_search_text` 同样能命中只写了 `fields`、`text` 留空的文档；要「只查某个
  字段」得用 `bitcask_search_fields` 的 `field:` 限定。
- 同一段正文既放 `text` 又放某个 field ⟹ DocValue 存两份值，且该词在默认字段里的
  tf 被累加两次，抬高本文档的 BM25 得分。正文要么走 `text`、要么走 field，别两头下注。

**编码**：`name` / `value` 都必须是 UTF-8。非法序列被替换成 U+FFFD、整段退化成一个
检索不到的 token，且**静默**——存得进、搜不出，没有任何错误码。

### 7.4 `bitcask_kv_pair_t`（批量写）

```c
typedef struct {
    bitcask_slice_t key;
    bitcask_slice_t value;
} bitcask_kv_pair_t;
```

### 7.5 `bitcask_iter_entry_t`

```c
typedef struct {
    bitcask_slice_t key;         // 指向内部 malloc 缓冲
    bitcask_slice_t value;       // 指向内部 malloc 缓冲
    uint64_t        tstamp;
    uint32_t        file_id;
    uint64_t        offset;
    uint32_t        total_sz;
    int             is_tombstone;
    uint64_t        ord;
} bitcask_iter_entry_t;
```

**所有权**：`key.data` / `value.data` 是 malloc 缓冲（来自 `fill_iter_entry`，见 `c_api/internal.h`）。`bitcask_iter_entry_free` 释放二者并清零——**逐条释放**（每条 entry 一次调用）。

### 7.5b `bitcask_range_entry_t`（S33-6）

```c
typedef struct {
    bitcask_slice_t key;    // 指向内部 malloc 缓冲
    bitcask_slice_t value;  // 指向内部 malloc 缓冲
    uint64_t        tstamp;
    uint64_t        ord;
} bitcask_range_entry_t;
```

比 `bitcask_iter_entry_t` 少了 `file_id` / `offset` / `total_sz` / `is_tombstone`——range 迭代只产出活 key，位置信息在内部经 OKI / IndexAuthority 回查时已消化。**所有权**同上：`bitcask_range_entry_free` 逐条释放 key/value 并清零。

### 7.6 批量搜索结果数组所有权

`bitcask_search_*_batch` 返回 `bitcask_search_result_t**`（指针的指针）：

- 外层数组是 `calloc(n, sizeof(...))`。
- 每个元素 `out_results[i]`：
  - 成功 → 指向独立 malloc 的 `bitcask_search_result_t`（其 `hits[i].key` 都是 strdup）
  - 失败 → `NULL`（单查询错误体现为对应槽 NULL，整体仍返回 `BITCASK_OK`）
- 用 `bitcask_search_result_batch_free(out_results, n)` 释放：内部逐元素调 `bitcask_search_result_free`（`NULL` 是 no-op），最后 free 外层数组。

### 7.7 `bitcask_status_t` / `bitcask_status_ex_t`

```c
typedef struct {
    uint64_t key_count;
    uint64_t key_bytes;
    uint64_t epoch;
    uint64_t index_errors;  // indexed worker 抛异常时自增；非零 = 索引可能漂移
} bitcask_status_t;

typedef struct {
    uint64_t key_count;
    uint64_t key_bytes;
    uint64_t epoch;
    uint64_t index_errors;
    uint64_t hnsw_nodes;           // HNSW 图节点数（含软删；无向量索引 = 0）
    uint64_t search_cache_entries; // 查询缓存当前条目数（无索引 = 0）
    uint64_t read_handles;         // read 句柄缓存当前大小（fd+mmap 数）
} bitcask_status_ex_t;
```

两个结构都是调用方栈/静态分配；`bitcask_status` / `bitcask_status_ex` 写入字段后返回，**无堆分配、无需 free**。

### 7.8 `bitcask_needs_merge_t`

```c
typedef struct {
    int     needs;        // 0=不需要，1=需要
    char**  files;        // 候选文件路径列表（strdup 数组，可能为 NULL）
    size_t  files_count;
} bitcask_needs_merge_t;
```

`bitcask_needs_merge` 内部对每个 path 调 `strdup`，最后 malloc `char**` 数组；调用方负责 `bitcask_needs_merge_free`。

### 7.9 Meta 过滤结构

```c
typedef struct {
    bitcask_meta_value_type_t type;
    int64_t     i64;  // BOOL（0/1）与 INT64 用
    double      f64;  // FLOAT64 用
    const char* str;  // STRING 用（NUL 结尾；其它类型忽略）
} bitcask_meta_value_t;

typedef struct {
    const char*                 key;   // 必填，NUL 结尾
    bitcask_meta_op_t           op;
    bitcask_meta_value_t        value;        // IN/EXISTS 之外使用
    const bitcask_meta_value_t* values;       // 仅 IN：候选值数组
    size_t                      values_count; // 仅 IN
} bitcask_meta_condition_t;

typedef struct bitcask_meta_filter {
    int logic_or;  // 0=AND（默认语义），非 0=OR
    const bitcask_meta_condition_t*   conditions;
    size_t                            conditions_count;
    const struct bitcask_meta_filter* children;  // 子树数组（嵌套组合）
    size_t                            children_count;
} bitcask_meta_filter_t;
```

**所有权**：所有指针借调用方存储（栈上/静态构造即可），仅在 `*_filtered` 搜索调用期间读取；调用返回后即可释放——引擎内部会转换成自有表示。空树（无条件无子树）恒通过。

非法条件：`key == NULL`、`STRING` 值缺 `str`、`op`/`type` 越界、嵌套深度 > 32 → `BITCASK_ERR_INVALID_OPTION`。

> 过滤树只是**读端**。要让它有东西可过滤，写入时得给文档带上 meta blob——生产/读取
> 该 blob 的函数见 [§10.4](#104-meta-blob-编解码s39)。注意 `filter` 非空时**没有 meta 段的
> 文档一律不通过**（含 `Neq` / `Exists` 等否定式条件）。

---

## 8. 生命周期：打开与关闭

### 8.1 `bitcask_open`

```c
BITCASK_API bitcask_error_t bitcask_open(const char* dirname,
                                         const bitcask_options_t* opts,
                                         bitcask_t** out,
                                         bitcask_fault_t* fault);
```

| 参数 | 含义 |
|------|------|
| `dirname` | 数据目录路径（NUL 结尾）|
| `opts`    | 打开选项（`NULL`=使用默认值）|
| `out`     | 成功时 `*out` 指向新实例，失败时 `*out = NULL` |
| `fault`   | 错误详情（`NULL`=忽略）|

**返回**：`BITCASK_OK` 或错误码。

**打开模式三态**（由 `bitcask_options_t` 字段决定，C API 无独立 `open_mode` 枚举）：

| 模式 | `read_write` | `merge_only` | 语义 |
|------|-------------|--------------|------|
| 只读 | `0` | `0` | 默认；不允许任何写操作 |
| 读写 | `1` | `0` | 允许 put/delete/sync |
| merge-only | `0` | `1` | 仅执行 `bitcask_merge`，拒绝读写 |

可能错误：`BITCASK_ERR_IO`、`BITCASK_ERR_WRITE_LOCKED`、`BITCASK_ERR_INVALID_OPTION`（含同义词文件无法打开）、`BITCASK_ERR_MODE_MISMATCH`、`BITCASK_ERR_ANALYZER_MISMATCH`。

### 8.1b `bitcask_open_ex` + `bitcask_merge_policy_t`（6.4.0：merge 策略）

```c
typedef struct {
    int       frag_merge_trigger;        // 60（%）
    uint64_t  dead_bytes_merge_trigger;  // 512 MiB
    int       deletion_rate_trigger;     // 0 = 禁用（%；仅索引模式）
    int       frag_threshold;            // 40（%）
    uint64_t  dead_bytes_threshold;      // 128 MiB
    uint64_t  small_file_threshold;      // 10 MiB；0 = 禁用
    uint32_t  expiry_secs;               // 0 = 禁用
    uint32_t  expiry_grace_time;         // 0
    uint64_t  max_merge_size;            // 0 = 无上限
} bitcask_merge_policy_t;

BITCASK_API void bitcask_merge_policy_init(bitcask_merge_policy_t* policy);
BITCASK_API bitcask_error_t bitcask_open_ex(const char* dirname,
                                            const bitcask_options_t* opts,
                                            const bitcask_merge_policy_t* policy,
                                            bitcask_t** out,
                                            bitcask_fault_t* fault);
```

`bitcask::merge::PolicyOptions` 逐字段一一映射（此前 C API 拿不到它，只能吃缺省：
碎片 ≥ 60% 才触发 ⇒ 盘上占用上界 ≈ 2.5 × 活数据；桌面型宿主想收到 30–40%）。
`bitcask_merge_policy_init` 填的缺省**从 C++ 结构体抄**，与 `PolicyOptions{}` 逐字相同。

- `policy == NULL` ⇒ 与 `bitcask_open` **逐字节等价**；`bitcask_open` 本身就是
  `bitcask_open_ex(…, NULL, …)`，形状与行为一个字节没变。
- 百分比三格（`frag_merge_trigger` / `frag_threshold` / `deletion_rate_trigger`）
  取值 `[0, 100]`，越界 → `BITCASK_ERR_INVALID_OPTION`，`fault->detail` 点名哪格，
  `*out = NULL`，**不碰盘**（101 = 永不触发、-1 = 恒触发，两种都是静默的，所以拒）。
- ⚠️ `expiry_secs` 与 `bitcask_options_t.expiry_secs` 是**两格**：那格管 get/iter
  的可见性，这格管「整个文件都过期 ⇒ 可并」——上游 C++ 本来就是两格，这里不替
  调用方合并。
- 策略是 open-time 一次性读进去的（与 `opts` 同一条纪律），运行期改要重开。
- ⚠️ 为什么不放进 `bitcask_options_t`：那会改结构体布局 ⇒ ABI 破坏 ⇒ major bump
  （6.0.0 `keydir_cache_entries` 的先例）。独立结构体 + 新入口是纯加法，SOVERSION 6 不动。

### 8.1c `bitcask_open_ex2` + `bitcask_open_tuning_t`（6.6.0：开库调优）

```c
typedef struct {
    size_t    struct_size;         // bitcask_open_tuning_init 填 sizeof(本结构)
    int       segment_verify_crc;  // 1（缺省）= 开库逐节校验 BM25 段 CRC；0 = 只验页脚/目录
    size_t    seal_ram_budget_bytes;  // S92：在建 BM25 段 RAM 预算（缺省 16 MiB；0 = 关）
} bitcask_open_tuning_t;

BITCASK_API void bitcask_open_tuning_init(bitcask_open_tuning_t* tuning);
BITCASK_API bitcask_error_t bitcask_open_ex2(const char* dirname,
                                             const bitcask_options_t* opts,
                                             const bitcask_merge_policy_t* policy,
                                             const bitcask_open_tuning_t* tuning,
                                             bitcask_t** out,
                                             bitcask_fault_t* fault);
```

来源：下游 keel 转 coxswain 的账（`feedbacks/2026-09-23-search-open-resident-memory-no-c-api-knob.md`）
——`enable_search` 的库一打开，常驻内存约为盘上大小的 1.8 倍。

- `tuning == NULL` ⇒ 与 `bitcask_open_ex` **逐字节等价**（`bitcask_open_ex` 本身就是
  `bitcask_open_ex2(…, NULL, …)`）。
- **`struct_size` 是向后兼容的口子**：以后在尾部追加字段不再开新入口，库只读调用方
  `struct_size` 覆盖到的前缀，其余取缺省。**务必先 `init` 再改字段**；`struct_size`
  连首个字段都没覆盖（如 0）→ `BITCASK_ERR_INVALID_OPTION`，`*out = NULL`，不碰盘。
- `segment_verify_crc`：BM25 v2 段开库时是否逐节校验 CRC。
  - `1`（缺省）：校验。6.6.0 起走**分块定位读**，不再扫 mmap 映射——此前逐节校验
    会把整个 `bm25_segments/` 映射页扫进工作集（104 MB 段目录 ⇒ 开库即 104 MB 工作集），
    现在数据经 OS 文件缓存进一块 1 MiB 缓冲，校验强度不变。但开库仍要把段目录整读一遍
    I/O（冷缓存上百 MB 级是秒级）。
  - `0`：只校验页脚 / 目录 CRC 与节边界，节内容信任盘——可信盘上的冷启动加速。
    注意：盘上损坏会读出错误数据而不是报错，风险自担。
  - 只影响 BM25 段；向量磁盘段（IVF / DiskANN）不受此格控制。
- `seal_ram_budget_bytes`（S92 追加）：检索库在建 BM25 段的 RAM 预算，字节、近似记账、全部索引分片合计。
  新写的文档先进堆上的在建段，`bitcask_flush_index` 只让它可见、不落盘；超预算就地封口成盘上 mmap 段、交还堆内存。
  - 缺省 16 MiB（`init` 填）。按旧头文件编译的调用方（`struct_size` 不覆盖这一格）同样取缺省。
  - `0` = 关闭：回到 S92 之前的行为——在建段只在攒满 65536 篇 / 自动 checkpoint / close 时封口，句柄打开期间
    写入的每篇文档的倒排一直留在堆上（`feedbacks/2026-12-30-building-segment-unbounded-ram.md`）。
  - 预算越小封出的段越碎：S93 起每次封口后在维护线程上做 tiered merge 收敛（不等 checkpoint），收敛态段数
    ≤ 7 × 层数（`merge_fan_in` = 8），代价是合并写放大（每升一层每篇重写一次）；见 `doc/merge-policy-zh.md` §1.2。
- 与 `bitcask_merge_policy_t` 同一条纪律：不追加进 `bitcask_options_t`（改布局 ⇒ ABI 破坏）。

### 8.1d `bitcask_set_thread_limits`（6.6.0：进程级线程数上限）

```c
BITCASK_API bitcask_error_t bitcask_set_thread_limits(size_t index_workers,
                                                      size_t search_slots,
                                                      bitcask_fault_t* fault);
```

来源：`feedbacks/2026-09-23-c-api-no-search-thread-count-knob.md`——`enable_search` 首次
开库起约 `hardware_concurrency` 条线程，宿主没有口子压低。

**进程级而非每库**：这两处线程本来就是进程共享的（C API 的 registry 是进程级单例，见 §4.3）。

| 参数 | 管什么 | 0 = |
|---|---|---|
| `index_workers` | 索引池分片线程数（首个 search 库 open 时建池；另有 1 条串行道线程和 1 条维护线程） | `hardware_concurrency`（至少 2） |
| `search_slots` | 批量查询并发池（`task_arena`）槽数；**非 0 且 TBB 所有权为 `LIBRARY`（缺省）时顺带**用 `tbb::global_control` 把本库经 TBB 跑的并行段（查询内短语 / 通配 / 模糊 / HNSW 重排）的 worker 总数封到 `search_slots - 1`；所有权为 `HOST` 时只定池大小（§8.1f） | `hardware_concurrency`（至少 2），且不装 `global_control` |

两格都是 0 即 6.5.0 及以前的行为。

- **「第一个开 search 库的人定终身」**：须在首个 `enable_search = 1` 的 `bitcask_open*`
  之前调。之后池已按生效值建好：再调且值不同 → `BITCASK_ERR_INVALID_OPTION`，
  `fault->detail` 注明生效值，**不静默忽略**；值相同 → `BITCASK_OK`（幂等）。
  纯 KV 库的 open 不冻结，可在其后设置。
- 注意：`tbb::global_control` 管的是 TBB 运行时（进程级）：宿主若与本库共用同一份 TBB
  动态库，宿主自己的 TBB 并行也会被 `search_slots` 约束——不想这样就声明
  `BITCASK_TBB_OWNER_HOST`（§8.1f）。
- 等价于只改两个线程值、所有权不变的 `bitcask_runtime_configure`。
- 不管的：纯 KV 恢复的临时线程、`prefetch_threads` / 并行扫描的 `n_threads` 这类
  **单次调用级**的线程（调用返回即回收，本来就由调用方给数）。

### 8.1f `bitcask_runtime_configure` / `bitcask_runtime_info`（S90：TBB 所有权约定）

```c
typedef enum { BITCASK_TBB_OWNER_LIBRARY = 0, BITCASK_TBB_OWNER_HOST = 1 } bitcask_tbb_owner_t;

typedef struct {
    size_t              struct_size;
    bitcask_tbb_owner_t tbb_owner;      /* 缺省 LIBRARY */
    size_t              index_workers;  /* 同 §8.1d */
    size_t              search_slots;   /* 同 §8.1d */
} bitcask_runtime_options_t;

BITCASK_API void bitcask_runtime_options_init(bitcask_runtime_options_t* opts);
BITCASK_API bitcask_error_t bitcask_runtime_configure(const bitcask_runtime_options_t* opts,
                                                      bitcask_fault_t* fault);

BITCASK_API void bitcask_runtime_info_init(bitcask_runtime_info_t* info);
BITCASK_API bitcask_error_t bitcask_runtime_info(bitcask_runtime_info_t* info);
```

设计：[`designs/tbb-provider-design-zh.md`](../designs/tbb-provider-design-zh.md) §4.1。oneTBB 的 worker
池、`global_control`、`finalize` 都是**进程级**的；oneTBB 没有公开接口能查「进程里还有谁在用」，宿主也
可能在本库初始化之后才开始用，自动判断靠不住——所以由宿主**明说**谁管：

| 所有权 | `search_slots` 非 0 时建 `global_control` | `bitcask_shutdown` 调 `finalize` | 适用 |
|---|---|---|---|
| `LIBRARY`（缺省，与 S90 之前逐字相同） | 是 | 是；别人仍持 TBB → `BUSY` | 只有本库在用这份 TBB；bundled 私有副本 |
| `HOST` | 否：总上限归宿主，同样作用到本库 | 否：只停本库自己的线程 / arena，返回 `OK` | 宿主与本库共用一份共享 TBB（system / prefix / parent）且自己也在用 |

- **时机**：与 §8.1d 同一个冻结点——首个 `enable_search = 1` 的 `bitcask_open*` 之后，所有权与线程值一起
  冻结；再调且任何一项不同 → `BITCASK_ERR_INVALID_OPTION`（detail 注明生效值），相同 → `OK`。
- 宿主什么都不调时本库**不主动碰**进程级 TBB 设置：`search_slots` 缺省 0 不建 `global_control`；
  `finalize` 只在 `bitcask_shutdown` 里调，别人还在用时它只是立即返回失败、不影响对方。
- `HOST` 下宿主的责任：最后由**一个**从头到尾持 `task_scheduler_handle` 的一方阻塞 `finalize`
  （否则最后一份引用会被非阻塞地释放、worker 没人 join）；先 `bitcask_shutdown`（返回 `OK`、
  `tbb_state = HOST_OWNED`），再拆 TBB。
- **私有静态 TBB**（`bitcask_runtime_info().tbb_private == 1`：bundled 构建，或找到的 TBB 本身是静态库）
  只认 `LIBRARY`——宿主的上限与 finalize 都管不到它；传 `HOST` 返回 `BITCASK_ERR_INVALID_OPTION`，不静默忽略。
  线程值照常生效（`configure` 不是空函数）。
- `opts` 为 NULL / 没经 `_init`（`struct_size` 不够）/ `tbb_owner` 越界 → `BITCASK_ERR_INVALID_OPTION`。

`bitcask_runtime_info_t`（按 `struct_size` 只写调用方认得的前缀）：

| 字段 | 含义 |
|---|---|
| `tbb_provider` | `"bundled"` / `"system"` / `"prefix"` / `"parent"`（静态字符串） |
| `tbb_private` | 1 = 私有静态 TBB |
| `tbb_interface_compiled` / `tbb_interface_runtime` | 编译时 `TBB_INTERFACE_VERSION` / 进程里实际 TBB 的 `TBB_runtime_interface_version()` |
| `tbb_runtime_version` | 进程里实际 TBB 的版本串（静态字符串） |
| `tbb_owner` / `frozen` | 当前生效的所有权 / 是否已冻结 |
| `index_workers` / `search_slots` | 登记值（0 = 缺省，未解析） |

**版本自检**：`bitcask_open*` 首次调用时比较上面两个接口版本（结果缓存），运行时更旧 →
`BITCASK_ERR_TBB_TOO_OLD`，开库前就拒，不运行到一半出错。

### 8.1e `bitcask_meta_read`（S55：不开库读 meta）

```c
BITCASK_API bitcask_error_t bitcask_meta_read(const char* dirname,
                                               bitcask_meta_info_t** out,
                                               bitcask_fault_t* fault);
BITCASK_API void bitcask_meta_info_free(bitcask_meta_info_t* info);   /* NULL 安全 */
```

不开库、不拿锁读 `bitcask.meta`：拿到陌生目录先看它是什么库、建库配置是什么，再按记录打开（向量配置必须与 meta
完全一致；分析器可直接用 `BITCASK_ANALYZER_STORED`）。成功时 `*out` 指向 malloc 出的结构（用完 `bitcask_meta_info_free`）。

| 字段 | 含义 |
|---|---|
| `meta_version` | 5 / 6（6 = 用过原子批）|
| `index_mode` | 0 = KV，1 = 检索库 |
| `vector_metric` / `vector_dim` / `vector_quantized` / `vector_inmem_int8` / `vector_engine` | 建库时的向量配置（`dim = 0` = 无向量）|
| `icu_major` / `unicode_major` | 建索引时的 ICU / Unicode 主版本（0 = 未记录）|
| `analyzer_fingerprint` | C1 指纹（0 = 未记录）|
| `analyzer_recorded` | 1 = 下面的分析器配置有效（C2）；0 = 9.2.0 之前建 / 被旧二进制重写过 meta / KV |
| `analyzer_type` / `analyzer_min_n` / `analyzer_max_n` / `enable_stop_words` / `stop_words` / `min_token_length` / `max_token_bytes` / `enable_stemming` | 建库时的分析器配置；`stop_words` 是 NULL 结尾的自定义表，`NULL` = 内置表 |

| 返回 | 情形 |
|---|---|
| `BITCASK_ERR_INVALID_OPTION` | `dirname` / `out` 为 NULL |
| `BITCASK_ERR_NOT_FOUND` | 目录不存在 / 不是目录 / 没有 `bitcask.meta` |
| `BITCASK_ERR_BAD_CRC` | meta 损坏（magic、截断、CRC、字段取值非法）|
| `BITCASK_ERR_UNSUPPORTED_FORMAT` | 纪元门禁拒开的旧格式（v1～v4）/ 未知版本；detail 写明迁移还是重建 |
| `BITCASK_ERR_IO` | 其余读失败（`errnum` 有效）|

### 8.2 `bitcask_close`

```c
BITCASK_API void bitcask_close(bitcask_t* cask);
```

关闭并释放实例。内部调 `Cask::close()` 后 delete 句柄包装。`cask` 句柄此后不可使用。`cask == NULL` 是 no-op。**注意**：`bitcask_close` 调用 `delete`，因此句柄本身被 free——之后任何使用该指针的调用返回 `BITCASK_ERR_CLOSED`，不崩溃。

**内存配对**：`bitcask_open` ↔ `bitcask_close`。

### 8.3 `bitcask_shutdown`（拆除后台线程，供卸载动态库）

```c
BITCASK_API bitcask_error_t bitcask_shutdown(bitcask_fault_t* fault);
```

本库在进程里留有常驻后台线程：索引池（`index_workers` 条分片线程 + 1 条串行道线程 +
1 条维护线程，首个 search 库 open 时建）、Search 池（`task_arena`）与 TBB worker。宿主要在进程存活
期间卸载动态库（`dlclose` / `FreeLibrary` / JVM FFM 关闭 `Arena` / .NET
`NativeLibrary.Free`）时，先调本函数把它们拆掉。不调就卸载：这些线程仍在跑本库的
代码——Linux/glibc 上实测表现为库**卸不掉**（`dlclose` 后仍驻留映射），其它平台 /
libc 上有崩溃风险。进程退出前不打算卸载的宿主**不需要**调用。

依次做三件事：

1. 停索引池，join 其全部线程；
2. 释放 Search 池对 TBB 运行时的引用；
3. `tbb::finalize`：阻塞直到 TBB worker 线程全部退出。

| 返回 | 含义 |
|---|---|
| `BITCASK_OK` | 后台线程已全部退出，可卸载 |
| `BITCASK_ERR_BUSY` | 仍有库打开（第 1 步前就返回，什么都不动），或第 3 步未能等到 TBB 收尾；`fault->detail` 注明哪种。**不可卸载**，但库仍完全可用 |

前置条件（宿主负责）：

- 所有 `bitcask_t` 已 `bitcask_close`，迭代器已 release。
- 不与本库的任何其它调用并发；不得在 `log_fn` / `bitcask_scan_fn` 回调里调。
- **除调用线程外，曾进入过本库 TBB 并行段的其它线程须已退出**。TBB 在这些线程上留有
  线程局部状态，只在线程退出时释放（调用线程自己的那份由本函数清掉）。会进入并行段的
  调用：带 search 的 open（恢复）、文本 / 向量检索（尤其 `_batch`）、merge 等。
  JVM / .NET 线程池里执行过这些调用的常驻线程是典型违例——要么把对本库的调用收到一条
  专用线程上、shutdown 前结束它，要么接受 `BUSY` 并放弃卸载。
- TBB 运行时是进程级的：宿主若与本库共用同一份 TBB 动态库且自己也在用，第 3 步返回
  `BUSY`（不会强拆宿主的 TBB）。这种宿主应声明 `BITCASK_TBB_OWNER_HOST`（§8.1f）：
  第 3 步整个跳过，第 1、2 步完成即返回 `OK`——TBB worker 里已不再有本库代码，可以卸载本库，
  TBB 由宿主最后统一拆。
- bundled 构建（私有静态 TBB）：宿主自己的 TBB 是另一份，挡不住本库这份的 finalize。

`bitcask_shutdown_ex`（S90）：同一件事，另把各步做了什么写进 report（可 NULL；非 NULL 须先
`bitcask_shutdown_report_init`，否则 `INVALID_OPTION`）。`bitcask_shutdown(fault)` = `bitcask_shutdown_ex(NULL, fault)`。

```c
typedef enum {
    BITCASK_TBB_NOT_ATTEMPTED    = 0,  /* 还有库打开，没走到 TBB 这一步 */
    BITCASK_TBB_FINALIZED        = 1,  /* LIBRARY：finalize 成功（或 TBB 从未初始化） */
    BITCASK_TBB_STILL_REFERENCED = 2,  /* LIBRARY：别的线程 / 宿主仍持 TBB（返回 BUSY） */
    BITCASK_TBB_HOST_OWNED       = 3,  /* HOST：按约定不 finalize */
} bitcask_tbb_state_t;

typedef struct {
    size_t              struct_size;
    size_t              open_databases;     /* >0 ⇒ BUSY，什么都没动 */
    int                 index_pool_joined;  /* 1 = 索引池线程已 join（或从未建） */
    int                 arenas_released;    /* 1 = Search 池已 terminate（或从未建） */
    bitcask_tbb_state_t tbb_state;
} bitcask_shutdown_report_t;

BITCASK_API void bitcask_shutdown_report_init(bitcask_shutdown_report_t* report);
BITCASK_API bitcask_error_t bitcask_shutdown_ex(bitcask_shutdown_report_t* report,
                                                bitcask_fault_t* fault);
```

其它语义：

- shutdown 之后（无论成败）库仍可继续使用：再 open 时各池按 `bitcask_set_thread_limits`
  冻结的值懒重建（§8.1d 的上限不随 shutdown 解冻）。可重复调用；并发调用内部串行。
- 从未初始化过任何池时直接返回 `BITCASK_OK`（不为 finalize 去建 TBB 运行时）。
- 边角：若 TBB 的最后一份引用是由「另一条线程退出」释放的，TBB 走非阻塞拆除，其 worker
  异步离场——只跑 libtbb 自己的代码，不碍卸载 libbitcask；宿主若紧接着连 libtbb 一起
  卸载，存在一个很短的窗口。

---

## 9. KV 操作

### 9.1 `bitcask_get`

```c
BITCASK_API bitcask_error_t bitcask_get(bitcask_t* cask,
                                        bitcask_slice_t key,
                                        bitcask_get_result_t** out,
                                        bitcask_fault_t* fault);
```

成功返回 `BITCASK_OK`，`*out` 指向新建结果（`malloc`，内含 malloc 的 value/meta/vector 缓冲），调用方负责 `bitcask_get_result_free`。key 不存在返回 `BITCASK_ERR_NOT_FOUND`，`*out = NULL`。

### 9.2 `bitcask_put`

```c
BITCASK_API bitcask_error_t bitcask_put(bitcask_t* cask,
                                        bitcask_slice_t key,
                                        bitcask_slice_t value,
                                        uint64_t tstamp,
                                        bitcask_fault_t* fault);
```

`tstamp = 0` 表示使用当前时间。

### 9.3 `bitcask_put_ex`（带 per-key TTL）

```c
BITCASK_API bitcask_error_t bitcask_put_ex(bitcask_t* cask,
                                           bitcask_slice_t key,
                                           bitcask_slice_t value,
                                           uint64_t tstamp,
                                           uint64_t expiry_at,
                                           bitcask_fault_t* fault);
```

`expiry_at` = 绝对 unix 秒（`0` = 永不过期，等价 `bitcask_put`）。过期后 `get` / `iter` 视作不存在，空间 merge 时回收。

### 9.4 `bitcask_delete`

```c
BITCASK_API bitcask_error_t bitcask_delete(bitcask_t* cask,
                                           bitcask_slice_t key,
                                           uint64_t tstamp,
                                           bitcask_fault_t* fault);
```

软删除（写入墓碑）。`tstamp = 0` 使用当前时间。

### 9.5 `bitcask_sync`

```c
BITCASK_API bitcask_error_t bitcask_sync(bitcask_t* cask,
                                         bitcask_fault_t* fault);
```

`fsync` active data file（macOS 上是 `F_FULLFSYNC`，约 4 ms / 次）。`o_sync` 模式下 no-op（已每条 fsync）。

### 9.6 `bitcask_close_write_file`

```c
BITCASK_API bitcask_error_t bitcask_close_write_file(bitcask_t* cask,
                                                     bitcask_fault_t* fault);
```

关 active write file，释放 write lock。下次 `put` 自动重开。

### 9.7 `bitcask_get_result_free`

```c
BITCASK_API void bitcask_get_result_free(bitcask_get_result_t* result);
```

**所有权**：`result == NULL` 是 no-op；否则依次 `free(value.data)` / `free(meta.data)` / `free(vector)`，最后 `free(result)`（实现见 `c_api/bitcask_kv.cpp::bitcask_get_result_free`）。

**内存配对**：`bitcask_get` ↔ `bitcask_get_result_free`。

### 9.8 `bitcask_get_doc`（S41：读回命名字段）

```c
BITCASK_API bitcask_error_t bitcask_get_doc(bitcask_t* cask,
                                            bitcask_slice_t key,
                                            bitcask_get_doc_result_t** out,
                                            bitcask_fault_t* fault);
```

读取结构化文档并交出命名字段；盘上 field id 由 `field.schema` 翻译回原名。
定位、TTL、CRC、merge-retry 语义同 `bitcask_get`。key 不存在或已过期返回
`BITCASK_ERR_NOT_FOUND`；DocValue 解码失败或 field id 缺 schema 名返回
`BITCASK_ERR_IO`。既有 `bitcask_get` 的布局与语义零改动。

### 9.9 `bitcask_get_doc_result_free`

```c
BITCASK_API void bitcask_get_doc_result_free(bitcask_get_doc_result_t* result);
```

**所有权**：`result == NULL` 是 no-op；否则依次释放 `value.data` / `meta.data` /
`vector` / 每个 `fields[i].name` / `fields[i].value.data` / `fields` 数组，最后
释放 `result`。内存配对：`bitcask_get_doc` ↔ `bitcask_get_doc_result_free`。

---

## 10. 结构化文档与批量写

### 10.1 `bitcask_put_doc`

```c
BITCASK_API bitcask_error_t bitcask_put_doc(bitcask_t* cask,
                                            bitcask_slice_t key,
                                            const bitcask_doc_input_t* doc,
                                            uint64_t tstamp,
                                            bitcask_fault_t* fault);
```

写入结构化文档（索引模式）。`doc == NULL` 返回 `BITCASK_ERR_INVALID_OPTION`。

### 10.1b `bitcask_put_doc_ex`（S39：带命名字段）

```c
BITCASK_API bitcask_error_t bitcask_put_doc_ex(bitcask_t* cask,
                                               bitcask_slice_t key,
                                               const bitcask_doc_input_ex_t* doc,
                                               uint64_t tstamp,
                                               bitcask_fault_t* fault);
```

`fields_count == 0` 时与 `bitcask_put_doc` 完全同义。字段结构与语义见 [§7.3](#73-bitcask_doc_input_t--bitcask_doc_input_ex_t)。

- `doc == NULL`、`fields == NULL && fields_count > 0`、任一 `name`/`value` 切片非法
  （`data == NULL && size != 0`）→ `BITCASK_ERR_INVALID_OPTION`，零副作用。
- `fields` 数组借调用方存储，仅在调用期间读取；字段名在库内按值拷贝并 intern。

**这条补的是一个死 API**：S39 之前，纯 C 建的库无从写入命名字段，`bitcask_search_fields`
的 `field:term` 在这类库上永远 0 命中。

### 10.1c `bitcask_update_doc`（S61：文档部分更新）

```c
typedef struct {
    const bitcask_doc_field_t*  set_fields;      size_t set_fields_count;
    const bitcask_slice_t*      remove_fields;   size_t remove_fields_count;
    const bitcask_meta_entry_t* set_meta;        size_t set_meta_count;
    const char* const*          remove_meta;     size_t remove_meta_count;
} bitcask_doc_patch_t;

BITCASK_API bitcask_error_t bitcask_update_doc(bitcask_t* cask, bitcask_slice_t key,
                                              const bitcask_doc_patch_t* patch,
                                              uint64_t tstamp, uint64_t* out_ord,
                                              bitcask_fault_t* fault);
```

只改命名字段与 meta 的若干键：`set_fields` 新增或整值替换（name 非空），`remove_fields` 删除，
`set_meta` 新增或替换（值表示同 [§10.4](#104-meta-blob-编解码s39) 的 `bitcask_meta_entry_t`），`remove_meta` 删除；
要删的本来不存在 ⇒ 忽略。正文、向量、per-key 过期时刻原样保留；fields 保持原顺序、新字段追加在后。

- 引擎内原子读-改-写：读当前版本 → 套补丁 → 条件写回（期望版本不变）；读写之间被并发写改过就重读重试，
  至多 16 次，仍冲突 ⇒ `BITCASK_ERR_CONDITION_FAILED`（调用方可再试）。不必外部加锁。
- key 不存在 / 已删 / 已过期 ⇒ `BITCASK_ERR_NOT_FOUND`；只读 / merge_only ⇒ `BITCASK_ERR_READ_ONLY`。
- 同一名字 / 键重复或既 set 又 remove、空字段名、`count > 0` 而数组为 NULL ⇒ `BITCASK_ERR_INVALID_OPTION`，零副作用。
- `out_ord` 可为 NULL；非 NULL 时成功写回新版本 LSN（同 `bitcask_get_doc` 的 `ord`）。
- ⚠️ **不省盘**：bitcask 只追加写，新版本仍是一条完整记录、整篇重建索引。省掉的是调用方的读-改-写往返与竞态。

### 10.2 `bitcask_put_batch`（批量写）

```c
BITCASK_API bitcask_error_t bitcask_put_batch(bitcask_t* cask,
                                              const bitcask_kv_pair_t* items,
                                              size_t n,
                                              uint64_t tstamp,
                                              bitcask_fault_t* fault);
```

语义同逐条 `bitcask_put`，但整批一次提交：记录聚合写入、单次 flush 后才应用到 IndexAuthority / OKI 并返回——**本进程内 all-or-nothing 可见**。`items` 借调用方存储；校验（key/value 大小）在任何写之前全批完成。

- `n == 0`：no-op，返回 `BITCASK_OK`。
- `items == NULL && n > 0`：`BITCASK_ERR_INVALID_OPTION`。
- durability 与单条 `put` 的 sync 策略一致（`o_sync` 即时；`sync_every_n > 0` 整批一次组提交；否则由 `bitcask_sync` 控制）。
- 失败返回时整批不可见（磁盘可能残留前缀，重启后可见——与连续单条 `put` 的崩溃语义一致）。

### 10.3 原子批与多键事务（S34/S35：`bitcask_put_batch_atomic` / `bitcask_txn_*`）

```c
typedef struct {
    uint8_t         op;     /* 0 = put, 1 = remove（remove 忽略 value） */
    bitcask_slice_t key;
    bitcask_slice_t value;
} bitcask_txn_op_t;

BITCASK_API bitcask_error_t bitcask_put_batch_atomic(bitcask_t* cask,
                                                     const bitcask_txn_op_t* ops,
                                                     size_t n_ops,
                                                     bitcask_fault_t* fault);
BITCASK_API bitcask_error_t bitcask_txn_commit(bitcask_t* cask,
                                               const bitcask_txn_op_t* ops,
                                               size_t n_ops,
                                               int sync_on_commit,
                                               bitcask_fault_t* fault);
BITCASK_API bitcask_error_t bitcask_txn_recover(bitcask_t* cask,
                                                size_t* out_replayed,
                                                bitcask_fault_t* fault);
BITCASK_API bitcask_error_t bitcask_txn_pending_count(bitcask_t* cask,
                                                      size_t* out_count,
                                                      bitcask_fault_t* fault);
```

S35 引擎原子批（设计 `doc/atomic-batch-design-zh.md`；模式原理 `doc/multikey-txn-zh.md`）。崩溃原子性（A）+ 持久性（D）。S63 起提交对并发读者一次性生效，但**不是快照隔离**（I）：两次读之间仍可能插入一个完整提交；一致读用 S46 的 `*_cond` 两个函数和 check op（按 key 的 ord 做前置条件，见下）。key 命名空间 `_txn:` 保留。

- `bitcask_put_batch_atomic`：引擎原子批直通——崩溃/掉电后整批要么全可见要么全不可见；S63 起对并发读者一次性生效。同 key 多次出现时最后一个 op 生效；各 key 之间没有可观察的先后（不校验重复）。**首次调用把目录 meta 懒升级为 v6**（旧于 5.1.0 的读端拒开该目录；从不调用则停留 v5）。durability 同 `bitcask_put_batch`。只含 check op 的批在写锁内校验后返回，不写字节、不分配 ord、不升级 meta。
- `bitcask_txn_commit`：= 原子批 + 事务级校验（空批 / 空 key / 重复 key / `_txn:` 前缀 → `BITCASK_ERR_INVALID_OPTION` 零副作用）。`sync_on_commit` 非零 = 提交后显式 fsync（防掉电丢批——原子性与持久性正交）。
- `bitcask_put_batch_atomic_ex` / `bitcask_txn_commit_ex`（下游反馈 2026-10-06，纯加法）：op 数组换成 `bitcask_txn_op_ex_t`，多一种 `op = 2`（put_doc）——写结构化文档，编码与索引登记同 `bitcask_put_doc_ex`（meta / vector / fields / expiry_at 都能进批），`value` 被忽略，`doc` 必填（`NULL` → `BITCASK_ERR_INVALID_OPTION`，零副作用）；`op = 0 / 1` 与旧结构同义。其余语义分别同上两条。典型用途：文档与它的二级索引项同批落盘（改 meta 时 put 文档 + put 新索引项 + remove 旧索引项一批完成）。

  ```c
  typedef struct {
      uint8_t                       op;     /* 0 = put, 1 = remove, 2 = put_doc */
      bitcask_slice_t               key;
      bitcask_slice_t               value;  /* op = 0 时用；1 / 2 忽略 */
      const bitcask_doc_input_ex_t* doc;    /* op = 2 必填；0 / 1 忽略 */
  } bitcask_txn_op_ex_t;
  ```
- `bitcask_put_batch_atomic_cond` / `bitcask_txn_commit_cond`（S46，下游反馈 2026-11-17，纯加法）：带前置条件的原子批 / 事务——乐观并发，取代外部锁做读-改-写。`expect = 1`：key 当前不存在（从未写过 / 已删 / 已过期，口径同 `bitcask_get` 返回 `BITCASK_ERR_NOT_FOUND`）；`expect = 2`：key 当前存在且 ord（`bitcask_get_result_t.ord`）`== expect_ord`。`op = 3`（check）只校验不写，`expect` 必须非 0。全部条件在写锁内、任何字节落盘前对照**批开始前**的状态判断；任一不成立 ⇒ `BITCASK_ERR_CONDITION_FAILED`（不是故障：重读后重试），整批零副作用，`*out_failed_op` = 首个不成立的 op 下标（其余情况为 `SIZE_MAX`）。成功时 `out_ords[i]` = 第 i 个 op 落盘记录的 ord（check 为 0），可直接用作下一轮 `expect = 2` 的期望值。`out_ords`（`n_ops` 个元素）与 `out_failed_op` 可为 `NULL`。其余语义分别同 `_ex` 两个函数（txn 版仍校验 key 互不重复）。ord 契约：一个 key 的 ord 只在它被写入时改变——merge、重开、索引重建都不改变它。

  ```c
  typedef struct {
      uint8_t                       op;          /* 0 put, 1 remove, 2 put_doc, 3 check */
      uint8_t                       expect;      /* 0 none, 1 absent, 2 ord_equals */
      uint64_t                      expect_ord;  /* 仅 expect = 2 */
      bitcask_slice_t               key;
      bitcask_slice_t               value;       /* op = 0 时用 */
      const bitcask_doc_input_ex_t* doc;         /* op = 2 必填 */
  } bitcask_cond_op_t;
  ```
- `bitcask_txn_recover` / `bitcask_txn_pending_count`（B2 起恒返回 0）：方案 B 意图重放已删除（意图日志从未随发布版本存在）；签名保留。`out_replayed` 可为 `NULL`。
- `bitcask_txn_pending_count`：legacy 巡检；S35 后正常恒 0。

### 10.4 Meta blob 编解码（S39）

`bitcask_doc_input_t.meta` 收的是「V5 结构化 KV」二进制 blob。S39 之前 C 侧既没有
编码器也没有解码器：要用 [§7.9](#79-meta-过滤结构) 那棵过滤树，调用方得照着
`include/bitcask/meta_codec.hpp` 的格式自己拼 varint；`bitcask_get_result_t.meta`
拿回来也只能当裸字节看。本组补齐两端，全部是纯函数（不碰 `bitcask_t*`），线程安全、
可重入、无 I/O。

```c
typedef struct {
    const char*          key;    // 必填，NUL 结尾 UTF-8
    bitcask_meta_value_t value;  // 复用 §7.9 的值表示
} bitcask_meta_entry_t;

BITCASK_API bitcask_error_t bitcask_meta_encode(const bitcask_meta_entry_t* entries,
                                                size_t n,
                                                bitcask_slice_t* out_blob,
                                                bitcask_fault_t* fault);
BITCASK_API void bitcask_meta_blob_free(bitcask_slice_t* blob);
```

**排序由库内做。** 格式有一条不变式：entry 必须按 key 字典序升序且不重复——
`meta_lookup` 靠它「遇到更大的 key 即提前退出」。C++ 侧只有 `assert` 兜底，Release
（`NDEBUG`）下顺序错了不报错，而是过滤**静默**失配。故本编码器不要求调用方预排序，
内部自己排；重复 key 判为调用方错误：

- 重复 key、`key == NULL`、`STRING` 缺 `str`、`type` 越界 → `BITCASK_ERR_INVALID_OPTION`，
  `*out_blob` 保持空（`fault.detail` 给出具体 key）。
- `n == 0` → `BITCASK_OK` + 空 blob（`data = NULL, size = 0`，**无需 free**），语义等价「不带 meta」。
- 成功时 `*out_blob` 指向 `malloc` 缓冲，用完调 `bitcask_meta_blob_free`（幂等，接受 `NULL`）。

读回一侧是零拷贝视图，不需要任何释放：

```c
typedef struct {
    bitcask_meta_value_type_t type;
    int64_t         i64;  // BOOL（0/1）与 INT64
    double          f64;  // FLOAT64
    bitcask_slice_t str;  // STRING：借 blob 内存，不保证 NUL 结尾，用 str.size
} bitcask_meta_value_view_t;

BITCASK_API int bitcask_meta_lookup(bitcask_slice_t blob, const char* key,
                                    bitcask_meta_value_view_t* out_value);

typedef struct { size_t offset; uint64_t remaining; } bitcask_meta_iter_t;
BITCASK_API int bitcask_meta_iter_begin(bitcask_slice_t blob, bitcask_meta_iter_t* it);
BITCASK_API int bitcask_meta_iter_next(bitcask_slice_t blob, bitcask_meta_iter_t* it,
                                       bitcask_slice_t* out_key,
                                       bitcask_meta_value_view_t* out_value);
```

- `bitcask_meta_lookup`：单 key 查询，不全量解码（引擎过滤热路径走的就是这条）。
  命中返回 1，未命中 / blob 为空 / 格式非法返回 0 并把 `*out_value` 置 NULL 类型。
- 遍历游标零分配、无需释放，key 按升序给出；`out_key` / `out_value` 允许为 `NULL`。
  blob 必须在整个遍历期间保持有效（视图借的是它的内存）。
- 损坏的 blob 不报错，`iter_next` 提前返回 0 收尾——与 `meta_lookup` 的「非法即未命中」一致。

`bitcask_meta_value_view_t` 与 `bitcask_meta_value_t` 的唯一区别是字符串表示：后者的
`str` 是调用方提供的 NUL 结尾串（用于构造过滤/编码输入），前者是借 blob 的
`{ptr, len}` 切片（用于读出）。

用法：

```c
bitcask_meta_entry_t es[2] = {0};
es[0].key = "price"; es[0].value.type = BITCASK_META_VALUE_INT64;  es[0].value.i64 = 42;
es[1].key = "author"; es[1].value.type = BITCASK_META_VALUE_STRING; es[1].value.str = "david";

bitcask_slice_t meta = {0};
bitcask_meta_encode(es, 2, &meta, &fault);   /* 无需预排序 */

bitcask_doc_input_ex_t doc = {0};
doc.text.data = "hello world"; doc.text.size = 11;
doc.meta = meta;
bitcask_put_doc_ex(cask, key, &doc, 0, &fault);
bitcask_meta_blob_free(&meta);

/* 读回 */
bitcask_get_result_t* g = NULL;
bitcask_get(cask, key, &g, &fault);
bitcask_meta_value_view_t v;
if (bitcask_meta_lookup(g->meta, "price", &v) && v.type == BITCASK_META_VALUE_INT64) {
    printf("price=%lld\n", (long long)v.i64);
}
bitcask_get_result_free(g);
```

---

## 11. 迭代与并行扫描

### 10.4b 字符串数组 meta（S62）

```c
/* 枚举追加 */
BITCASK_META_VALUE_STRING_ARRAY = 5;                 /* bitcask_meta_value_type_t */
BITCASK_META_OP_CONTAINS = 8; BITCASK_META_OP_CONTAINS_ANY = 9;   /* bitcask_meta_op_t */

typedef struct {
    const char*            key;
    bitcask_meta_value_t   value;        /* type == STRING_ARRAY ⇒ 看 items */
    const bitcask_slice_t* items;
    size_t                 items_count;
} bitcask_meta_entry_ex_t;

BITCASK_API bitcask_error_t bitcask_meta_encode_ex(const bitcask_meta_entry_ex_t* entries, size_t n,
                                                 bitcask_slice_t* out_blob, bitcask_fault_t* fault);
BITCASK_API int bitcask_meta_array_next(bitcask_slice_t region, size_t* cursor,
                                        bitcask_slice_t* out_item);
BITCASK_API bitcask_error_t bitcask_update_doc_ex(bitcask_t* cask, bitcask_slice_t key,
                                                 const bitcask_doc_patch_ex_t* patch, uint64_t tstamp,
                                                 uint64_t* out_ord, bitcask_fault_t* fault);
```

- **写**：`bitcask_meta_encode_ex` 编码含数组的 meta（其余规则同 `bitcask_meta_encode`）；部分更新用 `bitcask_update_doc_ex`
  （补丁里的 `set_meta` 是 `bitcask_meta_entry_ex_t`）。旧入口 `bitcask_meta_encode` / `bitcask_update_doc` 给
  `STRING_ARRAY` ⇒ `BITCASK_ERR_INVALID_OPTION`（报文指向 `_ex`）。
- **读**：`bitcask_meta_lookup` / `bitcask_meta_iter_next` 签名与视图布局不变；数组时 `type = STRING_ARRAY`、`i64 = 元素个数`、
  `str = 元素区间`，用 `bitcask_meta_array_next(view.str, &cursor, &item)` 逐个取（cursor 从 0 起，零分配）。
- **过滤**：`CONTAINS` 用 `value`、`CONTAINS_ANY` 用 `values`（都必须是 `STRING`）。存储值是数组 ⇒ 任一元素命中；是 string ⇒
  等于即命中；其它 / 不存在 ⇒ 不过。既有操作符碰到数组按类型不匹配（`EQ` / `IN` / `GT…` 不过，`NEQ` 过）。旧库收到 8 / 9 ⇒
  `BITCASK_ERR_INVALID_OPTION`。
- ⚠️ **纪元**：第一次把含数组值的 meta 写进目录（`bitcask_put_doc_ex` / 原子批 / 事务 / `bitcask_update_doc_ex`）之前，
  `bitcask.meta` 懒升 **v7**（`bitcask_meta_info_t.meta_version == 7`）——≤ 11.2 的旧版本从此打不开这个目录（干净拒开）。
  不写数组的目录停在 v5 / v6。混跑新旧版本的部署要先全部升级再开始写数组。

### 11.1 `bitcask_iter_start`

```c
BITCASK_API bitcask_error_t bitcask_iter_start(bitcask_t* cask,
                                               int maxage,
                                               int maxputs,
                                               int see_tombstones,
                                               bitcask_iter_t** out,
                                               bitcask_fault_t* fault);
```

启动迭代器快照。

- `maxage`：freshness 容忍度（`-1`=不限）
- `maxputs`：容忍的 pending puts 数（`-1`=不限）
- `see_tombstones`：`0`=跳过墓碑，`1`=包含
- 返回 `BITCASK_OK` 或 `BITCASK_ERR_INVALID_OPTION`（快照过期，caller 重试）

**内存配对**：`bitcask_iter_start` ↔ `bitcask_iter_release`。

#### `bitcask_iter_start_prefix`（S33-6）

```c
BITCASK_API bitcask_error_t bitcask_iter_start_prefix(bitcask_t* cask,
                                                      int maxage,
                                                      int maxputs,
                                                      int see_tombstones,
                                                      bitcask_slice_t key_prefix,
                                                      bitcask_iter_t** out,
                                                      bitcask_fault_t* fault);
```

带 key 前缀过滤的迭代器快照（C++ `CaskIter::start(..., key_prefix)` 在 C 侧的补齐）。`key_prefix` 为空切片（`{NULL, 0}`）时与 `bitcask_iter_start` 完全等价——后者就是以空切片调用本函数。

- 过滤发生在索引权威快照层（不读 value）；扫描仍是 O(全表) 遍历，省的是不匹配 key
  的 value 读取与跨界拷贝。
- 有序范围扫描（O(range)）请用本章 §11.7 `bitcask_range_iter_*`。
- 其余参数、返回码、内存配对同 `bitcask_iter_start`。

### 11.2 `bitcask_iter_next`

```c
BITCASK_API int bitcask_iter_next(bitcask_iter_t* iter,
                                  bitcask_iter_entry_t* entry,
                                  bitcask_fault_t* fault);
```

返回值：

| 返回 | 含义 |
|------|------|
| `1`  | 有数据（`entry` 已填充，key/value 指向 malloc 缓冲）|
| `0`  | 迭代结束 |
| `< 0` | 错误（`fault` 已回填）|

**所有权**：`entry` 内的 `key.data` / `value.data` 是 malloc 缓冲，**每次返回 `1` 后调用方必须调 `bitcask_iter_entry_free`**。

### 11.3 `bitcask_iter_next_batch`

```c
BITCASK_API int bitcask_iter_next_batch(bitcask_iter_t* iter,
                                        bitcask_iter_entry_t* entries,
                                        size_t max_n,
                                        bitcask_fault_t* fault);
```

取最多 `max_n` 条。返回取到的条数（`0`=迭代结束），`< 0`=错误。`entries` 是调用方分配的数组，`max_n` 为数组大小。

**所有权**：

- 返回 `>= 0`：每条 entry 的 key/value 是 malloc 缓冲，调用方**逐条**调 `bitcask_iter_entry_free`。
- 返回 `< 0`（错误）：**实现已释放中途填充的条目缓冲**——调用方无需（也不可）对 `entries` 做任何 free（见 `c_api/bitcask_kv.cpp::bitcask_iter_next_batch` 中错误路径的释放循环）。

### 11.3a `bitcask_iter_next_batch_view`（S75，免分配批视图）

```c
typedef struct {
    bitcask_slice_t key;
    bitcask_slice_t value;   /* 墓碑恒空 */
    bitcask_slice_t meta;    /* bitcask_iter_start_ex 的 want_meta 非 0 时填，否则空 */
    uint64_t        tstamp;
    uint32_t        file_id;
    uint64_t        offset;
    uint32_t        total_sz;
    int             is_tombstone;
    uint64_t        ord;
} bitcask_iter_entry_view_t;

BITCASK_API int bitcask_iter_next_batch_view(bitcask_iter_t* iter,
                                             bitcask_iter_entry_view_t* entries,
                                             size_t max_n,
                                             bitcask_fault_t* fault);
```

取最多 `max_n` 条（单条用 `max_n = 1`）。遍历语义、快照一致性、墓碑 / 前缀 / meta 过滤都与 `bitcask_iter_next_batch_ex` 相同，区别只在所有权：**整批零堆分配，调用方不释放任何东西**。`entries` 是调用方分配的数组（纯值结构，可栈分配 / 复用）。

- 返回取到的条数（`0` = 迭代结束），`< 0` = 错误（`fault` 已填，**整批不可依赖**）。`iter` / `entries` 为 NULL 或 `max_n == 0` 返回 `-1`。
- ⚠ **有效期**：`entries` 里的切片只在本迭代器的**下一次推进调用之前**有效——`bitcask_iter_next` / `_ex` / `_batch` / `_batch_ex` / `_batch_view`、`bitcask_iter_release` 都算推进；`bitcask_close` 不算（映射被迭代器钉住 / 记录在迭代器里，close 之后仍可读完当前批，读完再 `bitcask_iter_release`——release 与迭代器析构不访问 cask 句柄）。`bitcask_close` 之后**不可再推进**（句柄已销毁）。要保留请当下复制。
- 典型误用：先把一批 key 记进自己的数组，回头再读 value——中间只要调过一次 next，记下的切片就悬垂了。
- 空 key / value / meta 的切片是 `{NULL, 0}`（与 `*_ex` 对空 meta / 空值的表示一致）。

### 11.4 `bitcask_iter_release`

```c
BITCASK_API void bitcask_iter_release(bitcask_iter_t* iter);
```

释放迭代器（可提前调用，之后不可再用）。`iter == NULL` 是 no-op。内部 `delete` 句柄包装。

### 11.5 `bitcask_iter_entry_free`

```c
BITCASK_API void bitcask_iter_entry_free(bitcask_iter_entry_t* entry);
```

释放 entry 内部缓冲（key/value 的 malloc 缓冲），并把 `data` 置 `NULL`、`size` 置 `0`。`entry == NULL` 是 no-op。

**内存配对**：`bitcask_iter_next` / `_next_batch` 的每条 entry ↔ `bitcask_iter_entry_free`（返回 `1` 时调用；错误路径实现已自行释放）。

### 11.6 `bitcask_parallel_scan`：并行全表扫描

```c
typedef void (*bitcask_scan_fn)(void* ctx,
                                bitcask_slice_t key,
                                bitcask_slice_t value);

BITCASK_API bitcask_error_t bitcask_parallel_scan(bitcask_t* cask,
                                                  size_t n_threads,
                                                  bitcask_scan_fn fn,
                                                  void* ctx,
                                                  size_t* out_count,
                                                  bitcask_fault_t* fault);
```

单次快照所有 live key（调用线程串行，仅拷 key），按 `n_threads` 分段并发 `get` 读值并调 `fn`——把"多线程读安全"用于 analytics / export / reindex。

- `n_threads == 0` → `hardware_concurrency()`。
- `*out_count`（可为 NULL）= 遍历到的 key 数。
- **回调可能来自多个工作线程并发调用**——回调内写共享状态须自行加锁/用原子。
- `key` / `value` 是零拷贝 view，**仅在本次回调内有效**（需保留请自行拷贝）。
- 并发删除致某 key `get` 时 not-found → 跳过（near-real-time）；IO/CRC 错误 → 停止并返回。
- `cask` 已 close → `BITCASK_ERR_CLOSED`。

**所有权**：回调参数 `key` / `value` 是非拥有视图，无需 free。

#### `bitcask_parallel_scan_prefix`（S33-6）

```c
BITCASK_API bitcask_error_t bitcask_parallel_scan_prefix(bitcask_t* cask,
                                                         size_t n_threads,
                                                         bitcask_slice_t key_prefix,
                                                         bitcask_scan_fn fn,
                                                         void* ctx,
                                                         size_t* out_count,
                                                         bitcask_fault_t* fault);
```

带 key 前缀过滤的并行扫描。过滤在快照阶段（IndexAuthority / OKI 快照层）完成——只有匹配的 key 会进入并发 `get`。空切片等价 `bitcask_parallel_scan`（后者即以空切片调用本函数）。其余语义完全相同。

### 11.7 `bitcask_range_iter_*`：有序 range 迭代（S33-6）

按 key **字典序**遍历 `[lo, hi)`，走 OKI（有序 key 索引）——**O(range)**，与 `bitcask_iter_start_prefix` 的 O(全表) 相对。对应 C++ 的 `Cask::make_range_iter` / `CaskRangeIter`（语义细节见 [`api-cpp.md`](api-cpp.md) §6）。

```c
typedef struct bitcask_range_iter_t bitcask_range_iter_t;

typedef struct {
    bitcask_slice_t lo;               /* inclusive；空 = 从头 */
    bitcask_slice_t hi;               /* exclusive；空 = 到尾 */
    size_t          prefetch;         /* 0/1 = 关闭；>1 = 批量并发预取值 */
    size_t          prefetch_threads; /* 0 = 自动（≤ min(hw, 4)，不划算时串行）；>0 = 固定 */
} bitcask_range_options_t;

typedef struct {
    bitcask_slice_t key;    /* malloc 缓冲 */
    bitcask_slice_t value;  /* malloc 缓冲 */
    uint64_t        tstamp;
    uint64_t        ord;
} bitcask_range_entry_t;

BITCASK_API void bitcask_range_options_init(bitcask_range_options_t* opts);

BITCASK_API bitcask_error_t bitcask_range_iter_start(
    bitcask_t* cask, const bitcask_range_options_t* opts,
    bitcask_range_iter_t** out, bitcask_fault_t* fault);

BITCASK_API int  bitcask_range_iter_next(bitcask_range_iter_t* iter,
                                         bitcask_range_entry_t* entry,
                                         bitcask_fault_t* fault);
BITCASK_API int  bitcask_range_iter_next_batch(bitcask_range_iter_t* iter,
                                               bitcask_range_entry_t* entries,
                                               size_t max_n,
                                               bitcask_fault_t* fault);
BITCASK_API void bitcask_range_iter_release(bitcask_range_iter_t* iter);
BITCASK_API void bitcask_range_entry_free(bitcask_range_entry_t* entry);
```

- **一致性：快照**（S76 起，与 `bitcask_iter_*` 相同）——key 集合与值都是 `bitcask_range_iter_start` 那一刻的版本，之后的并发写（含删除）不可见；迭代期间 merge 把某个 key 的快照版本合并掉了（之后又改写过）时，这一个 key 交出当前值。取值与全表扫描同一条读路径（按视图里的位置映射读），不再逐 key 回查点查——20 万 key 重开后每行约 600～830 → 270～410 ns。≤ 13.0.0 是 per-key 弱一致（值在取的那一刻回查，被删的跳过、被改的交新值）。
- `opts == NULL` 等价「全域 + 无预取」；`opts` 指向的切片仅在 `bitcask_range_iter_start` 调用期间被引用（内部已拷贝边界），返回后调用方可释放。
- `prefetch > 1`：一次归并出 `prefetch` 个 key 后并发取值。**只改变取值时机，输出序与内容不变**。收益形态是「大窗口 + 值不在页缓存」；小窗口/值已缓存时线程成本可能反超——`prefetch_threads = 0`（缺省）时每批先串行试取 32 条计时，估算并行不划算就整批串行（S71），热缓存下与不开预取基本持平；显式给线程数则照给的并行（实测数字见 `api-cpp.md` §6 的 `prefetch` 条）。
- 错误：`BITCASK_ERR_NO_INDEX` = merge-only 打开（本句柄不建读视图）——只读打开不会返回它：目录没有 OKI 时 open 期从 data 建一份内存读视图（不写盘），照常迭代；`BITCASK_ERR_INDEX_REBUILD_FAILED` = OKI 试建而败：读写打开时重建失败，或只读打开时建内存读视图失败（IO/环境问题，见日志；修复后重开可重试）；`BITCASK_ERR_BAD_CRC` = run 损坏；其余同 `bitcask_get`。
- `next` 返回值 / `next_batch` 的错误路径所有权规则与 `bitcask_iter_next` / `_next_batch` **完全一致**（错误时实现已释放中途填充的条目）。
- 生命周期：迭代器须在 `bitcask_close` 之前 release。

**内存配对**：`bitcask_range_iter_start` ↔ `bitcask_range_iter_release`；每条 entry ↔ `bitcask_range_entry_free`。

```c
bitcask_range_options_t ro;
bitcask_range_options_init(&ro);
ro.lo.data = "user:";  ro.lo.size = 5;
ro.hi.data = "user;";  ro.hi.size = 5;   /* ':' + 1 */
ro.prefetch = 256;                        /* 可选 */

bitcask_range_iter_t* it = NULL;
if (bitcask_range_iter_start(cask, &ro, &it, &fault) == BITCASK_OK) {
    bitcask_range_entry_t e;
    while (bitcask_range_iter_next(it, &e, &fault) == 1) {
        /* e.key / e.value 升序；用完即 free */
        bitcask_range_entry_free(&e);
    }
    bitcask_range_iter_release(it);
}
```

### 11.7b `bitcask_range_iter_next_batch_view`（S75-3，免分配批视图）

```c
typedef struct {
    bitcask_slice_t key;
    bitcask_slice_t value;
    bitcask_slice_t meta;    /* bitcask_range_iter_start_ex 的 want_meta 非 0 时填，否则空 */
    uint64_t        tstamp;
    uint64_t        ord;
} bitcask_range_entry_view_t;

BITCASK_API int bitcask_range_iter_next_batch_view(bitcask_range_iter_t* iter,
                                                   bitcask_range_entry_view_t* entries,
                                                   size_t max_n,
                                                   bitcask_fault_t* fault);
```

与 §11.3a **同一契约**，只是对象换成 range。取最多 `max_n` 条；遍历语义、快照一致性、`lo` / `hi` / `prefetch` / `filter` / `want_meta` 都与 `bitcask_range_iter_next_ex` / `_next_batch_ex` 相同（输出序与内容一致），区别只在所有权：**整批稳态零堆分配，调用方不释放任何东西**。`entries` 是调用方分配的数组（纯值结构，可栈分配 / 复用）。

- 返回取到的条数（`0` = 迭代结束），`< 0` = 错误（`fault` 已填，**整批不可依赖**）。`iter` / `entries` 为 NULL 或 `max_n == 0` 返回 `-1`（`max_n == 0` 不推进）。
- ⚠ **有效期**：同 §11.3a——切片只在本迭代器的**下一次推进调用之前**有效（`bitcask_range_iter_next` / `_ex` / `_batch` / `_batch_ex` / `_batch_view`、`bitcask_range_iter_release` 都算推进）；`bitcask_close` **不算**：已取到的这一批在 close 之后仍可读（映射被迭代器钉住 / 记录留在迭代器里），读完再 `bitcask_range_iter_release`；close 之后**不可再推进**（`BITCASK_ERR_CLOSED`）。这是 §11.7「迭代器须在 `bitcask_close` 之前 release」的唯一例外，且只对视图版成立。
- 可与 `*_next` / `_ex` / `_batch` / `_batch_ex` 混用（预取缓冲共用，不丢不乱序）。
- 空 key / value / meta 的切片是 `{NULL, 0}`。
- **收益比扫描半边小**（range 每行的成本主要在定位与解码，不在分配；实测数字见 [`api-cpp.md`](api-cpp.md) §6 的 `next_batch_view` 条）。

```c
bitcask_range_entry_view_t batch[256];
bitcask_range_iter_t* it = NULL;
if (bitcask_range_iter_start(cask, &ro, &it, &fault) == BITCASK_OK) {
    int n;
    while ((n = bitcask_range_iter_next_batch_view(it, batch, 256, &fault)) > 0) {
        for (int i = 0; i < n; ++i) {
            /* batch[i].key / value 只在本轮内有效；要跨轮保留请当下 memcpy */
        }
    }
    /* n == 0：结束；n < 0：fault 已填，本批不可依赖 */
    bitcask_range_iter_release(it);
}
```

### 11.8 迭代时交出 meta / 按 meta 筛选（下游反馈 2026-10-06）

```c
typedef struct { bitcask_iter_entry_t  base; bitcask_slice_t meta; } bitcask_iter_entry_ex_t;
typedef struct { bitcask_range_entry_t base; bitcask_slice_t meta; } bitcask_range_entry_ex_t;

BITCASK_API bitcask_error_t bitcask_iter_start_ex(
    bitcask_t* cask, int maxage, int maxputs, int see_tombstones,
    bitcask_slice_t key_prefix, int want_meta,
    const bitcask_meta_filter_t* filter,
    bitcask_iter_t** out, bitcask_fault_t* fault);
BITCASK_API int  bitcask_iter_next_ex(bitcask_iter_t*, bitcask_iter_entry_ex_t*, bitcask_fault_t*);
BITCASK_API int  bitcask_iter_next_batch_ex(bitcask_iter_t*, bitcask_iter_entry_ex_t*, size_t max_n, bitcask_fault_t*);
BITCASK_API void bitcask_iter_entry_ex_free(bitcask_iter_entry_ex_t*);

BITCASK_API bitcask_error_t bitcask_range_iter_start_ex(
    bitcask_t* cask, const bitcask_range_options_t* opts, int want_meta,
    const bitcask_meta_filter_t* filter,
    bitcask_range_iter_t** out, bitcask_fault_t* fault);
BITCASK_API int  bitcask_range_iter_next_ex(bitcask_range_iter_t*, bitcask_range_entry_ex_t*, bitcask_fault_t*);
BITCASK_API int  bitcask_range_iter_next_batch_ex(bitcask_range_iter_t*, bitcask_range_entry_ex_t*, size_t max_n, bitcask_fault_t*);
BITCASK_API void bitcask_range_entry_ex_free(bitcask_range_entry_ex_t*);
```

- 既有条目 / 选项结构由调用方分配、布局不能改，故以「`base` 内嵌 + 追加 `meta`」的新类型承载，全部为 additive 新符号。
- `want_meta` 非 0：`meta` 填 DocValue 的 meta 段原样 blob（不解码；可用 §10.4 的 `bitcask_meta_lookup` / `bitcask_meta_iter_*` 读），与 `value` 出自**同一条记录**——不必逐条补 `bitcask_get`，也没有 text 与 meta 版本错配。无 meta / 纯 KV / 墓碑 / 未开 `want_meta` 时为 `{NULL, 0}`。
- `filter` 非 NULL：只交出 meta 满足条件的条目（引擎侧逐条求值，不通过的不读出 value）；无 meta 的不通过（同检索侧）；非法 → `BITCASK_ERR_INVALID_OPTION`。过滤树在调用期间转换并由迭代器句柄持有，返回后 C 侧存储即可释放。只作用于活条目：`see_tombstones` 时墓碑照常交出。
- 合用即「只按 meta 筛选的扫描」：有序 `[lo, hi)` 用 `bitcask_range_iter_start_ex`（需 OKI）；无 OKI 的句柄用 `bitcask_iter_start_ex` 全表版。
- `*_next_ex` / `*_next_batch_ex` 返回码与错误释放契约同非 ex 版；同一迭代器混调旧 `*_next` 合法（meta 被丢弃）。ex 条目用 `*_entry_ex_free` 释放（连同 `base` 的 key/value）。
- 释放迭代器仍用 `bitcask_iter_release` / `bitcask_range_iter_release`。`want_meta = 0` 且 `filter = NULL` 时与非 ex 版完全等价。

---

## 12. 状态与合并管理

### 12.1 `bitcask_status`

```c
BITCASK_API bitcask_error_t bitcask_status(bitcask_t* cask,
                                           bitcask_status_t* out,
                                           bitcask_fault_t* fault);
```

填充 `bitcask_status_t`（栈/调用方持有）。无堆分配。

### 12.2 `bitcask_status_ex`（扩展观测）

```c
BITCASK_API bitcask_error_t bitcask_status_ex(bitcask_t* cask,
                                              bitcask_status_ex_t* out,
                                              bitcask_fault_t* fault);
```

填充 `bitcask_status_ex_t`（栈/调用方持有）。无堆分配。在 `bitcask_status_t` 基础上追加 `hnsw_nodes`、`search_cache_entries`、`read_handles`。

> 7.0.0 的 OKI run / 归并 / 背压统计只加入 **C++ `StatusInfo`**（C++ ABI 破坏）；
> C ABI 签名与既有 `bitcask_status(_ex)_t` 布局保持零变化，因此这些诊断不经过 C API
> 暴露。C 端仍可通过目录 run 文件数与库日志观测归并状态。

### 12.3 `bitcask_needs_merge`

```c
BITCASK_API bitcask_error_t bitcask_needs_merge(bitcask_t* cask,
                                               bitcask_needs_merge_t* out,
                                               bitcask_fault_t* fault);
```

返回 `BITCASK_OK`，`out->needs` 标记是否需要（`0`/`1`），`out->files` 列出候选文件路径（strdup 数组）。调用方负责 `bitcask_needs_merge_free`。

### 12.4 `bitcask_needs_merge_free`

```c
BITCASK_API void bitcask_needs_merge_free(bitcask_needs_merge_t* nm);
```

**所有权**：`nm == NULL` 是 no-op；否则依次 `free(nm->files[i])`（i = 0..files_count-1），再 `free(nm->files)`，最后置 `files = NULL`、`files_count = 0`（实现见 `c_api/bitcask_kv.cpp::bitcask_needs_merge_free`）。

**内存配对**：`bitcask_needs_merge` ↔ `bitcask_needs_merge_free`。

### 12.5 `bitcask_merge`

```c
BITCASK_API bitcask_error_t bitcask_merge(bitcask_t* cask,
                                          bitcask_fault_t* fault);
```

执行 merge（内部自动调 `needs_merge` 决定；`needs=0` 时什么都不做、返回 `BITCASK_OK`）。与读写并发，不阻塞 writer。
只读句柄 ⇒ `BITCASK_ERR_READ_ONLY`（15.4.2 起，`bitcask_merge_files` 同）。

### 12.5b `bitcask_merge_files`（6.4.0：调用方指定文件）

```c
BITCASK_API bitcask_error_t bitcask_merge_files(bitcask_t* cask,
                                                const char* const* files,
                                                size_t files_count,
                                                bitcask_fault_t* fault);
```

在**调用方指定**的 data 文件上跑 merge（对应 C++ `Cask::merge(files)`；此前 C API 只有
「空表」那一支）。有了它宿主可以自己算碎片率、自己挑文件——`bitcask_needs_merge` 说
`needs=0` 时照样能并。`files[i]` 是 `bitcask_needs_merge` 给的那种路径（NUL 结尾）。

- ⚠️ `files == NULL` 或 `files_count == 0` ⇒ **等价于 `bitcask_merge`**（上游语义：
  空表 = 自动决定），**不是**「并零个文件」。要「什么都不并」就别调。
- 两道闸，都是 `BITCASK_ERR_INVALID_OPTION`、**不碰盘**：
  - 名字 parse 不出 data 文件 tstamp（`<tstamp>.bitcask.data`）——此前 C++ 层对这种
    是**静默跳过**（`MergeRunner` 里一句 `continue`），打错字什么都不报；
  - 是当前 **active 写文件**——并它 = 收尾时把 writer 正在追加的文件 unlink 掉
    （POSIX 上此后写的全丢，Windows 上 unlink 直接失败）。`needs_merge` 自动挑的
    从来排除它，显式表同一条纪律。先 `bitcask_close_write_file` 再并。
  - `files[i] == NULL` 或空串 → 同码，`detail` 点名下标。
- 线程安全与锁要求同 `bitcask_merge`（同一目录同时只许一次 merge）。

### 12.5c `bitcask_checkpoint`（6.4.0：手动 checkpoint）

```c
BITCASK_API bitcask_error_t bitcask_checkpoint(bitcask_t* cask,
                                               bitcask_fault_t* fault);
```

对应 C++ `Cask::checkpoint()`：OKI / IndexAuthority 提交集与 `search.ckpt` 主动落盘，把崩溃恢复的重放
窗口收到「自本次调用以来」。⭐ 顺带把上一轮 merge **退休的输入文件此刻删掉**——此前
C API 只能靠 `bitcask_close`（多一次重开）或下一次 merge 才回收那些盘。

- 只读 / merge-only 句柄 → `BITCASK_ERR_READ_ONLY`。
- 阻塞：大库序列化可达秒级；期间本库暂停应用索引事件，写者可能被背压。
- 线程安全：是（内部 `ckpt_mu_` 串行；与 put/get 并发安全；与 merge 收尾并发时最后写者赢，
  建议与 merge 同一运维线程串行调度）。

### 12.5d `bitcask_compact`（S88：一次调用的压缩）

```c
#define BITCASK_COMPACT_ALL_FILES     0x1u  /* 并全部已封口 data 文件（缺省：按 merge 策略选） */
#define BITCASK_COMPACT_KEEP_ACTIVE   0x2u  /* 不封口 active 文件 */
#define BITCASK_COMPACT_SKIP_SEGMENTS 0x4u  /* 检索库不回收 bm25 段 */
#define BITCASK_COMPACT_SKIP_VECTORS  0x8u  /* 检索库不按死节点占比重建向量索引 */

typedef struct {
    size_t    struct_size;          /* bitcask_compact_options_init 填 */
    uint32_t  flags;                /* BITCASK_COMPACT_*，缺省 0 */
    double    segment_dead_ratio;   /* 段回收阈值，缺省 0.2，取值 [0, 1] */
    double    vector_dead_ratio;    /* 向量重建阈值（死节点占比），缺省 0.2，取值 [0, 1] */
} bitcask_compact_options_t;

/* bitcask_compact_report_t 末尾的向量字段（检索库带向量；否则恒 0） */
    int       vector_rebuild;       /* BITCASK_COMPACT_VECTOR_REBUILD_NONE / _MERGE / _RATIO */
    uint64_t  vector_nodes_before, vector_live_before, vector_nodes_after, vector_live_after;
    uint64_t  vector_nodes_dropped; /* 重建清掉的死节点数 */
    uint64_t  vector_bytes_before, vector_bytes_after;

BITCASK_API void bitcask_compact_options_init(bitcask_compact_options_t* opts);
BITCASK_API void bitcask_compact_report_init(bitcask_compact_report_t* report);
BITCASK_API bitcask_error_t bitcask_compact(bitcask_t* cask,
                                            const bitcask_compact_options_t* opts,   /* NULL = 缺省 */
                                            bitcask_compact_report_t* report,        /* 可 NULL */
                                            bitcask_fault_t* fault);
```

`BITCASK_COMPACT_ALL_FILES` 覆盖全部已封口的数据文件，包括空文件和只剩墓碑的文件。输入文件按需打开、用完即关，
打开的文件数不随输入数增长。同一目录同时只能有一个 merge / compact，由调用方保证。

对应 C++ `Cask::compact(const CompactOptions&)`。**库不会自动压缩**（见 `doc/merge-policy-zh.md` §1）；以前要回收空间，
下游得自己编排 `bitcask_close_write_file` → `bitcask_needs_merge` → `bitcask_merge` → `bitcask_checkpoint`，漏一步就不回收
（active 文件从不进候选；退休文件要到 checkpoint / 下次 merge / 关库才删）。`bitcask_compact` 一次做完：

1. **封口 active**（同步落盘后换下；**写锁不放**，下次写入建新 active）——`BITCASK_COMPACT_KEEP_ACTIVE` 关掉；
2. **选文件并 merge**：缺省与 `bitcask_needs_merge` 同一策略（打开时的 `bitcask_merge_policy_t`），策略说不需要就不并；
   `BITCASK_COMPACT_ALL_FILES` 并全部已封口文件；
3. **检索库回收 bm25 段**：在维护线程独占执行（本库暂停应用，与 checkpoint 封口同一静止点），死文档占比
   ≥ `segment_dead_ratio`（且至少一篇死）的段每 `merge_fan_in` 个一组重写成新段，全死段直接摘除；随后**同一个独占闭包**
   成对保存 checkpoint——段清单提交，被回收段的文件随之删除。纯 KV 库这一步只落 keydir 快照；
   **向量**（检索库带向量、第 2 步没 merge 过时）：同一个独占闭包里，死节点（已删 / 被覆盖写的旧版本）占比
   ≥ `vector_dead_ratio`（且至少一个死）⇒ 重建向量索引（HNSW 结构化拷贝存活节点换图；IVF / DiskANN 只收活条目重建
   封口段），同一次保存写 base，盘上向量文件缩小。第 2 步已 merge 过 ⇒ merge 收尾本就重建，不重复
   （`vector_rebuild = BITCASK_COMPACT_VECTOR_REBUILD_MERGE`）；`BITCASK_COMPACT_SKIP_VECTORS` 关掉这一步；
4. **当场删除退休 data 文件**（含此前 merge 留下的）。

回报 `bitcask_compact_report_t`（调用方分配，先 `bitcask_compact_report_init`）：前后 data 文件数 / 字节、库目录总字节、
并了几个文件、删了几个退休文件、merge 保留记录数 / 输出字节、是否封口了 active；检索库另有前后段数 / 段字节、回收段数、
新写段数、清掉的死文档槽位数；带向量的另有 `vector_rebuild`（NONE / MERGE / RATIO）、前后向量节点数与存活数、清掉的
死节点数（RATIO = 重建那一刻精确值；MERGE = merge 前一刻的快照，并发删写时近似）、前后向量组件字节。字节都是盘上实测
（向量字节含 `.prev`——上一代 base 要到下一次 base 才轮转掉，见 `doc/merge-policy-zh.md` §1.3）。库只写
`report->struct_size` 覆盖到的前缀；`opts->struct_size` 没覆盖到 `vector_dead_ratio` 的旧调用方取缺省 0.2。

- **KV merge 不碰 bm25 段**：`bitcask_merge` / `bitcask_merge_files` 只重写 data 文件（及 merge 收尾的死 posting 压实——
  mmap 段不可原地压实，对封口段是空操作；全死段会被摘除）。死文档的 posting 只在两处物理回收：
  ① checkpoint 静止点（`bitcask_checkpoint`、自动 checkpoint、merge 收尾、`bitcask_close`）的自动段合并——判据**写死**为
  单段 `live ≤ doc_count / 2`、**每次至多一组**，没有写入就不会有 checkpoint 去触发它；② `bitcask_compact`（阈值可配，
  一次做完全部够格段，不写的库也能回收）。段的现状用 `bitcask_segment_stats`（§13.14b）看。
- 参数：`opts->struct_size` 不足 `flags` 末尾（没经 init）、未知 flag 位、`segment_dead_ratio` / `vector_dead_ratio` 越界 / NaN、
  `report->struct_size` 不足首个字段 ⇒ `BITCASK_ERR_INVALID_OPTION`，不碰盘。
- 只读句柄 ⇒ `BITCASK_ERR_READ_ONLY`；已关 ⇒ `BITCASK_ERR_CLOSED`；独占段超时（30 s）⇒ `BITCASK_ERR_IO`（已完成的 merge 不回滚）。
  merge-only 旁车只做第 2、4 步（不封口、不碰段 / 向量、不写 checkpoint——检索索引归写者）。
- 线程安全：与并发 put / delete / get / 检索安全（段换入与向量重建时本库暂停应用，查询经 pin / 图快照并发）。**锁要求**：compact 算一次
  merge——同一目录同时只许一次 merge / compact（含 merge-only 旁车）。
- 退休文件当场删除后，持旧定位的在途 get 走既有的重查重试（同 `bitcask_checkpoint` 入口排水的处境），迭代器 pin 了 fd。
- 阻塞：merge + 段重写 + 向量重建 + checkpoint 的总时长；建议放在应用启动加载 / 空闲时调。

### 12.6 `bitcask_is_empty` / `bitcask_is_frozen`

```c
BITCASK_API int bitcask_is_empty(bitcask_t* cask);   // 写过 key 后即使删光也返回 0
BITCASK_API int bitcask_is_frozen(bitcask_t* cask);  // IndexAuthority 是否被 fold/iter pin 住
```

返回 `0` / `1`。`cask == NULL` 时分别返回 `1` / `0`。

### 12.7 `bitcask_flush_index`

```c
BITCASK_API void bitcask_flush_index(bitcask_t* cask);
```

刷新异步索引队列（索引模式下，确保 pending 写入被索引）。`cask == NULL` 是 no-op。

---

## 13. BM25 文本检索

> 需要索引模式（`enable_search = 1` 且 `analyzer_type != NONE`）。无索引调用 → `BITCASK_ERR_NO_INDEX`。

### 13.1 `bitcask_search_text`（词袋）

```c
BITCASK_API bitcask_error_t bitcask_search_text(bitcask_t* cask,
                                                const char* query,
                                                size_t k,
                                                bitcask_search_result_t** out,
                                                bitcask_fault_t* fault);
```

`query`：NUL 结尾 UTF-8。`k`：返回 top-k。`out`：成功 `*out` 指向 malloc 结果，调用方 `bitcask_search_result_free`。

- **边界 k**（S86，全部检索入口同一口径：文本 / 短语 / 布尔 / 多字段 / BM25F / 近邻 / 模糊 / 通配 / 高亮 / 向量 / 混合 / `bitcask_vector_rank` 及其 `_filtered` / `_ex` / 批量变体）：`k = 0` ⇒ `BITCASK_OK` + `count == 0`，不论带不带过滤、`offset` 是多少（≤ 15.1.0：无过滤的多字段 / 短语 / 布尔 / 近邻 / 模糊 / 通配段错误，带过滤的反而回全部命中）；`k` 极大（含上层有符号负数转 `size_t`）⇒ 与「`k` 足够大」同一结果，不报错（≤ 15.1.0：向量 / 混合报 `BITCASK_ERR_IO "unexpected exception: vector::reserve"`）。参数本身的错误（已关闭、向量维度不符、BM25F 字段表不合法）在 `k = 0` 时照旧报。

### 13.2 `bitcask_search_text_filtered`（词袋 + meta 过滤）

```c
BITCASK_API bitcask_error_t bitcask_search_text_filtered(
    bitcask_t* cask, const char* query, size_t k,
    const bitcask_meta_filter_t* filter,
    bitcask_search_result_t** out, bitcask_fault_t* fault);
```

- `filter == NULL` → 退化为 `bitcask_search_text`。
- `filter` 非法（`key == NULL`、`STRING` 值缺 `str`、嵌套深度 > 32、`op`/`type` 越界）→ `BITCASK_ERR_INVALID_OPTION`。
- **注意**：`filter` 非空时**没有 meta 段的文档一律不通过**（引擎"空 blob 不通过"约定，与 C++ `MetaFilter` 行为一致）——含 `Neq`/`Exists` 等否定式条件。
- **补取**（下游反馈 2026-10-06）：后过滤后命中不足 `k` 时引擎自动加大候选数重取，直到凑满 `k` 或候选穷尽——**返回少于 `k` 条即满足条件的就这么多**（此前只多取一轮 `max(k×4, 64)`，严 filter 下静默少返回）。全部带 filter 的文本检索与 hybrid 文本路同此语义。
- **同分序**（下游反馈 2026-10-06）：全部文本检索的结果是全序（分数降序、段次序、段内 docid 升序）下的前 `k` 名——小 `k` 结果恒为大 `k` 结果的前缀，`offset` 分页不重不漏；同分者大体按写入序先后。

### 13.3 `bitcask_search_text_batch`（批量词袋）

```c
BITCASK_API bitcask_error_t bitcask_search_text_batch(bitcask_t* cask,
                                                      const char* const* queries,
                                                      size_t n,
                                                      size_t k,
                                                      bitcask_search_result_t*** out_results,
                                                      bitcask_fault_t* fault);
```

一次 `prepare_search` flush 覆盖全批，比逐条调用省重复索引 flush。语义/可见性同 `bitcask_search_text`（并发读安全）。

- `queries`：`n` 个 NUL 结尾查询串的数组。
- `n == 0` → `*out_results = NULL` 且返回 `BITCASK_OK`。
- 任一 `queries[i] == NULL` → `BITCASK_ERR_INVALID_OPTION`。
- 返回 `BITCASK_OK`：批量已执行；**单查询错误体现为对应元素 `NULL`**（无命中则 `count == 0` 的非空结果）。
- `fault`：回填首个失败查询的错误详情（best-effort 诊断）。

### 13.4 `bitcask_search_phrase`（短语）

```c
BITCASK_API bitcask_error_t bitcask_search_phrase(bitcask_t* cask,
                                                  const char* query,
                                                  size_t k,
                                                  bitcask_search_result_t** out,
                                                  bitcask_fault_t* fault);
```

### 13.5 `bitcask_bool_search`（布尔：`+` / `-` / 括号 / 引号短语）

```c
BITCASK_API bitcask_error_t bitcask_bool_search(bitcask_t* cask,
                                                const char* query,
                                                size_t k,
                                                bitcask_search_result_t** out,
                                                bitcask_fault_t* fault);
```

语法（`parse_query` / `parse_query_tree`）：空白分词（**只认 ASCII 空白**：空格 `\t \n \r \f \v`——
UTF-8 续字节如 `0xA0` 不是空白；15.4.5 起，macOS 的 UTF-8 区域下 `std::isspace(0xA0)` 为真会把「无咎」这类词切开）；
`+term` 必须、`-term` 排除、裸词可选（有必须词时只加分、不扩大候选）；
含 `(` 或 `"` 时走树形解析——括号分组（组自身也可带 `+` / `-`）、`"…"` 短语叶子（短语过分析器切词，需 `index_positions`）。
**没有 `AND` / `OR` / `NOT` 关键字**：它们按普通词处理（`beta AND alpha` = `beta`、`AND`、`alpha` 三个可选词）。普通叶子不过分析器，
按原样逐字节比对（词要写成入库后的形态）。带 `+` 的混合查询建议加括号走树形解析：`(+beta alpha)`。

打分：与 `bitcask_search_text` 同口径——各段用同一份全局 N / avgdl / df（G-on-the-fly）。S82（14.0.0）之前布尔、短语、近邻、
模糊、通配检索用的是各段自己的统计，封口前新写入分散在各分片 building 段里时，段间分数不可比、排序会错。

### 13.6 `bitcask_search_fields`（多字段 `field:term^boost`）

```c
BITCASK_API bitcask_error_t bitcask_search_fields(bitcask_t* cask,
                                                  const char* query,
                                                  size_t k,
                                                  bitcask_search_result_t** out,
                                                  bitcask_fault_t* fault);
```

### 13.6a `bitcask_search_fields_ex` / `_ex_filtered`（带命中字段名）

```c
typedef struct {
    char*    key;           /* NUL 结尾 */
    uint64_t ord;
    double   score;         /* 同 bitcask_search_fields */
    char**   fields;        /* 命中的字段名；空串 = 默认字段 */
    size_t   fields_count;
} bitcask_search_hit_fields_t;

BITCASK_API bitcask_error_t bitcask_search_fields_ex(
    bitcask_t* cask, const char* query, size_t k,
    bitcask_search_fields_result_t** out, bitcask_fault_t* fault);
BITCASK_API bitcask_error_t bitcask_search_fields_ex_filtered(
    bitcask_t* cask, const char* query, size_t k,
    const bitcask_meta_filter_t* filter,
    bitcask_search_fields_result_t** out, bitcask_fault_t* fault);
BITCASK_API void bitcask_search_fields_result_free(
    bitcask_search_fields_result_t* result);
```

命中与打分同 `bitcask_search_fields`，另外给出每条命中落在哪些字段。结果为 `{hits, count}`，用
`bitcask_search_fields_result_free` 一次释放。还要片段时用 §13.13c。

### 13.6b `bitcask_search_fields_bm25f`（BM25F 多字段，S83）

```c
typedef struct bitcask_field_weight_t {
    const char* field;   /* 字段名；"" / NULL = 默认字段 */
    double      weight;  /* w_f，有限且 > 0 */
    double      b;       /* b_f ∈ [0, 1]；< 0 = 缺省 b（0.75） */
} bitcask_field_weight_t;

BITCASK_API bitcask_error_t bitcask_search_fields_bm25f(
    bitcask_t* cask, const char* query,
    const bitcask_field_weight_t* fields, size_t n_fields,
    size_t k, const bitcask_meta_filter_t* filter,
    bitcask_search_result_t** out, bitcask_fault_t* fault);
```

`bitcask_search_fields` 是逐字段各算 BM25 再乘 boost 相加（短字段加权后被放大，且逐字段先截 top-k）。本函数按 BM25F 合分：
`tf~ = Σ_f weight_f · tf_f / (1 − b_f + b_f · dl_f / avgdl_f)`，每个词 `idf · tf~ · (k1 + 1) / (k1 + tf~)`；df = 任一参与字段含该词的
存活文档数，N = 默认字段的存活文档数，都是全局统计。单字段、weight 1、b 缺省时等于该字段的 BM25（默认字段即 `bitcask_search_text`）。
穷举打分，小 k 是大 k 的前缀。

`query` 是词袋（可带 `^boost`）；`+` / `-` / `field:`、`n_fields == 0`、字段重名、weight 非有限或 ≤ 0、b 非有限或 > 1 ⇒
`BITCASK_ERR_INVALID_OPTION`。`filter` 可为 NULL；非空时没有 meta 段的文档不通过（同 `*_filtered`）。不存在的字段不报错（贡献 0）。

### 13.7 `bitcask_search_near`（近邻）

```c
BITCASK_API bitcask_error_t bitcask_search_near(bitcask_t* cask,
                                                const char* query,
                                                uint32_t slop,
                                                size_t k,
                                                bitcask_search_result_t** out,
                                                bitcask_fault_t* fault);
```

`slop` = term 间允许的最大间隙（`0` = 短语）。

### 13.8 `bitcask_search_fuzzy`（模糊，Levenshtein）

```c
BITCASK_API bitcask_error_t bitcask_search_fuzzy(bitcask_t* cask,
                                                 const char* query,
                                                 size_t k,
                                                 uint32_t max_edit_distance,
                                                 bitcask_search_result_t** out,
                                                 bitcask_fault_t* fault);
```

`max_edit_distance` = Levenshtein 编辑距离上限。

### 13.9 `bitcask_search_wildcard`（通配符 `*` / `?`）

```c
BITCASK_API bitcask_error_t bitcask_search_wildcard(bitcask_t* cask,
                                                    const char* pattern,
                                                    size_t k,
                                                    bitcask_search_result_t** out,
                                                    bitcask_fault_t* fault);
```

### 13.10 `bitcask_search_result_free`（单查询结果）

```c
BITCASK_API void bitcask_search_result_free(bitcask_search_result_t* result);
```

**所有权**：`result == NULL` 是 no-op；否则对每个 `hits[i].key` 调 `free`，再 `free(hits)`，最后 `free(result)`（实现见 `c_api/bitcask_kv.cpp::bitcask_search_result_free`）。

**内存配对**：所有 `bitcask_search_*` 单查询入口 ↔ `bitcask_search_result_free`。

### 13.11 `bitcask_search_result_batch_free`（批量结果数组）

```c
BITCASK_API void bitcask_search_result_batch_free(bitcask_search_result_t** results,
                                                  size_t n);
```

**所有权**：`results == NULL` 是 no-op；否则对 `i = 0..n-1` 逐元素调 `bitcask_search_result_free(results[i])`（`NULL` 元素是 no-op），最后 `free(results)` 外层数组。

**内存配对**：`bitcask_search_text_batch` ↔ `bitcask_search_result_batch_free`；同理 `bitcask_search_vector_batch`、`bitcask_search_hybrid_batch`。

### 13.12 分页：`bitcask_search_text_ex` / `_phrase_ex` / `bool_search_ex`（S39）

C++ 侧 `search_text` / `search_phrase` / `bool_search` 一直有 `offset` 形参（S13-D10），
C 侧三个函数此前全无——纯 C 调用方做不了分页。S39 补上，既有四个函数签名零改动：

```c
BITCASK_API bitcask_error_t bitcask_search_text_ex(
    bitcask_t* cask, const char* query, size_t k,
    const bitcask_meta_filter_t* filter, size_t offset,
    bitcask_search_result_t** out, bitcask_fault_t* fault);

BITCASK_API bitcask_error_t bitcask_search_phrase_ex(
    bitcask_t* cask, const char* query, size_t k, size_t offset,
    bitcask_search_result_t** out, bitcask_fault_t* fault);

BITCASK_API bitcask_error_t bitcask_bool_search_ex(
    bitcask_t* cask, const char* query, size_t k, size_t offset,
    bitcask_search_result_t** out, bitcask_fault_t* fault);
```

- `bitcask_search_text_ex` 是既有 `bitcask_search_text` 与 `bitcask_search_text_filtered`
  的**超集**：`filter == NULL && offset == 0` 时三者同义。短语/布尔在 C++ 侧没有
  `filter` 形参，故只加 `offset`。
- `offset` = 跳过排名前 `offset` 条。实现是 overfetch `k + offset` 后截断——
  **深分页成本线性增长**；`offset` 很大时应改用游标式方案。
- `offset` 超过总命中数 → `BITCASK_OK` + `count == 0`，不是错误。
- `k + offset` 饱和、不回绕（S86；≤ 15.1.0 `k = SIZE_MAX`、`offset = 1` 回绕成 0，短语 / 布尔段错误、词袋回空）；`k = 0` ⇒ 空，不论 `offset`。
- **不提供总命中数**：WAND/BMW 剪枝下 total 只能给下界，误导大于价值（C++ 侧同样不给）。
- 结果所有权同 §13.10：`bitcask_search_result_free`。
- ⚠️ `filter` 非空时——**哪怕是一棵空树**——没有 meta 段的文档一律不通过（引擎
  「空 blob 不通过」约定）。要分页又要过滤，文档必须带 meta（见 [§10.4](#104-meta-blob-编解码s39)）。

### 13.12b 其余文本检索的 meta 过滤版（下游反馈 2026-10-06）

```c
BITCASK_API bitcask_error_t bitcask_search_phrase_filtered(
    bitcask_t* cask, const char* query, size_t k,
    const bitcask_meta_filter_t* filter, size_t offset,
    bitcask_search_result_t** out, bitcask_fault_t* fault);
BITCASK_API bitcask_error_t bitcask_bool_search_filtered(
    bitcask_t* cask, const char* query, size_t k,
    const bitcask_meta_filter_t* filter, size_t offset,
    bitcask_search_result_t** out, bitcask_fault_t* fault);
BITCASK_API bitcask_error_t bitcask_search_fields_filtered(
    bitcask_t* cask, const char* query, size_t k,
    const bitcask_meta_filter_t* filter,
    bitcask_search_result_t** out, bitcask_fault_t* fault);
BITCASK_API bitcask_error_t bitcask_search_near_filtered(
    bitcask_t* cask, const char* query, uint32_t slop, size_t k,
    const bitcask_meta_filter_t* filter,
    bitcask_search_result_t** out, bitcask_fault_t* fault);
BITCASK_API bitcask_error_t bitcask_search_fuzzy_filtered(
    bitcask_t* cask, const char* query, size_t k, uint32_t max_edit_distance,
    const bitcask_meta_filter_t* filter,
    bitcask_search_result_t** out, bitcask_fault_t* fault);
BITCASK_API bitcask_error_t bitcask_search_wildcard_filtered(
    bitcask_t* cask, const char* pattern, size_t k,
    const bitcask_meta_filter_t* filter,
    bitcask_search_result_t** out, bitcask_fault_t* fault);
```

- additive 新符号，既有签名零改动。`filter` 语义、非法判据、补取行为同 [§13.2](#132-bitcask_search_text_filtered词袋--meta-过滤)；`filter == NULL` 等价无过滤版。
- phrase / bool 的过滤版同时收 `offset`（是同名 `_ex` 的超集）；其余四个 C++ 侧本无 `offset`，故不收。
- 结果所有权同 §13.10：`bitcask_search_result_free`。

### 13.13 `bitcask_search_text_highlight`（词袋 + 高亮片段，S39）

```c
BITCASK_API bitcask_error_t bitcask_search_text_highlight(
    bitcask_t* cask, const char* query, size_t k,
    const bitcask_highlight_options_t* opts,
    bitcask_search_result_ex_t** out, bitcask_fault_t* fault);
```

补上 C++ `Cask::search_text_highlight`（S13-D3）的 C 表示。语义同 `bitcask_search_text`，
额外为每条命中生成片段。结果类型、片段可能为空的原因、配置默认值与所有权见
[§7.2b](#72b-高亮结果类型s39)。

```c
bitcask_search_result_ex_t* r = NULL;
if (bitcask_search_text_highlight(cask, "alpha", 10, NULL, &r, &fault) == BITCASK_OK) {
    for (size_t i = 0; i < r->count; i++) {
        printf("%s (%.3f)\n", r->hits[i].key, r->hits[i].score);
        for (size_t j = 0; j < r->hits[i].highlights_count; j++) {
            printf("  %s\n", r->hits[i].highlights[j].text);  /* ...<em>alpha</em>... */
        }
    }
    bitcask_search_result_ex_free(r);
}
```

### 13.13b `bitcask_search_text_highlight_ex`（冷文档也给片段，S53）

```c
#define BITCASK_HIGHLIGHT_LOAD_COLD 0x1u

BITCASK_API bitcask_error_t bitcask_search_text_highlight_ex(
    bitcask_t* cask, const char* query, size_t k,
    const bitcask_highlight_options_t* opts, uint32_t flags,
    bitcask_search_result_ex_t** out, bitcask_fault_t* fault);
```

`flags = 0` 与 `bitcask_search_text_highlight` 同义。`BITCASK_HIGHLIGHT_LOAD_COLD`：片段为空的命中
（原文 LRU 未命中）从存储读回正文——与 `bitcask_get_doc` 同一条读路径——再按本库分析器切片段，
与 LRU 命中时**同一条路**（NFKC 归一化、同一分词、同一 `opts`），片段逐字相同。

- 取哪段文字与原文 LRU 同口径：正文非空取正文；正文为空取第一个命名字段；纯 KV 写入的正文即 value。
- 只认命中的那一版：读回的版本（ord）≠ 命中的版本（文档已被覆盖 / 删除）⇒ 该条不补。
- 读回的原文**不**回填 LRU（批量看冷文档不把热条目挤出去）。
- 代价：每条冷命中一次点查 + 一次分析。热命中不受影响。
- 其余位保留，给了 ⇒ `BITCASK_ERR_INVALID_OPTION`（不静默忽略将来才有含义的位）。

### 13.13c `bitcask_search_fields_highlight`（逐字段片段，S60）

```c
typedef struct { char* field; bitcask_snippet_t* snippets; size_t snippets_count; } bitcask_field_snippets_t;
typedef struct {
    char* key; uint64_t ord; double score;
    char** fields; size_t fields_count;                         /* 同 bitcask_search_hit_fields_t */
    bitcask_field_snippets_t* field_snippets; size_t field_snippets_count;
} bitcask_search_hit_fields_hl_t;
typedef struct { bitcask_search_hit_fields_hl_t* hits; size_t count; } bitcask_search_fields_hl_result_t;

BITCASK_API bitcask_error_t bitcask_search_fields_highlight(
    bitcask_t* cask, const char* query, size_t k,
    const bitcask_highlight_options_t* opts, const bitcask_meta_filter_t* filter,
    bitcask_search_fields_hl_result_t** out, bitcask_fault_t* fault);
BITCASK_API void bitcask_search_fields_hl_result_free(bitcask_search_fields_hl_result_t* result);
```

命中、排序、`fields` 同 `bitcask_search_fields_ex(_filtered)`；每条命中再按它命中的字段各切一组片段：

- 原文从存储读回（`bitcask_get_doc` 同一条读路径），冷热一样：命名字段取该字段的值，默认字段（`field` 为空串）
  取正文，正文为空取第一个命名字段。
- 每个字段**只用查询里属于该字段的词**切：`title:rust memory` 的 title 片段只标 rust、默认字段片段只标 memory；
  同义词展开后的词也标。
- 读回的版本 ≠ 命中的版本（已被覆盖 / 删除）⇒ 该条 `field_snippets_count == 0`。
- `field_snippets` 与 `fields` 同序，只列切出了片段的字段。`opts` 语义同 [§13.13](#1313-bitcask_search_text_highlight词袋--高亮片段s39)。
- 代价：每条命中一次点查 + 每个命中字段一次分析。读回的原文不进原文 LRU。
- 结果类型与所有权同 `bitcask_search_text_highlight`。

> 什么时候是「冷」：本进程没写过这篇。新开进程 / 只读快照里，已经封进段的文档全是冷的；
> 重启后、或文档数超过 LRU 容量（缺省 1024）时也会冷。小库重开时会从数据重放（重放顺带填 LRU），
> 所以小库上往往看不出冷——别据此判断大库的行为。

### 13.14 分词与词统计：`bitcask_analyze` / `bitcask_term_stats`（S80）

给要自己挑词、自己算 IDF 的调用方（如 SAG 多跳检索挑「桥接词」）：拿到**这棵库自己的分析器**切出来的词，
和这些词在库里的 BM25 统计。两个都只读、纯新增（既有函数与结构零改动，SOVERSION 不变）。

```c
#define BITCASK_ANALYZE_QUERY 0x1u   /* flags：查询侧管线（加同义词展开） */
#define BITCASK_TOKEN_SYNONYM 0x1u   /* bitcask_token_t.flags：同义词展开出来的词 */

typedef struct {
    char* term; size_t term_len;                 /* NUL 结尾，malloc */
    uint32_t position, start_byte, end_byte;     /* 偏移在 normalized 上，[start, end) */
    uint32_t flags;                              /* BITCASK_TOKEN_* */
} bitcask_token_t;

typedef struct {
    size_t struct_size;                          /* = sizeof(bitcask_analyze_result_t)，库填 */
    bitcask_token_t* tokens; size_t count;
    char* normalized; size_t normalized_len;     /* 偏移的坐标系：NFKC + 小写后的 text */
} bitcask_analyze_result_t;

BITCASK_API bitcask_error_t bitcask_analyze(bitcask_t* cask, const char* text, uint32_t flags,
                                            bitcask_analyze_result_t** out, bitcask_fault_t* fault);
BITCASK_API void bitcask_analyze_result_free(bitcask_analyze_result_t* result);

typedef struct {
    size_t struct_size;                          /* = sizeof(bitcask_term_stats_t)，库填 */
    uint64_t doc_count;                          /* N */
    uint64_t sum_doc_len;                        /* Σdl */
    uint64_t* df; size_t n_terms;                /* 与输入 terms 同序 */
} bitcask_term_stats_t;

BITCASK_API bitcask_error_t bitcask_term_stats(bitcask_t* cask, const char* field,
                                               const char* const* terms, size_t n_terms,
                                               bitcask_term_stats_t** out, bitcask_fault_t* fault);
BITCASK_API void bitcask_term_stats_free(bitcask_term_stats_t* stats);
```

**`bitcask_analyze`**——用建库时定的分析器（ngram / whitespace / jieba，连同停用词、最短词长、词干配置；
与写文档时同一个实例）切 `text`，每个出现位一条，按 `(position, start_byte, end_byte, 原词先于同义词, term)` 排。

- `flags = 0`：索引侧，写文档时的切法。`BITCASK_ANALYZE_QUERY`：查询侧——在索引侧结果上做
  `bitcask_search_text` 对查询串做的同义词展开（每个词换成它所在的同义词组），组内其它词带
  `BITCASK_TOKEN_SYNONYM`、`position` 与偏移沿用源词。去重后的 term 集就是 `bitcask_search_text` 去查的词集。
  其余位保留，给了 ⇒ `BITCASK_ERR_INVALID_OPTION`。
- 偏移落在 `normalized` 上（分析器内部就在 NFKC + 小写后的串上切）。输入本已规范（小写 ASCII、常见 CJK）时
  `normalized` 与 `text` 逐字节相同；大写 / 全角会让两者不同。词干开着时 term 是词干、切片是原词形；
  同义词条目的 term 也不等于切片。
- 空串 ⇒ `count == 0`。不碰索引数据，不等索引追平。

**`bitcask_term_stats`**——一组**已切好的词**（通常是 `bitcask_analyze` 给的 term）在某字段上的 N / Σdl / df，
逐字节精确查、不再过分析器。`field` 为 `NULL` 或 `""` ⇒ 默认字段（与 `bitcask_search_text` 同口径）；否则该命名
字段（与 `bitcask_search_fields` 的 `field:term` 同口径）；没有的字段 ⇒ 全 0。`n_terms == 0` 时 `terms` 可为 `NULL`。

数字与此刻 BM25 打分所用的**逐位一致**（idf = ln(1 + (N − df + 0.5) / (df + 0.5))，avgdl = Σdl / N，k1 = 1.2、b = 0.75）：

- 先过读屏障（同 `bitcask_search_text`：之前完成的写入都已计入），再**一次**收集段视图（各封口段 + 正在写的
  building 段，全死段除外），逐段累加——不会 N 来自一个视图、df 来自另一个。
- 删除 / 覆盖只翻段内存活位，**三个数都是段级统计、按段收敛**：某段文档全死 ⇒ 该段立即退出，三者立即扣掉它；
  否则该段的数不动——building 段到 checkpoint 封口（只写活文档）时归正，封口段到段合并（checkpoint 时死占比
  ≥ 1/2 的段被重写）时归正。所以 merge 前三者都可能高估，df 含已删文档、可能大于活文档数。打分用的是同一套数。
- 持续写入下：段内计数是无锁原子，同一次调用里 N 与 df 不保证互相对齐（打分也一样）；停写后精确。
- 查询缓存：检索结果按 (查询, k) 缓存。**S81 起，统计被重定基准时（building 段封口 / 分片 building 段合并封口 /
  段合并 / 删除使某段全死）整缓存失效**，命中缓存的检索分与此刻的 `term_stats` 不会再对不上。
  仍只按「改动的词」选择性失效的是**新增 / 删除文档**这一类：它们让全局 N / avgdl 微变，未涉及条目的分有微小漂移，
  到下一次封口 / 合并清掉（记为不修）。

两个函数：非检索库 ⇒ `BITCASK_ERR_NO_INDEX`；已关 ⇒ `BITCASK_ERR_CLOSED`；空指针参数 ⇒ `BITCASK_ERR_INVALID_OPTION`。
线程安全：是。结果结构首字段 `struct_size` 由库填：以后只在尾部追加字段，读新字段前先比 `struct_size`。

---

### 13.14b `bitcask_segment_stats`（S88：bm25 段统计）

```c
typedef struct {
    uint64_t  seg_id;
    uint64_t  doc_count;   /* 段内文档槽位（含已删、被覆盖写的旧版本） */
    uint64_t  live_docs;   /* 仍有效的 */
    uint64_t  bytes;       /* 段文件 + live 旁车的盘上字节 */
} bitcask_segment_stat_t;

typedef struct {
    size_t                  struct_size;  /* 库填 */
    bitcask_segment_stat_t* segments;     /* count 项；count == 0 时 NULL */
    size_t                  count;
    uint64_t                total_docs, live_docs, bytes;  /* 合计 */
} bitcask_segment_stats_t;

BITCASK_API bitcask_error_t bitcask_segment_stats(bitcask_t* cask,
                                                  bitcask_segment_stats_t** out,
                                                  bitcask_fault_t* fault);
BITCASK_API void bitcask_segment_stats_free(bitcask_segment_stats_t* stats);
```

已封口 bm25 段逐段的文档数 / 存活数 / 盘上字节（对应 C++ `Cask::segment_stats()`），按段清单序（≈ 年龄序）。
尚未封口的 building 段（内存里，下次 checkpoint 才落盘）不在内。`doc_count - live_docs` 就是该段的死文档——它们的
posting 仍占盘，到段回收（checkpoint 静止点 `live ≤ 1/2`，或 `bitcask_compact` 按阈值）才清。
非检索库 ⇒ `BITCASK_ERR_NO_INDEX`；已关 ⇒ `BITCASK_ERR_CLOSED`。线程安全：是（并发写入时是某一刻的近似值）。

## 14. 向量检索（HNSW / IVF-RaBitQ / DiskANN）与 RRF 混合检索

> 向量引擎由 `bitcask_options_t::vector_engine` 建库时选定（见 [§6.5](#65-bitcask_options_t打开选项)），持久化进 `bitcask.meta`。`HNSW`（默认，内存图）/ `IVFRQ`（IVF 磁盘段，10M-100M 推荐）/ `DISKANN`（Vamana 图，实验性）。以下接口对三引擎统一——查询参数 `ef` 在 IVF 引擎下按 `nprobe` 解释。

### 14.1 `bitcask_search_vector`（向量 ANN）

```c
BITCASK_API bitcask_error_t bitcask_search_vector(bitcask_t* cask,
                                                  const float* query,
                                                  size_t query_len,
                                                  size_t k,
                                                  size_t ef,
                                                  bitcask_search_result_t** out,
                                                  bitcask_fault_t* fault);
```

- `query`：`query_len` 个 f32（`query_len` 必须等于 `vector_dim`）。
- `ef`：搜索时探索宽度（`0` = `max(k, 64)`）。

### 14.2 `bitcask_search_vector_batch`（批量向量）

```c
BITCASK_API bitcask_error_t bitcask_search_vector_batch(bitcask_t* cask,
                                                        const float* const* queries,
                                                        size_t n,
                                                        size_t query_len,
                                                        size_t k,
                                                        size_t ef,
                                                        bitcask_search_result_t*** out_results,
                                                        bitcask_fault_t* fault);
```

一次 flush 覆盖全批。`queries`：`n` 个向量指针（每个 `query_len` 个 f32）。结果数组语义/释放同 `bitcask_search_text_batch`（`bitcask_search_result_batch_free`）。

### 14.3 `bitcask_search_vector_filtered`（向量 + meta 过滤）

```c
BITCASK_API bitcask_error_t bitcask_search_vector_filtered(
    bitcask_t* cask, const float* query, size_t query_len, size_t k, size_t ef,
    const bitcask_meta_filter_t* filter,
    bitcask_search_result_t** out, bitcask_fault_t* fault);
```

过滤语义同 `bitcask_search_text_filtered`。

### 14.4 `bitcask_search_hybrid`（RRF 混合）

```c
BITCASK_API bitcask_error_t bitcask_search_hybrid(bitcask_t* cask,
                                                  const char* text_query,
                                                  const float* vec_query,
                                                  size_t vec_len,
                                                  size_t k,
                                                  bitcask_search_result_t** out,
                                                  bitcask_fault_t* fault);
```

- `text_query`：NUL 结尾 UTF-8（`NULL` = 纯向量路径）
- `vec_query`：f32 向量（`NULL` = 纯文本路径）
- 两路都 `NULL` → `BITCASK_ERR_INVALID_OPTION`

### 14.5 `bitcask_hybrid_query_t`：批量混合的单条输入

```c
typedef struct {
    const char*  text;        // NUL 结尾 UTF-8（NULL = 纯向量）
    const float* vector;      // f32 向量（NULL = 纯文本）
    size_t       vector_len;  // 向量元素数（vector==NULL 时忽略）
} bitcask_hybrid_query_t;
```

### 14.6 `bitcask_search_hybrid_batch`（批量混合）

```c
BITCASK_API bitcask_error_t bitcask_search_hybrid_batch(bitcask_t* cask,
                                                        const bitcask_hybrid_query_t* queries,
                                                        size_t n,
                                                        size_t k,
                                                        bitcask_search_result_t*** out_results,
                                                        bitcask_fault_t* fault);
```

一次 flush 覆盖全批。每条查询是 `(text, vector)` 对——text / vector 至少一非空。结果数组语义/释放同 `bitcask_search_text_batch`（`bitcask_search_result_batch_free`）。

### 14.7 `bitcask_search_hybrid_filtered`（混合 + meta 过滤）

```c
BITCASK_API bitcask_error_t bitcask_search_hybrid_filtered(
    bitcask_t* cask, const char* text_query,
    const float* vec_query, size_t vec_len, size_t k,
    const bitcask_meta_filter_t* filter,
    bitcask_search_result_t** out, bitcask_fault_t* fault);
```

过滤语义同 `bitcask_search_text_filtered`；两路查询语义同 `bitcask_search_hybrid`。

---

### 14.8 `bitcask_vector_stats`（S88：向量索引统计）

```c
typedef struct {
    size_t                  struct_size;  /* bitcask_vector_stats_init 填 */
    bitcask_vector_engine_t engine;
    uint32_t                dim;
    uint64_t                total_nodes;  /* 索引条目，含软删死节点 */
    uint64_t                live_nodes;   /* 其中仍存活的 */
    uint64_t                bytes;        /* 本引擎组件文件的盘上字节 */
} bitcask_vector_stats_t;

BITCASK_API void bitcask_vector_stats_init(bitcask_vector_stats_t* stats);
BITCASK_API bitcask_error_t bitcask_vector_stats(bitcask_t* cask,
                                                 bitcask_vector_stats_t* stats,
                                                 bitcask_fault_t* fault);
```

对应 C++ `Cask::vector_stats()`。条目：HNSW = 图节点；IVF / DiskANN = 封口段记录 + 内存窗口节点。删除 / 覆盖写只在
docmap 里标死，`total_nodes - live_nodes` 就是还占内存与盘的死节点——到重建（merge 收尾，或 `bitcask_compact` 按
`vector_dead_ratio`，§12.5d）才清。`bytes` = 库目录下本引擎组件文件之和：HNSW `vec.ckpt` / `.prev` / `.d<seq>` /
`vec.vec` / `vec.qc8`，IVF `ivf.*`（含 `ivf.biv`），DiskANN `diskann.*`（含 `diskann.bda`）；还没 checkpoint 过 ⇒ 0。
- 调用方分配、先 init；库只写 `struct_size` 覆盖到的前缀（以后尾部追加字段不破 ABI）。`struct_size` 不足 `engine`
  末尾 ⇒ `BITCASK_ERR_INVALID_OPTION`。
- 非检索库 ⇒ `BITCASK_ERR_NO_INDEX`；检索库但没配向量 ⇒ `BITCASK_ERR_INVALID_OPTION`；已关 ⇒ `BITCASK_ERR_CLOSED`。
  只读句柄可用。
- 线程安全：是（索引快照 + 批量 is_live；并发写入时是某一刻的近似值）。代价 O(条目数)，别放进热路径。

## 15. 内存管理：ownership 配对

**FFI 头号事故来源**就是误配 `*_free`（泄漏 / double-free）。下表精确列出每个返回堆内存的函数 + 对应释放函数。所有 `*_free` 函数的语义均经 `c_api/*.cpp` 实现逐条核对（实现仅调用 `std::free`，与 C `free()` 等价）。

| 分配方（返回堆内存/句柄） | 释放方 | 释放实现细节 | 备注 |
|--------------------------|--------|------|------|
| `bitcask_open` → `bitcask_t*` | `bitcask_close` | `delete` 句柄包装（内部先调 `Cask::close()`）| 同一 handle 必须恰好 1 次 `close`；句柄指针之后失效 |
| `bitcask_get` → `bitcask_get_result_t*` | `bitcask_get_result_free` | 依次 `free(value.data)` / `free(meta.data)` / `free(vector)`，最后 `free(result)` | 仅在 `BITCASK_OK` 时有效；`BITCASK_ERR_NOT_FOUND` 时 `*out = NULL` 不需 free |
| `bitcask_get_doc` → `bitcask_get_doc_result_t*` | `bitcask_get_doc_result_free` | 依次 `free(value.data)` / `free(meta.data)` / `free(vector)` / 逐字段 `free(name)`、`free(value.data)`，再 `free(fields)`，最后 `free(result)` | 仅在 `BITCASK_OK` 时有效；找不到 key 时 `*out = NULL` 不需 free |
| `bitcask_search_*`（单查询）→ `bitcask_search_result_t*` | `bitcask_search_result_free` | 对每个 `hits[i].key` 调 `free`，再 `free(hits)`，最后 `free(result)` | 包含 `search_text / _phrase / _bool / _fields / _near / _fuzzy / _wildcard / _vector / _hybrid`、对应 `_filtered`，以及 S39 新增的 `_text_ex / _phrase_ex / bool_search_ex`、反馈 2026-10-06 新增的 `_phrase / bool_search / _fields / _near / _fuzzy / _wildcard` 六个 `_filtered`，共 21 个单查询入口（高亮版另有自己的 free，见上一行） |
| `bitcask_search_text_highlight` → `bitcask_search_result_ex_t*` | `bitcask_search_result_ex_free` | 逐 hit `free(key)` + 逐片段 `free(text)` + `free(highlights)`，再 `free(hits)`、`free(result)` | **不可**用 `bitcask_search_result_free` 释放（结构不同）|
| `bitcask_analyze` → `bitcask_analyze_result_t*` | `bitcask_analyze_result_free` | 逐 token `free(term)`，再 `free(tokens)`、`free(normalized)`、`free(result)` | S80；接受 `NULL` |
| `bitcask_term_stats` → `bitcask_term_stats_t*` | `bitcask_term_stats_free` | `free(df)`，再 `free(stats)` | S80；接受 `NULL` |
| `bitcask_segment_stats` → `bitcask_segment_stats_t*` | `bitcask_segment_stats_free` | `free(segments)`，再 `free(stats)` | S88；接受 `NULL` |
| `bitcask_meta_encode` → `bitcask_slice_t.data` | `bitcask_meta_blob_free` | `free(blob->data)` 并清零（幂等，接受 `NULL`）| `n == 0` 时返回空 blob，无需 free |
| `bitcask_search_*_batch` → `bitcask_search_result_t**` | `bitcask_search_result_batch_free` | 逐元素调 `bitcask_search_result_free`（`NULL` no-op），最后 `free(results)` | 适用于 `search_text_batch / _vector_batch / _hybrid_batch` |
| `bitcask_needs_merge` → `bitcask_needs_merge_t.files` | `bitcask_needs_merge_free` | 依次 `free(files[i])`，再 `free(files)`，最后置 `files = NULL`、`files_count = 0` | 即使 `needs == 0` 也调用以保证幂等（`files` 可能为 NULL → no-op）|
| `bitcask_iter_start` → `bitcask_iter_t*` | `bitcask_iter_release` | `delete` 句柄包装 | 可早于迭代结束调用 |
| `bitcask_iter_next` / `_next_batch` → 每条 `bitcask_iter_entry_t` 内的 key/value | `bitcask_iter_entry_free` | `free(key.data)` / `free(value.data)` 并清零 | **逐条调用**；`bitcask_iter_next_batch` 错误路径已自行释放，调用方不可再 free |
| `bitcask_range_iter_start` → `bitcask_range_iter_t*` | `bitcask_range_iter_release` | `delete` 句柄包装 | 可早于迭代结束调用；须在 `bitcask_close` 之前 |
| `bitcask_range_iter_next` / `_next_batch` → 每条 `bitcask_range_entry_t` 内的 key/value | `bitcask_range_entry_free` | `free(key.data)` / `free(value.data)` 并清零 | **逐条调用**；错误路径同 `bitcask_iter_next_batch`（实现已释放，不可再 free）|
| `bitcask_iter_next_batch_view` → 每条 `bitcask_iter_entry_view_t` 内的 key/value/meta | **无**（借库内存储） | 不释放 | 只在本迭代器下一次推进调用之前有效；要保留当下复制（§11.3a）|
| `bitcask_range_iter_next_batch_view` → 每条 `bitcask_range_entry_view_t` 内的 key/value/meta | **无**（借库内存储） | 不释放 | 只在本迭代器下一次推进调用之前有效；要保留当下复制（§11.7b）；close 后当前批仍可读、不可再推进 |

**无需 free** 的"看起来返回指针"的函数：

| 函数 | 实际语义 |
|------|---------|
| `bitcask_version_string()` | 库内 `BITCASK_VERSION_STRING` 字符串字面量（静态生命周期）|
| `bitcask_options_init()` | 写入调用方栈/堆上的 `bitcask_options_t`，不分配 |
| `bitcask_status()` / `bitcask_status_ex()` | 写入调用方栈/堆上的结构，无堆分配 |
| `bitcask_compact()` 的 `report` / `bitcask_compact_options_init()` / `bitcask_compact_report_init()` | 写入调用方提供的结构，无堆分配（S88）|
| `bitcask_iter_next()` / `_next_batch()` 的 `entry` | 由调用方提供，库写入字段；`key/value` 数据才是堆 |
| `bitcask_range_options_init()` / `bitcask_range_iter_next()` 的 `entry` | 同上：结构由调用方提供，只有 `key/value` 数据在堆上 |
| `bitcask_fault_t::detail` | 结构内嵌 512B 数组，随实例生命周期 |
| 所有 `*_slice_t` / `*_scan_fn` 回调的 key/value | 非拥有视图 |
| `bitcask_meta_filter_t` / `bitcask_meta_value_t` / `bitcask_doc_input_t` / `bitcask_hybrid_query_t` / `bitcask_kv_pair_t` | 调用方栈/静态构造即可 |

**所有权陷阱**：

- `bitcask_iter_entry_free` **只释放 entry 内的 malloc 缓冲**（`key.data` / `value.data`），**不释放** entry 结构本身（entry 是栈/调用方提供）。
- `bitcask_iter_next_batch` 错误返回 `< 0` 时**实现已释放已填充条目**；调用方不可再对 `entries` 调 `bitcask_iter_entry_free`（否则 double-free）。
- `bitcask_iter_next_batch_view` 返回的切片**不是 malloc 缓冲**：对它调 `bitcask_iter_entry_free` 是未定义行为（free 非堆指针）；它也不跨下一次推进调用存活。
- `bitcask_range_iter_next_batch_view` 同理：对它调 `bitcask_range_entry_free` / `bitcask_range_entry_ex_free` 是未定义行为。
- `bitcask_search_result_batch_free` 第二个参数 `n` 必须与分配时的 `n` 一致；外层数组 `calloc(n, ...)` 后 free 必须按 `n` 释放（实现按 `n` 遍历）。
- 已 `bitcask_close` 的 `bitcask_t*` 再调任何函数返回 `BITCASK_ERR_CLOSED`，不崩溃（fail-fast 生命周期）。

---

## 16. 线程安全模型

与 C++ 核心一致（**通用 C++ 库：同一 handle 多线程安全**）。C API 是 `bitcask::Cask` 的薄包装，无 C 层共享可变态，完全继承其契约。

图例：✅ 多线程安全；⚠️ 有条件/生命周期。

| 操作 | 线程安全 |
|------|---------|
| `bitcask_open` | ✅（产生独立对象，可并发打开不同目录/同目录）|
| `bitcask_close` | ⚠️（生命周期：close 即 `delete` 句柄包装；caller 须保证无在途调用且不再使用）|
| `bitcask_get` | ✅（读路径无锁）|
| `bitcask_put` / `bitcask_put_ex` / `bitcask_put_doc` / `bitcask_put_batch` / `bitcask_delete` / `bitcask_sync` / `bitcask_close_write_file` | ✅（内部 `write_mu_` 串行化；同一 handle 多线程写安全。单写吞吐不受锁影响；多写**安全但不提速**——更高写并发按目录分片多实例横向扩展）|
| `bitcask_search_text` / `_phrase` / `_bool` / `_fields` / `_near` / `_fuzzy` / `_wildcard` / `_filtered` | ✅（并发读安全，shared_lock / 无锁）|
| `bitcask_search_vector` / `_hybrid` 及对应 `_filtered` / `_batch` | ✅（向量引擎读路径；批量接口走共享 `search_arena` inter-query 并行）|
| 同义词词典（`options.synonym_file_path`，open-time） | ✅（不可变 → 并发查询安全；无运行期 setter）|
| `bitcask_iter_*` | ⚠️（同一 iter 不可并发；每线程一个迭代器；不同 iter 之间并发安全）|
| `bitcask_range_iter_start` | ✅（取 OKI 只读视图）|
| `bitcask_range_iter_next` / `_next_batch` / `_next_batch_view` / `_release` | ⚠️（同一 iter 不可并发；每线程一个；与并发写/merge 安全——读 start 时的快照，S76）|
| `bitcask_parallel_scan` / `_prefix` | ✅（内部多线程并发 `get`；**回调可能多线程并发触发**——回调须线程安全）|
| `bitcask_status` / `bitcask_status_ex` / `bitcask_needs_merge` / `bitcask_merge` / `bitcask_is_empty` / `bitcask_is_frozen` / `bitcask_flush_index` | ✅ |
| 读 / 写并发 | ✅（搜索可见性 near-real-time）|
| `bitcask_merge` 与读写并发 | ✅（IndexAuthority 写序闸门 / 共享读 + 独立 `merge.lock`，不阻塞 writer）|
| `bitcask_shutdown` | ⚠️（多个 shutdown 之间内部串行；但**不得与本库任何其它调用并发**，且须所有句柄已关闭，见 §8.3）|

---

## 17. 完整 C 示例

### 17.1 最小 KV（open → put → get → close）

```c
#include "bitcask_c.h"
#include <stdio.h>

int main(void) {
    bitcask_options_t opts;
    bitcask_options_init(&opts);
    opts.read_write = 1;

    bitcask_t* cask = NULL;
    bitcask_fault_t fault;
    if (bitcask_open("/tmp/db", &opts, &cask, &fault) != BITCASK_OK) {
        fprintf(stderr, "open: %s\n", fault.detail);
        return 1;
    }

    bitcask_slice_t key = {"hello", 5}, val = {"world", 5};
    if (bitcask_put(cask, key, val, 0, &fault) != BITCASK_OK) {
        fprintf(stderr, "put: %s\n", fault.detail);
    }

    bitcask_get_result_t* res = NULL;
    if (bitcask_get(cask, key, &res, &fault) == BITCASK_OK) {
        printf("value: %.*s\n", (int)res->value.size, (char*)res->value.data);
        bitcask_get_result_free(res);
    }

    bitcask_close(cask);
    return 0;
}
```

### 17.2 索引模式（BM25 + 向量 + 混合）

```c
#include "bitcask_c.h"
#include <stdio.h>

int main(void) {
    bitcask_options_t opts;
    bitcask_options_init(&opts);
    opts.read_write    = 1;
    opts.enable_search = 1;
    opts.analyzer_type = BITCASK_ANALYZER_NGRAM;
    opts.vector_dim    = 4;
    opts.vector_metric = BITCASK_VECTOR_METRIC_COSINE;

    bitcask_t* cask = NULL;
    bitcask_fault_t fault;
    if (bitcask_open("/tmp/libbitcask_demo", &opts, &cask, &fault) != BITCASK_OK) {
        fprintf(stderr, "open failed: %s\n", fault.detail);
        return 1;
    }

    /* ---- 写入文档 ---- */
    bitcask_slice_t key = {"doc:1", 5};
    float vec[4] = {0.1f, 0.2f, 0.3f, 0.4f};
    bitcask_doc_input_t doc = {
        .text = {"北京今天天气晴朗", 24},
        .vector = vec, .vector_len = 4,
    };
    bitcask_put_doc(cask, key, &doc, 0, &fault);
    bitcask_flush_index(cask);

    /* ---- 词袋检索 ---- */
    bitcask_search_result_t* res = NULL;
    if (bitcask_search_text(cask, "北京 天气", 10, &res, &fault) == BITCASK_OK) {
        for (size_t i = 0; i < res->count; ++i)
            printf("hit[%zu] %s score=%.4f\n",
                   i, res->hits[i].key, res->hits[i].score);
        bitcask_search_result_free(res);
    }

    /* ---- 迭代 ---- */
    bitcask_iter_t* it = NULL;
    if (bitcask_iter_start(cask, -1, -1, 0, &it, &fault) == BITCASK_OK) {
        bitcask_iter_entry_t e;
        while (bitcask_iter_next(it, &e, &fault) == 1) {
            printf("iter key: %.*s\n", (int)e.key.size, (char*)e.key.data);
            bitcask_iter_entry_free(&e);
        }
        bitcask_iter_release(it);
    }

    bitcask_close(cask);
    return 0;
}
```

### 17.3 编译

```bash
gcc demo.c -I<c_api 头目录> -L<lib 目录> -lbitcask -o demo
```

更多端到端用例见 `tests/c_api_test.c`。

---

> 配套文档：[`api-cpp.md`](api-cpp.md)（C++ 接口）/ [`cpp-arch.md`](cpp-arch.md)（架构）/ [`concurrency-zh.md`](concurrency-zh.md)（并发模型）/ [`format-zh.md`](format-zh.md)（字节级格式）。
