// S82：逐段检索（布尔 / 短语 / 近邻 / 模糊 / 通配）用全局统计打分。
//
// 反馈 feedbacks/2026-12-02-bool-and-per-segment-searches-score-with-local-stats-before-seal.md：这五种检索逐段求分后
// 直接合并，各段用的是段内 N / avgdl / df。封口前新写入分在各分片 building 段里，段间分数不可比 ⇒ 同样的正文分不同、
// `(+beta alpha)` 把没有 alpha 的文档排前面。search_text / search_fields 早就是 G-on-the-fly，不受影响。
//
// 判据：
//   - 正文相同的文档，五种检索给的分相同（封口前）；
//   - 一份确定的语料上，每种检索封口前的分 == checkpoint 之后的分（封口后只剩一个段，段内统计即全局统计）——
//     模糊 / 通配展开出的、只在部分分片里出现的词也在内；
//   - `(+beta alpha)`：含 alpha 的排第一，分与 search_text("beta alpha") 相同。
// 只走 C API（链 bitcask_shared）；临时目录用 support/test_paths.hpp 的 scratch_dir()。

#include <gtest/gtest.h>

#include "bitcask_c.h"
#include "support/test_paths.hpp"

#include <cmath>
#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;

constexpr std::size_t kAll = 10000;  // 取全部命中

fs::path fresh_dir(const std::string& tag) {
    auto p = bitcask::test::scratch_dir() / ("s82_" + tag);
    std::error_code ec;
    fs::remove_all(p, ec);
    return p;
}

bitcask_t* open_ws(const fs::path& dir) {
    bitcask_options_t o;
    bitcask_options_init(&o);
    o.read_write = 1;
    o.enable_search = 1;
    o.analyzer_type = BITCASK_ANALYZER_WHITESPACE;
    bitcask_t* cask = nullptr;
    bitcask_fault_t f{};
    const std::string d = dir.string();
    EXPECT_EQ(bitcask_open(d.c_str(), &o, &cask, &f), BITCASK_OK) << f.detail;
    return cask;
}

void put_text(bitcask_t* c, const std::string& key, const std::string& text) {
    bitcask_doc_input_t doc{};
    doc.text = {text.data(), text.size()};
    bitcask_fault_t f{};
    ASSERT_EQ(bitcask_put_doc(c, {key.data(), key.size()}, &doc, 0, &f), BITCASK_OK) << f.detail;
}

void checkpoint(bitcask_t* c) {
    bitcask_fault_t f{};
    ASSERT_EQ(bitcask_checkpoint(c, &f), BITCASK_OK) << f.detail;
}

using Hits = std::map<std::string, double>;
using Call = std::function<bitcask_error_t(bitcask_t*, bitcask_search_result_t**, bitcask_fault_t*)>;

Hits run(bitcask_t* c, const Call& call) {
    bitcask_search_result_t* r = nullptr;
    bitcask_fault_t f{};
    Hits m;
    EXPECT_EQ(call(c, &r, &f), BITCASK_OK) << f.detail;
    if (!r) return m;
    for (size_t i = 0; i < r->count; ++i) m[r->hits[i].key] = r->hits[i].score;
    bitcask_search_result_free(r);
    return m;
}

std::vector<std::string> ranked_keys(bitcask_t* c, const Call& call) {
    bitcask_search_result_t* r = nullptr;
    bitcask_fault_t f{};
    std::vector<std::string> v;
    EXPECT_EQ(call(c, &r, &f), BITCASK_OK) << f.detail;
    if (!r) return v;
    for (size_t i = 0; i < r->count; ++i) v.emplace_back(r->hits[i].key);
    bitcask_search_result_free(r);
    return v;
}

struct Method {
    const char* name;
    Call call;
};

// 五种逐段检索（外加 search_text 作对照），各一条查询。
std::vector<Method> methods(const std::string& word, const std::string& phrase,
                            const std::string& fuzzy, const std::string& pattern) {
    return {
        {"bool", [=](bitcask_t* c, bitcask_search_result_t** o, bitcask_fault_t* f) {
             return bitcask_bool_search(c, word.c_str(), kAll, o, f); }},
        {"bool_tree", [=](bitcask_t* c, bitcask_search_result_t** o, bitcask_fault_t* f) {
             const std::string q = "(" + word + ")";
             return bitcask_bool_search(c, q.c_str(), kAll, o, f); }},
        {"phrase", [=](bitcask_t* c, bitcask_search_result_t** o, bitcask_fault_t* f) {
             return bitcask_search_phrase(c, phrase.c_str(), kAll, o, f); }},
        {"near", [=](bitcask_t* c, bitcask_search_result_t** o, bitcask_fault_t* f) {
             return bitcask_search_near(c, phrase.c_str(), 1, kAll, o, f); }},
        {"fuzzy", [=](bitcask_t* c, bitcask_search_result_t** o, bitcask_fault_t* f) {
             return bitcask_search_fuzzy(c, fuzzy.c_str(), kAll, 1, o, f); }},
        {"wildcard", [=](bitcask_t* c, bitcask_search_result_t** o, bitcask_fault_t* f) {
             return bitcask_search_wildcard(c, pattern.c_str(), kAll, o, f); }},
        {"text", [=](bitcask_t* c, bitcask_search_result_t** o, bitcask_fault_t* f) {
             return bitcask_search_text(c, word.c_str(), kAll, o, f); }},
    };
}

void expect_same_scores(const Hits& want, const Hits& got, const std::string& what) {
    ASSERT_EQ(want.size(), got.size()) << what;
    for (const auto& [k, s] : want) {
        auto it = got.find(k);
        ASSERT_NE(it, got.end()) << what << " 少了 " << k;
        EXPECT_NEAR(it->second, s, 1e-5 * std::max(1.0, std::fabs(s))) << what << " " << k;
    }
}

}  // namespace

// 正文相同的文档，封口前五种检索给的分相同（S82 之前：所在分片段不同 ⇒ 分不同）。
TEST(S82SegmentGlobalStats, IdenticalDocsScoreEquallyBeforeSeal) {
    const auto dir = fresh_dir("identical");
    bitcask_t* c = open_ws(dir);
    ASSERT_NE(c, nullptr);
    for (int i = 0; i < 8; ++i) put_text(c, "same" + std::to_string(i), "alpha beta");
    put_text(c, "w1", "gamma delta");
    put_text(c, "w2", "beta gamma delta epsilon");

    for (const auto& m : methods("beta", "alpha beta", "betx", "bet*")) {
        const Hits h = run(c, m.call);
        double first = -1.0;
        int seen = 0;
        for (int i = 0; i < 8; ++i) {
            auto it = h.find("same" + std::to_string(i));
            ASSERT_NE(it, h.end()) << m.name;
            if (first < 0) first = it->second;
            EXPECT_NEAR(it->second, first, 1e-6) << m.name << " same" << i;
            ++seen;
        }
        EXPECT_EQ(seen, 8) << m.name;
    }
    bitcask_close(c);
    std::error_code ec;
    fs::remove_all(dir, ec);
}

// 确定的语料：每种检索封口前的分 == checkpoint 之后的分。模糊 / 通配展开出的词只出现在部分文档（部分分片）里。
TEST(S82SegmentGlobalStats, ScoresBeforeSealEqualScoresAfterSeal) {
    const auto dir = fresh_dir("before_after");
    bitcask_t* c = open_ws(dir);
    ASSERT_NE(c, nullptr);
    const std::vector<std::string> vocab = {"alpha", "beta", "betz", "bets", "gamma", "delta",
                                            "epsilon", "zeta", "theta", "iota", "kappa", "lambda"};
    std::uint32_t x = 12345;
    auto next = [&] { x = x * 1103515245u + 12345u; return (x >> 16) & 0x7fff; };
    for (int d = 0; d < 60; ++d) {
        std::string text;
        const int len = 2 + static_cast<int>(next() % 7);
        for (int w = 0; w < len; ++w) {
            if (w) text += ' ';
            text += vocab[next() % vocab.size()];
        }
        if (d % 5 == 0) text += " alpha beta";  // 保证短语 / 近邻有命中
        put_text(c, "d" + std::to_string(d), text);
    }

    const auto ms = methods("beta", "alpha beta", "betx", "bet*");
    std::vector<Hits> before;
    for (const auto& m : ms) {
        before.push_back(run(c, m.call));
        EXPECT_FALSE(before.back().empty()) << m.name;
    }
    checkpoint(c);
    for (std::size_t i = 0; i < ms.size(); ++i) {
        expect_same_scores(run(c, ms[i].call), before[i], ms[i].name);
    }
    // 第二组查询（多词布尔 / 带 must_not）
    const auto ms2 = methods("+gamma delta -zeta", "gamma delta", "kapa", "*eta");
    std::vector<Hits> after2;
    for (const auto& m : ms2) after2.push_back(run(c, m.call));
    bitcask_close(c);

    // 重开后再写一批（新的 building 段与封口段并存），封口前后再比一次
    c = open_ws(dir);
    ASSERT_NE(c, nullptr);
    for (std::size_t d = 60; d < 90; ++d) {
        put_text(c, "d" + std::to_string(d), vocab[d % vocab.size()] + " " + vocab[(d * 7) % vocab.size()] + " gamma delta");
    }
    std::vector<Hits> mixed;
    for (const auto& m : ms2) mixed.push_back(run(c, m.call));
    checkpoint(c);
    for (std::size_t i = 0; i < ms2.size(); ++i) {
        expect_same_scores(run(c, ms2[i].call), mixed[i], std::string("mixed ") + ms2[i].name);
    }
    bitcask_close(c);
    std::error_code ec;
    fs::remove_all(dir, ec);
}

// 反馈里的例 2：`(+beta alpha)` 含 alpha 的排第一，分与 search_text 相同（封口前）。
TEST(S82SegmentGlobalStats, MustWithOptionalRanksLikeSearchText) {
    const auto dir = fresh_dir("must_optional");
    bitcask_t* c = open_ws(dir);
    ASSERT_NE(c, nullptr);
    put_text(c, "a", "alpha beta");
    put_text(c, "b", "alpha");
    put_text(c, "c", "beta gamma");

    const Call bool_q = [](bitcask_t* cc, bitcask_search_result_t** o, bitcask_fault_t* f) {
        return bitcask_bool_search(cc, "(+beta alpha)", kAll, o, f);
    };
    const Call text_q = [](bitcask_t* cc, bitcask_search_result_t** o, bitcask_fault_t* f) {
        return bitcask_search_text(cc, "beta alpha", kAll, o, f);
    };
    const auto order = ranked_keys(c, bool_q);
    ASSERT_EQ(order.size(), 2u);
    EXPECT_EQ(order[0], "a");
    EXPECT_EQ(order[1], "c");
    const Hits b = run(c, bool_q);
    const Hits t = run(c, text_q);
    EXPECT_NEAR(b.at("a"), t.at("a"), 1e-5);
    EXPECT_NEAR(b.at("c"), t.at("c"), 1e-5);
    bitcask_close(c);
    std::error_code ec;
    fs::remove_all(dir, ec);
}
