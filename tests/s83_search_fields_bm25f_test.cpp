// S83：BM25F 多字段检索（bitcask_search_fields_bm25f / Cask::search_fields_bm25f）。
//
// 反馈 feedbacks/2026-12-02-search-fields-per-field-bm25-overweights-short-fields-want-bm25f.md：search_fields 逐字段各算 BM25
// 再乘权重相加，短字段（标题）df 小、idf 大、tf 近饱和，加权后被放大；MuSiQue 上比 FTS5 的 BM25F 低 5 点。
//
// 判据：
//   - 手算：两字段、标题 ×2 的小语料，分数等于 BM25F 公式（tf̃ 逐字段归一后加权合成、一次饱和、df = 任一字段含词的文档数）；
//     同一语料上 search_fields 把「标题偶然含词」的排在「正文两次」前面，BM25F 反过来；
//   - 单字段（默认字段）、权重 1 ⇒ 与 search_text 同分同序；
//   - 封口前（多个 building 段）与 checkpoint 之后同分（G-on-the-fly 全局统计）；
//   - top-k 是全量排序的前缀（穷举，没有逐字段截断）；`^boost` 按倍数放大；
//   - 不合法参数 ⇒ BITCASK_ERR_INVALID_OPTION。
// 只走 C API（链 bitcask_shared）。

#include <gtest/gtest.h>

#include "bitcask_c.h"
#include "support/test_paths.hpp"

#include <cmath>
#include <filesystem>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;

constexpr std::size_t kAll = 10000;

fs::path fresh_dir(const std::string& tag) {
    auto p = bitcask::test::scratch_dir() / ("s83_" + tag);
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

void put_fields(bitcask_t* c, const std::string& key, const std::string& title, const std::string& body) {
    const std::string tn = "title", bn = "body";
    bitcask_doc_field_t fs[2] = {{{tn.data(), tn.size()}, {title.data(), title.size()}},
                                 {{bn.data(), bn.size()}, {body.data(), body.size()}}};
    bitcask_doc_input_ex_t doc{};
    doc.fields = fs;
    doc.fields_count = 2;
    bitcask_fault_t f{};
    ASSERT_EQ(bitcask_put_doc_ex(c, {key.data(), key.size()}, &doc, 0, &f), BITCASK_OK) << f.detail;
}

void checkpoint(bitcask_t* c) {
    bitcask_fault_t f{};
    ASSERT_EQ(bitcask_checkpoint(c, &f), BITCASK_OK) << f.detail;
}

using Ranked = std::vector<std::pair<std::string, double>>;

Ranked take(bitcask_search_result_t* r) {
    Ranked v;
    if (!r) return v;
    for (size_t i = 0; i < r->count; ++i) v.emplace_back(r->hits[i].key, r->hits[i].score);
    bitcask_search_result_free(r);
    return v;
}

Ranked bm25f(bitcask_t* c, const char* q, const std::vector<bitcask_field_weight_t>& fw, size_t k = kAll) {
    bitcask_search_result_t* r = nullptr;
    bitcask_fault_t f{};
    EXPECT_EQ(bitcask_search_fields_bm25f(c, q, fw.data(), fw.size(), k, nullptr, &r, &f), BITCASK_OK) << f.detail;
    return take(r);
}

Ranked text(bitcask_t* c, const char* q) {
    bitcask_search_result_t* r = nullptr;
    bitcask_fault_t f{};
    EXPECT_EQ(bitcask_search_text(c, q, kAll, &r, &f), BITCASK_OK) << f.detail;
    return take(r);
}

Ranked fields(bitcask_t* c, const char* q) {
    bitcask_search_result_t* r = nullptr;
    bitcask_fault_t f{};
    EXPECT_EQ(bitcask_search_fields(c, q, kAll, &r, &f), BITCASK_OK) << f.detail;
    return take(r);
}

std::map<std::string, double> as_map(const Ranked& v) { return {v.begin(), v.end()}; }

// k1 = Bm25Params::k1 = 1.2F（float；按库里的 float 值算，否则差 ~5e-9）
double sat(double tf) {
    const double k1 = static_cast<double>(1.2F);
    return tf * (k1 + 1.0) / (k1 + tf);
}

const std::vector<bitcask_field_weight_t> kTitle2Body1 = {{"title", 2.0, -1.0}, {"body", 1.0, -1.0}};

// 三篇：A 标题含 paris、正文 6 词不含；B 标题不含、正文 "paris paris"；C 都不含。
void put_abc(bitcask_t* c) {
    put_fields(c, "A", "paris", "w1 w2 w3 w4 w5 w6");
    put_fields(c, "B", "other", "paris paris");
    put_fields(c, "C", "x", "y");
}

}  // namespace

TEST(S83Bm25f, HandComputedTwoFields) {
    auto dir = fresh_dir("hand");
    bitcask_t* c = open_ws(dir);
    ASSERT_NE(c, nullptr);
    put_abc(c);
    checkpoint(c);
    // N = 3；avgdl_title = 1、avgdl_body = (6 + 2 + 1) / 3 = 3；df(paris) = 2（A 的标题、B 的正文，并集）。
    const double idf = std::log(1.0 + (3.0 - 2.0 + 0.5) / (2.0 + 0.5));
    const double tf_a = 2.0 * 1.0 / (0.25 + 0.75 * 1.0 / 1.0);   // 标题：w 2、tf 1、dl 1
    const double tf_b = 1.0 * 2.0 / (0.25 + 0.75 * 2.0 / 3.0);   // 正文：w 1、tf 2、dl 2
    const auto got = bm25f(c, "paris", kTitle2Body1);
    ASSERT_EQ(got.size(), 2u);
    EXPECT_EQ(got[0].first, "B");
    EXPECT_EQ(got[1].first, "A");
    EXPECT_NEAR(got[0].second, idf * sat(tf_b), 1e-9);
    EXPECT_NEAR(got[1].second, idf * sat(tf_a), 1e-9);
    // 对照：逐字段相加把「标题偶然含词」的 A 排在前面（反馈里的现象）
    const auto pf = fields(c, "title:paris^2 body:paris");
    ASSERT_EQ(pf.size(), 2u);
    EXPECT_EQ(pf[0].first, "A");
    bitcask_close(c);
}

TEST(S83Bm25f, PerFieldB) {
    auto dir = fresh_dir("b");
    bitcask_t* c = open_ws(dir);
    ASSERT_NE(c, nullptr);
    put_abc(c);
    // 正文 b = 0（不做长度归一）：tf̃_B = 2
    const double idf = std::log(1.0 + (3.0 - 2.0 + 0.5) / (2.0 + 0.5));
    const auto got = as_map(bm25f(c, "paris", {{"title", 2.0, -1.0}, {"body", 1.0, 0.0}}));
    EXPECT_NEAR(got.at("B"), idf * sat(2.0), 1e-9);
    EXPECT_NEAR(got.at("A"), idf * sat(2.0), 1e-9);
    bitcask_close(c);
}

TEST(S83Bm25f, SingleDefaultFieldEqualsSearchText) {
    auto dir = fresh_dir("single");
    bitcask_t* c = open_ws(dir);
    ASSERT_NE(c, nullptr);
    put_text(c, "a", "alpha beta beta gamma");
    put_text(c, "b", "alpha delta");
    put_text(c, "c", "beta gamma gamma gamma epsilon zeta");
    put_text(c, "d", "omega");
    for (int round = 0; round < 2; ++round) {
        const auto t = text(c, "beta gamma alpha");
        const auto f = bm25f(c, "beta gamma alpha", {{"", 1.0, -1.0}});
        ASSERT_EQ(t.size(), f.size());
        for (size_t i = 0; i < t.size(); ++i) {
            EXPECT_EQ(t[i].first, f[i].first) << "round " << round << " rank " << i;
            EXPECT_NEAR(t[i].second, f[i].second, 1e-5 * std::max(1.0, t[i].second));
        }
        checkpoint(c);
    }
    bitcask_close(c);
}

TEST(S83Bm25f, SameScoresBeforeAndAfterSeal) {
    auto dir = fresh_dir("seal");
    bitcask_t* c = open_ws(dir);
    ASSERT_NE(c, nullptr);
    for (int i = 0; i < 60; ++i) {
        const std::string t = (i % 7 == 0) ? "alpha topic" : "misc " + std::to_string(i);
        std::string b = "w" + std::to_string(i % 5);
        for (int j = 0; j < i % 4; ++j) b += " alpha";
        b += (i % 3 == 0) ? " beta" : " gamma";
        put_fields(c, "k" + std::to_string(i), t, b);
    }
    const auto before = as_map(bm25f(c, "alpha beta", kTitle2Body1));
    checkpoint(c);
    const auto after = as_map(bm25f(c, "alpha beta", kTitle2Body1));
    ASSERT_EQ(before.size(), after.size());
    ASSERT_FALSE(before.empty());
    for (const auto& [k, v] : after) EXPECT_NEAR(before.at(k), v, 1e-9) << k;
    bitcask_close(c);
}

TEST(S83Bm25f, TopKIsPrefixAndBoostScales) {
    auto dir = fresh_dir("topk");
    bitcask_t* c = open_ws(dir);
    ASSERT_NE(c, nullptr);
    for (int i = 0; i < 40; ++i) {
        std::string b;
        for (int j = 0; j <= i % 6; ++j) b += "alpha ";
        b += "filler" + std::to_string(i);
        put_fields(c, "k" + std::to_string(i), (i % 5 == 0) ? "alpha" : "t", b);
    }
    const auto all = bm25f(c, "alpha", kTitle2Body1);
    const auto top3 = bm25f(c, "alpha", kTitle2Body1, 3);
    ASSERT_EQ(top3.size(), 3u);
    for (size_t i = 0; i < 3; ++i) EXPECT_EQ(top3[i], all[i]);
    const auto boosted = as_map(bm25f(c, "alpha^2", kTitle2Body1));
    for (const auto& [k, v] : all) EXPECT_NEAR(boosted.at(k), 2.0 * v, 1e-9) << k;
    bitcask_close(c);
}

TEST(S83Bm25f, InvalidArguments) {
    auto dir = fresh_dir("invalid");
    bitcask_t* c = open_ws(dir);
    ASSERT_NE(c, nullptr);
    put_abc(c);
    auto code = [&](const char* q, const std::vector<bitcask_field_weight_t>& fw) {
        bitcask_search_result_t* r = nullptr;
        bitcask_fault_t f{};
        const auto e = bitcask_search_fields_bm25f(c, q, fw.empty() ? nullptr : fw.data(), fw.size(), 10, nullptr, &r, &f);
        if (r) bitcask_search_result_free(r);
        return e;
    };
    EXPECT_EQ(code("paris", {}), BITCASK_ERR_INVALID_OPTION);
    EXPECT_EQ(code("paris", {{"title", 0.0, -1.0}}), BITCASK_ERR_INVALID_OPTION);
    EXPECT_EQ(code("paris", {{"title", NAN, -1.0}}), BITCASK_ERR_INVALID_OPTION);
    EXPECT_EQ(code("paris", {{"title", 1.0, 1.5}}), BITCASK_ERR_INVALID_OPTION);
    EXPECT_EQ(code("paris", {{"title", 1.0, -1.0}, {"title", 2.0, -1.0}}), BITCASK_ERR_INVALID_OPTION);
    EXPECT_EQ(code("paris", {{"", 1.0, -1.0}, {nullptr, 2.0, -1.0}}), BITCASK_ERR_INVALID_OPTION);
    EXPECT_EQ(code("+paris", kTitle2Body1), BITCASK_ERR_INVALID_OPTION);
    EXPECT_EQ(code("paris -x", kTitle2Body1), BITCASK_ERR_INVALID_OPTION);
    EXPECT_EQ(code("title:paris", kTitle2Body1), BITCASK_ERR_INVALID_OPTION);
    EXPECT_EQ(code("paris", kTitle2Body1), BITCASK_OK);
    EXPECT_EQ(code("", kTitle2Body1), BITCASK_OK);                 // 空查询 ⇒ 空结果
    EXPECT_EQ(code("paris", {{"nosuchfield", 1.0, -1.0}}), BITCASK_OK);
    bitcask_close(c);
}
