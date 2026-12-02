// 搜索结果/错误共享类型（S18-3 自 search_layer.hpp 抽出）。
//
// P4 拆分后 TextPlugin/VectorPlugin/HybridSearcher 与 SearchLayer shim
// 共用这组类型——独立成头避免插件头反向依赖 search_layer.hpp。

#pragma once

#include "bitcask/analyzer.hpp"     // TermPositionsMap（ReduceJob 载荷）
#include "bitcask/highlighter.hpp"  // Snippet（SearchHitEx）
#include "bitcask/index_ids.hpp"    // S27-1：Lsn/DocId 角色别名

#include <cstdint>
#include <string>
#include <vector>

namespace bitcask::search {

// 默认字段哨兵（S8.6）：旧单-text 文档与无字段限定查询都映射到此字段，
// 使新旧路径收敛；用不可见前缀避免与用户字段名冲突。
// 首字节 0x01 不可见，后续 "_bitcask:default" 仅作可读性标记；
// 转义写法拆开，避免对后续字符是否为 hex 产生歧义。
inline constexpr std::string_view kDefaultField = "\x01" "_bitcask:default";

// S83：BM25F 多字段检索的一个参与字段（TextPlugin / Cask::search_fields_bm25f）。
//   field  字段名；空串 = 默认字段（text / catch-all）。同一次查询里不能重复。
//   weight 字段权重 w_f（有限且 > 0）：tf̃ = Σ_f w_f · tf_f / (1 − b_f + b_f · dl_f / avgdl_f)。
//   b      本字段的长度归一 b_f ∈ [0, 1]；< 0（缺省）⇒ 用 Bm25Params::b。
struct FieldWeight {
    std::string field;
    double      weight = 1.0;
    double      b      = -1.0;
};

// 搜索结果条目。
struct SearchHit {
    std::string   key;   // 外部 key（由 ord 经 DocTable::ord_to_ext 翻译）
    Lsn           ord;   // 文档 ord。S27-1：对外语义 = LSN（版本键；RRF 并桶键）
    double        score; // BM25 / 距离 / RRF 分数（按查询类型）
};

// 字段归属命中（反馈 2026-11-13 #4）：SearchHit + 本文档命中了哪些字段。
// fields 去重、按字段首次命中序；默认字段（text / catch-all）记空串
// （内部哨兵 kDefaultField 翻译回 ""，对外不暴露）。
struct SearchFieldHit {
    std::string              key;    // 同 SearchHit.key
    Lsn                      ord;    // 同 SearchHit.ord
    double                   score;  // 跨字段累加后的 BM25 分（同 search_fields）
    std::vector<std::string> fields; // 命中字段名（空串 = 默认字段）
};

// S60（反馈 2026-11-13 #1 后半）：某个命中字段上的高亮片段。
struct FieldSnippets {
    std::string          field;     // 同 SearchFieldHit::fields 的元素（空串 = 默认字段）
    std::vector<Snippet> snippets;  // 该字段原文里、只用该字段的查询词切出的片段
};

// S60：字段归属命中 + 逐字段片段（Cask::search_fields_highlight）。前四个成员与
// SearchFieldHit 同义；field_snippets 与 fields 同序，只列切出了片段的字段。
struct SearchFieldHitEx {
    std::string                key;
    Lsn                        ord;
    double                     score;
    std::vector<std::string>   fields;
    std::vector<FieldSnippets> field_snippets;
};

// S9-P2-d：搜索层错误类型。强类型枚举只表达「哪类错误」，由 Cask 边界
// （cask.cpp `search_fault`）翻译成 CaskFault（kind + 可读 detail）。
// 当前三种都映射到 CaskError::kInvalidOption。
enum class SearchError {
    kNoVectorIndex,       // 无向量索引配置（hnsw 为空）
    kVectorDimMismatch,   // 查询向量维度与配置不符
    kEmptyHybridQuery,    // hybrid 两路皆空（无文本、无向量）
};

// 带高亮的搜索结果。
struct SearchHitEx {
    std::string              key;
    Lsn                      ord;   // S27-1：对外语义 = LSN
    double                   score;
    std::vector<Snippet>     highlights;
};

// S6-P0: map_analyze 的产出 / apply（reduce 相）的输入。
// 把「纯函数 analyze + catch-all 合并」的结果封装为一个 owning 结构，
// 供 reducer 在锁下逐字段 apply（跨线程传递）。
struct ReduceJob {
    std::string          key;           // owning key (apply 要用)
    Lsn                  ord = 0;        // S27-1：写入序列号 = LSN

    // 每字段的分词结果（field_name 已映射：空名 → kDefaultField）。
    // terms 可能为空（该字段无有效 token）→ apply 跳过 add_doc。
    struct FieldResult {
        std::string                   field_name;
        text::TermPositionsMap        terms;
        std::uint32_t                 doc_len = 0;  // Σ tf
    };
    std::vector<FieldResult> fields;

    std::uint32_t        total_doc_len = 0;

    // catch-all 合并结果（非默认字段词项合并到默认字段，使 search_text 能命中多字段文档）
    text::TermPositionsMap ca_data;      // 空 = 无需 catch-all add_doc
    std::uint32_t        ca_len = 0;
    bool                 wrote_default = false;  // 有字段直接写了默认字段 → 跳过 catch-all

    // 高亮原文缓存（默认取第一个字段的 text）
    std::string          doc_text;

    // DocSlot 定位数据
    std::uint32_t        file_id = 0;
    std::uint64_t        offset = 0;
    std::uint32_t        total_sz = 0;
    std::uint64_t        tstamp = 0;
};

}  // namespace bitcask::search
