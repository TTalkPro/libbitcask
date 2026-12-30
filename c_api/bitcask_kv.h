// bitcask_kv.h — C API：基础类型/配置/生命周期/KV/迭代/Meta 过滤/管理
//（S19-5 自 bitcask_c.h 拆分；聚合头 bitcask_c.h 保全量兼容）。

#ifndef BITCASK_KV_H
#define BITCASK_KV_H

#include <stddef.h>   // size_t
#include <stdint.h>   // uint32_t, uint64_t, int32_t

#ifdef __cplusplus
extern "C" {
#endif

/* ===========================================================================
 *  符号导出宏
 * ========================================================================= */
#if defined(BITCASK_STATIC_LIB)
    // 静态链接时无导出修饰
#   define BITCASK_API
#elif defined(_WIN32) || defined(__CYGWIN__)
#   if defined(BITCASK_DLL_EXPORTS)
#       define BITCASK_API __declspec(dllexport)
#   else
#       define BITCASK_API __declspec(dllimport)
#   endif
#else
#   if defined(BITCASK_DLL_EXPORTS)
#       define BITCASK_API __attribute__((visibility("default")))
#   else
#       define BITCASK_API
#   endif
#endif

/* ===========================================================================
 *  版本信息
 * ========================================================================= */

BITCASK_API int bitcask_version_major(void);
BITCASK_API int bitcask_version_minor(void);
BITCASK_API int bitcask_version_patch(void);
// 返回 "major.minor.patch"，NUL 结尾，不需要 free
BITCASK_API const char* bitcask_version_string(void);

/* ===========================================================================
 *  基础类型
 * ========================================================================= */

// 不透明句柄 — 内部包装 bitcask::Cask
typedef struct bitcask_t bitcask_t;

// 不透明迭代器句柄 — 内部包装 bitcask::CaskIter
typedef struct bitcask_iter_t bitcask_iter_t;

// S33-6：不透明有序 range 迭代器句柄 — 内部包装 bitcask::CaskRangeIter
typedef struct bitcask_range_iter_t bitcask_range_iter_t;

// 二进制安全的数据切片（对应 C++ std::span<const std::byte>）
// data 指向的数据在调用期间必须有效，函数返回后不再引用
typedef struct {
    const void* data;
    size_t      size;
} bitcask_slice_t;

// 错误码（对应 bitcask::CaskError，数值固定不变）
typedef enum {
    BITCASK_OK                = 0,
    BITCASK_ERR_IO            = 1,
    BITCASK_ERR_BAD_CRC       = 2,
    BITCASK_ERR_NOT_FOUND     = 3,
    BITCASK_ERR_KEY_TOO_LARGE = 4,
    BITCASK_ERR_VALUE_TOO_LARGE = 5,
    BITCASK_ERR_ALREADY_EXISTS  = 6,
    BITCASK_ERR_READ_ONLY      = 7,
    BITCASK_ERR_WRITE_LOCKED   = 8,
    BITCASK_ERR_INVALID_OPTION = 9,
    BITCASK_ERR_NO_INDEX       = 10,
    BITCASK_ERR_MODE_MISMATCH  = 11,
    BITCASK_ERR_ANALYZER_MISMATCH = 12,
    BITCASK_ERR_CLOSED         = 13,  // 对已 bitcask_close 的 handle 发起调用（S12-5）
    BITCASK_ERR_INDEX_REBUILD_FAILED = 14,  // OKI 试建而败（可写 open 重建 / 只读 open
                                            // 建内存读视图失败；与 NO_INDEX 的
                                            // 「本就不建」区分）
    BITCASK_ERR_BUSY           = 15,  // 6.7.0：仅 C 侧（无 CaskError 对应）——
                                      // bitcask_shutdown 时运行时仍被占用
    BITCASK_ERR_INDEX_CORRUPT  = 16,  // S43-1：定位成功但读回 record 的 key
                                      // 不同；不得当作 NotFound 或返回错值。
    BITCASK_ERR_CONDITION_FAILED = 17,  // S46：原子批前置条件不成立（整批零
                                        // 副作用；重读后重试）。不是故障。
    BITCASK_ERR_UNSUPPORTED_FORMAT = 18,  // S55：仅 C 侧（bitcask_meta_read）——
                                          // 纪元门禁拒开的旧格式 / 未知 meta 版本
                                          // （detail 写明迁移还是重建）。
    BITCASK_ERR_TBB_TOO_OLD    = 19,  // S90：仅 C 侧（bitcask_open*）——进程里实际装上的
                                      // oneTBB 比编译本库时的头旧（预装失败退到发行版的旧
                                      // libtbb.so.12、宿主先装了别人的 tbb12.dll 等）；
                                      // detail 带两边接口版本。
} bitcask_error_t;

// 错误详情（对应 bitcask::CaskFault）
// detail 是固定 512 字节缓冲，栈安全，不需要 free
// detail[0] = '\0' 表示无详情
#define BITCASK_DETAIL_MAX 512

typedef struct {
    bitcask_error_t code;
    int             errnum;   // errno 值（IO 错误时有效，否则 0）
    char            detail[BITCASK_DETAIL_MAX];
} bitcask_fault_t;

/* ===========================================================================
 *  配置类型
 * ========================================================================= */

// 分析器类型（对应 bitcask::text::AnalyzerType）
typedef enum {
    BITCASK_ANALYZER_NONE      = 0,  // 纯 KV 模式，不建索引
    BITCASK_ANALYZER_NGRAM     = 1,  // CJK n-gram + 拉丁空白切分
    BITCASK_ANALYZER_WHITESPACE = 2, // 纯空白切分
    BITCASK_ANALYZER_JIEBA     = 3,  // jieba 中文分词
    /* S55：按库里记的分析器配置打开（bitcask.meta 的 C2 尾段；类型、n、停用词、token
       长度、词干全取记录值，analyzer_min_n 等字段被忽略；jieba_dict_path 仍取选项——
       路径机器相关、不入 meta，记录是 jieba 时照常要给有效词典）。给不知道建库配置的
       只读查看 / 诊断工具用。库没记录（9.2.0 之前建）时：C1 指纹恰是某个缺省配置
       （ngram / whitespace / jieba × 停用词 × 词干）就按它开，否则 INVALID_OPTION。
       新建目录按 NGRAM 缺省建并记录。先用 bitcask_meta_read 看记录是什么。 */
    BITCASK_ANALYZER_STORED    = 4,
} bitcask_analyzer_type_t;

// 向量距离度量（对应 bitcask::meta::VectorMetric）
typedef enum {
    BITCASK_VECTOR_METRIC_NONE    = 0,  // 无向量
    BITCASK_VECTOR_METRIC_COSINE  = 1,  // 归一化余弦（写入时归一，查询用内积）
    BITCASK_VECTOR_METRIC_L2      = 2,  // 欧氏距离
    BITCASK_VECTOR_METRIC_DOT     = 3,  // 内积
} bitcask_vector_metric_t;

/* S32-M0/M3/M5：向量引擎（对应 bitcask::meta::VectorEngine）。建库时一次性
   选定并持久化进 bitcask.meta；重开不一致 → BITCASK_ERR_MODE_MISMATCH。
   运行期不可切换——唯一切换路径是离线工具 vec_engine_migrate。 */
typedef enum {
    BITCASK_VECTOR_ENGINE_HNSW    = 0,  /* 内存图（默认；≤2-4M 向量、µs 级延迟） */
    BITCASK_VECTOR_ENGINE_IVFRQ   = 1,  /* IVF 磁盘段（磁盘档推荐；10M-100M） */
    BITCASK_VECTOR_ENGINE_DISKANN = 2,  /* DiskANN（实验性——真实语料验证前不建议生产） */
} bitcask_vector_engine_t;

// 打开选项（对应 bitcask::CaskOptions + search config 扁平化）
// 用 bitcask_options_init() 初始化为默认值，再按需修改字段
typedef struct {
    // --- KV 基础 ---
    int       read_write;        // 0 = 只读，1 = 读写
    uint64_t  max_file_size;     // 单 data file 上限（默认 2 GiB）
    size_t    max_read_handles;  // read 句柄缓存上限（0 = 自动，按 RLIMIT_NOFILE 推导、同进程各库平分；SIZE_MAX = 不限）
    int       o_sync;            // 每条写 durable（O_SYNC）
    uint32_t  sync_every_n;      // 每 N 次写 group-commit 一次（0 = 关闭）
    uint32_t  expiry_secs;       // 过期秒数（0 = 禁用）
    int       merge_only;        // merge-only 模式（与 read_write 互斥语义）
    uint8_t   tombstone_version; // 墓碑格式版本（0 或 2）

    // --- 搜索/索引 ---
    int       enable_search;     // 启用索引模式
    // 分析器配置
    bitcask_analyzer_type_t analyzer_type;
    uint32_t  analyzer_min_n;    // Ngram: 最小 n（默认 2）
    uint32_t  analyzer_max_n;    // Ngram: 最大 n（默认 3）
    const char* jieba_dict_path; // Jieba: 词典目录（NULL = 用库内默认路径）
    int       enable_stop_words; // 启用停用词过滤
    const char* const* stop_words; // 自定义停用词表（NULL 结尾数组，NULL = 默认）
    uint32_t  min_token_length;  // 拉丁整词最小 codepoint 长度（默认 1）
    int       enable_stemming;   // 启用 Porter 词干提取
    // 同义词词典文件（NULL = 不启用）。open 时一次性加载，构造后不可变 → 并发查询
    // 安全。每行一组、逗号分隔，如 "番茄, 西红柿, tomato"。文件无法打开 → open 返
    // BITCASK_ERR_INVALID_OPTION。运行期更换词典请重开库。
    const char* synonym_file_path;

    // --- 向量 ---
    uint16_t  vector_dim;        // 向量维度（0 = 无向量）
    bitcask_vector_metric_t vector_metric;
    int       vector_quantized;  // 落盘 int8 量化
    int       vector_inmem_int8; // HNSW int8-only 内存模式（仅 hnsw 引擎）
    /* S32：向量引擎选择（默认 HNSW；磁盘档引擎要求 COSINE/DOT 度量，
       L2 组合返回 BITCASK_ERR_INVALID_OPTION）。 */
    bitcask_vector_engine_t vector_engine;

    /* S13-D11：HNSW 建图参数（0 = 默认：M=16 / ef_construction=200）。
       仅影响新插入与 merge 期重建出的图。 */
    uint32_t  hnsw_m;
    uint32_t  hnsw_ef_construction;
    /* S29-11-②：HNSW 建图导航 int8 混合精度（默认 1 = 开；仅 COSINE/DOT +
       int8 SIMD 内核可用时生效，入选邻居仍 f32 精选、召回零损失实测。
       0 = 回退全 f32 导航（召回门逃生闸）。 */
    int       hnsw_build_nav_int8;

    /* S32-M1：向量组件 base rebase 窗口门槛（崩溃恢复重放上界；全引擎）。
       0 = 关（仅链长门）；不设默认 262144。 */
    uint32_t  vector_rebase_min_docs;
    /* S32-M3：IVF 引擎参数（engine=IVFRQ 时生效；0 = 自动：
       nlist = 4·√N，nprobe = max(nlist/32, 8)）。 */
    uint32_t  vector_ivf_nlist;
    uint32_t  vector_ivf_nprobe;
    /* S32-M5：DiskANN 引擎参数（engine=DISKANN 时生效；0 = 自动：
       r = 32，l_build = max(64, 2r)）。 */
    uint32_t  vector_diskann_r;
    uint32_t  vector_diskann_l_build;

    /* S13-D7：日志回调（open-time 不可变）。库内 best-effort 静默失败点
       （checkpoint 保存失败、索引 worker 异常、merge 收尾异常等）经此上报。
       level: 0 = warn, 1 = error。msg 为 NUL 结尾单行文本，仅回调期间有效。
       可能从任意内部线程调用——回调须线程安全、不得回调进本 cask。
       NULL = 不上报（默认，零开销）。 */
    void (*log_fn)(int level, const char* msg, void* ctx);
    void* log_ctx;

    /* S36：OKI 磁盘驻留（Level B）。字段名为 ABI 兼容保留（keydir 索引
       已于 7.0.0 退役，语义即 OKI Level B 开关）。0 = 关（默认，内存
       索引全量驻留 = 现状）。>0 = 热点缓存条目预算：超预算逐出，点查走
       组合视图（active memdelta + frozen 段 + BCOK v3 磁盘 run，
       bloom + 块缓存，冷 get ≤2 次 pread）——1 亿 key 常驻从 ~11GB 降到
       ~1.1GB。首次对旧目录开启会全量重建 OKI（一次性开销）；Level A
       （=0）写者重开会清模式戳、再开启时重建自愈；merge_only 旁车对
       Level B 目录 open 返回 BITCASK_ERR_IO。详见 doc/api-c.md 选项表与
       doc/api-cpp.md §11.3。
       本字段为 6.0.0 新增——结构体布局较 5.1.0 变更即本版 bump major
       （SOVERSION 6）的原因，见 CHANGELOG [6.0.0] 段。 */
    size_t    keydir_cache_entries;
} bitcask_options_t;

// 初始化为默认值
BITCASK_API void bitcask_options_init(bitcask_options_t* opts);

/* 6.4.0：merge 策略（对应 bitcask::merge::PolicyOptions，逐字段一一映射）。
   此前 C API 只能拿上游缺省（碎片 ≥ 60% 才触发 ⇒ 盘上占用上界 ≈ 2.5 × 活数据），
   下游 keel（锦书 2026-09-13）要把它收到 30–40%。
   用 bitcask_merge_policy_init() 初始化为**与 C++ 缺省逐字相同**的值，再按需改。
   ⚠️ 不放进 bitcask_options_t：那会改结构体布局 ⇒ ABI 破坏 ⇒ major bump
   （6.0.0 的 keydir_cache_entries 先例）。走独立结构体 + bitcask_open_ex，
   bitcask_open 的形状与行为一个字节不变。
   百分比三格取值 [0, 100]，越界 → bitcask_open_ex 返回 BITCASK_ERR_INVALID_OPTION。 */
typedef struct {
    // --- 触发（任一满足整体就要 merge）---
    int       frag_merge_trigger;        // 某文件碎片率 ≥ 此百分比（默认 60）
    uint64_t  dead_bytes_merge_trigger;  // 某文件死字节 ≥ 此值（默认 512 MiB）
    int       deletion_rate_trigger;     // 索引删除率 ≥ 此百分比（默认 0 = 禁用；仅索引模式）
    // --- per-file 阈值（任一满足该文件入选）---
    int       frag_threshold;            // 碎片率 ≥（默认 40）
    uint64_t  dead_bytes_threshold;      // 死字节 ≥（默认 128 MiB）
    uint64_t  small_file_threshold;      // 文件小于此值即入选（默认 10 MiB；0 = 禁用）
    // --- 过期 ---
    uint32_t  expiry_secs;               // 0 = 禁用（⚠️ 与 bitcask_options_t.expiry_secs
                                         //   是两格：那格管 get/iter 的可见性，这格管
                                         //   「整个文件都过期 ⇒ 可并」；上游 C++ 也是两格）
    uint32_t  expiry_grace_time;         // 默认 0
    // --- 输出体积上限 ---
    uint64_t  max_merge_size;            // 默认 0 = 无上限
} bitcask_merge_policy_t;

// 初始化为上游缺省（与 bitcask::merge::PolicyOptions{} 逐字相同）
BITCASK_API void bitcask_merge_policy_init(bitcask_merge_policy_t* policy);

/* 6.6.0：开库调优（bitcask_open_ex2 的第四份参数）。下游 keel（转 coxswain
   2026-09-22）报 search 库开库常驻 ≈ 盘上 1.8 倍，其中 BM25 段目录的逐节
   CRC 校验是可调的一块。与 bitcask_merge_policy_t 同一条纪律：不进
   bitcask_options_t（改布局 = ABI 破坏 = major bump）。
   struct_size 由 bitcask_open_tuning_init 填为 sizeof(本结构)——以后在尾部
   追加字段不必再开新入口：库按 struct_size 只读调用方认得的前缀，其余取
   缺省。**务必先 init 再改字段**，不要手填 struct_size。 */
typedef struct {
    size_t    struct_size;
    /* BM25 v2 段开库时是否逐节校验 CRC（默认 1）。
       1 = 校验（6.6.0 起走分块定位读，不再把整段映射扫进工作集；开库仍要
           把段目录整读一遍 I/O——百 MB 级段目录在冷缓存上是秒级）；
       0 = 只校验页脚 / 目录 CRC 与节边界，节内容信任盘（可信盘上的冷启动
           加速；盘上损坏会读出错误数据而不是报错，风险自担）。
       只影响 BM25 段；向量磁盘段（IVF / DiskANN）不受此格控制。 */
    int       segment_verify_crc;
    /* S92：检索库在建 BM25 段的 RAM 预算（字节，近似记账，全部索引分片合计）。
       新写的文档先进堆上的在建段，flush_index 只让它可见、不落盘；超过预算就地封口成
       盘上 mmap 段、交还堆内存。缺省 16 MiB（init 填）；0 = 关闭，回到 15.x 及以前的
       行为——在建段只在攒满 65536 篇 / 自动 checkpoint / close 时封口，句柄打开期间
       写入的每篇文档的倒排一直留在堆上。预算越小段越碎（checkpoint 静止点的 tiered
       merge 收敛），查询要归并的段越多。只对 enable_search 的库生效。
       调用方按旧头文件编译（struct_size 不覆盖本格）⇒ 取缺省。 */
    size_t    seal_ram_budget_bytes;
} bitcask_open_tuning_t;

// 初始化为缺省（struct_size = sizeof(bitcask_open_tuning_t)，segment_verify_crc = 1，
// seal_ram_budget_bytes = 16 MiB）
BITCASK_API void bitcask_open_tuning_init(bitcask_open_tuning_t* tuning);

/* ===========================================================================
 *  结果类型
 * ========================================================================= */

// get 返回结果（对应 bitcask::GetResult）
// 调用方负责调用 bitcask_get_result_free() 释放
typedef struct {
    bitcask_slice_t value;      // text 段（DocValue 解码后）
    bitcask_slice_t meta;       // meta 段（可为空：data=NULL, size=0）
    const float*    vector;     // 向量段（可为 NULL）
    size_t          vector_len; // 向量元素数（vector_dim 或 0）
    uint64_t        tstamp;     // 时间戳
    uint64_t        ord;        // 写入序号
} bitcask_get_result_t;

/* ===========================================================================
 *  结构化文档读取（反馈 2026-11-13 #2）
 * ========================================================================= */

/* get_doc 返回的单个命名字段。name/value 均独立 malloc，由
 * bitcask_get_doc_result_free() 统一释放。 */
typedef struct {
    char*           name;   /* NUL 结尾；由 field.schema 翻译回原名 */
    bitcask_slice_t value;  /* 原始字节（与写入时相同的 UTF-8 载荷） */
} bitcask_doc_field_result_t;

/* get_doc 返回结果（对应 bitcask::GetResult + fields）。
 * 调用方负责调用 bitcask_get_doc_result_free() 释放。 */
typedef struct {
    bitcask_slice_t              value;       /* text 段（DocValue 解码后） */
    bitcask_slice_t              meta;        /* meta 段（可为空） */
    const float*                 vector;      /* 向量段（可为 NULL） */
    size_t                       vector_len;  /* 向量元素数（0 = 无向量） */
    bitcask_doc_field_result_t*  fields;      /* fields_count 可为 0，此时 NULL */
    size_t                       fields_count;
    uint64_t                     tstamp;
    uint64_t                     ord;
} bitcask_get_doc_result_t;

// 单条搜索命中（对应 bitcask::search::SearchHit）
typedef struct {
    char*     key;    // NUL 结尾，malloc 分配，由 bitcask_search_result_free 释放
    uint64_t  ord;    // 文档写入序号
    double    score;  // 相关性分数
} bitcask_search_hit_t;

// 搜索结果（对应 bitcask::TextSearchResult）
typedef struct {
    bitcask_search_hit_t* hits;
    size_t                count;
} bitcask_search_result_t;

// 迭代器条目（对应 bitcask::CaskIter::Entry）
typedef struct {
    bitcask_slice_t key;        // 指向内部 malloc 缓冲
    bitcask_slice_t value;      // 指向内部 malloc 缓冲
    uint64_t        tstamp;
    uint32_t        file_id;
    uint64_t        offset;
    uint32_t        total_sz;
    int             is_tombstone;
    uint64_t        ord;
} bitcask_iter_entry_t;

// S33-6：有序 range 迭代器选项（对应 bitcask::RangeOptions）。
// lo 含、hi 不含；两端皆可为空切片（{NULL,0} = 该端不限）。
typedef struct {
    bitcask_slice_t lo;               /* inclusive；空 = 从头 */
    bitcask_slice_t hi;               /* exclusive；空 = 到尾 */
    /* 值预取：0/1 = 关闭（逐 key 惰性取值）；>1 = 一次归并出 prefetch 个
     * key 后并发取值。仅改变取值时机，输出序与内容不变。 */
    size_t          prefetch;
    /* 预取线程数；0 = 自动（至多 min(hardware_concurrency, 4)；每批先串行试取
     * 一小段计时，页缓存热、值小、并行不划算时整批串行）；>0 = 按给的数并行 */
    size_t          prefetch_threads;
} bitcask_range_options_t;

// S33-6：range 迭代条目（对应 bitcask::CaskRangeIter::Entry）。
// 与 bitcask_iter_entry_t 不同：无 file_id/offset/total_sz/墓碑
// （range 只产出活 key，位置回查在 OKI 组合视图内部消化）。
typedef struct {
    bitcask_slice_t key;        // 指向内部 malloc 缓冲
    bitcask_slice_t value;      // 指向内部 malloc 缓冲
    uint64_t        tstamp;
    uint64_t        ord;
} bitcask_range_entry_t;

// 下游反馈 2026-10-06：带 meta 的迭代条目（bitcask_iter_next_ex / _batch_ex 填）。
// 既有 bitcask_iter_entry_t 由调用方分配、布局不能改，故以 base 内嵌 + 追加
// meta 的新类型承载。meta 指向内部 malloc 缓冲（DocValue 的 meta 段原样 blob，
// 不解码；无 meta / 纯 KV / 墓碑 / 迭代器未开 want_meta 时为 {NULL,0}），
// 由 bitcask_iter_entry_ex_free 连同 base 一并释放。
typedef struct {
    bitcask_iter_entry_t base;
    bitcask_slice_t      meta;
} bitcask_iter_entry_ex_t;

// 同上，range 版（bitcask_range_iter_next_ex / _batch_ex 填）。
typedef struct {
    bitcask_range_entry_t base;
    bitcask_slice_t       meta;
} bitcask_range_entry_ex_t;

// 状态信息（对应 bitcask::StatusInfo，简化版——不含文件列表）
typedef struct {
    uint64_t key_count;
    uint64_t key_bytes;
    uint64_t epoch;
    // indexed worker 抛异常时自增；非零 = 索引可能漂移，搜索结果可能陈旧
    uint64_t index_errors;
} bitcask_status_t;

// S13-D8：扩展状态（additive 新结构 + 新函数，既有 bitcask_status 的
// struct 布局与语义不动——ABI 兼容）。
typedef struct {
    uint64_t key_count;
    uint64_t key_bytes;
    uint64_t epoch;
    uint64_t index_errors;
    uint64_t hnsw_nodes;           // HNSW 图节点数（含软删；无向量索引 = 0）
    uint64_t search_cache_entries; // 查询缓存当前条目数（无索引 = 0）
    uint64_t read_handles;         // read 句柄缓存当前大小（fd+mmap 数）
} bitcask_status_ex_t;

// needs_merge 结果
typedef struct {
    int      needs;       // 0 = 不需要，1 = 需要
    // 候选文件列表（需要 merge 的文件路径）
    char**   files;
    size_t   files_count;
} bitcask_needs_merge_t;

/* ===========================================================================
 *  生命周期
 * ========================================================================= */

// 打开 Cask 实例。
// dirname: 数据目录路径（NUL 结尾）
// opts:   打开选项（NULL = 使用默认值）
// out:    成功时 *out 指向新实例，失败时 *out = NULL
// fault:  错误详情（NULL = 忽略详情）
// 返回 BITCASK_OK 或错误码
BITCASK_API bitcask_error_t bitcask_open(const char* dirname,
                                          const bitcask_options_t* opts,
                                          bitcask_t** out,
                                          bitcask_fault_t* fault);

// 6.4.0：同 bitcask_open，多收一份 merge 策略。
// policy: NULL = 上游缺省（此时与 bitcask_open 逐字节等价）。
// 百分比三格越界 [0, 100] → BITCASK_ERR_INVALID_OPTION，*out = NULL，不碰盘。
// ⚠️ 策略是 open-time 一次性读进去的（与 opts 同一条纪律），运行期改要重开。
BITCASK_API bitcask_error_t bitcask_open_ex(const char* dirname,
                                             const bitcask_options_t* opts,
                                             const bitcask_merge_policy_t* policy,
                                             bitcask_t** out,
                                             bitcask_fault_t* fault);

// 6.6.0：同 bitcask_open_ex，多收一份开库调优。
// tuning: NULL = 缺省（此时与 bitcask_open_ex 逐字节等价）。
// tuning->struct_size 小于首个字段的末尾（未经 init）→ BITCASK_ERR_INVALID_OPTION，
// *out = NULL，不碰盘。
BITCASK_API bitcask_error_t bitcask_open_ex2(const char* dirname,
                                              const bitcask_options_t* opts,
                                              const bitcask_merge_policy_t* policy,
                                              const bitcask_open_tuning_t* tuning,
                                              bitcask_t** out,
                                              bitcask_fault_t* fault);

/* S55：不开库、不拿锁读 bitcask.meta——拿到陌生目录先看它是什么库、建库配置是什么，
   再按记录打开（向量配置要与 meta 完全一致；分析器可直接用 BITCASK_ANALYZER_STORED）。
   成功时 *out 指向 malloc 出的结构，用完调 bitcask_meta_info_free；失败时 *out = NULL。
   错误：dirname 为 NULL ⇒ INVALID_OPTION；目录不存在 / 不是目录 / 没有 bitcask.meta ⇒
   NOT_FOUND；meta 损坏（magic / 截断 / CRC / 字段非法）⇒ BAD_CRC；纪元门禁拒开的旧格式 ⇒
   UNSUPPORTED_FORMAT（detail 写明迁移还是重建）；其余 ⇒ IO。detail 写明是哪一种。 */
typedef struct {
    uint8_t  meta_version;       /* 5 / 6 / 7（6 = 用过原子批；7 = S62，还写过字符串数组 meta） */
    int      index_mode;         /* 0 = KV，1 = 检索库 */
    bitcask_vector_metric_t vector_metric;   /* NONE = 无向量 */
    uint16_t vector_dim;         /* 0 = 无向量 */
    int      vector_quantized;
    int      vector_inmem_int8;
    bitcask_vector_engine_t vector_engine;
    uint8_t  icu_major;          /* 建索引时的 ICU / Unicode 主版本；0 = 未记录 */
    uint8_t  unicode_major;
    uint32_t analyzer_fingerprint;  /* C1 指纹；0 = 未记录 */
    /* 分析器配置（C2）。analyzer_recorded = 0 ⇒ 下面各字段无意义（9.2.0 之前建 / 被旧
       二进制重写过 meta / KV 库）。 */
    int      analyzer_recorded;
    bitcask_analyzer_type_t analyzer_type;   /* NGRAM / WHITESPACE / JIEBA */
    uint32_t analyzer_min_n;
    uint32_t analyzer_max_n;
    int      enable_stop_words;
    const char* const* stop_words;   /* 自定义停用词表（NULL 结尾）；NULL = 内置表 */
    uint32_t min_token_length;
    uint32_t max_token_bytes;
    int      enable_stemming;
} bitcask_meta_info_t;

BITCASK_API bitcask_error_t bitcask_meta_read(const char* dirname,
                                               bitcask_meta_info_t** out,
                                               bitcask_fault_t* fault);
/* 释放 bitcask_meta_read 的产物（NULL 安全）。 */
BITCASK_API void bitcask_meta_info_free(bitcask_meta_info_t* info);

// 6.6.0：进程级线程数上限（下游 keel 转 coxswain 2026-09-22：C API 收不了
// 线程数，enable_search 首次开库起 hardware_concurrency 条线程）。
//
// 进程级而非每库——两处线程本来就是进程共享的：
//   index_workers: 索引池 map worker 数（首个 search 库 open 时建池，外加
//                  1 条 reducer）。
//   search_slots:  批量查询并发池（task_arena）槽数；非 0 且 TBB 所有权为
//                  LIBRARY（缺省）时顺带封顶本库经 TBB 跑的并行段（查询内
//                  parallel_for / parallel_reduce）的 worker 总数为
//                  search_slots - 1（tbb::global_control）。所有权为 HOST 时
//                  只定批量查询池大小，总上限归宿主（见 bitcask_runtime_configure）。
//   0 = 缺省（hardware_concurrency，至少 2），即 6.5.0 及以前的行为。
//
// 「第一个开 search 库的人定终身」：须在首个 enable_search 的 bitcask_open*
// 之前调。之后再调且值与生效值不同 → BITCASK_ERR_INVALID_OPTION（fault 注明
// 生效值），不静默忽略；与生效值相同 → BITCASK_OK（幂等）。纯 KV 库的
// open 不冻结，可在其后设置。
// 注意：tbb::global_control 是 TBB 运行时进程级的：宿主若与本库共用同一份
// TBB 动态库，它自己的 TBB 并行也会被 search_slots 约束——不想这样就声明
// BITCASK_TBB_OWNER_HOST（S90）。
// 等价于只改两个线程值的 bitcask_runtime_configure（所有权保持不变）。
BITCASK_API bitcask_error_t bitcask_set_thread_limits(size_t index_workers,
                                                       size_t search_slots,
                                                       bitcask_fault_t* fault);

// 6.7.0：拆除本库的进程级后台线程，使宿主可以安全卸载动态库（dlclose /
// FreeLibrary / JVM FFM Arena 关闭 / .NET NativeLibrary.Free）。
// 不调本函数就卸载：TBB worker 与索引池线程仍在跑已卸载的代码 → 进程崩溃。
//
// 依次：
//   1. 停索引池（index_workers 条 map worker + 1 条 reducer，join）；
//   2. 释放 Search 池对 TBB 的引用；
//   3. tbb::finalize：阻塞等 TBB worker 线程全部退出。
//
// 前置条件（宿主负责）：
//   - 所有 bitcask_t 已 bitcask_close（迭代器已 release）；否则返回
//     BITCASK_ERR_BUSY，什么都不动。
//   - 不与本库的任何其它调用并发；不得在 log_fn / scan 回调里调。
//   - 除调用线程外，**曾进入过本库 TBB 并行段的其它线程须已退出**——TBB
//     在这些线程上留有线程局部状态（被调线程自身的会被本函数清掉）。会进入
//     并行段的调用：带 search 的 open（恢复）、搜索（尤其批量）、merge 等。
//     .NET 线程池 / JVM 线程池里的常驻线程是典型违例：要么让这些调用走
//     专用线程并在 shutdown 前结束它，要么接受 BUSY 并放弃卸载。
//
// 返回：
//   BITCASK_OK   — 后台线程全部退出，可卸载。
//   BITCASK_ERR_BUSY — 仍有打开的库（步骤 1 前就返回），或步骤 3 未能等到
//                  TBB 收尾（其它线程仍持 TBB 状态 / 宿主自己也在用同一份
//                  TBB）。fault 注明哪种。**不可卸载**，但库仍完全可用。
//
// shutdown 之后（无论成败）库仍可继续使用：再 open 时各池按冻结的
// bitcask_set_thread_limits 值懒重建。可重复调用。
// 注意：TBB 运行时是进程级的。宿主若与本库共用同一份 TBB 动态库且自己也
// 在用，步骤 3 会返回 BUSY（不会强拆宿主的 TBB）。
// S90：所有权为 BITCASK_TBB_OWNER_HOST 时**跳过步骤 3**（不拿 handle、不
// finalize）：步骤 1、2 完成即返回 BITCASK_OK——此时 TBB worker 里已无本库代码、
// 线程局部状态属于 libtbb，可以卸载本库；TBB 的拆除由宿主负责。
// = bitcask_shutdown_ex(NULL, fault)。
BITCASK_API bitcask_error_t bitcask_shutdown(bitcask_fault_t* fault);

/* ===========================================================================
 * S90：TBB 所有权约定 + 运行时信息（designs/tbb-provider-design-zh.md §4.1）
 *
 * oneTBB 的 worker 池、global_control、finalize 都是进程级的。本库与宿主共用
 * 同一份 TBB 时，谁来设全局上限、谁来拆运行时，由宿主在**首个带 search 的
 * bitcask_open* 之前**声明一次（与线程上限同一个冻结点）：
 *
 *   BITCASK_TBB_OWNER_LIBRARY（缺省，与 S90 之前逐字相同）：本库负责——
 *       search_slots 非 0 时建 global_control；bitcask_shutdown 调 finalize。
 *       宿主什么都不调时本库不主动碰进程级 TBB 设置（search_slots 缺省 0 不建
 *       global_control；finalize 只在 shutdown 里，别人还在用时只是返回 BUSY）。
 *   BITCASK_TBB_OWNER_HOST：宿主负责——本库不建 global_control（search_slots 只定
 *       批量查询池大小，总上限由宿主设，同样作用到本库）；bitcask_shutdown 不
 *       finalize。宿主须保证最后由**一个**从头到尾持 task_scheduler_handle 的
 *       一方阻塞 finalize（否则最后一个引用会被非阻塞地释放、worker 没人 join）。
 *
 * 本库的 TBB 是**私有静态副本**（bundled 构建，或找到的 TBB 是静态库；看
 * bitcask_runtime_info().tbb_private）时，宿主的上限和 finalize 都管不到它 ⇒
 * 只认 LIBRARY；传 HOST 返回 BITCASK_ERR_INVALID_OPTION（不静默忽略）。
 * ======================================================================== */
typedef enum {
    BITCASK_TBB_OWNER_LIBRARY = 0,
    BITCASK_TBB_OWNER_HOST    = 1,
} bitcask_tbb_owner_t;

/* 与 bitcask_open_tuning_t 同一条纪律：struct_size 由 init 填，库按 struct_size 只读
 * 调用方认得的前缀，其余取缺省。务必先 init 再改字段。 */
typedef struct {
    size_t              struct_size;
    bitcask_tbb_owner_t tbb_owner;      /* 缺省 LIBRARY */
    size_t              index_workers;  /* 同 bitcask_set_thread_limits；缺省 0 */
    size_t              search_slots;   /* 同 bitcask_set_thread_limits；缺省 0 */
} bitcask_runtime_options_t;

BITCASK_API void bitcask_runtime_options_init(bitcask_runtime_options_t* opts);

/* 声明 TBB 所有权并设线程上限（取代单独的 bitcask_set_thread_limits）。
 * 返回：
 *   BITCASK_OK — 已生效；或已冻结但与生效值相同（幂等）。
 *   BITCASK_ERR_INVALID_OPTION — opts 为 NULL / 未经 init / tbb_owner 越界；
 *       已冻结且与生效值不同（fault 注明生效值，什么都不改）；私有静态 TBB 上传 HOST。 */
BITCASK_API bitcask_error_t bitcask_runtime_configure(const bitcask_runtime_options_t* opts,
                                                      bitcask_fault_t* fault);

typedef struct {
    size_t              struct_size;
    const char*         tbb_provider;            /* "bundled" / "system" / "prefix" / "parent"（静态字符串） */
    int                 tbb_private;             /* 1 = 私有静态 TBB：所有权只认 LIBRARY */
    int                 tbb_interface_compiled;  /* 编译时 TBB_INTERFACE_VERSION */
    int                 tbb_interface_runtime;   /* 进程里实际 TBB 的 TBB_runtime_interface_version() */
    const char*         tbb_runtime_version;     /* 进程里实际 TBB 的版本串（静态字符串） */
    bitcask_tbb_owner_t tbb_owner;               /* 当前生效的所有权 */
    int                 frozen;                  /* 1 = 已冻结（首个带 search 的库已建池） */
    size_t              index_workers;           /* 登记值（0 = 缺省，未解析） */
    size_t              search_slots;
} bitcask_runtime_info_t;

BITCASK_API void bitcask_runtime_info_init(bitcask_runtime_info_t* info);
/* 只写调用方认得的前缀。info 为 NULL / 未经 init → BITCASK_ERR_INVALID_OPTION。 */
BITCASK_API bitcask_error_t bitcask_runtime_info(bitcask_runtime_info_t* info);

typedef enum {
    BITCASK_TBB_NOT_ATTEMPTED    = 0,  /* 还有库打开，没走到 TBB 这一步 */
    BITCASK_TBB_FINALIZED        = 1,  /* LIBRARY：finalize 成功（或 TBB 从未初始化） */
    BITCASK_TBB_STILL_REFERENCED = 2,  /* LIBRARY：别的线程 / 宿主仍持 TBB，未拆（返回 BUSY） */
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

/* 同 bitcask_shutdown，另把各步做了什么写进 report（可 NULL；非 NULL 时须先 init）。
 * 返回值与 bitcask_shutdown 相同：OK / BUSY（fault 注明哪种）/ INVALID_OPTION（report 未 init）。 */
BITCASK_API bitcask_error_t bitcask_shutdown_ex(bitcask_shutdown_report_t* report,
                                                bitcask_fault_t* fault);

// 关闭并释放 Cask 实例。cask 句柄此后不可使用。
// 内部调用 Cask::close() 后 delete 句柄包装。
BITCASK_API void bitcask_close(bitcask_t* cask);

/* ===========================================================================
 *  KV 操作
 * ========================================================================= */

// 读取 key 对应的值。
// 成功返回 BITCASK_OK，*out 指向新建结果，调用方需 free。
// key 不存在返回 BITCASK_ERR_NOT_FOUND，*out = NULL。
BITCASK_API bitcask_error_t bitcask_get(bitcask_t* cask,
                                          bitcask_slice_t key,
                                          bitcask_get_result_t** out,
                                          bitcask_fault_t* fault);

// 写入 key-value。
// tstamp = 0 表示使用当前时间。
BITCASK_API bitcask_error_t bitcask_put(bitcask_t* cask,
                                          bitcask_slice_t key,
                                          bitcask_slice_t value,
                                          uint64_t tstamp,
                                          bitcask_fault_t* fault);

/* S13-D5：带 per-key TTL 的写入。expiry_at = 绝对 unix 秒（0 = 永不过期，
 * 等价 bitcask_put）。过期后 get/iter 视作不存在，空间 merge 时回收。 */
BITCASK_API bitcask_error_t bitcask_put_ex(bitcask_t* cask,
                                           bitcask_slice_t key,
                                           bitcask_slice_t value,
                                           uint64_t tstamp,
                                           uint64_t expiry_at,
                                           bitcask_fault_t* fault);

// 删除 key（写入墓碑）。
// tstamp = 0 表示使用当前时间。
BITCASK_API bitcask_error_t bitcask_delete(bitcask_t* cask,
                                             bitcask_slice_t key,
                                             uint64_t tstamp,
                                             bitcask_fault_t* fault);

// fsync active data file。
BITCASK_API bitcask_error_t bitcask_sync(bitcask_t* cask,
                                           bitcask_fault_t* fault);

// 关闭 active write file，释放 write lock。下次 put 自动重开。
BITCASK_API bitcask_error_t bitcask_close_write_file(bitcask_t* cask,
                                                       bitcask_fault_t* fault);

// 释放 get 结果
BITCASK_API void bitcask_get_result_free(bitcask_get_result_t* result);

/* 读取 key 对应的结构化文档，并交出命名字段（field id 已翻译为字段名）。
 * 成功返回 BITCASK_OK，*out 指向新建结果；key 不存在 / 已过期返回
 * BITCASK_ERR_NOT_FOUND；DocValue 损坏或 field.schema 缺项返回
 * BITCASK_ERR_IO。既有 bitcask_get 的布局与语义零改动。 */
BITCASK_API bitcask_error_t bitcask_get_doc(bitcask_t* cask,
                                            bitcask_slice_t key,
                                            bitcask_get_doc_result_t** out,
                                            bitcask_fault_t* fault);

/* 释放 bitcask_get_doc 返回的结果。NULL 安全。 */
BITCASK_API void bitcask_get_doc_result_free(bitcask_get_doc_result_t* result);

/* ===========================================================================
 *  结构化文档写入
 * ========================================================================= */

// put_doc 输入（对应 bitcask::DocInput 简化版）
typedef struct {
    bitcask_slice_t text;       // required（多字段时可空，作默认字段）
    bitcask_slice_t meta;       // optional（data=NULL 跳过）
    const float*    vector;     // optional（NULL = 无向量）
    size_t          vector_len; // 向量元素数
    uint64_t        expiry_at;  // S13-D5：per-key 过期时刻（绝对 unix 秒；0=永不）
} bitcask_doc_input_t;

// 写入结构化文档（索引模式）。
BITCASK_API bitcask_error_t bitcask_put_doc(bitcask_t* cask,
                                              bitcask_slice_t key,
                                              const bitcask_doc_input_t* doc,
                                              uint64_t tstamp,
                                              bitcask_fault_t* fault);

/* S39：多字段文档写入——C 侧此前只能写 text/meta/vector，命名字段（fields）
 * 无从表达，于是 bitcask_search_fields 的 `field:term` 在纯 C 建的库上永远
 * 搜不到东西。本组补齐该缺口。
 *
 * ABI：既有 bitcask_doc_input_t / bitcask_put_doc 的布局与语义**零改动**——
 * additive 新结构 + 新函数（同 bitcask_status_ex_t 的先例），SOVERSION 不变，
 * 既有调用方无需重新编译。
 *
 * fields 与 meta 正交，别混：
 *   - fields = **进倒排索引的命名文本**，值会被分词，经 bitcask_search_fields
 *     的 `field:term^boost` 检索，参与 BM25 打分；
 *   - meta   = **结构化属性**，不分词，只经 bitcask_meta_filter_t 做布尔过滤。
 *
 * text 与 fields 的关系（不冲突，但会重复计数）：
 *   - text 进「默认字段」；命名字段各自进各自的倒排；
 *   - 命名字段的词项**默认还会被并进默认字段**（catch-all，对应 C++ 侧
 *     SearchLayerConfig::index_catch_all，默认 true，C 侧暂不可关）。所以
 *     bitcask_search_text 同样能命中只写了 fields、text 留空的文档；
 *     要「只查某个字段」得用 bitcask_search_fields 的 `field:term`。
 *   - 同一段正文既放 text 又放某个 field ⟹ DocValue 存两份值，且该词在默认
 *     字段里的 tf 被累加两次（catch-all 逐字段累加），抬高本文档的 BM25 得分。
 *     不是错误，但通常不是本意——正文要么走 text，要么走 field，别两头下注。
 *
 * 编码：name 与 value 都必须是 **UTF-8**（库全程只认 UTF-8）。非法序列被替换
 * 成 U+FFFD、整段退化成一个检索不到的 token，且**静默**——存得进、搜不出，
 * 没有任何错误码。拿不准就先转码（C++ 侧 bitcask/text_encoding.hpp）。
 * name 为空切片 = 默认字段（与 C++ 侧一致）。字段名不落在每条记录里，
 * 经 <dir>/field.schema 注册表 intern 成小整数 id。 */
typedef struct {
    bitcask_slice_t name;   /* 字段名（UTF-8；空切片 = 默认字段） */
    bitcask_slice_t value;  /* 字段值（UTF-8 文本，会被分词） */
} bitcask_doc_field_t;

/* 等价 bitcask_doc_input_t + fields。fields_count==0 时与 bitcask_put_doc
 * 逐字节同义。fields 数组借调用方存储，仅在调用期间读取。 */
typedef struct {
    bitcask_slice_t            text;         /* 必需（多字段时可空，作默认字段） */
    bitcask_slice_t            meta;         /* 可选（data=NULL 跳过） */
    const float*               vector;       /* 可选（NULL = 无向量） */
    size_t                     vector_len;   /* 向量元素数 */
    uint64_t                   expiry_at;    /* per-key 过期时刻（绝对 unix 秒；0=永不） */
    const bitcask_doc_field_t* fields;       /* 可选（NULL = 无命名字段） */
    size_t                     fields_count; /* fields 元素数 */
} bitcask_doc_input_ex_t;

BITCASK_API bitcask_error_t bitcask_put_doc_ex(bitcask_t* cask,
                                              bitcask_slice_t key,
                                              const bitcask_doc_input_ex_t* doc,
                                              uint64_t tstamp,
                                              bitcask_fault_t* fault);



/* 批量写（S13-D1）。语义同逐条 bitcask_put，但整批一次提交：记录聚合写入、
 * 单次 flush 后才更新 OKI 并返回——本进程内 all-or-nothing 可见；
 * durability 与单条 put 的 sync 策略一致（o_sync 即时；sync_every_n>0 整批一次
 * 组提交；否则由 bitcask_sync 控制）。失败返回时整批不可见（磁盘可能残留
 * 前缀，重启后可见——与连续单条 put 的崩溃语义一致）。
 * 校验（key/value 大小）在任何写之前全批完成。items 借调用方存储。 */
typedef struct {
    bitcask_slice_t key;
    bitcask_slice_t value;
} bitcask_kv_pair_t;

BITCASK_API bitcask_error_t bitcask_put_batch(bitcask_t* cask,
                                              const bitcask_kv_pair_t* items,
                                              size_t n,
                                              uint64_t tstamp,
                                              bitcask_fault_t* fault);

/* ===========================================================================
 *  多键事务（S34/S35）——引擎原子批
 *
 *  提供崩溃原子性(A)与持久性(D)。S63 起提交对并发读者一次性生效，但不是
 *  快照隔离(I)——两次读之间仍可插入一个完整提交；一致读用 *_cond /
 *  check op。CAS 见下方 *_cond（S46，按 key 的 ord 做前置条件）。S35 起提交路径 = 引擎原子批（kBatchHeader，设计
 *  doc/atomic-batch-design-zh.md）；模式原理 doc/multikey-txn-zh.md。
 *  key 命名空间 "_txn:" 保留（legacy 意图日志），业务 key 不得使用。
 * ========================================================================= */

typedef struct {
    uint8_t         op;     /* 0 = put, 1 = remove（remove 忽略 value） */
    bitcask_slice_t key;
    bitcask_slice_t value;
} bitcask_txn_op_t;

/* S35：引擎原子批直通。整批崩溃/掉电后要么全可见要么全不可见；S63 起对
 * 并发读者一次性生效。同 key 多次出现时最后一个 op 生效；各 key 之间没有
 * 可观察的先后（不校验重复）。**首次调用把目录 meta 懒升级为 v6**——旧于
 * 5.1.0 的读端拒开该目录（unsupported
 * meta version）。durability 同 bitcask_put_batch。ops 借调用方存储。 */
BITCASK_API bitcask_error_t bitcask_put_batch_atomic(bitcask_t* cask,
                                                     const bitcask_txn_op_t* ops,
                                                     size_t n_ops,
                                                     bitcask_fault_t* fault);

/* 原子提交一批操作：一次引擎原子批（= bitcask_put_batch_atomic + 事务级
 * 校验）。崩溃/掉电后全生效或全不生效，无恢复重放依赖。
 * sync_on_commit 非零 = 提交后显式 fsync（防掉电丢批——原子性与持久性
 * 正交）；0 = 依赖 o_sync / sync_every_n 配置。首次调用懒升级 meta v6。
 * 校验失败（空批 / 空 key / 重复 key / "_txn:" 前缀）→
 * BITCASK_ERR_INVALID_OPTION，零副作用。ops 借调用方存储。 */
BITCASK_API bitcask_error_t bitcask_txn_commit(bitcask_t* cask,
                                               const bitcask_txn_op_t* ops,
                                               size_t n_ops,
                                               int sync_on_commit,
                                               bitcask_fault_t* fault);

/* 下游反馈 2026-10-06：带文档的原子批 / 事务。bitcask_txn_op_t 的 value
 * 一律按 text 写，带 meta / vector / fields / expiry_at 的文档进不了批，
 * 于是「文档 + 它的二级索引项」无法同批落盘。本组按纯加法补齐：
 * bitcask_txn_op_t 与两个既有函数**零改动**，新结构 + 新函数（SOVERSION 不变）。
 *
 * op = 2（put_doc）：写结构化文档，编码与索引登记与 bitcask_put_doc_ex
 * 逐项相同；value 被忽略，doc 必填（NULL → BITCASK_ERR_INVALID_OPTION，
 * 零副作用）。op = 0 / 1 与 bitcask_txn_op_t 同义（doc 被忽略）。
 * 其余语义（原子性、meta v6 懒升级、durability、事务级校验）分别同
 * bitcask_put_batch_atomic / bitcask_txn_commit。ops 与 doc 借调用方存储。 */
typedef struct {
    uint8_t                       op;     /* 0 = put, 1 = remove, 2 = put_doc */
    bitcask_slice_t               key;
    bitcask_slice_t               value;  /* op = 0 时用；1 / 2 忽略 */
    const bitcask_doc_input_ex_t* doc;    /* op = 2 必填；0 / 1 忽略 */
} bitcask_txn_op_ex_t;

BITCASK_API bitcask_error_t bitcask_put_batch_atomic_ex(bitcask_t* cask,
                                                        const bitcask_txn_op_ex_t* ops,
                                                        size_t n_ops,
                                                        bitcask_fault_t* fault);

BITCASK_API bitcask_error_t bitcask_txn_commit_ex(bitcask_t* cask,
                                                  const bitcask_txn_op_ex_t* ops,
                                                  size_t n_ops,
                                                  int sync_on_commit,
                                                  bitcask_fault_t* fault);

/* S46（下游反馈 2026-11-17）：带前置条件的原子批 / 事务——乐观并发。
 * 纯加法：新结构 + 新函数，既有结构与函数零改动。
 *
 * expect：0 = 无条件；1 = 该 key 当前不存在（从未写过 / 已删 / 已过期，
 *         口径同 bitcask_get 返回 BITCASK_ERR_NOT_FOUND）；2 = 该 key 当前
 *         存在且 ord（bitcask_get_result_t.ord）== expect_ord。
 * op = 3（check）：只校验不写，expect 必须非 0（否则 INVALID_OPTION）。
 * 全部条件在写锁内、任何字节落盘前对照**批开始前**的状态判断；任一不成立
 * ⇒ BITCASK_ERR_CONDITION_FAILED，整批零副作用，*out_failed_op = 首个不成立
 * 的 op 下标。成功时 out_ords[i] = 第 i 个 op 落盘记录的 ord（check 为 0），
 * 可直接作为下一轮 expect = 2 的期望值。out_ords（n_ops 个元素）与
 * out_failed_op 均可为 NULL。其余语义分别同 bitcask_put_batch_atomic_ex /
 * bitcask_txn_commit_ex（txn 版仍校验 key 互不重复）。 */
typedef struct {
    uint8_t                       op;          /* 0 put, 1 remove, 2 put_doc, 3 check */
    uint8_t                       expect;      /* 0 none, 1 absent, 2 ord_equals */
    uint64_t                      expect_ord;  /* 仅 expect = 2 */
    bitcask_slice_t               key;
    bitcask_slice_t               value;       /* op = 0 时用 */
    const bitcask_doc_input_ex_t* doc;         /* op = 2 必填 */
} bitcask_cond_op_t;

BITCASK_API bitcask_error_t bitcask_put_batch_atomic_cond(bitcask_t* cask,
                                                          const bitcask_cond_op_t* ops,
                                                          size_t n_ops,
                                                          uint64_t* out_ords,
                                                          size_t* out_failed_op,
                                                          bitcask_fault_t* fault);

BITCASK_API bitcask_error_t bitcask_txn_commit_cond(bitcask_t* cask,
                                                    const bitcask_cond_op_t* ops,
                                                    size_t n_ops,
                                                    int sync_on_commit,
                                                    uint64_t* out_ords,
                                                    size_t* out_failed_op,
                                                    bitcask_fault_t* fault);

/* B2（6.0.0）：恒返回 0——方案 B 的意图重放已删除（发布版从未写过
 * 意图 blob；签名保留为 API 稳定面）。开发期残留的 "_txn:" 前缀 key
 * 可经普通 KV API 手工清理。out_replayed 可为 NULL。 */
BITCASK_API bitcask_error_t bitcask_txn_recover(bitcask_t* cask,
                                                size_t* out_replayed,
                                                bitcask_fault_t* fault);

/* B2：恒返回 0（同 bitcask_txn_recover——意图重放已删除，签名保留）。 */
BITCASK_API bitcask_error_t bitcask_txn_pending_count(bitcask_t* cask,
                                                      size_t* out_count,
                                                      bitcask_fault_t* fault);

/* ===========================================================================
 *  Meta 过滤（S13-D2）——V5 结构化 meta 过滤的 C 表示
 *
 *  一棵过滤树 = 叶子条件数组 + 子树数组，logic 决定 AND/OR 合流。全部指针
 *  借调用方存储（栈上/静态构造即可），仅在 search 调用期间读取，调用返回后
 *  即可释放——引擎内部会转换成自有表示。空树（无条件无子树）恒通过。
 *  类型规则与 C++ 端一致：Eq/Neq 同型比较；Gt/Gte/Lt/Lte 仅 int64/float64；
 *  In 用 values 数组（Eq 语义逐项）；Exists 只看 key 是否存在。
 * ========================================================================= */

typedef enum {
    BITCASK_META_OP_EQ     = 0,
    BITCASK_META_OP_NEQ    = 1,
    BITCASK_META_OP_GT     = 2,
    BITCASK_META_OP_GTE    = 3,
    BITCASK_META_OP_LT     = 4,
    BITCASK_META_OP_LTE    = 5,
    BITCASK_META_OP_IN     = 6,
    BITCASK_META_OP_EXISTS = 7,
    /* S62：字符串数组「包含」。存储值是字符串数组 ⇒ 任一元素 == 操作数；是 string ⇒
     * 等于操作数（标量当单元素集合）；其它 / 不存在 / 操作数不是 STRING ⇒ 不过。
     * CONTAINS 用 value，CONTAINS_ANY 用 values（任一命中即过）。既有操作符碰到
     * 数组一律按类型不匹配（EQ/IN/GT… 不过，NEQ 过）。旧库收到 8/9 ⇒ INVALID_OPTION。 */
    BITCASK_META_OP_CONTAINS     = 8,
    BITCASK_META_OP_CONTAINS_ANY = 9
} bitcask_meta_op_t;

typedef enum {
    BITCASK_META_VALUE_NULL    = 0,
    BITCASK_META_VALUE_BOOL    = 1,
    BITCASK_META_VALUE_INT64   = 2,
    BITCASK_META_VALUE_FLOAT64 = 3,
    BITCASK_META_VALUE_STRING  = 4,
    /* S62：字符串数组。只出现在读取视图（bitcask_meta_value_view_t）与
     * bitcask_meta_entry_ex_t 里；bitcask_meta_value_t（过滤操作数 / 旧编码入口）
     * 表达不了数组，给这个类型 ⇒ INVALID_OPTION。 */
    BITCASK_META_VALUE_STRING_ARRAY = 5
} bitcask_meta_value_type_t;

typedef struct {
    bitcask_meta_value_type_t type;
    int64_t     i64;  /* BOOL（0/1）与 INT64 用 */
    double      f64;  /* FLOAT64 用 */
    const char* str;  /* STRING 用（NUL 结尾；其余类型忽略） */
} bitcask_meta_value_t;

typedef struct {
    const char*                 key;   /* 必填，NUL 结尾 */
    bitcask_meta_op_t           op;
    bitcask_meta_value_t        value;        /* IN/EXISTS 之外使用 */
    const bitcask_meta_value_t* values;       /* 仅 IN：候选值数组 */
    size_t                      values_count; /* 仅 IN */
} bitcask_meta_condition_t;

typedef struct bitcask_meta_filter {
    int logic_or;  /* 0 = AND（默认语义），非 0 = OR */
    const bitcask_meta_condition_t*   conditions;
    size_t                            conditions_count;
    const struct bitcask_meta_filter* children;  /* 子树数组（嵌套组合） */
    size_t                            children_count;
} bitcask_meta_filter_t;

/* ===========================================================================
 *  Meta 编解码（S39）——C 侧生产/读取 doc_input.meta 那块 blob
 *
 *  bitcask_doc_input_t.meta 收的是「V5 结构化 KV」二进制 blob。此前 C 侧既没有
 *  编码器也没有解码器：要用上面那棵过滤树，调用方得照着 meta_codec.hpp 的格式
 *  自己拼 varint；get 回来的 meta 段也只能当裸字节看。本组补齐两端。
 *
 *  格式有一条**不变式**：entry 必须按 key 字典序升序且不重复——meta_lookup 靠
 *  它「遇到更大的 key 即提前退出」。C++ 侧只有 assert 兜底，Release（NDEBUG）
 *  下顺序错了不会报错，而是过滤/查找**静默**失配。故本编码器不要求调用方预排
 *  序：内部自己排，重复 key 直接判非法。这个坑封在库内，不外泄给绑定作者。
 *
 *  全组均为纯函数（不碰 cask 句柄）：线程安全、可重入、无 I/O。
 * ========================================================================= */

typedef struct {
    const char*          key;    /* 必填，NUL 结尾 UTF-8 */
    bitcask_meta_value_t value;  /* 复用过滤树的值表示 */
} bitcask_meta_entry_t;

/* 把 entries 编码成 meta blob。entries **无需预排序**（内部按 key 升序排）。
 * 重复 key、key==NULL、STRING 缺 str、type 越界 → BITCASK_ERR_INVALID_OPTION，
 * 且 *out_blob 保持空。n==0 → 空 blob（data=NULL, size=0；无需 free），
 * 语义等价「不带 meta」。
 * 成功时 *out_blob 指向 malloc 缓冲，用完调 bitcask_meta_blob_free。 */
BITCASK_API bitcask_error_t bitcask_meta_encode(const bitcask_meta_entry_t* entries,
                                              size_t n,
                                              bitcask_slice_t* out_blob,
                                              bitcask_fault_t* fault);

/* 释放 bitcask_meta_encode 的产物（幂等；blob 置空）。 */
BITCASK_API void bitcask_meta_blob_free(bitcask_slice_t* blob);

/* S62：可写字符串数组的编码入口。value.type == STRING_ARRAY 时读 items / items_count
 * （每个元素是 UTF-8 切片，借调用方存储；允许 0 个元素；value 其余字段忽略），否则
 * 同 bitcask_meta_entry_t 只看 value。其余规则（无需预排序、重复 key 非法、产物用
 * bitcask_meta_blob_free 释放）同 bitcask_meta_encode。
 * ⚠️ 纪元：把含数组值的 meta 写进目录时，目录 bitcask.meta 会懒升 v7——≤ 11.2 的
 * 旧版本从此打不开这个目录（干净拒开，不会读错）。 */
typedef struct {
    const char*            key;          /* 必填，NUL 结尾 UTF-8 */
    bitcask_meta_value_t   value;        /* type == STRING_ARRAY ⇒ 看下面两项 */
    const bitcask_slice_t* items;        /* 数组元素（items_count > 0 时必填） */
    size_t                 items_count;
} bitcask_meta_entry_ex_t;

BITCASK_API bitcask_error_t bitcask_meta_encode_ex(const bitcask_meta_entry_ex_t* entries,
                                                 size_t n,
                                                 bitcask_slice_t* out_blob,
                                                 bitcask_fault_t* fault);

/* S61（反馈 2026-11-13 #3）：文档部分更新。只改命名字段与 meta 的若干键，正文 / 向量 /
 * per-key 过期时刻原样保留；引擎内原子读-改-写（条件写回，期间被并发写改过就重读重试，
 * 至多 16 次，仍冲突 ⇒ BITCASK_ERR_CONDITION_FAILED，调用方可再试）。
 *   set_fields    : 新增或整值替换的命名字段（name 非空；同名两次 ⇒ INVALID_OPTION）
 *   remove_fields : 要删的字段名（本来没有 ⇒ 忽略）
 *   set_meta      : 新增或替换的 meta 键（值表示同 bitcask_meta_encode）
 *   remove_meta   : 要删的 meta 键（NUL 结尾；本来没有 ⇒ 忽略）
 *   同一名字 / 键既 set 又 remove ⇒ INVALID_OPTION。各数组借调用方存储，调用期间读取。
 * key 不存在 ⇒ BITCASK_ERR_NOT_FOUND。out_ord 可为 NULL；非 NULL 时成功写回新版本 LSN。
 * ⚠️ 不省盘：新版本仍是一条完整记录、整篇重建索引；省的是调用方的往返与外部加锁。 */
typedef struct {
    const bitcask_doc_field_t*  set_fields;
    size_t                      set_fields_count;
    const bitcask_slice_t*      remove_fields;
    size_t                      remove_fields_count;
    const bitcask_meta_entry_t* set_meta;
    size_t                      set_meta_count;
    const char* const*          remove_meta;
    size_t                      remove_meta_count;
} bitcask_doc_patch_t;

BITCASK_API bitcask_error_t bitcask_update_doc(bitcask_t* cask,
                                              bitcask_slice_t key,
                                              const bitcask_doc_patch_t* patch,
                                              uint64_t tstamp,
                                              uint64_t* out_ord,
                                              bitcask_fault_t* fault);

/* S62：同 bitcask_doc_patch_t，但 set_meta 是 bitcask_meta_entry_ex_t（可写字符串数组）。
 * 语义与错误同 bitcask_update_doc。 */
typedef struct {
    const bitcask_doc_field_t*     set_fields;
    size_t                         set_fields_count;
    const bitcask_slice_t*         remove_fields;
    size_t                         remove_fields_count;
    const bitcask_meta_entry_ex_t* set_meta;
    size_t                         set_meta_count;
    const char* const*             remove_meta;
    size_t                         remove_meta_count;
} bitcask_doc_patch_ex_t;

BITCASK_API bitcask_error_t bitcask_update_doc_ex(bitcask_t* cask,
                                                 bitcask_slice_t key,
                                                 const bitcask_doc_patch_ex_t* patch,
                                                 uint64_t tstamp,
                                                 uint64_t* out_ord,
                                                 bitcask_fault_t* fault);

/* 零拷贝值视图：STRING 的 str 借 blob 内存，**不保证 NUL 结尾**（用 str.size），
 * 生命周期跟着 blob 走，不需要 free。这是与 bitcask_meta_value_t 的唯一区别
 * ——后者的 str 是调用方提供的 NUL 结尾串，用于构造过滤/编码输入。
 * S62：type == STRING_ARRAY 时 i64 = 元素个数，str = 元素区间（借 blob），用
 * bitcask_meta_array_next 逐个取元素。布局不变。 */
typedef struct {
    bitcask_meta_value_type_t type;
    int64_t         i64;  /* BOOL（0/1）与 INT64；STRING_ARRAY 时为元素个数 */
    double          f64;  /* FLOAT64 */
    bitcask_slice_t str;  /* STRING（借 blob 内存，非 NUL 结尾）；STRING_ARRAY 时为元素区间 */
} bitcask_meta_value_view_t;

/* S62：逐个取字符串数组的元素。region = 视图的 str（type == STRING_ARRAY），*cursor
 * 从 0 开始。取到返回 1 并填 *out_item（借 blob，非 NUL 结尾）、推进 *cursor；取完或
 * 区间损坏返回 0。零分配。 */
BITCASK_API int bitcask_meta_array_next(bitcask_slice_t region, size_t* cursor,
                                        bitcask_slice_t* out_item);

/* 单 key 查询，不全量解码（引擎过滤热路径用的就是这条）。
 * 命中返回 1 并填 *out_value；未命中、blob 为空或格式非法返回 0 并把
 * *out_value 置为 NULL 类型。零分配。blob 通常来自 bitcask_get_result_t.meta。 */
BITCASK_API int bitcask_meta_lookup(bitcask_slice_t blob,
                                    const char* key,
                                    bitcask_meta_value_view_t* out_value);

/* 顺序遍历游标（绑定作者把 meta 整个转成宿主语言 map 时用）。零分配、无需
 * 释放；游标只是 blob 上的偏移，blob 必须在遍历期间保持有效。
 * 用法：
 *     bitcask_meta_iter_t it;
 *     bitcask_slice_t k; bitcask_meta_value_view_t v;
 *     bitcask_meta_iter_begin(blob, &it);
 *     while (bitcask_meta_iter_next(blob, &it, &k, &v)) { ... }
 * key 按升序给出（格式不变式）。遇到损坏的 blob 时 next 返回 0 提前收尾，
 * 不报错——与 meta_lookup 的「非法即未命中」一致。 */
typedef struct {
    size_t   offset;     /* blob 内下一条 entry 的字节偏移 */
    uint64_t remaining;  /* 还没读出的 entry 条数 */
} bitcask_meta_iter_t;

/* 初始化游标。blob 合法且非空返回 1，否则返回 0（游标置空，next 恒返回 0）。 */
BITCASK_API int bitcask_meta_iter_begin(bitcask_slice_t blob,
                                        bitcask_meta_iter_t* it);

/* 取下一条。返回 1 = 取到（*out_key / *out_value 已填），0 = 遍历结束或损坏。
 * out_key / out_value 允许为 NULL（只想数条数时）。 */
BITCASK_API int bitcask_meta_iter_next(bitcask_slice_t blob,
                                       bitcask_meta_iter_t* it,
                                       bitcask_slice_t* out_key,
                                       bitcask_meta_value_view_t* out_value);

// 释放搜索结果
BITCASK_API void bitcask_search_result_free(bitcask_search_result_t* result);

/* ===========================================================================
 *  高亮检索结果（S39）——bitcask_search_text_highlight 的结果类型
 *
 *  C++ 侧 Cask::search_text_highlight（S13-D3）此前没有 C 表示，连
 *  SearchHitEx.highlights 都无从表达。这里补上：hit 结构 = 普通 hit + 片段数组。
 *
 *  片段来自「原文 LRU」（SearchLayerConfig::doc_text_cache_max，默认 1024 条）：
 *  **LRU 未命中的冷文档降级为 highlights_count == 0 的 hit，而不是整条丢弃**——
 *  结果集不会因缓存容量而缩水，但也不保证每条命中都有片段。
 * ========================================================================= */

typedef struct {
    char*  text;   /* NUL 结尾，malloc；已含 pre_tag/post_tag 包裹的高亮标记 */
    double score;  /* 片段相关性（用于挑最优片段，非 BM25 文档分） */
} bitcask_snippet_t;

typedef struct {
    char*              key;               /* NUL 结尾，malloc */
    uint64_t           ord;
    double             score;             /* BM25 文档分（同 bitcask_search_hit_t） */
    bitcask_snippet_t* highlights;        /* 片段数组（可能为 NULL/空，见上） */
    size_t             highlights_count;
} bitcask_search_hit_ex_t;

typedef struct {
    bitcask_search_hit_ex_t* hits;
    size_t                   count;
} bitcask_search_result_ex_t;

/* 高亮配置。字段留 0/NULL 即取 C++ 侧默认值（HighlightOptions）。 */
typedef struct {
    const char* pre_tag;        /* NULL = "<em>" */
    const char* post_tag;       /* NULL = "</em>" */
    size_t      fragment_size;  /* 0 = 120（片段目标字节数：归一化正文的字节、不含标签；S84 起以命中为中心、前后带正文，见 highlighter.hpp） */
    size_t      max_fragments;  /* 0 = 3（每条命中最多几个片段） */
} bitcask_highlight_options_t;

/* 释放 bitcask_search_text_highlight 的结果（逐 hit 释放 key 与片段）。
 * result 为 NULL 时是 no-op。 */
BITCASK_API void bitcask_search_result_ex_free(bitcask_search_result_ex_t* result);

/* ===========================================================================
 *  迭代
 * ========================================================================= */

// 启动迭代器快照。
// maxage:          freshness 容忍度（-1 = 不限）。
// maxputs:         容忍的 pending puts 数（-1 = 不限）。
// see_tombstones:  0 = 跳过墓碑，1 = 包含墓碑。
// 返回 BITCASK_OK 或 BITCASK_ERR_OUT_OF_DATE（快照过期，调用方重试）。
//   注：BITCASK_ERR_OUT_OF_DATE 为 BITCASK_ERR_INVALID_OPTION 的别名使用场景，
//   调用方应检查返回码并重试。
BITCASK_API bitcask_error_t bitcask_iter_start(bitcask_t* cask,
                                                 int maxage,
                                                 int maxputs,
                                                 int see_tombstones,
                                                 bitcask_iter_t** out,
                                                 bitcask_fault_t* fault);

// S13-D4 能力补齐（S33-6）：带 key 前缀过滤的迭代器快照。
// key_prefix 为空切片时等价 bitcask_iter_start。过滤发生在快照阶段
// （不读 value），但快照枚举本身是 O(全表)，省的是 value
// 读取与跨界拷贝。有序范围扫描请用 bitcask_range_iter_*（O(range)）。
// 其余参数与返回码同 bitcask_iter_start。
BITCASK_API bitcask_error_t bitcask_iter_start_prefix(bitcask_t* cask,
                                                 int maxage,
                                                 int maxputs,
                                                 int see_tombstones,
                                                 bitcask_slice_t key_prefix,
                                                 bitcask_iter_t** out,
                                                 bitcask_fault_t* fault);

// 取下一项。
// 返回 1 = 有数据（entry 已填充），0 = 迭代结束，<0 = 错误。
// entry 内部的 key/value 指向 malloc 缓冲，调用方需调 bitcask_iter_entry_free。
BITCASK_API int bitcask_iter_next(bitcask_iter_t* iter,
                                    bitcask_iter_entry_t* entry,
                                    bitcask_fault_t* fault);

// 批量取最多 max_n 条。
// 返回取到的条数（0 = 迭代结束），<0 = 错误。
// entries 是调用方分配的数组，max_n 为数组大小。
// 每条 entry 的 key/value 指向 malloc 缓冲，需逐条 free。
// 错误（<0）时本函数已释放中途填充的条目缓冲——调用方无需（也不可）
// 对 entries 做任何 free。
BITCASK_API int bitcask_iter_next_batch(bitcask_iter_t* iter,
                                          bitcask_iter_entry_t* entries,
                                          size_t max_n,
                                          bitcask_fault_t* fault);

// 释放迭代器（可提前调用，之后不可再用）。
BITCASK_API void bitcask_iter_release(bitcask_iter_t* iter);

// 释放迭代器条目内部缓冲（key/value 的 malloc 缓冲）。
BITCASK_API void bitcask_iter_entry_free(bitcask_iter_entry_t* entry);

/* S75（反馈 2026-11-23-keydir-scan 第 3 条）：免分配批视图条目。字段是
 * bitcask_iter_entry_t 的全集 + meta（同 *_ex），但 key/value/meta **借库内
 * 存储**，没有、也不需要 free 函数。 */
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

/* 免分配批量取最多 max_n 条（单条用 max_n = 1）。遍历语义、快照一致性、
 * 墓碑 / 前缀 / meta 过滤都与 bitcask_iter_next_batch_ex 相同，区别只在所有权：
 * 整批零堆分配，调用方不释放任何东西。
 * 返回取到的条数（0 = 迭代结束），<0 = 错误（fault 已填，**整批不可依赖**）。
 * entries 是调用方分配的数组（纯值结构，可栈分配 / 复用）。
 * ⚠ 有效期：entries 里的切片只在本迭代器的下一次推进调用之前有效——
 * bitcask_iter_next / _ex / _batch / _batch_ex / _batch_view、bitcask_iter_release
 * 都算推进；bitcask_close 不算（之后仍可读完当前批再 release，但不可再推进）。
 * 要保留请当下复制。
 *   典型误用：先把一批 key 记进自己的数组，回头再读 value——中间只要调过
 *   一次 next，记下的切片就悬垂了。 */
BITCASK_API int bitcask_iter_next_batch_view(bitcask_iter_t* iter,
                                             bitcask_iter_entry_view_t* entries,
                                             size_t max_n,
                                             bitcask_fault_t* fault);

/* ---------------------------------------------------------------------------
 *  S33-6：有序 range 迭代（OKI 有序 key 索引，O(range) 而非 O(全表)）
 * ------------------------------------------------------------------------- */

// 选项结构填默认值（lo/hi 空 = 全域，prefetch 关闭）。opts 为 NULL 时 no-op。
BITCASK_API void bitcask_range_options_init(bitcask_range_options_t* opts);

// 启动有序 range 迭代：按 key 字典序遍历 [lo, hi)。
// opts 为 NULL 时等价「全域 + 无预取」。opts 指向的切片仅在本调用期间被引用
// （内部已拷贝边界），返回后调用方可释放。
// 一致性：**快照**（S76 起，与 bitcask_iter_* 相同）——key 集合与值都是
// start 那一刻的版本，之后的并发写（含删除）不可见；迭代期间 merge 把某个 key
// 的快照版本合并掉了（之后又改写过）时，这一个 key 交出当前值。≤ 13.0.0 是
// per-key 弱一致（值在取的那一刻回查，被删的跳过、被改的交新值）。
// 返回 BITCASK_OK，或：
//   BITCASK_ERR_NO_INDEX  — merge-only 打开（本句柄不建读视图）。只读打开
//                           不会返回它：目录没有 OKI 时 open 期从 data 建一份
//                           内存读视图（不写盘），照常迭代（S54 勘误）。
//   BITCASK_ERR_INDEX_REBUILD_FAILED — OKI 试建而败：读写打开时重建失败，或
//                           只读打开时建内存读视图失败（IO/环境问题，见日志）；
//                           修复后重新打开可重试。
//   BITCASK_ERR_CLOSED / BITCASK_ERR_BAD_CRC 等 — 见 fault 详情。
// 生命周期：迭代器须在 bitcask_close 之前 release。
BITCASK_API bitcask_error_t bitcask_range_iter_start(
    bitcask_t* cask,
    const bitcask_range_options_t* opts,
    bitcask_range_iter_t** out,
    bitcask_fault_t* fault);

// 取下一项（key 升序）。
// 返回 1 = 有数据（entry 已填充），0 = 迭代结束，<0 = 错误。
// entry 内部的 key/value 指向 malloc 缓冲，调用方需调 bitcask_range_entry_free。
BITCASK_API int bitcask_range_iter_next(bitcask_range_iter_t* iter,
                                        bitcask_range_entry_t* entry,
                                        bitcask_fault_t* fault);

// 批量取最多 max_n 条。语义与 bitcask_iter_next_batch 一致：
// 返回取到的条数（0 = 迭代结束），<0 = 错误；错误时本函数已释放中途填充的
// 条目缓冲——调用方无需（也不可）再 free。
BITCASK_API int bitcask_range_iter_next_batch(bitcask_range_iter_t* iter,
                                              bitcask_range_entry_t* entries,
                                              size_t max_n,
                                              bitcask_fault_t* fault);

// 释放 range 迭代器（可提前调用，之后不可再用）。
BITCASK_API void bitcask_range_iter_release(bitcask_range_iter_t* iter);

// 释放 range 条目内部缓冲（key/value 的 malloc 缓冲）。
BITCASK_API void bitcask_range_entry_free(bitcask_range_entry_t* entry);

/* ---------------------------------------------------------------------------
 *  迭代时交出 meta / 按 meta 筛选（下游反馈 2026-10-06，additive 新符号）
 *
 *  want_meta — 非 0 时条目的 meta 填 DocValue 的 meta 段原样 blob，与 value
 *    出自**同一条记录**（不必逐条补 bitcask_get，也没有 text 与 meta 版本
 *    错配）。只有 *_next_ex / *_next_batch_ex 能取到 meta；对同一迭代器调
 *    旧的 *_next / *_next_batch 也合法，meta 被丢弃。
 *  filter    — 非 NULL 时只交出 meta 满足条件的条目（引擎侧逐条求值，不通过
 *    的不读出 value）；无 meta 的不通过（同检索侧）。过滤树在本调用期间
 *    转换并由迭代器句柄持有，返回后 C 侧存储即可释放。filter 非法 →
 *    BITCASK_ERR_INVALID_OPTION（判据同 bitcask_search_text_filtered）。
 *    只作用于活条目：see_tombstones 时墓碑照常交出（墓碑没有 meta 可判）。
 *  want_meta=0 + filter=NULL 时与无 _ex 的同名函数完全等价。
 *  合用即「只按 meta 筛选的扫描」：有序 [lo, hi) 用 bitcask_range_iter_start_ex
 *  （需 OKI）；无 OKI 的句柄用 bitcask_iter_start_ex 全表版。
 * ------------------------------------------------------------------------- */

// bitcask_iter_start_prefix 的全参版；key_prefix 为空切片 = 不限前缀。
// 其余参数与返回码同 bitcask_iter_start_prefix。
BITCASK_API bitcask_error_t bitcask_iter_start_ex(bitcask_t* cask,
                                                  int maxage,
                                                  int maxputs,
                                                  int see_tombstones,
                                                  bitcask_slice_t key_prefix,
                                                  int want_meta,
                                                  const bitcask_meta_filter_t* filter,
                                                  bitcask_iter_t** out,
                                                  bitcask_fault_t* fault);

// 同 bitcask_iter_next，条目带 meta。返回 1 = 有数据，0 = 结束，<0 = 错误。
// 调用方须对返回 1 的条目调 bitcask_iter_entry_ex_free。
BITCASK_API int bitcask_iter_next_ex(bitcask_iter_t* iter,
                                     bitcask_iter_entry_ex_t* entry,
                                     bitcask_fault_t* fault);

// 同 bitcask_iter_next_batch，条目带 meta；错误时已填条目由本函数释放。
BITCASK_API int bitcask_iter_next_batch_ex(bitcask_iter_t* iter,
                                           bitcask_iter_entry_ex_t* entries,
                                           size_t max_n,
                                           bitcask_fault_t* fault);

// 释放 ex 条目的全部内部缓冲（key / value / meta）。entry 为 NULL 时 no-op。
BITCASK_API void bitcask_iter_entry_ex_free(bitcask_iter_entry_ex_t* entry);

// bitcask_range_iter_start 的全参版（opts 语义同原函数，NULL = 全域无预取）。
// 返回码同 bitcask_range_iter_start，另加 filter 非法 → INVALID_OPTION。
BITCASK_API bitcask_error_t bitcask_range_iter_start_ex(
    bitcask_t* cask,
    const bitcask_range_options_t* opts,
    int want_meta,
    const bitcask_meta_filter_t* filter,
    bitcask_range_iter_t** out,
    bitcask_fault_t* fault);

BITCASK_API int bitcask_range_iter_next_ex(bitcask_range_iter_t* iter,
                                           bitcask_range_entry_ex_t* entry,
                                           bitcask_fault_t* fault);

BITCASK_API int bitcask_range_iter_next_batch_ex(bitcask_range_iter_t* iter,
                                                 bitcask_range_entry_ex_t* entries,
                                                 size_t max_n,
                                                 bitcask_fault_t* fault);

BITCASK_API void bitcask_range_entry_ex_free(bitcask_range_entry_ex_t* entry);

/* S75-3：range 的免分配批视图（与 bitcask_iter_next_batch_view 同一契约）。
 * key/value/meta **借库内存储**，没有、也不需要 free 函数。 */
typedef struct {
    bitcask_slice_t key;
    bitcask_slice_t value;
    bitcask_slice_t meta;    /* bitcask_range_iter_start_ex 的 want_meta 非 0 时填，否则空 */
    uint64_t        tstamp;
    uint64_t        ord;
} bitcask_range_entry_view_t;

/* 免分配批量取最多 max_n 条（单条用 max_n = 1）。遍历语义、快照一致性、
 * lo/hi / filter / want_meta / 预取都与 bitcask_range_iter_next_batch_ex 相同
 * （输出序与内容一致），区别只在所有权：稳态零堆分配，调用方不释放任何东西。
 * 与 *_next_ex / *_next_batch_ex 可混用（预取缓冲共用，不丢不乱序）。
 * 返回取到的条数（0 = 迭代结束），<0 = 错误（fault 已填，**整批不可依赖**）。
 * entries 是调用方分配的数组（纯值结构，可栈分配 / 复用）。
 * ⚠ 有效期：entries 里的切片只在本迭代器的下一次推进调用之前有效——
 * bitcask_range_iter_next / _ex / _batch / _batch_ex / _batch_view、
 * bitcask_range_iter_release 都算推进；bitcask_close 不算（之后仍可读完当前批
 * 再 release，但不可再推进——bitcask_close 会释放库对象）。要保留请当下复制。
 *   典型误用：先把一批 key 记进自己的数组，回头再读 value——中间只要调过
 *   一次 next，记下的切片就悬垂了。 */
BITCASK_API int bitcask_range_iter_next_batch_view(bitcask_range_iter_t* iter,
                                                   bitcask_range_entry_view_t* entries,
                                                   size_t max_n,
                                                   bitcask_fault_t* fault);

// 并行全表扫描回调（S12-5）。对每个 live 文档调用一次；**可能来自多个工作线程并发调用**。
//   ctx  : bitcask_parallel_scan 透传的用户指针（C 无闭包，用它带状态）
//   key/value: 零拷贝 view，仅在本次回调内有效（返回后即失效，需保留请自行拷贝）
// **回调必须线程安全**——不同工作线程并发调用，各处理不相交 key 段（若写共享状态需自行加锁）。
typedef void (*bitcask_scan_fn)(void* ctx,
                                bitcask_slice_t key,
                                bitcask_slice_t value);

// 并行全表扫描（S12-5）。单次快照所有 live key（调用线程串行，仅拷 key），按 n_threads
// 分段并发 get 读值并调 fn——把「多线程读安全」用于 analytics/export/reindex。
//   n_threads==0 → hardware_concurrency()。
//   并发删除致某 key get 时 not-found → 跳过（near-real-time）；IO/CRC 错误 → 停止并返回。
//   成功时 *out_count（可为 NULL）= 遍历到的 key 数。cask 已 close → BITCASK_ERR_CLOSED。
// 线程安全: 是（快照串行 + get 并发安全）。
BITCASK_API bitcask_error_t bitcask_parallel_scan(bitcask_t* cask,
                                                    size_t n_threads,
                                                    bitcask_scan_fn fn,
                                                    void* ctx,
                                                    size_t* out_count,
                                                    bitcask_fault_t* fault);

// S33-6：带 key 前缀过滤的并行扫描（C++ parallel_scan 的 key_prefix 形参在
// C 侧的补齐）。key_prefix 为空切片时等价 bitcask_parallel_scan。过滤在快照
// 阶段（OKI 组合视图枚举）完成——只有匹配的 key 会被并发 get。
BITCASK_API bitcask_error_t bitcask_parallel_scan_prefix(
    bitcask_t* cask,
    size_t n_threads,
    bitcask_slice_t key_prefix,
    bitcask_scan_fn fn,
    void* ctx,
    size_t* out_count,
    bitcask_fault_t* fault);

/* ===========================================================================
 *  管理
 * ========================================================================= */

// 获取状态信息。
BITCASK_API bitcask_error_t bitcask_status(bitcask_t* cask,
                                              bitcask_status_t* out,
                                              bitcask_fault_t* fault);

// S13-D8：扩展观测（见 bitcask_status_ex_t）。
BITCASK_API bitcask_error_t bitcask_status_ex(bitcask_t* cask,
                                              bitcask_status_ex_t* out,
                                              bitcask_fault_t* fault);

// 检查是否需要 merge。
// 返回 BITCASK_OK，out->needs 标记是否需要，out->files 列出候选文件。
// 调用方负责调用 bitcask_needs_merge_free 释放 files。
BITCASK_API bitcask_error_t bitcask_needs_merge(bitcask_t* cask,
                                                  bitcask_needs_merge_t* out,
                                                  bitcask_fault_t* fault);

// 释放 needs_merge 结果
BITCASK_API void bitcask_needs_merge_free(bitcask_needs_merge_t* nm);

// 执行 merge：自动调 needs_merge 决定并哪些文件（needs=0 时什么都不做，返回 OK）。
BITCASK_API bitcask_error_t bitcask_merge(bitcask_t* cask,
                                            bitcask_fault_t* fault);

// 6.4.0：在**调用方指定**的文件上跑 merge（对应 C++ Cask::merge(files)）。
// files: data 文件路径数组（bitcask_needs_merge 给的那种；NUL 结尾串），
//        files_count 个。⚠️ files == NULL 或 files_count == 0 时**等价于
//        bitcask_merge**（上游语义：空表 = 自动决定），不是「并零个文件」。
// 有了它宿主可以自己算碎片率、自己挑文件——needs_merge 说「不需要」时
// 照样能并。两条拒绝（BITCASK_ERR_INVALID_OPTION，不碰盘）：
//   · 名字不是 data 文件的形状（此前 C++ 层对这种是**静默跳过**，打错字
//     什么都不报）；
//   · 是当前 active 写文件——并它等于把 writer 正在追加的文件 unlink 掉，
//     先 bitcask_close_write_file 再说。
// 线程安全与锁要求同 bitcask_merge（同一目录同时只许一次 merge）。
BITCASK_API bitcask_error_t bitcask_merge_files(bitcask_t* cask,
                                                  const char* const* files,
                                                  size_t files_count,
                                                  bitcask_fault_t* fault);

// 6.4.0：手动 checkpoint（对应 C++ Cask::checkpoint()）：OKI manifest +
// search.ckpt 主动落盘，把崩溃恢复的重放窗口收到「自本次调用以来」；
// ⭐ 顺带把上一轮 merge 退休的输入文件**此刻删掉**——此前 C API 只能靠
// bitcask_close / 下一次 merge 才回收那些盘。
// 只读 / merge_only 句柄 → BITCASK_ERR_READ_ONLY。阻塞：大库序列化可达秒级。
// 线程安全：是（内部串行；与 put/get 并发安全）。
BITCASK_API bitcask_error_t bitcask_checkpoint(bitcask_t* cask,
                                                 bitcask_fault_t* fault);

/* ===========================================================================
 *  S88：一次调用的压缩（反馈 2026-12-28 no-auto-compaction；对应 C++ Cask::compact）
 * ========================================================================= */

/* 选项位（bitcask_compact_options_t::flags）。未知位 ⇒ BITCASK_ERR_INVALID_OPTION。 */
#define BITCASK_COMPACT_ALL_FILES     0x1u  /* 并全部已封口 data 文件（缺省：按打开时的 merge 策略选，同 bitcask_needs_merge） */
#define BITCASK_COMPACT_KEEP_ACTIVE   0x2u  /* 不封口 active 文件（缺省封口：active 从不进 merge 候选） */
#define BITCASK_COMPACT_SKIP_SEGMENTS 0x4u  /* 检索库不回收 bm25 段（缺省回收） */
#define BITCASK_COMPACT_SKIP_VECTORS  0x8u  /* 检索库不按死节点占比重建向量索引（缺省重建；merge 收尾的重建不受影响） */

/* 与 bitcask_open_tuning_t 同一条纪律：struct_size 由 init 填，库按 struct_size 只读调用方认得的
 * 前缀，其余取缺省。**务必先 init 再改字段**。 */
typedef struct {
    size_t    struct_size;
    uint32_t  flags;               /* BITCASK_COMPACT_*，缺省 0 */
    /* 段内死文档占比 ≥ 此值（且至少一篇死）即重写该段，缺省 0.2。取值 [0, 1]：0 = 有死文档就重写，
       1 = 只摘全死段；越界 / NaN ⇒ BITCASK_ERR_INVALID_OPTION（不碰盘）。
       checkpoint 静止点的自动段回收（死 ≥ 1/2、每次至多一组）不受此值影响。 */
    double    segment_dead_ratio;
    /* 向量索引死节点（已删 / 被覆盖写的旧版本）占比 ≥ 此值（且至少一个死）即重建，缺省 0.2。取值
       [0, 1]：0 = 有死节点就重建，1 = 只在全死时重建；越界 / NaN ⇒ BITCASK_ERR_INVALID_OPTION。
       本次已 merge 过文件（merge 收尾本就重建）⇒ 不重复。HNSW / IVF / DiskANN 三引擎都生效。 */
    double    vector_dead_ratio;
} bitcask_compact_options_t;

BITCASK_API void bitcask_compact_options_init(bitcask_compact_options_t* opts);

/* 压缩回报。调用方分配，先 bitcask_compact_report_init（填 struct_size）；库只写 struct_size
 * 覆盖到的前缀（以后尾部追加字段不破 ABI）。字节数都是盘上实测。 */
typedef struct {
    size_t    struct_size;
    /* data 文件（库目录下 *.bitcask.data，含尚未删除的退休文件） */
    uint64_t  data_files_before;
    uint64_t  data_files_after;
    uint64_t  data_bytes_before;
    uint64_t  data_bytes_after;
    uint64_t  files_merged;        /* 进 merge 的输入文件数 */
    uint64_t  files_removed;       /* 本次当场删除的退休 data 文件数（含此前 merge 留下的） */
    uint64_t  merge_records_kept;  /* merge 复制到输出的活记录数 */
    uint64_t  merge_bytes_written; /* merge 输出字节 */
    int       active_sealed;       /* 本次封口了 active 文件 ⇒ 1 */
    /* bm25 段（已登记段文件 + live 旁车；纯 KV 库恒 0） */
    uint64_t  segments_before;
    uint64_t  segments_after;
    uint64_t  segment_bytes_before;
    uint64_t  segment_bytes_after;
    uint64_t  segments_reclaimed;  /* 被回收的输入段数（重写的 + 全死摘除的） */
    uint64_t  segments_written;    /* 新写出的合并段数 */
    uint64_t  segment_docs_dropped;/* 物理清掉的死文档槽位数 */
    /* 库目录（递归）全部普通文件 */
    uint64_t  total_bytes_before;
    uint64_t  total_bytes_after;
    /* 向量索引（检索库带向量；否则恒 0）。节点 = 索引条目，含软删死节点；before / after 是 compact
       开始 / 结束时的值。bytes = 库目录下本引擎组件文件（base + .prev + delta 链 + 侧车）。 */
    int       vector_rebuild;      /* BITCASK_COMPACT_VECTOR_REBUILD_*：本次是否重建、由谁触发 */
    uint64_t  vector_nodes_before;
    uint64_t  vector_live_before;
    uint64_t  vector_nodes_after;
    uint64_t  vector_live_after;
    uint64_t  vector_nodes_dropped;/* 重建清掉的死节点数（MERGE 路径取 merge 前一刻，并发写时近似） */
    uint64_t  vector_bytes_before;
    uint64_t  vector_bytes_after;
} bitcask_compact_report_t;

/* bitcask_compact_report_t::vector_rebuild 取值。 */
#define BITCASK_COMPACT_VECTOR_REBUILD_NONE  0  /* 没重建 */
#define BITCASK_COMPACT_VECTOR_REBUILD_MERGE 1  /* 本次 merge 收尾重建（不再按阈值重复） */
#define BITCASK_COMPACT_VECTOR_REBUILD_RATIO 2  /* 没 merge，死节点占比达 vector_dead_ratio ⇒ 重建 */

BITCASK_API void bitcask_compact_report_init(bitcask_compact_report_t* report);

/* 一次调用做完：封口 active（写锁不放）→ 选文件 merge → 检索库在独占维护上下文里按死文档占比
 * 回收 bm25 段、按死节点占比重建向量索引（没 merge 过时；merge 收尾本就重建），并在同一处成对保存
 * checkpoint（段清单提交、被回收段的文件删除、向量组件写 base ⇒ 盘上缩小）→ 当场删除退休
 * data 文件（不等下一次 checkpoint / merge / close）。等价于下游以前自己编排的
 * close_write_file → needs_merge → merge → checkpoint，外加段回收。**KV merge（bitcask_merge）
 * 本身不碰 bm25 段**；段回收只在这里（阈值可配）与 checkpoint 静止点（死 ≥ 1/2、每次一组）发生，
 * 不写的库也能经这里回收。
 *   opts   : NULL = 缺省（按策略选文件、封口 active、回收段与向量、两阈值 0.2）；struct_size 不足首个
 *            字段 ⇒ BITCASK_ERR_INVALID_OPTION。
 *   report : 可 NULL；非 NULL 时 struct_size 不足首个字段 ⇒ BITCASK_ERR_INVALID_OPTION。
 * 返回：只读句柄 ⇒ BITCASK_ERR_READ_ONLY；已关 ⇒ BITCASK_ERR_CLOSED；独占段超时（30 s）⇒
 * BITCASK_ERR_IO（已完成的 merge 不回滚）。merge_only 旁车只做「选文件 merge + 删退休文件」（不碰段 / 向量）。
 * 线程安全：与并发 put / remove / get / 检索安全（段换入与向量重建在本库应用暂停时进行，查询经
 * pin / 图快照并发）。
 * 锁要求：compact 算一次 merge——同一目录同时只许一次 merge / compact（含 merge_only 旁车）。 */
BITCASK_API bitcask_error_t bitcask_compact(bitcask_t* cask,
                                            const bitcask_compact_options_t* opts,
                                            bitcask_compact_report_t* report,
                                            bitcask_fault_t* fault);

// 是否空（写过 key 后即使删光也返回 0）。
BITCASK_API int bitcask_is_empty(bitcask_t* cask);

// OKI 读视图是否被 fold/iterator pin 住。
BITCASK_API int bitcask_is_frozen(bitcask_t* cask);

// 刷新异步索引队列（索引模式下，确保 pending 写入被索引）。
BITCASK_API void bitcask_flush_index(bitcask_t* cask);


#ifdef __cplusplus
} // extern "C"
#endif


#endif // BITCASK_KV_H
