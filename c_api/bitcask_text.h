// bitcask_text.h — C API：BM25 文本搜索（S19-5 自 bitcask_c.h 拆分）。

#ifndef BITCASK_TEXT_H
#define BITCASK_TEXT_H

#include "bitcask_kv.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ===========================================================================
 *  搜索（BM25 全文检索 + HNSW 向量检索 + RRF 混合检索）
 *  需要索引模式（open 时 enable_search = 1 + analyzer_type != NONE）
 * ========================================================================= */

// BM25 词袋搜索。
// query: NUL 结尾的 UTF-8 查询字符串。
// k:     返回 top-k 结果。
// out:   成功时 *out 指向新建结果，调用方需 free。
BITCASK_API bitcask_error_t bitcask_search_text(bitcask_t* cask,
                                                   const char* query,
                                                   size_t k,
                                                   bitcask_search_result_t** out,
                                                   bitcask_fault_t* fault);

// BM25 文本批量搜索（S12-5）。一次 prepare_search flush 覆盖全批，比逐条调用省重复
// 索引 flush；语义/可见性同 bitcask_search_text（并发读安全）。
//   queries : n 个 NUL 结尾查询串的数组（n==0 时 *out_results 置 NULL 并返回 OK）
//   out_results : 成功时 *out_results 指向 malloc 的 n 元数组，out_results[i] 为第 i 个
//                 查询的结果指针（该查询失败则为 NULL）。用 bitcask_search_result_batch_free
//                 (*out_results, n) 释放整个数组。
//   fault   : 若有查询失败，回填首个失败查询的错误详情（best-effort 诊断）。
// 返回：BITCASK_OK（批量已执行；单查询错误体现为对应元素 NULL）；
//       BITCASK_ERR_INVALID_OPTION（cask/out_results 为空，或某 query 指针为空）。
BITCASK_API bitcask_error_t bitcask_search_text_batch(bitcask_t* cask,
                                                         const char* const* queries,
                                                         size_t n,
                                                         size_t k,
                                                         bitcask_search_result_t*** out_results,
                                                         bitcask_fault_t* fault);

// 释放 bitcask_search_text_batch 分配的结果数组（逐个 result_free 后释放数组本身）。
// results 为 NULL 时是 no-op。
BITCASK_API void bitcask_search_result_batch_free(bitcask_search_result_t** results,
                                                     size_t n);

// BM25 短语搜索。
BITCASK_API bitcask_error_t bitcask_search_phrase(bitcask_t* cask,
                                                     const char* query,
                                                     size_t k,
                                                     bitcask_search_result_t** out,
                                                     bitcask_fault_t* fault);

// BM25 布尔搜索。
BITCASK_API bitcask_error_t bitcask_bool_search(bitcask_t* cask,
                                                   const char* query,
                                                   size_t k,
                                                   bitcask_search_result_t** out,
                                                   bitcask_fault_t* fault);

// BM25 多字段搜索（field:term^boost 语法）。
BITCASK_API bitcask_error_t bitcask_search_fields(bitcask_t* cask,
                                                     const char* query,
                                                     size_t k,
                                                     bitcask_search_result_t** out,
                                                     bitcask_fault_t* fault);

// BM25 近邻搜索。
// slop: term 间允许的最大间隙（0 = 短语）。
BITCASK_API bitcask_error_t bitcask_search_near(bitcask_t* cask,
                                                   const char* query,
                                                   uint32_t slop,
                                                   size_t k,
                                                   bitcask_search_result_t** out,
                                                   bitcask_fault_t* fault);

// BM25 模糊搜索（Levenshtein 编辑距离）。
BITCASK_API bitcask_error_t bitcask_search_fuzzy(bitcask_t* cask,
                                                    const char* query,
                                                    size_t k,
                                                    uint32_t max_edit_distance,
                                                    bitcask_search_result_t** out,
                                                    bitcask_fault_t* fault);

// BM25 通配符搜索（* 和 ? 模式匹配）。
BITCASK_API bitcask_error_t bitcask_search_wildcard(bitcask_t* cask,
                                                       const char* pattern,
                                                       size_t k,
                                                       bitcask_search_result_t** out,
                                                       bitcask_fault_t* fault);

/* 带 meta 过滤的检索变体（S13-D2）。filter==NULL 等价于无过滤版本；
 * filter 非法（key 为 NULL、STRING 值缺 str、嵌套深度 > 32、op/type 越界）
 * → BITCASK_ERR_INVALID_OPTION。其余语义与同名无 _filtered 函数一致。
 * 注意：filter 非空时**没有 meta 段的文档一律不通过**（引擎「空 blob 不通过」
 * 约定，与 C++ MetaFilter 行为一致）——含 Neq/Exists 等否定式条件。 */
BITCASK_API bitcask_error_t bitcask_search_text_filtered(
    bitcask_t* cask, const char* query, size_t k,
    const bitcask_meta_filter_t* filter,
    bitcask_search_result_t** out, bitcask_fault_t* fault);

/* ===========================================================================
 *  分页（S39）——C++ 侧 search_text / search_phrase / bool_search 一直有
 *  offset 参数（S13-D10），C 侧此前三个函数全无，纯 C 调用方做不了分页。
 *
 *  additive 新符号，既有四个函数签名零改动。
 *
 *  offset = 跳过排名前 offset 条。实现是 overfetch k+offset 后截断——**深分页
 *  成本线性增长**，offset 很大时应改用别的方案（如按 score/ord 游标）。
 *  另：本 API **不提供总命中数**——WAND/BMW 剪枝下 total 只能给下界，误导大于
 *  价值（C++ 侧同样不给，见 cask.hpp S13-D10 注）。
 * ========================================================================= */

/* search_text 的全参版：filter 与 offset 都能给。filter == NULL 等价无过滤，
 * offset == 0 等价 bitcask_search_text——即本函数是既有两个 text 入口的超集。
 * 注意 filter 非空时**没有 meta 段的文档一律不通过**（同 *_filtered）。 */
BITCASK_API bitcask_error_t bitcask_search_text_ex(
    bitcask_t* cask, const char* query, size_t k,
    const bitcask_meta_filter_t* filter, size_t offset,
    bitcask_search_result_t** out, bitcask_fault_t* fault);

/* 短语/布尔搜索的分页版（只加 offset；filter + offset 全参版见下方
 * bitcask_search_phrase_filtered / bitcask_bool_search_filtered）。 */
BITCASK_API bitcask_error_t bitcask_search_phrase_ex(
    bitcask_t* cask, const char* query, size_t k, size_t offset,
    bitcask_search_result_t** out, bitcask_fault_t* fault);

BITCASK_API bitcask_error_t bitcask_bool_search_ex(
    bitcask_t* cask, const char* query, size_t k, size_t offset,
    bitcask_search_result_t** out, bitcask_fault_t* fault);

/* ===========================================================================
 *  其余文本检索的 meta 过滤版（下游反馈 2026-10-06）——C++ 侧 phrase / bool /
 *  fields / near / fuzzy / wildcard 补上 filter 形参，C 侧以 additive 新符号
 *  跟进，既有函数签名零改动。
 *
 *  filter == NULL 等价无过滤；filter 非法 → BITCASK_ERR_INVALID_OPTION（判据同
 *  bitcask_search_text_filtered）。filter 非空时**没有 meta 段的文档一律不通过**。
 *  过滤树在调用期间转换，返回后 C 侧存储即可释放。
 *
 *  补取语义（全部文本检索通用，含既有 *_filtered / *_ex）：后过滤后命中不足
 *  k 时引擎自动加大候选数重取，直到凑满 k 或候选穷尽——**返回少于 k 条即满足
 *  条件的就这么多**。结果是全序（分数降序、段次序、段内 docid 升序）下的
 *  前 k 名：小 k 结果恒为大 k 结果的前缀，offset 分页不重不漏。
 *
 *  phrase / bool 的过滤版同时收 offset（与 bitcask_search_text_ex 对齐，是
 *  同名 _ex 的超集）；其余四个 C++ 侧本无 offset，故不收。
 * ========================================================================= */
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

/* ===========================================================================
 *  BM25F 多字段检索（S83；反馈 2026-12-02 search-fields-per-field-bm25）
 *
 *  bitcask_search_fields 是「逐字段各算 BM25（各自的 df / avgdl / 饱和）再乘 boost 相加」：
 *  短字段（标题）df 小、idf 大、tf 近饱和，加权后被放大。本函数按 BM25F 合分：
 *    tf~(t, d) = Σ_f weight_f · tf_f(t, d) / (1 − b_f + b_f · dl_f(d) / avgdl_f)
 *    score(d)  = Σ_t boost_t · idf(t) · tf~ · (k1 + 1) / (k1 + tf~)
 *  df(t) = 在任一参与字段含 t 的存活文档数；N = 默认字段的存活文档数；idf 同 bitcask_search_text。
 *  单字段、weight 1、b 缺省时分数等于该字段的 BM25（默认字段即 bitcask_search_text 的分）。
 *  穷举打分（不剪枝），没有逐字段先截 top-k 的近似。
 *
 *  query  词袋，词可带 `^boost`；`+` / `-` / `field:` ⇒ BITCASK_ERR_INVALID_OPTION（字段由 fields 给）。
 *  fields n_fields 个参与字段：field 为 "" 或 NULL = 默认字段（text）；weight 有限且 > 0；
 *         b ∈ [0, 1]，< 0 = 库的缺省 b（0.75）。字段重名 / n_fields == 0 ⇒ BITCASK_ERR_INVALID_OPTION。
 *  filter NULL = 不过滤；非空时没有 meta 段的文档一律不通过（同 *_filtered）。
 *  additive 新符号，既有函数零改动。线程安全：是。
 * ========================================================================= */
typedef struct bitcask_field_weight_t {
    const char* field;   /* 字段名；"" / NULL = 默认字段 */
    double      weight;  /* w_f，有限且 > 0 */
    double      b;       /* b_f ∈ [0, 1]；< 0 = 缺省 b */
} bitcask_field_weight_t;

BITCASK_API bitcask_error_t bitcask_search_fields_bm25f(
    bitcask_t* cask, const char* query,
    const bitcask_field_weight_t* fields, size_t n_fields,
    size_t k, const bitcask_meta_filter_t* filter,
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

/* ===========================================================================
 *  字段命中归属检索（反馈 2026-11-13 #4）——bitcask_search_fields 的归属版
 *
 *  语义同 bitcask_search_fields（含 _filtered），每条命中额外附「本文档命中
 *  了哪些字段」：去重、按字段首次命中序；默认字段（text / catch-all）记
 *  空串。既有 bitcask_search_fields* 的布局与语义零改动——additive 新结构 +
 *  新函数，SOVERSION 不变。
 * ========================================================================= */

typedef struct {
    char*    key;           /* NUL 结尾，malloc 分配，由 bitcask_search_fields_result_free 释放 */
    uint64_t ord;
    double   score;         /* 跨字段累加后的 BM25 分（同 bitcask_search_fields） */
    char**   fields;        /* 命中字段名数组（每个 NUL 结尾，独立 malloc；空串 = 默认字段） */
    size_t   fields_count;
} bitcask_search_hit_fields_t;

typedef struct {
    bitcask_search_hit_fields_t* hits;
    size_t                       count;
} bitcask_search_fields_result_t;

BITCASK_API bitcask_error_t bitcask_search_fields_ex(
    bitcask_t* cask, const char* query, size_t k,
    bitcask_search_fields_result_t** out, bitcask_fault_t* fault);

BITCASK_API bitcask_error_t bitcask_search_fields_ex_filtered(
    bitcask_t* cask, const char* query, size_t k,
    const bitcask_meta_filter_t* filter,
    bitcask_search_fields_result_t** out, bitcask_fault_t* fault);

BITCASK_API void bitcask_search_fields_result_free(
    bitcask_search_fields_result_t* result);

/* ===========================================================================
 *  逐字段片段（S60，反馈 2026-11-13 #1 后半）——bitcask_search_fields_ex 的高亮版
 *
 *  命中、排序、fields 同 bitcask_search_fields_ex(_filtered)；每条命中再按它命中的字段
 *  各切一组片段：原文从存储读回（bitcask_get_doc 同一条读路径；命名字段取该字段的值，
 *  默认字段取正文，正文空取第一个命名字段），每个字段只用查询里属于该字段的词切
 *  （`title:rust body:memory` 的 title 片段只标 rust），同义词展开后的词也标。读回的版本
 *  ≠ 命中的版本（已被覆盖 / 删除）⇒ 该条 field_snippets_count == 0。
 *  代价：每条命中一次点查 + 每个命中字段一次分析。纯新增，既有结构零改动。
 * ========================================================================= */

typedef struct {
    char*              field;           /* NUL 结尾，malloc；空串 = 默认字段 */
    bitcask_snippet_t* snippets;        /* 片段数组（同 bitcask_search_hit_ex_t.highlights） */
    size_t             snippets_count;
} bitcask_field_snippets_t;

typedef struct {
    char*                     key;                  /* NUL 结尾，malloc */
    uint64_t                  ord;
    double                    score;                /* 同 bitcask_search_hit_fields_t */
    char**                    fields;               /* 同 bitcask_search_hit_fields_t */
    size_t                    fields_count;
    bitcask_field_snippets_t* field_snippets;       /* 与 fields 同序，只列切出了片段的字段 */
    size_t                    field_snippets_count;
} bitcask_search_hit_fields_hl_t;

typedef struct {
    bitcask_search_hit_fields_hl_t* hits;
    size_t                          count;
} bitcask_search_fields_hl_result_t;

/* opts：NULL / 字段留 0 = 默认（同 bitcask_search_text_highlight）；filter：NULL = 不过滤。
 * 成功时 *out 指向新建结果，用完调 bitcask_search_fields_hl_result_free。线程安全：是。 */
BITCASK_API bitcask_error_t bitcask_search_fields_highlight(
    bitcask_t* cask, const char* query, size_t k,
    const bitcask_highlight_options_t* opts,
    const bitcask_meta_filter_t* filter,
    bitcask_search_fields_hl_result_t** out, bitcask_fault_t* fault);

BITCASK_API void bitcask_search_fields_hl_result_free(
    bitcask_search_fields_hl_result_t* result);

/* ===========================================================================
 *  高亮检索（S39）——补上 C++ Cask::search_text_highlight（S13-D3）的 C 表示
 * ========================================================================= */

/* BM25 词袋搜索 + 高亮片段。语义同 bitcask_search_text，额外为每条命中生成
 * 片段（结果类型/所有权/LRU 降级语义见 bitcask_kv.h 的 bitcask_search_result_ex_t）。
 *   opts : NULL = 全默认（<em>/</em>、fragment_size=120、max_fragments=3）
 *   out  : 成功时 *out 指向新建结果，调用方须调 bitcask_search_result_ex_free
 * 线程安全：是（并发读安全，同 bitcask_search_text）。 */
BITCASK_API bitcask_error_t bitcask_search_text_highlight(
    bitcask_t* cask, const char* query, size_t k,
    const bitcask_highlight_options_t* opts,
    bitcask_search_result_ex_t** out, bitcask_fault_t* fault);

/* S53：冷文档也给片段（feedbacks/2026-11-19-highlight-cold-docs-never-get-snippets.md）。
 * 片段只取原文 LRU（缺省 1024 篇，只在写入 / 建索引时填，读文档不填）⇒ 新开进程 / 只读快照里
 * bitcask_search_text_highlight 的每条命中都是 highlights_count == 0。
 *   flags : 0 = 同 bitcask_search_text_highlight；
 *           BITCASK_HIGHLIGHT_LOAD_COLD = 片段为空的命中从存储读回正文（bitcask_get_doc 同一条读路径）
 *           再按本库分析器切片段（与 LRU 命中同一条路）。取正文；正文为空取第一个命名字段；
 *           读回的版本 ≠ 命中的版本（已被覆盖 / 删除）则该条不补；读回的原文不回填 LRU。
 *           代价：每条冷命中一次点查 + 一次分析。
 *           其余位保留，给了 ⇒ BITCASK_ERR_INVALID_OPTION。
 * 其余参数与所有权同 bitcask_search_text_highlight。线程安全：是。 */
#define BITCASK_HIGHLIGHT_LOAD_COLD 0x1u

BITCASK_API bitcask_error_t bitcask_search_text_highlight_ex(
    bitcask_t* cask, const char* query, size_t k,
    const bitcask_highlight_options_t* opts, uint32_t flags,
    bitcask_search_result_ex_t** out, bitcask_fault_t* fault);

/* ===========================================================================
 *  分词与词统计（S80）——只读，给要自己挑词 / 自己算 IDF 的调用方
 *  （如 SAG 多跳检索挑桥接词）。纯新增：既有函数与结构零改动，SOVERSION 不变。
 *
 *  两个结果结构都以 struct_size 开头：库填 sizeof(本结构)（库编译时的布局）。
 *  以后只在**尾部**追加字段；调用方读新字段前先比 struct_size，旧库给的结果里
 *  没有就当缺省。token 数组元素 bitcask_token_t 的布局固定不变。
 * ========================================================================= */

/* bitcask_analyze 的 flags。其余位保留，给了 ⇒ BITCASK_ERR_INVALID_OPTION。 */
#define BITCASK_ANALYZE_QUERY 0x1u   /* 查询侧管线：再做 search_text 对查询串做的同义词展开 */

/* bitcask_token_t.flags */
#define BITCASK_TOKEN_SYNONYM 0x1u   /* 同义词展开出来的词（原文里没有；偏移沿用源词） */

typedef struct {
    char*    term;        /* NUL 结尾，malloc（随 bitcask_analyze_result_free 释放） */
    size_t   term_len;    /* term 的字节数（不含 NUL） */
    uint32_t position;    /* 词位序号（分析器给的，从 0 起；ngram 同起点的 2/3-gram 可同位） */
    uint32_t start_byte;  /* 在 normalized 里的字节区间 [start_byte, end_byte) */
    uint32_t end_byte;
    uint32_t flags;       /* BITCASK_TOKEN_* */
} bitcask_token_t;

typedef struct {
    size_t           struct_size;     /* = sizeof(bitcask_analyze_result_t)，库填 */
    bitcask_token_t* tokens;          /* 按 (position, start_byte, end_byte, 原词先于同义词, term) 排 */
    size_t           count;
    /* 偏移的坐标系：text 经 NFKC 归一化 + 小写后的串（分析器内部就在它上面切），NUL 结尾。
       text 本已规范（小写 ASCII、常见 CJK 等）时与 text 逐字节相同；全角 / 大写 / 兼容字符
       会让两者长度不同——要切原文请先比对 normalized。 */
    char*            normalized;
    size_t           normalized_len;
} bitcask_analyze_result_t;

/* 用**这棵库建库时定的分析器**（ngram / whitespace / jieba，含停用词、最短词长、词干等配置，
 * 与写文档时同一个实例）切 text，回每个词的出现位。
 *   text  : NUL 结尾 UTF-8（非法字节同写入路径一样被替换成 U+FFFD）。空串 ⇒ count == 0。
 *   flags : 0 = 索引侧（写文档时的切法）；BITCASK_ANALYZE_QUERY = 查询侧：在索引侧结果上
 *           再做同义词展开——每个词换成它所在的同义词组（同 bitcask_search_text 对查询串做的
 *           那一步），组内其它词以 BITCASK_TOKEN_SYNONYM 标出、position / 偏移沿用源词。
 *           去重后的 term 集 = bitcask_search_text 实际去查的词集。没配同义词时两者相同。
 *   out   : 成功时 *out 指向新建结果，用完调 bitcask_analyze_result_free。
 * 词干开着时 term 是词干，按偏移切回来的是原词形；同义词条目的 term 也不等于切片。
 * 返回：非检索库（enable_search == 0 / 无分析器）⇒ BITCASK_ERR_NO_INDEX；已关 ⇒
 * BITCASK_ERR_CLOSED；cask / text / out 为空或 flags 带保留位 ⇒ BITCASK_ERR_INVALID_OPTION。
 * 不碰索引数据、不等索引追平。线程安全：是。 */
BITCASK_API bitcask_error_t bitcask_analyze(bitcask_t* cask, const char* text,
                                            uint32_t flags,
                                            bitcask_analyze_result_t** out,
                                            bitcask_fault_t* fault);

/* 释放 bitcask_analyze 的结果。NULL 安全。 */
BITCASK_API void bitcask_analyze_result_free(bitcask_analyze_result_t* result);

typedef struct {
    size_t    struct_size;   /* = sizeof(bitcask_term_stats_t)，库填 */
    uint64_t  doc_count;     /* N：该字段的文档数（删除后的收敛时机见下方口径） */
    uint64_t  sum_doc_len;   /* Σdl：同上文档的词数和；avgdl = sum_doc_len / doc_count（N == 0 时打分取 1） */
    uint64_t* df;            /* n_terms 元，与输入 terms 同序（重复的词各给一份） */
    size_t    n_terms;
} bitcask_term_stats_t;

/* 一组**已经切好的词**（通常先 bitcask_analyze）在某字段上的 BM25 统计。每个词逐字节精确查，
 * 不再过分析器（大小写、全角等须调用方先规范——bitcask_analyze 给的 term 就是）。
 *   field : NULL 或 "" ⇒ 默认字段（与 bitcask_search_text 同口径）；否则该命名字段（与
 *           bitcask_search_fields 的 `field:term` 同口径，逐字段各自统计）。不存在的字段 ⇒ 全 0。
 *   terms : n_terms 个 NUL 结尾 UTF-8；n_terms == 0 时 terms 可为 NULL（只回 N / Σdl）。
 *   out   : 成功时 *out 指向新建结果，用完调 bitcask_term_stats_free。
 * 口径（与此刻 BM25 打分**逐位一致**，idf = ln(1 + (N - df + 0.5) / (df + 0.5))）：
 *   - 先过读屏障（同 bitcask_search_text：本调用之前完成的写入都已计入）；
 *   - N / Σdl / df 取自**同一次段视图收集**（各封口段 + 正在写的 building 段，全死段除外），
 *     逐段累加，不会 N 来自一个视图、df 来自另一个；
 *   - 删除 / 覆盖只翻段内存活位，**N、Σdl、df 都是段级统计、按段收敛**（Lucene 式近似，
 *     打分同样用它们）：某段文档全死 ⇒ 该段立即退出，三者立即扣掉它；否则该段的数不动——
 *     正在写的 building 段到 checkpoint 封口（只写活文档）时归正，已封口的段到段合并（checkpoint
 *     时死文档占比 ≥ 1/2 的段被重写；bitcask_compact 按其阈值重写）时归正。所以 merge 前三者都可能高估（df 含已删文档）。
 *   - 持续写入期间两次调用之间数字会变；段内计数是无锁原子，并发写入下同一次调用的 N 与 df
 *     不保证互相对齐（打分也一样）。
 *   - 检索的查询缓存命中时，回的分来自算它时的那套统计（缓存按改动的词失效，封口 / 段合并
 *     不失效），可能与此刻的 term_stats 对不上；现算的检索与 term_stats 逐位一致。
 * 返回：非检索库 ⇒ BITCASK_ERR_NO_INDEX；已关 ⇒ BITCASK_ERR_CLOSED；cask / out 为空、
 * n_terms > 0 而 terms 为空、某 terms[i] 为空 ⇒ BITCASK_ERR_INVALID_OPTION。线程安全：是。 */
BITCASK_API bitcask_error_t bitcask_term_stats(bitcask_t* cask, const char* field,
                                               const char* const* terms,
                                               size_t n_terms,
                                               bitcask_term_stats_t** out,
                                               bitcask_fault_t* fault);

/* 释放 bitcask_term_stats 的结果。NULL 安全。 */
BITCASK_API void bitcask_term_stats_free(bitcask_term_stats_t* stats);

/* S88：bm25 段统计（反馈 2026-12-28 no-auto-compaction）。一个已封口段一项，按段清单序（≈ 年龄序）；
 * 尚未封口的 building 段（内存里，下次 checkpoint 才落盘）不在内。 */
typedef struct {
    uint64_t  seg_id;
    uint64_t  doc_count;   /* 段内文档槽位（含已删、已被覆盖写的旧版本） */
    uint64_t  live_docs;   /* 其中仍有效的；doc_count - live_docs = 死文档（posting 仍占盘，段回收才清） */
    uint64_t  bytes;       /* 段文件 + live 旁车的盘上字节 */
} bitcask_segment_stat_t;

typedef struct {
    size_t                  struct_size;  /* = sizeof(bitcask_segment_stats_t)，库填 */
    bitcask_segment_stat_t* segments;     /* count 项；count == 0 时为 NULL */
    size_t                  count;
    uint64_t                total_docs;   /* 各项合计 */
    uint64_t                live_docs;
    uint64_t                bytes;
} bitcask_segment_stats_t;

/* 取段统计。out：成功时 *out 指向新建结果，用完调 bitcask_segment_stats_free。
 * 返回：非检索库 ⇒ BITCASK_ERR_NO_INDEX；已关 ⇒ BITCASK_ERR_CLOSED；cask / out 为空 ⇒
 * BITCASK_ERR_INVALID_OPTION。线程安全：是（并发写入时是某一刻的近似值）。 */
BITCASK_API bitcask_error_t bitcask_segment_stats(bitcask_t* cask,
                                                  bitcask_segment_stats_t** out,
                                                  bitcask_fault_t* fault);

/* 释放 bitcask_segment_stats 的结果。NULL 安全。 */
BITCASK_API void bitcask_segment_stats_free(bitcask_segment_stats_t* stats);

#ifdef __cplusplus
} // extern "C"
#endif


#endif // BITCASK_TEXT_H
