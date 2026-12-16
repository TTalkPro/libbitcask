// cask_search.cpp — Cask 搜索门面：错误翻译、查询读屏障、单条/批量查询
// 骨架与全部 search_* 入口。S21-3 B1：从 cask.cpp 纯物理平移拆出（函数体
// 不变），先例同 meta_file.cpp / legacy_ckpt.cpp。
#include "bitcask/cask.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "bitcask/search_arena.hpp"  // S19-2：批量查询并发入口（原经 shim 头）

#include "cask_internal.hpp"  // err

namespace bitcask {

// S9-P2-d: 搜索层 SearchError → CaskFault 边界翻译（消除 expected<,string> 的
// leaky abstraction）。当前三种都映射 kInvalidOption，但语义集中在此一处、
// detail 文案由枚举确定性派生——新增搜索错误时只改这里，不必各 caller 猜 kind。
// S19-1：提为 Cask 静态成员（Searcher 门面共享同一翻译）。
CaskFault Cask::search_error_fault(search::SearchError e) {
    switch (e) {
        case search::SearchError::kNoVectorIndex:
            return err(CaskError::kInvalidOption, "no vector index configured");
        case search::SearchError::kVectorDimMismatch:
            return err(CaskError::kInvalidOption, "query vector dim mismatch");
        case search::SearchError::kEmptyHybridQuery:
            return err(CaskError::kInvalidOption,
                       "hybrid query empty (no text, no vector)");
    }
    return err(CaskError::kInvalidOption, "unknown search error");
}

static CaskFault search_fault(search::SearchError e) {
    return Cask::search_error_fault(e);
}

// S86：分页 overfetch 的候选数 = k + offset，饱和、不回绕（此前 k = SIZE_MAX、offset = 1 回绕成 0，
// 短语 / 布尔带着 0 进内核段错误，search_text 回空）。k = 0 ⇒ 0：这一页不要结果，不论 offset。
static std::size_t page_window(std::size_t k, std::size_t offset) {
    if (k == 0) return 0;
    constexpr auto kMax = std::numeric_limits<std::size_t>::max();
    return offset > kMax - k ? kMax : k + offset;
}

// S14-4/S19-2：merge/close 收链入口（原 SearchLayer::force_ckpt_rebase）。
void Cask::force_ckpt_rebase() {
    ckpt_rebase_needed_.store(true, std::memory_order_relaxed);
    if (text_) text_->force_rebase();
    if (vec_plugin_) vec_plugin_->force_rebase();
}

// S19-1：查询读屏障公开化（Searcher 门面消费；语义 = closed 检查 +
// prepare_search 的 flush 读屏障）。
std::expected<void, CaskFault> Cask::drain_plugins() {
    if (is_closed()) {
        return std::unexpected(err(CaskError::kClosed, "cask is closed"));
    }
    return prepare_search();
}

// S45-5：索引一致性核对（声明见 cask.hpp）。docmap 逐行对 OKI 当前版本。
std::expected<IndexConsistencyReport, CaskFault>
Cask::verify_index_consistency(std::size_t max_samples) {
    if (auto g = drain_plugins(); !g) return std::unexpected(g.error());
    IndexConsistencyReport rep;
    rep.kv_live_keys = authority_ ? authority_->info().key_count : 0;
    auto note = [&](std::string s) {
        if (rep.samples.size() < max_samples) rep.samples.push_back(std::move(s));
    };
    using LS = oki::OkiState::LocateStatus;
    std::uint64_t unavailable = 0;
    docmap_->for_each_live([&](std::uint64_t ord, std::string_view key,
                               const index::DocSlot&) {
        ++rep.docmap_live;
        const auto r = authority_->state().locate(key);
        if (r.status == LS::kUnavailable) {
            ++unavailable;
            return;
        }
        if (r.status == LS::kMiss || r.tomb) {
            ++rep.ghost_in_index;
            note("ghost: " + std::string(key) + " @" + std::to_string(ord));
        } else if (r.ord != ord) {
            ++rep.version_mismatch;
            note("version: " + std::string(key) + " index@" + std::to_string(ord) +
                 " kv@" + std::to_string(r.ord));
        } else {
            ++rep.matched;
        }
    });
    if (unavailable > 0) {
        return std::unexpected(err(CaskError::kIndexCorrupt,
            "verify_index_consistency: oki unavailable (rebuild in progress?)"));
    }
    const std::uint64_t accounted = rep.matched + rep.version_mismatch;
    rep.missing_in_index =
        rep.kv_live_keys > accounted ? rep.kv_live_keys - accounted : 0;
    if (rep.missing_in_index > 0) {
        note("missing: " + std::to_string(rep.missing_in_index) +
             " live key(s) have no index row");
    }
    return rep;
}

// S8-R3: 单条搜索公共骨架。flush → 可选 vector 校验 → 跑内核 → 包错误/结果。
std::expected<TextSearchResult, CaskFault>
Cask::run_search_one(
    bool require_vector,
    const std::function<
        std::expected<std::vector<search::SearchHit>, search::SearchError>()>& run) {
    if (is_closed()) return std::unexpected(err(CaskError::kClosed, "cask is closed"));  // S11-W3
    if (auto g = prepare_search(); !g) return std::unexpected(g.error());
    if (require_vector && meta_config_.vector_dim == 0) {
        return std::unexpected(err(CaskError::kInvalidOption,
            "collection has no vector config"));
    }
    auto hits = run();
    if (!hits) return std::unexpected(search_fault(hits.error()));
    return TextSearchResult{std::move(*hits)};
}

// search_vector：HNSW 向量检索(V3.3)。归一化/live 过滤/ord 翻译都在
// VectorPlugin（live/ord 经 DocTable）。
std::expected<TextSearchResult, CaskFault>
Cask::search_vector(std::span<const float> query, std::size_t k,
                     std::size_t ef, const meta::MetaFilter* filter) {
    return run_search_one(/*require_vector=*/true,
        [&] { return vec_plugin_->search(query, k, ef, filter); });
}

// S67：候选集内的精确向量排序（契约见头文件）。不碰向量索引：候选的向量从文档
// 本身读（data 是向量的权威来源），所以对 HNSW / IVF / DiskANN 三种引擎一视同仁。
std::expected<TextSearchResult, CaskFault>
Cask::rank_by_vector(std::span<const float> query,
                     std::span<const std::span<const std::byte>> keys,
                     std::size_t k) {
    if (is_closed()) return std::unexpected(err(CaskError::kClosed, "cask is closed"));
    if (meta_config_.vector_dim == 0) {
        return std::unexpected(err(CaskError::kInvalidOption,
            "collection has no vector config"));
    }
    if (query.size() != meta_config_.vector_dim) {
        return std::unexpected(err(CaskError::kInvalidOption,
            "query vector dimension mismatch"));
    }
    TextSearchResult out;
    if (k == 0 || keys.empty()) return out;

    const bool l2 = meta_config_.vector_metric == meta::VectorMetric::kL2;
    std::vector<float> qn;
    std::span<const float> q = query;
    if (meta_config_.vector_metric == meta::VectorMetric::kCosineNormalized) {
        double sq = 0.0;
        for (const float x : query) sq += static_cast<double>(x) * x;
        if (sq <= 0.0) return out;  // 零向量没有方向（同 search_vector）
        const auto inv = static_cast<float>(1.0 / std::sqrt(sq));
        qn.resize(query.size());
        for (std::size_t i = 0; i < query.size(); ++i) qn[i] = query[i] * inv;
        q = qn;
    }

    struct Scored {
        std::size_t index;
        std::uint64_t ord;
        double score;
    };
    std::vector<Scored> scored;
    scored.reserve(keys.size());
    std::unordered_set<std::string_view> seen;
    seen.reserve(keys.size());
    for (std::size_t i = 0; i < keys.size(); ++i) {
        if (!seen.insert(bytes_to_view(keys[i])).second) continue;
        auto doc = read_doc(keys[i], /*want_fields=*/false);
        if (!doc) {
            if (doc.error().kind == CaskError::kNotFound) continue;
            return std::unexpected(doc.error());
        }
        const std::span<const float> v = doc->vector;
        if (v.size() != q.size()) continue;  // 没有向量（或维度不符的历史数据）
        double s = 0.0;
        if (l2) {
            for (std::size_t d = 0; d < v.size(); ++d) {
                const double diff = static_cast<double>(q[d]) - v[d];
                s -= diff * diff;
            }
        } else {
            for (std::size_t d = 0; d < v.size(); ++d) {
                s += static_cast<double>(q[d]) * v[d];
            }
        }
        scored.push_back({i, doc->ord, s});
    }
    const std::size_t take = std::min(k, scored.size());
    std::partial_sort(scored.begin(),
                      scored.begin() + static_cast<std::ptrdiff_t>(take), scored.end(),
                      [](const Scored& a, const Scored& b) {
                          if (a.score != b.score) return a.score > b.score;
                          return a.index < b.index;
                      });
    out.hits.reserve(take);
    for (std::size_t i = 0; i < take; ++i) {
        const auto key = bytes_to_view(keys[scored[i].index]);
        out.hits.push_back(search::SearchHit{std::string(key), scored[i].ord,
                                             scored[i].score});
    }
    return out;
}

// search_hybrid:RRF 混合检索(V3.6)。两路检索与 RRF 融合在
// search::HybridSearcher（Cask 门面只做校验 + 委托）。
std::expected<TextSearchResult, CaskFault>
Cask::search_hybrid(std::string_view text_query,
                     std::span<const float> vec_query, std::size_t k,
                     const meta::MetaFilter* filter) {
    return run_search_one(/*require_vector=*/true,
        [&] { return hybrid_->search(text_query, vec_query, k, filter); });
}

// search_text：BM25 词袋模式搜索。
std::expected<TextSearchResult, CaskFault>
Cask::search_text(std::string_view query, std::size_t k,
                  const meta::MetaFilter* filter, std::size_t offset) {
    return run_search_one(/*require_vector=*/false,
        [&] {
            auto hits = text_->search_text(query, page_window(k, offset), nullptr, filter);
            if (hits && offset > 0) {  // S13-D10：overfetch 后丢前 offset 条
                if (hits->size() > offset) {
                    hits->erase(hits->begin(),
                                hits->begin() + static_cast<std::ptrdiff_t>(offset));
                } else {
                    hits->clear();
                }
            }
            return hits;
        });
}

// S13-D3：带高亮搜索——补门面缺口（README 宣称有而 Cask 无）。骨架与
// run_search_one 相同（closed fail-fast → prepare_search flush → 内核 →
// 错误翻译），仅命中类型是 SearchHitEx、无法复用泛型骨架。
std::expected<Cask::HighlightSearchResult, CaskFault>
Cask::search_text_highlight(std::string_view query, std::size_t k,
                            const search::HighlightOptions& opts) {
    return search_text_highlight(query, k, opts, search::ColdText::kSkip);
}

// S53：冷文档（原文 LRU 未命中）读回正文补片段。契约见 cask.hpp。
std::expected<Cask::HighlightSearchResult, CaskFault>
Cask::search_text_highlight(std::string_view query, std::size_t k,
                            const search::HighlightOptions& opts,
                            search::ColdText cold) {
    if (is_closed()) return std::unexpected(err(CaskError::kClosed, "cask is closed"));  // S11-W3
    if (auto g = prepare_search(); !g) return std::unexpected(g.error());
    auto hits = text_->search_text_highlight(query, k, opts);
    if (!hits) return std::unexpected(search_fault(hits.error()));
    if (cold == search::ColdText::kLoad) {
        for (auto& h : *hits) {
            if (!h.highlights.empty()) continue;  // 热：LRU 已给
            auto doc = get_doc_view(
                std::as_bytes(std::span<const char>(h.key.data(), h.key.size())));
            // 读不到（已删 / 过期 / 记录坏）或已被覆盖（ord 变了）⇒ 不补，⛔ 拿新版正文配旧版命中。
            if (!doc || doc->ord != h.ord) continue;
            std::span<const std::byte> src = doc->value;
            if (src.empty() && !doc->fields.empty()) src = doc->fields.front().value;  // 同原文 LRU 口径
            if (src.empty()) continue;
            const std::string_view text(reinterpret_cast<const char*>(src.data()), src.size());
            h.highlights = text_->highlight_snippets(query, text, opts);
        }
    }
    return HighlightSearchResult{std::move(*hits)};
}

// S80：分析器切词。不碰索引数据（只读 analyzer_ / synonym_map_，open 后不可变）⇒
// 不过 prepare_search 的 flush 读屏障。
std::expected<text::AnalyzedText, CaskFault>
Cask::analyze_text(std::string_view text, bool query_side) {
    if (is_closed()) return std::unexpected(err(CaskError::kClosed, "cask is closed"));
    if (!text_) return std::unexpected(err(CaskError::kNoIndex));
    return text_->analyze_tokens(text, query_side);
}

// S80：BM25 统计。读屏障同 search_text（调用前的写入可见），之后一次视图收集取齐。
std::expected<text::TermStats, CaskFault>
Cask::term_stats(std::optional<std::string_view> field,
                 std::span<const std::string_view> terms) {
    if (is_closed()) return std::unexpected(err(CaskError::kClosed, "cask is closed"));
    if (auto g = prepare_search(); !g) return std::unexpected(g.error());
    return text_->term_stats(field, terms);
}

// S7-4: 批量搜索公共骨架。空批早退 → 一次 prepare_search（flush 覆盖全批）→
// 可选向量配置校验 → N 条查询并发跑共享 Search 池，保序写各自结果槽。
std::vector<std::expected<TextSearchResult, CaskFault>>
Cask::run_search_batch(
    std::size_t n, bool require_vector,
    const std::function<
        std::expected<TextSearchResult, CaskFault>(std::size_t)>& run_one) {
    std::vector<std::expected<TextSearchResult, CaskFault>> out(n);
    if (n == 0) return out;
    if (is_closed()) {  // S11-W3：全槽同 closed 错误
        for (auto& o : out)
            o = std::unexpected(err(CaskError::kClosed, "cask is closed"));
        return out;
    }
    // 前置校验一次覆盖全批（所有查询共享同一 search_/lane）；失败 → 全槽同错。
    if (auto g = prepare_search(); !g) {
        for (auto& o : out) o = std::unexpected(g.error());
        return out;
    }
    if (require_vector && meta_config_.vector_dim == 0) {
        for (auto& o : out)
            o = std::unexpected(err(CaskError::kInvalidOption,
                                    "collection has no vector config"));
        return out;
    }
    // 各槽独立、互不重叠 → 无需锁。grainsize=1：每 item 是一条完整重查询。
    search::parallel_for_queries(n, [&](std::size_t i) { out[i] = run_one(i); });
    return out;
}

// S7-4: 批量文本搜索——K 条独立查询并发跑共享 Search 池，保序返回。
std::vector<std::expected<TextSearchResult, CaskFault>>
Cask::search_text_batch(std::span<const std::string_view> queries,
                        std::size_t k, const meta::MetaFilter* filter) {
    return run_search_batch(queries.size(), /*require_vector=*/false,
        [&](std::size_t i) -> std::expected<TextSearchResult, CaskFault> {
            auto hits = text_->search_text(queries[i], k, nullptr, filter);
            if (!hits) return std::unexpected(search_fault(hits.error()));
            return TextSearchResult{std::move(*hits)};
        });
}

// S7-4: 批量向量检索——K 条独立查询并发跑共享 Search 池，保序返回。
std::vector<std::expected<TextSearchResult, CaskFault>>
Cask::search_vector_batch(std::span<const std::span<const float>> queries,
                          std::size_t k, std::size_t ef,
                          const meta::MetaFilter* filter) {
    return run_search_batch(queries.size(), /*require_vector=*/true,
        [&](std::size_t i) -> std::expected<TextSearchResult, CaskFault> {
            auto hits = vec_plugin_->search(queries[i], k, ef, filter);
            if (!hits) return std::unexpected(search_fault(hits.error()));
            return TextSearchResult{std::move(*hits)};
        });
}

// S7-4: 批量 hybrid 检索——K 条独立 (text,vec) 查询并发跑共享 Search 池。
std::vector<std::expected<TextSearchResult, CaskFault>>
Cask::search_hybrid_batch(std::span<const HybridQuery> queries,
                          std::size_t k, const meta::MetaFilter* filter) {
    return run_search_batch(queries.size(), /*require_vector=*/true,
        [&](std::size_t i) -> std::expected<TextSearchResult, CaskFault> {
            auto hits = hybrid_->search(queries[i].text, queries[i].vec, k, filter);
            if (!hits) return std::unexpected(search_fault(hits.error()));
            return TextSearchResult{std::move(*hits)};
        });
}

// search_phrase：BM25 短语模式搜索。
std::expected<TextSearchResult, CaskFault>
Cask::search_phrase(std::string_view query, std::size_t k,
                    std::size_t offset, const meta::MetaFilter* filter) {
    return run_search_one(/*require_vector=*/false,
        [&] {
            auto hits = text_->search_phrase(query, page_window(k, offset), nullptr, filter);
            if (hits && offset > 0) {  // S13-D10
                if (hits->size() > offset) {
                    hits->erase(hits->begin(),
                                hits->begin() + static_cast<std::ptrdiff_t>(offset));
                } else {
                    hits->clear();
                }
            }
            return hits;
        });
}

// search_fields：BM25 多字段搜索（S8.6），支持 field:term^boost。
std::expected<TextSearchResult, CaskFault>
Cask::search_fields(std::string_view query, std::size_t k,
                    const meta::MetaFilter* filter) {
    return run_search_one(/*require_vector=*/false,
        [&] { return text_->search_fields(query, k, nullptr, filter); });
}

// S83：BM25F 多字段搜索。契约见 cask.hpp。
std::expected<TextSearchResult, CaskFault>
Cask::search_fields_bm25f(std::string_view query,
                          std::span<const search::FieldWeight> fields,
                          std::size_t k, const meta::MetaFilter* filter) {
    if (auto bad = text::TextPlugin::bm25f_check(query, fields)) {
        return std::unexpected(err(CaskError::kInvalidOption, std::move(*bad)));
    }
    return run_search_one(/*require_vector=*/false,
        [&] { return text_->search_fields_bm25f(query, fields, k, nullptr, filter); });
}

// search_fields_attributed：归属版（反馈 2026-11-13 #4）。骨架同 run_search_one，
// 命中类型是 SearchFieldHit、无法复用泛型骨架。
std::expected<std::vector<search::SearchFieldHit>, CaskFault>
Cask::search_fields_attributed(std::string_view query, std::size_t k,
                               const meta::MetaFilter* filter) {
    if (is_closed()) return std::unexpected(err(CaskError::kClosed, "cask is closed"));  // S11-W3
    if (auto g = prepare_search(); !g) return std::unexpected(g.error());
    auto hits = text_->search_fields_attributed(query, k, nullptr, filter);
    if (!hits) return std::unexpected(search_fault(hits.error()));
    return std::expected<std::vector<search::SearchFieldHit>, CaskFault>(
        std::in_place, std::move(*hits));
}

// S60：逐字段片段。契约见 cask.hpp。
std::expected<std::vector<search::SearchFieldHitEx>, CaskFault>
Cask::search_fields_highlight(std::string_view query, std::size_t k,
                              const search::HighlightOptions& opts,
                              const meta::MetaFilter* filter) {
    auto hits = search_fields_attributed(query, k, filter);  // 含 closed / prepare_search
    if (!hits) return std::unexpected(hits.error());
    const auto field_terms = text_->field_query_terms(query);
    auto terms_of = [&field_terms](const std::string& f) -> const text::TermFreqMap* {
        for (const auto& [name, terms] : field_terms) {
            if (name == f) return &terms;
        }
        return nullptr;
    };
    std::vector<search::SearchFieldHitEx> out;
    out.reserve(hits->size());
    for (auto& h : *hits) {
        search::SearchFieldHitEx x{std::move(h.key), h.ord, h.score, std::move(h.fields), {}};
        auto doc = get_doc_view(
            std::as_bytes(std::span<const char>(x.key.data(), x.key.size())));
        // 读不到 / 已被覆盖 ⇒ 不给片段，⛔ 拿新版原文配旧版命中。
        if (doc && doc->ord == x.ord) {
            for (const auto& f : x.fields) {
                const auto* terms = terms_of(f);
                if (terms == nullptr || terms->empty()) continue;
                std::span<const std::byte> src;
                if (f.empty()) {
                    src = doc->value;
                    if (src.empty() && !doc->fields.empty()) src = doc->fields.front().value;
                } else {
                    for (const auto& fv : doc->fields) {
                        if (fv.name == f) { src = fv.value; break; }
                    }
                }
                if (src.empty()) continue;
                const std::string_view text(reinterpret_cast<const char*>(src.data()),
                                            src.size());
                auto sn = text_->snippets_for_terms(*terms, text, opts);
                if (!sn.empty()) x.field_snippets.push_back({f, std::move(sn)});
            }
        }
        out.push_back(std::move(x));
    }
    return out;
}

// search_near：BM25 近邻搜索（S8.7）。
std::expected<TextSearchResult, CaskFault>
Cask::search_near(std::string_view query, std::uint32_t slop, std::size_t k,
                  const meta::MetaFilter* filter) {
    return run_search_one(/*require_vector=*/false,
        [&] { return text_->search_near(query, slop, k, nullptr, filter); });
}

// bool_search：BM25 布尔搜索（AND/OR/NOT）。
std::expected<TextSearchResult, CaskFault>
Cask::bool_search(std::string_view query, std::size_t k,
                  std::size_t offset, const meta::MetaFilter* filter) {
    return run_search_one(/*require_vector=*/false,
        [&] {
            auto hits = text_->bool_search(query, page_window(k, offset), nullptr, filter);
            if (hits && offset > 0) {  // S13-D10
                if (hits->size() > offset) {
                    hits->erase(hits->begin(),
                                hits->begin() + static_cast<std::ptrdiff_t>(offset));
                } else {
                    hits->clear();
                }
            }
            return hits;
        });
}

// S8.3：模糊搜索（Levenshtein 编辑距离匹配）。
std::expected<TextSearchResult, CaskFault>
Cask::search_fuzzy(std::string_view query, std::size_t k, std::uint32_t max_edit_distance,
                   const meta::MetaFilter* filter) {
    return run_search_one(/*require_vector=*/false,
        [&] { return text_->search_fuzzy(query, k, max_edit_distance, nullptr, filter); });
}

// S8.4：通配符搜索（* / ? 模式匹配）。
std::expected<TextSearchResult, CaskFault>
Cask::search_wildcard(std::string_view pattern, std::size_t k,
                      const meta::MetaFilter* filter) {
    return run_search_one(/*require_vector=*/false,
        [&] { return text_->search_wildcard(pattern, k, nullptr, filter); });
}

}  // namespace bitcask
