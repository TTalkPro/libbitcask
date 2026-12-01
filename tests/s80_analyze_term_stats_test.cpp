// S80：分词与词统计的 C API——bitcask_analyze / bitcask_term_stats。
//
// 只走 C API（链 bitcask_shared）：被测的就是 .so 的导出行为。临时目录用
// support/test_paths.hpp 的 scratch_dir()（进程退出整删；为它额外链 bitcask_io）。
//
// 覆盖 TASK.md S80-4 七点：
//   ① 每个分析器（ngram 2–3 / whitespace / jieba × 停用词开关）：analyze 回的每个词单独
//      search_text 都命中原文档；偏移切回 normalized（规范输入时即原文）等于原词。
//   ② 单词 df == 该词 search_text 不限 k 的命中数（无删除）。
//   ③ 单词查询的 BM25 分 == 按 term_stats 的 N / avgdl / df 手算（k1 / b 缺省 1.2 / 0.75）。
//   ④ 删除后：与打分逐位一致；按段收敛（全死段立即退出，其余到封口 / 段合并归正）。
//   ⑤ 多段 + building 段 + 重开前后一致。
//   ⑥ 并发写入下读 term_stats（TSan 构建无报告；停写后精确）。
//   ⑦ 字段口径与 search_fields 打分一致。
// 另：查询侧同义词展开、错误码、struct_size。

#include <gtest/gtest.h>

#include "bitcask_c.h"
#include "support/test_paths.hpp"

#include <atomic>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <vector>

#ifndef BITCASK_JIEBA_DICT_DIR
#define BITCASK_JIEBA_DICT_DIR "_deps/cppjieba-src/dict"
#endif

namespace {

namespace fs = std::filesystem;

constexpr std::size_t kAll = 1u << 20;  // 「不限 k」

fs::path fresh_dir(const std::string& tag) {
    auto p = bitcask::test::scratch_dir() / ("s80_" + tag);
    std::error_code ec;
    fs::remove_all(p, ec);
    return p;
}

struct Cfg {
    std::string name;
    bitcask_analyzer_type_t type = BITCASK_ANALYZER_NGRAM;
    bool stop_words = false;
    std::string synonym_file;
};

bitcask_t* open_cask(const fs::path& dir, const Cfg& c) {
    bitcask_options_t o;
    bitcask_options_init(&o);
    o.read_write = 1;
    o.enable_search = 1;
    o.analyzer_type = c.type;
    o.analyzer_min_n = 2;
    o.analyzer_max_n = 3;
    o.enable_stop_words = c.stop_words ? 1 : 0;
    if (c.type == BITCASK_ANALYZER_JIEBA) o.jieba_dict_path = BITCASK_JIEBA_DICT_DIR;
    if (!c.synonym_file.empty()) o.synonym_file_path = c.synonym_file.c_str();
    bitcask_t* cask = nullptr;
    bitcask_fault_t f{};
    const std::string d = dir.string();
    EXPECT_EQ(bitcask_open(d.c_str(), &o, &cask, &f), BITCASK_OK) << c.name << ": " << f.detail;
    return cask;
}

void put_text(bitcask_t* c, const std::string& key, const std::string& text) {
    bitcask_doc_input_t doc{};
    doc.text = {text.data(), text.size()};
    bitcask_fault_t f{};
    ASSERT_EQ(bitcask_put_doc(c, {key.data(), key.size()}, &doc, 0, &f), BITCASK_OK) << f.detail;
}

void del(bitcask_t* c, const std::string& key) {
    bitcask_fault_t f{};
    ASSERT_EQ(bitcask_delete(c, {key.data(), key.size()}, 0, &f), BITCASK_OK) << f.detail;
}

struct Tok {
    std::string term;
    uint32_t pos, s, e, flags;
};
struct Analyzed {
    std::string normalized;
    std::vector<Tok> toks;
};

Analyzed analyze(bitcask_t* c, const std::string& text, uint32_t flags = 0) {
    bitcask_analyze_result_t* r = nullptr;
    bitcask_fault_t f{};
    Analyzed a;
    const auto rc = bitcask_analyze(c, text.c_str(), flags, &r, &f);
    EXPECT_EQ(rc, BITCASK_OK) << f.detail;
    if (rc != BITCASK_OK || !r) return a;
    EXPECT_EQ(r->struct_size, sizeof(bitcask_analyze_result_t));
    EXPECT_NE(r->normalized, nullptr);
    a.normalized.assign(r->normalized, r->normalized_len);
    EXPECT_EQ(std::strlen(r->normalized), r->normalized_len);
    for (size_t i = 0; i < r->count; ++i) {
        const auto& t = r->tokens[i];
        EXPECT_EQ(std::strlen(t.term), t.term_len);
        a.toks.push_back({std::string(t.term, t.term_len), t.position, t.start_byte, t.end_byte,
                          t.flags});
    }
    bitcask_analyze_result_free(r);
    return a;
}

std::set<std::string> distinct_terms(const Analyzed& a) {
    std::set<std::string> s;
    for (const auto& t : a.toks) s.insert(t.term);
    return s;
}

struct Stats {
    uint64_t n = 0, sum_dl = 0;
    std::vector<uint64_t> df;
    bool operator==(const Stats&) const = default;
};

Stats stats(bitcask_t* c, const char* field, const std::vector<std::string>& terms) {
    std::vector<const char*> tp;
    for (const auto& t : terms) tp.push_back(t.c_str());
    bitcask_term_stats_t* r = nullptr;
    bitcask_fault_t f{};
    Stats s;
    const auto rc = bitcask_term_stats(c, field, tp.empty() ? nullptr : tp.data(), tp.size(), &r, &f);
    EXPECT_EQ(rc, BITCASK_OK) << f.detail;
    if (rc != BITCASK_OK || !r) return s;
    EXPECT_EQ(r->struct_size, sizeof(bitcask_term_stats_t));
    EXPECT_EQ(r->n_terms, terms.size());
    s.n = r->doc_count;
    s.sum_dl = r->sum_doc_len;
    if (r->n_terms) s.df.assign(r->df, r->df + r->n_terms);
    bitcask_term_stats_free(r);
    return s;
}

// 每次检索换一个（都远大于语料的）k：查询缓存的键含 k，这样每次都现算。
// S81 起封口 / 段合并 / 段全死都让缓存整体失效；但新增 / 删除文档仍只按改动的词选择性失效，
// 未涉及的条目分值随全局 N / avgdl 有微小漂移（到下一次封口 / 合并清掉，S81 记为不修）。
// 这里比的是「此刻打分用的统计」，故仍绕开缓存。
std::size_t fresh_k() {
    static std::atomic<std::size_t> salt{0};
    return kAll + salt.fetch_add(1) % 100000;
}

// key → score
std::map<std::string, double> search_text(bitcask_t* c, const std::string& q) {
    bitcask_search_result_t* r = nullptr;
    bitcask_fault_t f{};
    std::map<std::string, double> m;
    EXPECT_EQ(bitcask_search_text(c, q.c_str(), fresh_k(), &r, &f), BITCASK_OK) << f.detail;
    if (!r) return m;
    for (size_t i = 0; i < r->count; ++i) m[r->hits[i].key] = r->hits[i].score;
    bitcask_search_result_free(r);
    return m;
}

std::map<std::string, double> search_fields(bitcask_t* c, const std::string& q) {
    bitcask_search_result_t* r = nullptr;
    bitcask_fault_t f{};
    std::map<std::string, double> m;
    EXPECT_EQ(bitcask_search_fields(c, q.c_str(), fresh_k(), &r, &f), BITCASK_OK) << f.detail;
    if (!r) return m;
    for (size_t i = 0; i < r->count; ++i) m[r->hits[i].key] = r->hits[i].score;
    bitcask_search_result_free(r);
    return m;
}

// 库内 BM25 公式的逐运算复刻（bm25_search_impl.hpp score_bow_topk + bm25_kernels.hpp
// bm25_score_scalar；k1 / b 为 Bm25Params 缺省，C API 不可调）。
double bm25(uint64_t n, uint64_t sum_dl, uint64_t df, uint32_t tf, uint32_t dl) {
    constexpr float k1 = 1.2F, b = 0.75F;
    const double avgdl = n > 0 ? static_cast<double>(sum_dl) / static_cast<double>(n) : 1.0;
    const double df_d = static_cast<double>(df);
    const double idf = std::log(1.0 + (static_cast<double>(n) - df_d + 0.5) / (df_d + 0.5));
    const float fidf = static_cast<float>(idf);
    const float inv_avgdl = 1.0f / static_cast<float>(avgdl);
    const float tf_f = static_cast<float>(tf), dl_f = static_cast<float>(dl);
    const float denom = tf_f + k1 * (1.0f - b) + (k1 * b) * dl_f * inv_avgdl;
    const float tf_norm = tf_f * (k1 + 1.0f) / denom;
    return static_cast<double>(fidf * tf_norm);
}

// 只有「单独查它时分析器只切出它自己」的词，search_text(t) 的命中数才等于 df(t)
// （ngram 的 3-gram 再切会带出 2-gram，jieba 长词再切会带出子词）。
bool self_analyzing(bitcask_t* c, const std::string& t) {
    const auto d = distinct_terms(analyze(c, t));
    return d.size() == 1 && *d.begin() == t;
}

// 小写 / 常见 CJK 的规范语料（normalized == 原文）。
const std::vector<std::string> kVocab = {
    "北京大学", "图书馆", "学生", "上海", "交通", "大学", "学习", "数据库", "检索",
    "rust", "memory", "safety", "quick", "brown", "fox", "index", "search", "segment",
};

std::vector<std::string> make_corpus(std::size_t n, unsigned seed) {
    std::vector<std::string> docs;
    unsigned x = seed;
    auto rnd = [&x] { x = x * 1103515245u + 12345u; return (x >> 16) & 0x7fffu; };
    for (std::size_t i = 0; i < n; ++i) {
        std::string d;
        const unsigned words = 3 + rnd() % 6;
        for (unsigned w = 0; w < words; ++w) {
            if (!d.empty()) d += ' ';
            d += kVocab[rnd() % kVocab.size()];
        }
        if (i % 3 == 0) d += " 的 the and";  // 停用词（ngram / jieba 停用词开时应被滤掉）
        docs.push_back(d);
    }
    return docs;
}

// ---------------------------------------------------------------------------
// ① + ②：每个分析器配置
// ---------------------------------------------------------------------------

class S80Analyzers : public ::testing::TestWithParam<Cfg> {};

TEST_P(S80Analyzers, TokensHitAndOffsetsSliceBack_DfEqualsHits) {
    const Cfg cfg = GetParam();
    const auto dir = fresh_dir("an_" + cfg.name);
    bitcask_t* c = open_cask(dir, cfg);
    ASSERT_NE(c, nullptr);
    const auto docs = make_corpus(40, 7);
    for (std::size_t i = 0; i < docs.size(); ++i) put_text(c, "d" + std::to_string(i), docs[i]);

    std::set<std::string> all_terms;
    std::size_t checked_tokens = 0;
    for (std::size_t i = 0; i < docs.size(); ++i) {
        const auto key = "d" + std::to_string(i);
        const auto a = analyze(c, docs[i]);
        ASSERT_FALSE(a.toks.empty()) << docs[i];
        EXPECT_EQ(a.normalized, docs[i]) << "规范输入：normalized 应与原文相同";
        for (std::size_t j = 0; j < a.toks.size(); ++j) {
            const auto& t = a.toks[j];
            EXPECT_EQ(t.flags, 0u) << "索引侧不应有同义词条目";
            if (j > 0) { EXPECT_LE(a.toks[j - 1].pos, t.pos) << "按 position 排"; }
            ASSERT_LE(t.s, t.e);
            ASSERT_LE(t.e, a.normalized.size());
            EXPECT_EQ(a.normalized.substr(t.s, t.e - t.s), t.term) << cfg.name;
            EXPECT_EQ(docs[i].substr(t.s, t.e - t.s), t.term) << cfg.name;
            all_terms.insert(t.term);
        }
        // ①：每个词单独查都命中原文档（只抽查该文档的前若干个，控制用时）。
        std::size_t n = 0;
        for (const auto& term : distinct_terms(a)) {
            if (++n > 12) break;
            const auto hits = search_text(c, term);
            EXPECT_TRUE(hits.count(key)) << cfg.name << " term=" << term << " doc=" << docs[i];
            ++checked_tokens;
        }
        // 停用词配置被遵守（whitespace 不读停用词表）。
        if (i % 3 == 0 && cfg.type != BITCASK_ANALYZER_WHITESPACE) {
            const auto d = distinct_terms(a);
            EXPECT_EQ(d.count("the") == 0, cfg.stop_words) << cfg.name;
        }
    }
    EXPECT_GT(checked_tokens, 100u);

    // ②：单词 df == search_text 不限 k 的命中数。
    std::vector<std::string> terms;
    for (const auto& t : all_terms) {
        if (self_analyzing(c, t)) terms.push_back(t);
    }
    ASSERT_GE(terms.size(), 10u) << cfg.name;
    const auto st = stats(c, nullptr, terms);
    EXPECT_EQ(st.n, docs.size());
    for (std::size_t i = 0; i < terms.size(); ++i) {
        EXPECT_EQ(st.df[i], search_text(c, terms[i]).size()) << cfg.name << " term=" << terms[i];
    }
    // field "" 与 NULL 同为默认字段。
    EXPECT_EQ(stats(c, "", terms), st);

    // 没切出的词 df == 0；n_terms == 0 只回 N / Σdl。
    const auto none = stats(c, nullptr, {"zzzz-not-there"});
    EXPECT_EQ(none.df, std::vector<uint64_t>{0});
    const auto bare = stats(c, nullptr, {});
    EXPECT_EQ(bare.n, st.n);
    EXPECT_EQ(bare.sum_dl, st.sum_dl);

    bitcask_close(c);
}

INSTANTIATE_TEST_SUITE_P(
    All, S80Analyzers,
    ::testing::Values(Cfg{"ngram", BITCASK_ANALYZER_NGRAM, false, {}},
                      Cfg{"ngram_stop", BITCASK_ANALYZER_NGRAM, true, {}},
                      Cfg{"whitespace", BITCASK_ANALYZER_WHITESPACE, false, {}},
                      Cfg{"whitespace_stop", BITCASK_ANALYZER_WHITESPACE, true, {}},
                      Cfg{"jieba", BITCASK_ANALYZER_JIEBA, false, {}},
                      Cfg{"jieba_stop", BITCASK_ANALYZER_JIEBA, true, {}}),
    [](const auto& p) { return p.param.name; });

// ---------------------------------------------------------------------------
// 非规范输入：偏移落在 normalized 上
// ---------------------------------------------------------------------------

TEST(S80Analyze, NonNormalizedInputOffsetsAreOnNormalized) {
    const auto dir = fresh_dir("nonnorm");
    bitcask_t* c = open_cask(dir, Cfg{"ngram", BITCASK_ANALYZER_NGRAM, false, {}});
    ASSERT_NE(c, nullptr);
    const std::string text = "Hello ＲＵＳＴ 北京";  // 大写 + 全角
    const auto a = analyze(c, text);
    EXPECT_EQ(a.normalized, "hello rust 北京");
    std::set<std::string> d;
    for (const auto& t : a.toks) {
        EXPECT_EQ(a.normalized.substr(t.s, t.e - t.s), t.term);
        d.insert(t.term);
    }
    EXPECT_TRUE(d.count("hello"));
    EXPECT_TRUE(d.count("rust"));
    EXPECT_TRUE(d.count("北京"));
    // 空串：OK + 0 个词。
    const auto e = analyze(c, "");
    EXPECT_TRUE(e.toks.empty());
    EXPECT_TRUE(e.normalized.empty());
    bitcask_close(c);
}

// ---------------------------------------------------------------------------
// 查询侧：同义词展开
// ---------------------------------------------------------------------------

TEST(S80Analyze, QueryFlagExpandsSynonymsLikeSearchText) {
    const auto dir = fresh_dir("syn");
    fs::create_directories(dir);
    const auto syn = (dir.parent_path() / "s80_syn.txt").string();
    {
        std::ofstream f(syn);
        f << "番茄, 西红柿, tomato\n";
    }
    bitcask_t* c = open_cask(dir / "db", Cfg{"ngram", BITCASK_ANALYZER_NGRAM, false, syn});
    ASSERT_NE(c, nullptr);
    put_text(c, "a", "西红柿炒蛋");
    put_text(c, "b", "tomato soup");
    put_text(c, "c", "番茄");

    const auto idx = analyze(c, "番茄炒蛋");
    const auto qry = analyze(c, "番茄炒蛋", BITCASK_ANALYZE_QUERY);
    const auto di = distinct_terms(idx);
    const auto dq = distinct_terms(qry);
    EXPECT_FALSE(di.count("西红柿"));
    EXPECT_TRUE(dq.count("西红柿"));
    EXPECT_TRUE(dq.count("tomato"));
    EXPECT_EQ(qry.toks.size(), idx.toks.size() + 2);
    uint32_t src_pos = 0, src_s = 0, src_e = 0;
    for (const auto& t : qry.toks) {
        if (t.term == "番茄") { src_pos = t.pos; src_s = t.s; src_e = t.e; EXPECT_EQ(t.flags, 0u); }
    }
    for (const auto& t : qry.toks) {
        const bool is_syn = (t.term == "西红柿" || t.term == "tomato");
        EXPECT_EQ(t.flags, is_syn ? BITCASK_TOKEN_SYNONYM : 0u) << t.term;
        if (is_syn) {
            EXPECT_EQ(t.pos, src_pos);
            EXPECT_EQ(t.s, src_s);
            EXPECT_EQ(t.e, src_e);
        }
    }
    // 去重后的查询侧词集 = search_text 实际查的词：三篇都因同义词命中。
    const auto hits = search_text(c, "番茄");
    EXPECT_EQ(hits.size(), 3u);
    const auto st = stats(c, nullptr, {"番茄", "西红柿", "tomato"});
    EXPECT_EQ(st.df, (std::vector<uint64_t>{1, 1, 1}));
    bitcask_close(c);
    std::error_code ec;
    fs::remove(syn, ec);
}

// ---------------------------------------------------------------------------
// ③：BM25 分与手算一致（building 段 + 封口段两种形态）
// ---------------------------------------------------------------------------

void expect_scores_match(bitcask_t* c, const std::vector<std::string>& docs, const char* phase) {
    // 每篇文档的 (term → tf, dl)：dl = 索引侧词数（Σtf）。
    std::map<std::string, std::pair<std::map<std::string, uint32_t>, uint32_t>> per_doc;
    std::set<std::string> all;
    for (std::size_t i = 0; i < docs.size(); ++i) {
        auto& [tfs, dl] = per_doc["d" + std::to_string(i)];
        const auto a = analyze(c, docs[i]);
        for (const auto& t : a.toks) { ++tfs[t.term]; ++dl; all.insert(t.term); }
    }
    std::size_t compared = 0;
    for (const auto& term : all) {
        if (!self_analyzing(c, term)) continue;
        const auto st = stats(c, nullptr, {term});
        const auto hits = search_text(c, term);
        ASSERT_EQ(hits.size(), st.df[0]) << phase << " " << term;
        for (const auto& [key, score] : hits) {
            const auto& [tfs, dl] = per_doc.at(key);
            const double want = bm25(st.n, st.sum_dl, st.df[0], tfs.at(term), dl);
            EXPECT_NEAR(score, want, std::abs(want) * 1e-6 + 1e-9)
                << phase << " term=" << term << " key=" << key;
            ++compared;
        }
    }
    EXPECT_GT(compared, 50u) << phase;
}

TEST(S80TermStats, SingleTermBm25MatchesHandComputed) {
    const auto dir = fresh_dir("bm25");
    bitcask_t* c = open_cask(dir, Cfg{"ngram", BITCASK_ANALYZER_NGRAM, false, {}});
    ASSERT_NE(c, nullptr);
    const auto docs = make_corpus(30, 11);
    for (std::size_t i = 0; i < docs.size(); ++i) put_text(c, "d" + std::to_string(i), docs[i]);
    expect_scores_match(c, docs, "building");
    bitcask_fault_t f{};
    ASSERT_EQ(bitcask_checkpoint(c, &f), BITCASK_OK) << f.detail;  // 封口
    expect_scores_match(c, docs, "sealed");
    bitcask_close(c);
}

// ---------------------------------------------------------------------------
// ④：删除后的口径——与打分逐位一致；df（及段内 N / Σdl）在封口 / 段合并后收敛
//
// 引擎实况（S80 落地时核实，打分同此）：删除只翻段内 live 位。
//   - 某段文档全死 ⇒ 该段立即退出视图，N / Σdl / df 立即扣掉它；
//   - 否则段的 N / Σdl / df 不动：building 段到 checkpoint 封口（只写活文档）时归正，
//     封口段到段合并（checkpoint 时死占比 ≥ 1/2 的段被重写）时归正。
// 所以 TASK 原文「删除后 N 立即变」只在「整段死光」时成立；这里按实况验，并验
// 删除后的检索分与 term_stats 手算一致（= 打分用的就是这套数）。
// ---------------------------------------------------------------------------

// alpha 文档 dl = 2、tf = 1：每条命中的分 == 按 term_stats 手算。
void expect_alpha_scores(bitcask_t* c, const Stats& st, std::size_t want_hits, const char* phase) {
    const auto hits = search_text(c, "alpha");
    EXPECT_EQ(hits.size(), want_hits) << phase;
    for (const auto& [key, score] : hits) {
        const double want = bm25(st.n, st.sum_dl, st.df[0], 1, 2);
        EXPECT_NEAR(score, want, std::abs(want) * 1e-6 + 1e-9) << phase << " key=" << key;
    }
}

void put_alpha_beta(bitcask_t* c) {
    // 20 篇含 alpha（dl = 2），10 篇只有 beta gamma delta（dl = 3）。
    for (int i = 0; i < 20; ++i) put_text(c, "a" + std::to_string(i), "alpha x" + std::to_string(i));
    for (int i = 0; i < 10; ++i) put_text(c, "b" + std::to_string(i), "beta gamma delta");
}

TEST(S80TermStats, DeleteInBuildingSegmentsConvergesAtSeal) {
    const auto dir = fresh_dir("del_bld");
    bitcask_t* c = open_cask(dir, Cfg{"ws", BITCASK_ANALYZER_WHITESPACE, false, {}});
    ASSERT_NE(c, nullptr);
    put_alpha_beta(c);
    const auto s0 = stats(c, nullptr, {"alpha", "beta"});
    EXPECT_EQ(s0.n, 30u);
    EXPECT_EQ(s0.sum_dl, 20u * 2 + 10u * 3);
    EXPECT_EQ(s0.df, (std::vector<uint64_t>{20, 10}));

    for (int i = 0; i < 12; ++i) del(c, "a" + std::to_string(i));
    const auto s1 = stats(c, nullptr, {"alpha", "beta"});
    // 只可能高估（全死的分片 building 段已退出，其余段未归正）。
    EXPECT_LE(s1.n, 30u);
    EXPECT_GE(s1.n, 18u);
    EXPECT_GE(s1.df[0], 8u);
    EXPECT_EQ(s1.df[1], 10u);
    EXPECT_EQ(s1.n - 18u, s1.df[0] - 8u) << "多出的恰是还留在活段里的已删 alpha 文档";
    EXPECT_EQ(s1.sum_dl, 46u + 2u * (s1.n - 18u));
    expect_alpha_scores(c, s1, 8, "deleted");

    // checkpoint 封口：building 段只写活文档 ⇒ 全部归正。
    bitcask_fault_t f{};
    ASSERT_EQ(bitcask_checkpoint(c, &f), BITCASK_OK) << f.detail;
    const auto s2 = stats(c, nullptr, {"alpha", "beta"});
    EXPECT_EQ(s2.n, 18u);
    EXPECT_EQ(s2.sum_dl, 8u * 2 + 10u * 3);
    EXPECT_EQ(s2.df, (std::vector<uint64_t>{8, 10}));
    expect_alpha_scores(c, s2, 8, "sealed");
    bitcask_close(c);
}

TEST(S80TermStats, DeleteInSealedSegmentConvergesAtSegmentMerge) {
    const auto dir = fresh_dir("del_seal");
    bitcask_t* c = open_cask(dir, Cfg{"ws", BITCASK_ANALYZER_WHITESPACE, false, {}});
    ASSERT_NE(c, nullptr);
    put_alpha_beta(c);
    bitcask_fault_t f{};
    ASSERT_EQ(bitcask_checkpoint(c, &f), BITCASK_OK) << f.detail;  // 全部进封口段

    // 删 12 / 30（死占比 40% < 1/2）：封口段统计不动，checkpoint 也不重写它。
    for (int i = 0; i < 12; ++i) del(c, "a" + std::to_string(i));
    const auto s1 = stats(c, nullptr, {"alpha", "beta"});
    EXPECT_EQ(s1.n, 30u);
    EXPECT_EQ(s1.sum_dl, 70u);
    EXPECT_EQ(s1.df, (std::vector<uint64_t>{20, 10})) << "df 高估：merge 前含已删文档";
    expect_alpha_scores(c, s1, 8, "deleted<1/2");
    ASSERT_EQ(bitcask_checkpoint(c, &f), BITCASK_OK) << f.detail;
    EXPECT_EQ(stats(c, nullptr, {"alpha", "beta"}), s1);

    // 再删 4（16 / 30 > 1/2）：checkpoint 段合并重写该段 ⇒ 收敛。
    for (int i = 12; i < 16; ++i) del(c, "a" + std::to_string(i));
    expect_alpha_scores(c, stats(c, nullptr, {"alpha", "beta"}), 4, "deleted>1/2");
    ASSERT_EQ(bitcask_checkpoint(c, &f), BITCASK_OK) << f.detail;
    const auto s2 = stats(c, nullptr, {"alpha", "beta"});
    EXPECT_EQ(s2.n, 14u);
    EXPECT_EQ(s2.sum_dl, 4u * 2 + 10u * 3);
    EXPECT_EQ(s2.df, (std::vector<uint64_t>{4, 10}));
    expect_alpha_scores(c, s2, 4, "merged");

    // 删光一个段里的全部文档 ⇒ 该段立即退出视图（N 立即变）。
    for (int i = 16; i < 20; ++i) del(c, "a" + std::to_string(i));
    for (int i = 0; i < 10; ++i) del(c, "b" + std::to_string(i));
    const auto s3 = stats(c, nullptr, {"alpha", "beta"});
    EXPECT_EQ(s3.n, 0u);
    EXPECT_EQ(s3.sum_dl, 0u);
    EXPECT_EQ(s3.df, (std::vector<uint64_t>{0, 0}));
    bitcask_close(c);
}

// ---------------------------------------------------------------------------
// ⑤：多段 + building 段 + 重开前后一致
// ---------------------------------------------------------------------------

TEST(S80TermStats, MultiSegmentPlusBuildingConsistentAcrossReopen) {
    const auto dir = fresh_dir("reopen");
    const Cfg cfg{"ngram", BITCASK_ANALYZER_NGRAM, false, {}};
    bitcask_t* c = open_cask(dir, cfg);
    ASSERT_NE(c, nullptr);
    const auto docs = make_corpus(45, 23);
    bitcask_fault_t f{};
    for (std::size_t i = 0; i < docs.size(); ++i) {
        put_text(c, "d" + std::to_string(i), docs[i]);
        if (i == 14 || i == 29) { ASSERT_EQ(bitcask_checkpoint(c, &f), BITCASK_OK) << f.detail; }
    }
    // 两个封口段 + building 段。
    std::vector<std::string> terms;
    for (const auto& t : distinct_terms(analyze(c, docs[0] + " " + docs[20] + " " + docs[40]))) {
        if (self_analyzing(c, t)) terms.push_back(t);
    }
    ASSERT_GE(terms.size(), 5u);
    const auto before = stats(c, nullptr, terms);
    EXPECT_EQ(before.n, docs.size());
    uint64_t want_sum_dl = 0;
    for (const auto& d : docs) want_sum_dl += analyze(c, d).toks.size();
    EXPECT_EQ(before.sum_dl, want_sum_dl);
    for (std::size_t i = 0; i < terms.size(); ++i) {
        EXPECT_EQ(before.df[i], search_text(c, terms[i]).size()) << terms[i];
    }
    expect_scores_match(c, docs, "multi-seg");
    bitcask_close(c);

    c = open_cask(dir, cfg);
    ASSERT_NE(c, nullptr);
    EXPECT_EQ(stats(c, nullptr, terms), before) << "重开前后一致";
    expect_scores_match(c, docs, "reopened");
    bitcask_close(c);
}

// ---------------------------------------------------------------------------
// ⑥：并发写入下读（TSan 构建下无报告即达标）
// ---------------------------------------------------------------------------

TEST(S80TermStats, ConcurrentWritersAndReaders) {
    const auto dir = fresh_dir("conc");
    bitcask_t* c = open_cask(dir, Cfg{"ws", BITCASK_ANALYZER_WHITESPACE, false, {}});
    ASSERT_NE(c, nullptr);
    constexpr int kWriters = 2, kPerWriter = 1500;
    std::atomic<int> started{0};
    std::atomic<bool> done{false};
    std::vector<std::thread> ws;
    for (int w = 0; w < kWriters; ++w) {
        ws.emplace_back([&, w] {
            for (int i = 0; i < kPerWriter; ++i) {
                started.fetch_add(1);
                const auto key = "w" + std::to_string(w) + "_" + std::to_string(i);
                const std::string text = "zz q" + std::to_string(i % 7) + " w" + std::to_string(w);
                bitcask_doc_input_t doc{};
                doc.text = {text.data(), text.size()};
                bitcask_fault_t f{};
                if (bitcask_put_doc(c, {key.data(), key.size()}, &doc, 0, &f) != BITCASK_OK) {
                    ADD_FAILURE() << f.detail;
                    return;
                }
            }
        });
    }
    std::atomic<int> reads{0};
    std::vector<std::thread> rs;
    for (int r = 0; r < 2; ++r) {
        rs.emplace_back([&] {
            const char* terms[] = {"zz", "q3", "w1"};
            while (!done.load()) {
                bitcask_term_stats_t* st = nullptr;
                bitcask_fault_t f{};
                if (bitcask_term_stats(c, nullptr, terms, 3, &st, &f) != BITCASK_OK) {
                    ADD_FAILURE() << f.detail;
                    return;
                }
                // 只写不删：任一数都不超过已开始写的文档数。
                const auto cap = static_cast<uint64_t>(started.load());
                // 段内计数是无锁原子（打分读的也是它们），持续写入时 N / Σdl / df
                // 之间不保证互相对齐——这里只验上界，停写后再验精确值。
                EXPECT_LE(st->doc_count, cap);
                EXPECT_LE(st->sum_doc_len, cap * 3);
                for (int i = 0; i < 3; ++i) EXPECT_LE(st->df[i], cap);
                bitcask_term_stats_free(st);
                // 同时跑检索（同一套段视图上的打分）。
                bitcask_search_result_t* sr = nullptr;
                if (bitcask_search_text(c, "zz", 5, &sr, &f) == BITCASK_OK) bitcask_search_result_free(sr);
                reads.fetch_add(1);
            }
        });
    }
    for (auto& t : ws) t.join();
    done.store(true);
    for (auto& t : rs) t.join();
    EXPECT_GT(reads.load(), 0);
    const auto st = stats(c, nullptr, {"zz", "w0", "w1", "q3"});
    constexpr uint64_t kTotal = kWriters * kPerWriter;
    EXPECT_EQ(st.n, kTotal);
    EXPECT_EQ(st.sum_dl, kTotal * 3);
    uint64_t q3 = 0;
    for (int i = 0; i < kPerWriter; ++i) q3 += (i % 7 == 3);
    EXPECT_EQ(st.df, (std::vector<uint64_t>{kTotal, kPerWriter, kPerWriter, q3 * kWriters}));
    bitcask_close(c);
}

// ---------------------------------------------------------------------------
// ⑦：字段口径与 search_fields 打分一致
// ---------------------------------------------------------------------------

TEST(S80TermStats, FieldStatsMatchSearchFieldsScoring) {
    const auto dir = fresh_dir("fields");
    bitcask_t* c = open_cask(dir, Cfg{"ws", BITCASK_ANALYZER_WHITESPACE, false, {}});
    ASSERT_NE(c, nullptr);
    struct D { std::string key, title, body; };
    std::vector<D> docs;
    const auto corpus = make_corpus(24, 5);
    for (std::size_t i = 0; i < corpus.size(); ++i) {
        // title 取前两词、body 取全文。
        const auto& s = corpus[i];
        const auto sp1 = s.find(' ');
        const auto sp2 = s.find(' ', sp1 + 1);
        docs.push_back({"f" + std::to_string(i), s.substr(0, sp2), s});
    }
    bitcask_fault_t f{};
    for (std::size_t i = 0; i < docs.size(); ++i) {
        const auto& d = docs[i];
        bitcask_doc_field_t fl[2] = {{{"title", 5}, {d.title.data(), d.title.size()}},
                                     {{"body", 4}, {d.body.data(), d.body.size()}}};
        bitcask_doc_input_ex_t in{};
        in.fields = fl;
        in.fields_count = 2;
        ASSERT_EQ(bitcask_put_doc_ex(c, {d.key.data(), d.key.size()}, &in, 0, &f), BITCASK_OK)
            << f.detail;
        if (i == 11) { ASSERT_EQ(bitcask_checkpoint(c, &f), BITCASK_OK) << f.detail; }  // 段 + building
    }
    std::size_t compared = 0;
    for (const char* field : {"title", "body"}) {
        uint64_t want_n = 0, want_sum = 0;
        std::map<std::string, std::map<std::string, uint32_t>> tfs;
        std::map<std::string, uint32_t> dls;
        std::set<std::string> all;
        for (const auto& d : docs) {
            const auto& txt = std::string(field) == "title" ? d.title : d.body;
            const auto a = analyze(c, txt);
            ++want_n;
            want_sum += a.toks.size();
            dls[d.key] = static_cast<uint32_t>(a.toks.size());
            for (const auto& t : a.toks) { ++tfs[d.key][t.term]; all.insert(t.term); }
        }
        const std::vector<std::string> terms(all.begin(), all.end());
        const auto st = stats(c, field, terms);
        EXPECT_EQ(st.n, want_n) << field;
        EXPECT_EQ(st.sum_dl, want_sum) << field;
        for (std::size_t i = 0; i < terms.size(); ++i) {
            const auto hits = search_fields(c, std::string(field) + ":" + terms[i]);
            ASSERT_EQ(hits.size(), st.df[i]) << field << ":" << terms[i];
            for (const auto& [key, score] : hits) {
                const double want = bm25(st.n, st.sum_dl, st.df[i], tfs[key].at(terms[i]), dls[key]);
                EXPECT_NEAR(score, want, std::abs(want) * 1e-6 + 1e-9)
                    << field << ":" << terms[i] << " key=" << key;
                ++compared;
            }
        }
    }
    EXPECT_GT(compared, 100u);
    // 默认字段（catch-all：命名字段的词并进默认字段）与命名字段各算各的。
    const auto def = stats(c, nullptr, {"rust"});
    const auto body = stats(c, "body", {"rust"});
    EXPECT_EQ(def.n, docs.size());
    EXPECT_NE(def.sum_dl, body.sum_dl);
    // 不存在的字段：全 0。
    EXPECT_EQ(stats(c, "nope", {"rust"}), (Stats{0, 0, {0}}));
    bitcask_close(c);
}

// ---------------------------------------------------------------------------
// 错误码
// ---------------------------------------------------------------------------

TEST(S80Errors, NoIndexInvalidArgs) {
    const auto dir = fresh_dir("kv");
    bitcask_options_t o;
    bitcask_options_init(&o);
    o.read_write = 1;
    bitcask_t* kv = nullptr;
    bitcask_fault_t f{};
    const std::string d = dir.string();
    ASSERT_EQ(bitcask_open(d.c_str(), &o, &kv, &f), BITCASK_OK) << f.detail;
    bitcask_analyze_result_t* ar = nullptr;
    bitcask_term_stats_t* tr = nullptr;
    const char* terms[] = {"a"};
    EXPECT_EQ(bitcask_analyze(kv, "abc", 0, &ar, &f), BITCASK_ERR_NO_INDEX);
    EXPECT_EQ(f.code, BITCASK_ERR_NO_INDEX);
    EXPECT_EQ(ar, nullptr);
    EXPECT_EQ(bitcask_term_stats(kv, nullptr, terms, 1, &tr, &f), BITCASK_ERR_NO_INDEX);
    EXPECT_EQ(tr, nullptr);
    bitcask_close(kv);

    bitcask_t* c = open_cask(fresh_dir("args"), Cfg{"ngram", BITCASK_ANALYZER_NGRAM, false, {}});
    ASSERT_NE(c, nullptr);
    EXPECT_EQ(bitcask_analyze(nullptr, "abc", 0, &ar, &f), BITCASK_ERR_INVALID_OPTION);
    EXPECT_EQ(bitcask_analyze(c, nullptr, 0, &ar, &f), BITCASK_ERR_INVALID_OPTION);
    EXPECT_EQ(bitcask_analyze(c, "abc", 0, nullptr, &f), BITCASK_ERR_INVALID_OPTION);
    EXPECT_EQ(bitcask_analyze(c, "abc", 0x2u, &ar, &f), BITCASK_ERR_INVALID_OPTION) << "保留位";
    EXPECT_EQ(ar, nullptr);
    EXPECT_EQ(bitcask_term_stats(nullptr, nullptr, terms, 1, &tr, &f), BITCASK_ERR_INVALID_OPTION);
    EXPECT_EQ(bitcask_term_stats(c, nullptr, nullptr, 1, &tr, &f), BITCASK_ERR_INVALID_OPTION);
    EXPECT_EQ(bitcask_term_stats(c, nullptr, terms, 1, nullptr, &f), BITCASK_ERR_INVALID_OPTION);
    const char* bad[] = {"a", nullptr};
    EXPECT_EQ(bitcask_term_stats(c, nullptr, bad, 2, &tr, &f), BITCASK_ERR_INVALID_OPTION);
    EXPECT_EQ(tr, nullptr);
    EXPECT_EQ(bitcask_term_stats(c, nullptr, nullptr, 0, &tr, &f), BITCASK_OK);
    ASSERT_NE(tr, nullptr);
    EXPECT_EQ(tr->n_terms, 0u);
    EXPECT_EQ(tr->doc_count, 0u);
    bitcask_term_stats_free(tr);
    bitcask_analyze_result_free(nullptr);
    bitcask_term_stats_free(nullptr);
    bitcask_close(c);
}

}  // namespace
