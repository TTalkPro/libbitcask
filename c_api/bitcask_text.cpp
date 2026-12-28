// C API — BM25 文本搜索（S19-5 自 bitcask_c.cpp 拆分，符号与实现不变）。
// 单查询入口统一形态（S20-1 R1）：参数校验 → 委托 C++ 查询 →
// internal.h::finish_single 物化结果/翻译错误。
#include "internal.h"

using namespace bitcask::capi;

namespace meta = bitcask::meta;
namespace search = bitcask::search;
namespace text = bitcask::text;

extern "C" {


BITCASK_API bitcask_error_t bitcask_search_text(bitcask_t* cask,
                                                   const char* query,
                                                   size_t k,
                                                   bitcask_search_result_t** out,
                                                   bitcask_fault_t* fault) {
    // S13-M2：extern "C" 异常隔离
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask || !query || !out) return BITCASK_ERR_INVALID_OPTION;
    *out = nullptr;
    return finish_single(as_cpp_cask(cask)->search_text(query, k), out, fault);
    });
}

BITCASK_API bitcask_error_t bitcask_search_text_batch(bitcask_t* cask,
                                                      const char* const* queries,
                                                      size_t n,
                                                      size_t k,
                                                      bitcask_search_result_t*** out_results,
                                                      bitcask_fault_t* fault) {
    // S13-M2：extern "C" 异常隔离
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask || !out_results) return BITCASK_ERR_INVALID_OPTION;
    *out_results = nullptr;
    if (n == 0) return BITCASK_OK;
    if (!queries) return BITCASK_ERR_INVALID_OPTION;

    std::vector<std::string_view> qv;
    qv.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        if (!queries[i]) return BITCASK_ERR_INVALID_OPTION;
        qv.emplace_back(queries[i]);
    }

    // C++ 返回 n 个 expected（每查询一个结果或错误）。
    return fill_batch_results(as_cpp_cask(cask)->search_text_batch(qv, k),
                              n, out_results, fault);
    });
}

BITCASK_API bitcask_error_t bitcask_search_phrase(bitcask_t* cask,
                                                      const char* query,
                                                      size_t k,
                                                      bitcask_search_result_t** out,
                                                      bitcask_fault_t* fault) {
    // S13-M2：extern "C" 异常隔离
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask || !query || !out) return BITCASK_ERR_INVALID_OPTION;
    *out = nullptr;
    return finish_single(as_cpp_cask(cask)->search_phrase(query, k), out,
                         fault);
    });
}

BITCASK_API bitcask_error_t bitcask_bool_search(bitcask_t* cask,
                                                   const char* query,
                                                   size_t k,
                                                   bitcask_search_result_t** out,
                                                   bitcask_fault_t* fault) {
    // S13-M2：extern "C" 异常隔离
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask || !query || !out) return BITCASK_ERR_INVALID_OPTION;
    *out = nullptr;
    return finish_single(as_cpp_cask(cask)->bool_search(query, k), out, fault);
    });
}

BITCASK_API bitcask_error_t bitcask_search_fields(bitcask_t* cask,
                                                      const char* query,
                                                      size_t k,
                                                      bitcask_search_result_t** out,
                                                      bitcask_fault_t* fault) {
    // S13-M2：extern "C" 异常隔离
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask || !query || !out) return BITCASK_ERR_INVALID_OPTION;
    *out = nullptr;
    return finish_single(as_cpp_cask(cask)->search_fields(query, k), out,
                         fault);
    });
}

BITCASK_API bitcask_error_t bitcask_search_near(bitcask_t* cask,
                                                   const char* query,
                                                   uint32_t slop,
                                                   size_t k,
                                                   bitcask_search_result_t** out,
                                                   bitcask_fault_t* fault) {
    // S13-M2：extern "C" 异常隔离
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask || !query || !out) return BITCASK_ERR_INVALID_OPTION;
    *out = nullptr;
    return finish_single(as_cpp_cask(cask)->search_near(query, slop, k), out,
                         fault);
    });
}

BITCASK_API bitcask_error_t bitcask_search_fuzzy(bitcask_t* cask,
                                                     const char* query,
                                                     size_t k,
                                                     uint32_t max_edit_distance,
                                                     bitcask_search_result_t** out,
                                                     bitcask_fault_t* fault) {
    // S13-M2：extern "C" 异常隔离
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask || !query || !out) return BITCASK_ERR_INVALID_OPTION;
    *out = nullptr;
    return finish_single(
        as_cpp_cask(cask)->search_fuzzy(query, k, max_edit_distance), out,
        fault);
    });
}

BITCASK_API bitcask_error_t bitcask_search_wildcard(bitcask_t* cask,
                                                        const char* pattern,
                                                        size_t k,
                                                        bitcask_search_result_t** out,
                                                        bitcask_fault_t* fault) {
    // S13-M2：extern "C" 异常隔离
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask || !pattern || !out) return BITCASK_ERR_INVALID_OPTION;
    *out = nullptr;
    return finish_single(as_cpp_cask(cask)->search_wildcard(pattern, k), out,
                         fault);
    });
}

// S13-D2：带 meta 过滤的检索变体。filter==NULL 退化为无过滤；非法 filter →
// INVALID_OPTION。过滤树在调用期间转换为 C++ MetaFilter（调用返回后 C 侧
// 存储即可释放）。
BITCASK_API bitcask_error_t bitcask_search_text_filtered(
    bitcask_t* cask, const char* query, size_t k,
    const bitcask_meta_filter_t* filter,
    bitcask_search_result_t** out, bitcask_fault_t* fault) {
    // S13-M2：extern "C" 异常隔离
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask || !query || !out) return BITCASK_ERR_INVALID_OPTION;
    *out = nullptr;

    const auto pf = parse_meta_filter(filter);
    if (!pf.ok) return BITCASK_ERR_INVALID_OPTION;
    return finish_single(as_cpp_cask(cask)->search_text(query, k, pf.get()),
                         out, fault);
    });
}


/* ===========================================================================
 *  S39：分页（offset）与高亮
 * ========================================================================= */

// search_text 的全参版：filter == NULL 且 offset == 0 时与 bitcask_search_text
// 逐字节同义；是既有 text / text_filtered 两个入口的超集。
BITCASK_API bitcask_error_t bitcask_search_text_ex(
    bitcask_t* cask, const char* query, size_t k,
    const bitcask_meta_filter_t* filter, size_t offset,
    bitcask_search_result_t** out, bitcask_fault_t* fault) {
    // S13-M2：extern "C" 异常隔离
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask || !query || !out) return BITCASK_ERR_INVALID_OPTION;
    *out = nullptr;

    const auto pf = parse_meta_filter(filter);
    if (!pf.ok) return BITCASK_ERR_INVALID_OPTION;
    return finish_single(
        as_cpp_cask(cask)->search_text(query, k, pf.get(), offset), out, fault);
    });
}

BITCASK_API bitcask_error_t bitcask_search_phrase_ex(
    bitcask_t* cask, const char* query, size_t k, size_t offset,
    bitcask_search_result_t** out, bitcask_fault_t* fault) {
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask || !query || !out) return BITCASK_ERR_INVALID_OPTION;
    *out = nullptr;
    return finish_single(as_cpp_cask(cask)->search_phrase(query, k, offset),
                         out, fault);
    });
}

BITCASK_API bitcask_error_t bitcask_bool_search_ex(
    bitcask_t* cask, const char* query, size_t k, size_t offset,
    bitcask_search_result_t** out, bitcask_fault_t* fault) {
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask || !query || !out) return BITCASK_ERR_INVALID_OPTION;
    *out = nullptr;
    return finish_single(as_cpp_cask(cask)->bool_search(query, k, offset),
                         out, fault);
    });
}

// 下游反馈 2026-10-06：其余文本检索的 meta 过滤版（契约见 bitcask_text.h）。
BITCASK_API bitcask_error_t bitcask_search_phrase_filtered(
    bitcask_t* cask, const char* query, size_t k,
    const bitcask_meta_filter_t* filter, size_t offset,
    bitcask_search_result_t** out, bitcask_fault_t* fault) {
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask || !query || !out) return BITCASK_ERR_INVALID_OPTION;
    *out = nullptr;
    const auto pf = parse_meta_filter(filter);
    if (!pf.ok) return BITCASK_ERR_INVALID_OPTION;
    return finish_single(
        as_cpp_cask(cask)->search_phrase(query, k, offset, pf.get()), out, fault);
    });
}

BITCASK_API bitcask_error_t bitcask_bool_search_filtered(
    bitcask_t* cask, const char* query, size_t k,
    const bitcask_meta_filter_t* filter, size_t offset,
    bitcask_search_result_t** out, bitcask_fault_t* fault) {
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask || !query || !out) return BITCASK_ERR_INVALID_OPTION;
    *out = nullptr;
    const auto pf = parse_meta_filter(filter);
    if (!pf.ok) return BITCASK_ERR_INVALID_OPTION;
    return finish_single(
        as_cpp_cask(cask)->bool_search(query, k, offset, pf.get()), out, fault);
    });
}

BITCASK_API bitcask_error_t bitcask_search_fields_filtered(
    bitcask_t* cask, const char* query, size_t k,
    const bitcask_meta_filter_t* filter,
    bitcask_search_result_t** out, bitcask_fault_t* fault) {
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask || !query || !out) return BITCASK_ERR_INVALID_OPTION;
    *out = nullptr;
    const auto pf = parse_meta_filter(filter);
    if (!pf.ok) return BITCASK_ERR_INVALID_OPTION;
    return finish_single(as_cpp_cask(cask)->search_fields(query, k, pf.get()),
                         out, fault);
    });
}

/* S83：BM25F 多字段检索。契约见 bitcask_text.h。 */
BITCASK_API bitcask_error_t bitcask_search_fields_bm25f(
    bitcask_t* cask, const char* query,
    const bitcask_field_weight_t* fields, size_t n_fields,
    size_t k, const bitcask_meta_filter_t* filter,
    bitcask_search_result_t** out, bitcask_fault_t* fault) {
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask || !query || !out) return BITCASK_ERR_INVALID_OPTION;
    *out = nullptr;
    if (n_fields == 0 || !fields) return BITCASK_ERR_INVALID_OPTION;
    std::vector<search::FieldWeight> fw;
    fw.reserve(n_fields);
    for (size_t i = 0; i < n_fields; ++i) {
        fw.push_back(search::FieldWeight{fields[i].field ? std::string(fields[i].field) : std::string(),
                                         fields[i].weight, fields[i].b});
    }
    const auto pf = parse_meta_filter(filter);
    if (!pf.ok) return BITCASK_ERR_INVALID_OPTION;
    return finish_single(as_cpp_cask(cask)->search_fields_bm25f(query, fw, k, pf.get()),
                         out, fault);
    });
}

/* 反馈 2026-11-13 #4：字段命中归属版。语义同 bitcask_search_fields（含
 * _filtered），命中额外附「命中的字段名列表」（去重、首次命中序；默认字段
 * 记空串）。 */
BITCASK_API bitcask_error_t bitcask_search_fields_ex(
    bitcask_t* cask, const char* query, size_t k,
    bitcask_search_fields_result_t** out, bitcask_fault_t* fault) {
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask || !query || !out) return BITCASK_ERR_INVALID_OPTION;
    *out = nullptr;
    return finish_single_fields(
        as_cpp_cask(cask)->search_fields_attributed(query, k), out, fault);
    });
}

BITCASK_API bitcask_error_t bitcask_search_fields_ex_filtered(
    bitcask_t* cask, const char* query, size_t k,
    const bitcask_meta_filter_t* filter,
    bitcask_search_fields_result_t** out, bitcask_fault_t* fault) {
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask || !query || !out) return BITCASK_ERR_INVALID_OPTION;
    *out = nullptr;
    const auto pf = parse_meta_filter(filter);
    if (!pf.ok) return BITCASK_ERR_INVALID_OPTION;
    return finish_single_fields(
        as_cpp_cask(cask)->search_fields_attributed(query, k, pf.get()),
        out, fault);
    });
}

BITCASK_API void bitcask_search_fields_result_free(
    bitcask_search_fields_result_t* result) {
    if (!result) return;
    free_hit_fields_range(result->hits, result->count);
    std::free(result->hits);
    std::free(result);
}

// S60：逐字段片段。opts 语义同 bitcask_search_text_highlight（0/NULL = 默认）。
BITCASK_API bitcask_error_t bitcask_search_fields_highlight(
    bitcask_t* cask, const char* query, size_t k,
    const bitcask_highlight_options_t* opts,
    const bitcask_meta_filter_t* filter,
    bitcask_search_fields_hl_result_t** out, bitcask_fault_t* fault) {
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask || !query || !out) return BITCASK_ERR_INVALID_OPTION;
    *out = nullptr;
    search::HighlightOptions hopts;
    if (opts) {
        if (opts->pre_tag)  hopts.pre_tag  = opts->pre_tag;
        if (opts->post_tag) hopts.post_tag = opts->post_tag;
        if (opts->fragment_size > 0) hopts.fragment_size = opts->fragment_size;
        if (opts->max_fragments > 0) hopts.max_fragments = opts->max_fragments;
    }
    const auto pf = parse_meta_filter(filter);
    if (!pf.ok) return BITCASK_ERR_INVALID_OPTION;
    return finish_fields_hl(
        as_cpp_cask(cask)->search_fields_highlight(query, k, hopts, pf.get()), out, fault);
    });
}

BITCASK_API void bitcask_search_fields_hl_result_free(
    bitcask_search_fields_hl_result_t* result) {
    if (!result) return;
    free_hit_fields_hl_range(result->hits, result->count);
    std::free(result->hits);
    std::free(result);
}

BITCASK_API bitcask_error_t bitcask_search_near_filtered(
    bitcask_t* cask, const char* query, uint32_t slop, size_t k,
    const bitcask_meta_filter_t* filter,
    bitcask_search_result_t** out, bitcask_fault_t* fault) {
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask || !query || !out) return BITCASK_ERR_INVALID_OPTION;
    *out = nullptr;
    const auto pf = parse_meta_filter(filter);
    if (!pf.ok) return BITCASK_ERR_INVALID_OPTION;
    return finish_single(
        as_cpp_cask(cask)->search_near(query, slop, k, pf.get()), out, fault);
    });
}

BITCASK_API bitcask_error_t bitcask_search_fuzzy_filtered(
    bitcask_t* cask, const char* query, size_t k, uint32_t max_edit_distance,
    const bitcask_meta_filter_t* filter,
    bitcask_search_result_t** out, bitcask_fault_t* fault) {
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask || !query || !out) return BITCASK_ERR_INVALID_OPTION;
    *out = nullptr;
    const auto pf = parse_meta_filter(filter);
    if (!pf.ok) return BITCASK_ERR_INVALID_OPTION;
    return finish_single(
        as_cpp_cask(cask)->search_fuzzy(query, k, max_edit_distance, pf.get()),
        out, fault);
    });
}

BITCASK_API bitcask_error_t bitcask_search_wildcard_filtered(
    bitcask_t* cask, const char* pattern, size_t k,
    const bitcask_meta_filter_t* filter,
    bitcask_search_result_t** out, bitcask_fault_t* fault) {
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask || !pattern || !out) return BITCASK_ERR_INVALID_OPTION;
    *out = nullptr;
    const auto pf = parse_meta_filter(filter);
    if (!pf.ok) return BITCASK_ERR_INVALID_OPTION;
    return finish_single(
        as_cpp_cask(cask)->search_wildcard(pattern, k, pf.get()), out, fault);
    });
}

BITCASK_API bitcask_error_t bitcask_search_text_highlight(
    bitcask_t* cask, const char* query, size_t k,
    const bitcask_highlight_options_t* opts,
    bitcask_search_result_ex_t** out, bitcask_fault_t* fault) {
    return bitcask_search_text_highlight_ex(cask, query, k, opts, 0u, out, fault);
}

// S53：flags 带 BITCASK_HIGHLIGHT_LOAD_COLD ⇒ 冷文档读回正文补片段（Cask ColdText::kLoad）。
BITCASK_API bitcask_error_t bitcask_search_text_highlight_ex(
    bitcask_t* cask, const char* query, size_t k,
    const bitcask_highlight_options_t* opts, uint32_t flags,
    bitcask_search_result_ex_t** out, bitcask_fault_t* fault) {
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask || !query || !out) return BITCASK_ERR_INVALID_OPTION;
    *out = nullptr;
    if ((flags & ~static_cast<uint32_t>(BITCASK_HIGHLIGHT_LOAD_COLD)) != 0) {
        return BITCASK_ERR_INVALID_OPTION;  // 保留位：⛔ 静默忽略将来才有含义的位
    }

    // opts == NULL 或某字段为 0/NULL → 保留 C++ 侧默认值（不覆盖）。
    // 这样 C 调用方 memset(&opts, 0, ...) 后只填想改的那项即可。
    search::HighlightOptions hopts;
    if (opts) {
        if (opts->pre_tag)  hopts.pre_tag  = opts->pre_tag;
        if (opts->post_tag) hopts.post_tag = opts->post_tag;
        if (opts->fragment_size > 0) hopts.fragment_size = opts->fragment_size;
        if (opts->max_fragments > 0) hopts.max_fragments = opts->max_fragments;
    }
    const auto cold = (flags & BITCASK_HIGHLIGHT_LOAD_COLD) != 0
                          ? search::ColdText::kLoad
                          : search::ColdText::kSkip;
    return finish_single_ex(
        as_cpp_cask(cask)->search_text_highlight(query, k, hopts, cold), out, fault);
    });
}

/* ===========================================================================
 *  S80：分词与词统计（契约见 bitcask_text.h）
 * ========================================================================= */

BITCASK_API void bitcask_analyze_result_free(bitcask_analyze_result_t* result) {
    if (!result) return;
    if (result->tokens) {
        for (std::size_t i = 0; i < result->count; ++i) std::free(result->tokens[i].term);
        std::free(result->tokens);
    }
    std::free(result->normalized);
    std::free(result);
}

BITCASK_API bitcask_error_t bitcask_analyze(bitcask_t* cask, const char* text,
                                            uint32_t flags,
                                            bitcask_analyze_result_t** out,
                                            bitcask_fault_t* fault) {
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask || !text || !out) return BITCASK_ERR_INVALID_OPTION;
    *out = nullptr;
    if ((flags & ~static_cast<uint32_t>(BITCASK_ANALYZE_QUERY)) != 0) {
        return BITCASK_ERR_INVALID_OPTION;  // 保留位：⛔ 静默忽略将来才有含义的位
    }
    auto res = as_cpp_cask(cask)->analyze_text(
        text, (flags & BITCASK_ANALYZE_QUERY) != 0);
    if (!res) {
        to_c_error(res.error(), fault);
        return to_c_error_kind(res.error().kind);
    }

    // 物化：calloc 保证半成品可由 bitcask_analyze_result_free 整体回滚。
    auto* r = static_cast<bitcask_analyze_result_t*>(
        std::calloc(1, sizeof(bitcask_analyze_result_t)));
    if (!r) { set_oom_fault(fault); return BITCASK_ERR_IO; }
    r->struct_size = sizeof(bitcask_analyze_result_t);
    auto oom = [&]() -> bitcask_error_t {
        bitcask_analyze_result_free(r);
        set_oom_fault(fault);
        return BITCASK_ERR_IO;
    };
    const auto& norm = res->normalized;
    r->normalized = static_cast<char*>(std::malloc(norm.size() + 1));
    if (!r->normalized) return oom();
    std::memcpy(r->normalized, norm.data(), norm.size());
    r->normalized[norm.size()] = '\0';
    r->normalized_len = norm.size();

    const auto& toks = res->tokens;
    if (!toks.empty()) {
        r->tokens = static_cast<bitcask_token_t*>(
            std::calloc(toks.size(), sizeof(bitcask_token_t)));
        if (!r->tokens) return oom();
        for (std::size_t i = 0; i < toks.size(); ++i) {
            const auto& t = toks[i];
            auto& d = r->tokens[i];
            d.term = static_cast<char*>(std::malloc(t.term.size() + 1));
            if (!d.term) return oom();
            r->count = i + 1;  // 已分配的才计数（free 按 count 回收）
            std::memcpy(d.term, t.term.data(), t.term.size());
            d.term[t.term.size()] = '\0';
            d.term_len = t.term.size();
            d.position = t.info.position;
            d.start_byte = t.info.start_byte;
            d.end_byte = t.info.end_byte;
            d.flags = t.synonym ? BITCASK_TOKEN_SYNONYM : 0u;
        }
    }
    *out = r;
    return BITCASK_OK;
    });
}

BITCASK_API void bitcask_term_stats_free(bitcask_term_stats_t* stats) {
    if (!stats) return;
    std::free(stats->df);
    std::free(stats);
}

BITCASK_API bitcask_error_t bitcask_term_stats(bitcask_t* cask, const char* field,
                                               const char* const* terms,
                                               size_t n_terms,
                                               bitcask_term_stats_t** out,
                                               bitcask_fault_t* fault) {
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask || !out) return BITCASK_ERR_INVALID_OPTION;
    *out = nullptr;
    if (n_terms > 0 && !terms) return BITCASK_ERR_INVALID_OPTION;
    std::vector<std::string_view> tv;
    tv.reserve(n_terms);
    for (std::size_t i = 0; i < n_terms; ++i) {
        if (!terms[i]) return BITCASK_ERR_INVALID_OPTION;
        tv.emplace_back(terms[i]);
    }
    std::optional<std::string_view> fld;
    if (field) fld = std::string_view(field);
    auto res = as_cpp_cask(cask)->term_stats(fld, tv);
    if (!res) {
        to_c_error(res.error(), fault);
        return to_c_error_kind(res.error().kind);
    }

    auto* r = static_cast<bitcask_term_stats_t*>(
        std::calloc(1, sizeof(bitcask_term_stats_t)));
    if (!r) { set_oom_fault(fault); return BITCASK_ERR_IO; }
    r->struct_size = sizeof(bitcask_term_stats_t);
    r->doc_count = res->doc_count;
    r->sum_doc_len = res->sum_doc_len;
    r->n_terms = n_terms;
    if (n_terms > 0) {
        r->df = static_cast<uint64_t*>(std::malloc(n_terms * sizeof(uint64_t)));
        if (!r->df) {
            std::free(r);
            set_oom_fault(fault);
            return BITCASK_ERR_IO;
        }
        for (std::size_t i = 0; i < n_terms; ++i) r->df[i] = res->df[i];
    }
    *out = r;
    return BITCASK_OK;
    });
}

// S88：bm25 段统计。
BITCASK_API void bitcask_segment_stats_free(bitcask_segment_stats_t* stats) {
    if (!stats) return;
    std::free(stats->segments);
    std::free(stats);
}

BITCASK_API bitcask_error_t bitcask_segment_stats(bitcask_t* cask,
                                                  bitcask_segment_stats_t** out,
                                                  bitcask_fault_t* fault) {
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask || !out) return BITCASK_ERR_INVALID_OPTION;
    *out = nullptr;
    auto res = as_cpp_cask(cask)->segment_stats();
    if (!res) {
        to_c_error(res.error(), fault);
        return to_c_error_kind(res.error().kind);
    }
    auto* r = static_cast<bitcask_segment_stats_t*>(
        std::calloc(1, sizeof(bitcask_segment_stats_t)));
    if (!r) { set_oom_fault(fault); return BITCASK_ERR_IO; }
    r->struct_size = sizeof(bitcask_segment_stats_t);
    r->count = res->size();
    if (!res->empty()) {
        r->segments = static_cast<bitcask_segment_stat_t*>(
            std::malloc(res->size() * sizeof(bitcask_segment_stat_t)));
        if (!r->segments) {
            std::free(r);
            set_oom_fault(fault);
            return BITCASK_ERR_IO;
        }
        for (std::size_t i = 0; i < res->size(); ++i) {
            const auto& st = (*res)[i];
            r->segments[i] = bitcask_segment_stat_t{st.seg_id, st.doc_count,
                                                    st.live_docs, st.bytes};
            r->total_docs += st.doc_count;
            r->live_docs += st.live_docs;
            r->bytes += st.bytes;
        }
    }
    *out = r;
    return BITCASK_OK;
    });
}

}  // extern "C"
