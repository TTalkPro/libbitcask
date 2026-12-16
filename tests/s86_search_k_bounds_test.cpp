// S86：检索入口在边界 k 下的统一口径（feedbacks/2026-12-16-search-fields-k0-segv.md）。
//
// 病因：top-k 内核的入堆口 topk_offer 在 k = 0 时对空堆取 top()（空 vector front()，Release 段错误）；
// 无过滤时 initial_k_req 把 k = 0 原样传进内核，所以 search_fields / _ex / highlight 以及短语 / 布尔 /
// 近邻 / 模糊 / 通配都崩；带过滤时首轮候选数是 64，不崩，但 materialize_hits 把 k = 0 当「不截断」，
// 反而把全部命中返回。另外 `_ex` 分页的 k + offset 在大 k 时回绕（k = SIZE_MAX、offset = 1 ⇒ 0），
// 向量检索 k / ef 极大时 reserve 抛 length_error（C API 报成 BITCASK_ERR_IO）。
//
// 口径（修后）：
//   - k = 0 ⇒ 空结果、不报错（参数本身的错误——已关闭、维度不符、BM25F 字段表不合法——照旧报）；
//   - k 极大（含有符号负数转 size_t）⇒ 与「k 足够大」同一结果，不报错；
//   - 分页 offset 与大 k 相加饱和，不回绕。
// 每组断言在段封口前（building 段）与 checkpoint 之后（封口段）各跑一遍：两种段走的是同一批内核、
// 不同的取数路径。

#include <gtest/gtest.h>

#include <bitcask/cask.hpp>
#include <bitcask/index_registry.hpp>
#include <bitcask/inverted.hpp>
#include <bitcask/query.hpp>

#include "test_support.hpp"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

namespace fs = std::filesystem;
using bitcask::Cask;
using bitcask::CaskOptions;
using bitcask::DocInput;
using bitcask::search::SearchLayerConfig;
using bitcask::text::AnalyzerType;

constexpr std::size_t kMax = std::numeric_limits<std::size_t>::max();
constexpr std::size_t kBig = 1000;  // 远大于文档数（kDocs）的「足够大」
constexpr int kDocs = 6;
constexpr std::uint16_t kDim = 4;

bitcask::oki::IndexRegistry& test_registry() {
    static bitcask::oki::IndexRegistry reg;
    return reg;
}

std::span<const std::byte> bytes(std::string_view s) {
    return std::as_bytes(std::span<const char>(s.data(), s.size()));
}

std::vector<std::string> keys_of(const std::vector<bitcask::search::SearchHit>& hits) {
    std::vector<std::string> out;
    for (const auto& h : hits) out.push_back(h.key);
    return out;
}
template <class Hits>
std::vector<std::string> keys_of_any(const Hits& hits) {
    std::vector<std::string> out;
    for (const auto& h : hits) out.push_back(h.key);
    return out;
}

class SearchKBoundsTest : public ::testing::Test {
protected:
    void SetUp() override {
        const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        dir_ = fs::temp_directory_path() / (std::string("bitcask_s86_") + info->name());
        std::error_code ec;
        fs::remove_all(dir_, ec);
        fs::create_directories(dir_, ec);
        CaskOptions opts;
        opts.read_write = true;
        opts.enable_search = true;
        SearchLayerConfig cfg;
        cfg.analyzer_config.type = AnalyzerType::Whitespace;
        opts.search_config = cfg;
        opts.vector_dim = kDim;
        auto c = Cask::open(dir_.string(), opts, &test_registry());
        ASSERT_TRUE(c) << c.error().detail;
        c_ = std::move(*c);

        // 六篇文档：正文都含 alpha，title 字段都含 alpha，meta x = i，向量各不相同。
        static const char* kText[kDocs] = {
            "alpha beta gamma",       "alpha delta",          "beta alpha gamma alpha",
            "alpha beta beta gamma",  "gamma alpha beta",     "alpha alpha beta",
        };
        static const char* kTitle[kDocs] = {"alpha", "beta alpha", "alpha beta",
                                            "alpha gamma", "alpha", "alpha delta"};
        for (int i = 0; i < kDocs; ++i) {
            std::vector<bitcask::meta::MetaEntry> es{{"x", std::int64_t{i}}};
            std::vector<std::byte> meta;
            bitcask::meta::encode_meta(meta, es);
            const float v[kDim] = {1.0F, static_cast<float>(i), 0.5F, 0.25F * static_cast<float>(i)};
            const std::string key = "d" + std::to_string(i);
            DocInput d;
            d.text = bytes(kText[i]);
            d.meta = meta;
            d.vector = std::span<const float>(v, kDim);
            d.fields.emplace_back("title", bytes(kTitle[i]));
            ASSERT_TRUE(c_->put_doc(bytes(key), d));
        }
        exists_.conditions.push_back(
            {"x", bitcask::meta::MetaOp::Exists, bitcask::meta::MetaValue{}, {}});
    }
    void TearDown() override {
        if (c_) c_->close();
        c_.reset();
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }

    // 文本类单条入口（返回 TextSearchResult 的那些），filter 可空。
    std::vector<std::expected<bitcask::TextSearchResult, bitcask::CaskFault>>
    text_family(std::size_t k, const bitcask::meta::MetaFilter* f) {
        const std::vector<bitcask::search::FieldWeight> fw{{"title", 2.0, -1.0}, {"", 1.0, -1.0}};
        std::vector<std::expected<bitcask::TextSearchResult, bitcask::CaskFault>> out;
        out.push_back(c_->search_text("alpha", k, f));
        out.push_back(c_->search_phrase("alpha beta", k, 0, f));
        out.push_back(c_->bool_search("+alpha beta", k, 0, f));           // 扁平布尔
        out.push_back(c_->bool_search("+alpha (beta gamma)", k, 0, f));   // 树形布尔
        out.push_back(c_->search_fields("title:alpha beta", k, f));
        out.push_back(c_->search_fields_bm25f("alpha beta", fw, k, f));
        out.push_back(c_->search_near("alpha gamma", 3, k, f));
        out.push_back(c_->search_fuzzy("alphx", k, 1, f));
        out.push_back(c_->search_wildcard("alp*", k, f));
        return out;
    }
    static constexpr const char* kTextFamilyNames[] = {
        "search_text", "search_phrase", "bool_search(flat)", "bool_search(tree)", "search_fields",
        "search_fields_bm25f", "search_near", "search_fuzzy", "search_wildcard"};

    std::span<const float> qvec() const { return std::span<const float>(q_, kDim); }

    void expect_all_empty_at_k0() {
        for (const bitcask::meta::MetaFilter* f : {static_cast<const bitcask::meta::MetaFilter*>(nullptr),
                                                   static_cast<const bitcask::meta::MetaFilter*>(&exists_)}) {
            const char* tag = f ? "filter" : "no-filter";
            auto fam = text_family(0, f);
            for (std::size_t i = 0; i < fam.size(); ++i) {
                ASSERT_TRUE(fam[i]) << kTextFamilyNames[i] << " " << tag << ": " << fam[i].error().detail;
                EXPECT_TRUE(fam[i]->hits.empty()) << kTextFamilyNames[i] << " " << tag
                                                 << " 回了 " << fam[i]->hits.size() << " 条";
            }
            auto fa = c_->search_fields_attributed("title:alpha beta", 0, f);
            ASSERT_TRUE(fa) << tag;
            EXPECT_TRUE(fa->empty()) << "search_fields_attributed " << tag;
            auto fh = c_->search_fields_highlight("title:alpha beta", 0, {}, f);
            ASSERT_TRUE(fh) << tag;
            EXPECT_TRUE(fh->empty()) << "search_fields_highlight " << tag;
            auto v = c_->search_vector(qvec(), 0, 0, f);
            ASSERT_TRUE(v) << tag;
            EXPECT_TRUE(v->hits.empty()) << "search_vector " << tag;
            auto hy = c_->search_hybrid("alpha", qvec(), 0, f);
            ASSERT_TRUE(hy) << tag;
            EXPECT_TRUE(hy->hits.empty()) << "search_hybrid " << tag;
            const std::vector<std::string_view> qs{"alpha", "beta"};
            for (auto& r : c_->search_text_batch(qs, 0, f)) {
                ASSERT_TRUE(r) << tag;
                EXPECT_TRUE(r->hits.empty()) << "search_text_batch " << tag;
            }
            const std::vector<std::span<const float>> vqs{qvec()};
            for (auto& r : c_->search_vector_batch(vqs, 0, 0, f)) {
                ASSERT_TRUE(r) << tag;
                EXPECT_TRUE(r->hits.empty()) << "search_vector_batch " << tag;
            }
            const std::vector<Cask::HybridQuery> hqs{{"alpha", qvec()}};
            for (auto& r : c_->search_hybrid_batch(hqs, 0, f)) {
                ASSERT_TRUE(r) << tag;
                EXPECT_TRUE(r->hits.empty()) << "search_hybrid_batch " << tag;
            }
        }
        // 分页：k = 0 不论 offset 都是空。
        for (std::size_t off : {std::size_t{0}, std::size_t{1}, std::size_t{3}}) {
            auto t = c_->search_text("alpha", 0, nullptr, off);
            ASSERT_TRUE(t);
            EXPECT_TRUE(t->hits.empty()) << "search_text offset " << off;
            auto p = c_->search_phrase("alpha beta", 0, off);
            ASSERT_TRUE(p);
            EXPECT_TRUE(p->hits.empty()) << "search_phrase offset " << off;
            auto b = c_->bool_search("+alpha beta", 0, off);
            ASSERT_TRUE(b);
            EXPECT_TRUE(b->hits.empty()) << "bool_search offset " << off;
        }
        for (auto cold : {bitcask::search::ColdText::kSkip, bitcask::search::ColdText::kLoad}) {
            auto h = c_->search_text_highlight("alpha", 0, {}, cold);
            ASSERT_TRUE(h);
            EXPECT_TRUE(h->hits.empty()) << "search_text_highlight cold=" << static_cast<int>(cold);
        }
        const std::string k0 = "d0", k1 = "d1";
        const std::vector<std::span<const std::byte>> rk{bytes(k0), bytes(k1)};
        auto rr = c_->rank_by_vector(qvec(), rk, 0);
        ASSERT_TRUE(rr);
        EXPECT_TRUE(rr->hits.empty()) << "rank_by_vector";
    }

    void expect_huge_k_same_as_big_k() {
        for (const bitcask::meta::MetaFilter* f : {static_cast<const bitcask::meta::MetaFilter*>(nullptr),
                                                   static_cast<const bitcask::meta::MetaFilter*>(&exists_)}) {
            const char* tag = f ? "filter" : "no-filter";
            auto big = text_family(kBig, f);
            auto huge = text_family(kMax, f);
            ASSERT_EQ(big.size(), huge.size());
            for (std::size_t i = 0; i < big.size(); ++i) {
                ASSERT_TRUE(big[i]) << kTextFamilyNames[i] << " " << tag;
                ASSERT_TRUE(huge[i]) << kTextFamilyNames[i] << " " << tag << ": " << huge[i].error().detail;
                EXPECT_FALSE(big[i]->hits.empty()) << kTextFamilyNames[i] << " " << tag;
                EXPECT_EQ(keys_of(huge[i]->hits), keys_of(big[i]->hits)) << kTextFamilyNames[i] << " " << tag;
            }
            // 向量 / 混合：k 极大、ef 极大都不报错，结果同「k 足够大」。
            auto vb = c_->search_vector(qvec(), kBig, 0, f);
            ASSERT_TRUE(vb) << tag;
            ASSERT_EQ(vb->hits.size(), static_cast<std::size_t>(kDocs)) << tag;
            for (std::size_t ef : {std::size_t{0}, kMax}) {
                auto vh = c_->search_vector(qvec(), kMax, ef, f);
                ASSERT_TRUE(vh) << "search_vector k=MAX ef=" << ef << " " << tag << ": " << vh.error().detail;
                EXPECT_EQ(keys_of(vh->hits), keys_of(vb->hits)) << "ef=" << ef << " " << tag;
            }
            auto ve = c_->search_vector(qvec(), 3, kMax, f);
            ASSERT_TRUE(ve) << "search_vector k=3 ef=MAX " << tag << ": " << ve.error().detail;
            EXPECT_EQ(ve->hits.size(), 3U) << tag;
            auto hb = c_->search_hybrid("alpha", qvec(), kBig, f);
            auto hh = c_->search_hybrid("alpha", qvec(), kMax, f);
            ASSERT_TRUE(hb) << tag;
            ASSERT_TRUE(hh) << "search_hybrid k=MAX " << tag << ": " << hh.error().detail;
            EXPECT_EQ(keys_of(hh->hits), keys_of(hb->hits)) << tag;
            // k × 4 回绕的边界：2^62 × 4 = 2^64 ≡ 0。
            auto hq = c_->search_hybrid("alpha", qvec(), kMax / 4 + 1, f);
            ASSERT_TRUE(hq) << tag;
            EXPECT_EQ(keys_of(hq->hits), keys_of(hb->hits)) << "search_hybrid k=2^62 " << tag;
            auto fa_b = c_->search_fields_attributed("title:alpha beta", kBig, f);
            auto fa_h = c_->search_fields_attributed("title:alpha beta", kMax, f);
            ASSERT_TRUE(fa_b && fa_h) << tag;
            EXPECT_EQ(keys_of_any(*fa_h), keys_of_any(*fa_b)) << tag;
            auto fh_h = c_->search_fields_highlight("title:alpha beta", kMax, {}, f);
            ASSERT_TRUE(fh_h) << tag;
            EXPECT_EQ(keys_of_any(*fh_h), keys_of_any(*fa_b)) << tag;
        }
        auto hb = c_->search_text_highlight("alpha", kBig);
        auto hh = c_->search_text_highlight("alpha", kMax);
        ASSERT_TRUE(hb && hh);
        EXPECT_EQ(keys_of_any(hh->hits), keys_of_any(hb->hits));
        // 分页：k + offset 饱和，不回绕——k = SIZE_MAX、offset = 1 ⇒ 去掉第一条的全部命中。
        for (std::size_t off : {std::size_t{1}, std::size_t{2}}) {
            auto tb = c_->search_text("alpha", kBig, nullptr, off);
            auto th = c_->search_text("alpha", kMax, nullptr, off);
            ASSERT_TRUE(tb && th);
            EXPECT_EQ(tb->hits.size(), static_cast<std::size_t>(kDocs) - off);
            EXPECT_EQ(keys_of(th->hits), keys_of(tb->hits)) << "search_text offset " << off;
            auto tfb = c_->search_text("alpha", kBig, &exists_, off);
            auto tfh = c_->search_text("alpha", kMax, &exists_, off);
            ASSERT_TRUE(tfb && tfh);
            EXPECT_EQ(keys_of(tfh->hits), keys_of(tfb->hits)) << "search_text filter offset " << off;
            auto pb = c_->search_phrase("alpha beta", kBig, off);
            auto ph = c_->search_phrase("alpha beta", kMax, off);
            ASSERT_TRUE(pb && ph);
            EXPECT_EQ(keys_of(ph->hits), keys_of(pb->hits)) << "search_phrase offset " << off;
            auto bb = c_->bool_search("+alpha beta", kBig, off);
            auto bh = c_->bool_search("+alpha beta", kMax, off);
            ASSERT_TRUE(bb && bh);
            EXPECT_EQ(keys_of(bh->hits), keys_of(bb->hits)) << "bool_search offset " << off;
        }
        const std::string k0 = "d0", k1 = "d1";
        const std::vector<std::span<const std::byte>> rk{bytes(k0), bytes(k1)};
        auto rr = c_->rank_by_vector(qvec(), rk, kMax);
        ASSERT_TRUE(rr);
        EXPECT_EQ(rr->hits.size(), 2U);
    }

    fs::path dir_;
    std::unique_ptr<Cask> c_;
    bitcask::meta::MetaFilter exists_;
    float q_[kDim] = {1.0F, 0.0F, 0.0F, 0.0F};
};

TEST_F(SearchKBoundsTest, KZeroReturnsEmptyOnEveryEntryBuildingSegments) {
    expect_all_empty_at_k0();
}

TEST_F(SearchKBoundsTest, KZeroReturnsEmptyOnEveryEntrySealedSegments) {
    ASSERT_TRUE(c_->checkpoint());
    expect_all_empty_at_k0();
}

TEST_F(SearchKBoundsTest, HugeKSameAsBigKBuildingSegments) {
    expect_huge_k_same_as_big_k();
}

TEST_F(SearchKBoundsTest, HugeKSameAsBigKSealedSegments) {
    ASSERT_TRUE(c_->checkpoint());
    expect_huge_k_same_as_big_k();
}

// k = 0 时参数错误照旧报：k 不吞别的错。
TEST_F(SearchKBoundsTest, KZeroStillReportsArgumentErrors) {
    const float bad[2] = {1.0F, 0.0F};
    auto v = c_->search_vector(std::span<const float>(bad, 2), 0);
    ASSERT_FALSE(v);
    EXPECT_EQ(v.error().kind, bitcask::CaskError::kInvalidOption);
    auto hy = c_->search_hybrid("alpha", std::span<const float>(bad, 2), 0);
    ASSERT_FALSE(hy);
    EXPECT_EQ(hy.error().kind, bitcask::CaskError::kInvalidOption);
    const std::vector<bitcask::search::FieldWeight> dup{{"title", 1.0, -1.0}, {"title", 1.0, -1.0}};
    auto b = c_->search_fields_bm25f("alpha", dup, 0);
    ASSERT_FALSE(b);
    EXPECT_EQ(b.error().kind, bitcask::CaskError::kInvalidOption);
    c_->close();
    auto t = c_->search_fields("title:alpha", 0);
    ASSERT_FALSE(t);
    EXPECT_EQ(t.error().kind, bitcask::CaskError::kClosed);
    auto h = c_->search_fields_highlight("title:alpha", 0);
    ASSERT_FALSE(h);
    EXPECT_EQ(h.error().kind, bitcask::CaskError::kClosed);
    c_.reset();
}

// 内核层：倒排各条 top-k 路径直接收 k = 0（不经 TextPlugin 的入口早退）也回空。
TEST(SearchKBoundsKernel, InvertedIndexKernelsReturnEmptyAtKZero) {
    using bitcask::bm25::FakeLiveChecker;
    using bitcask::bm25::InvertedIndex;
    using bitcask::bm25::tp;
    InvertedIndex idx;
    idx.add_doc(0, {{"alpha", tp(2, {0, 2})}, {"beta", tp(1, {1})}});
    idx.add_doc(1, {{"alpha", tp(1, {0})}, {"beta", tp(1, {1})}, {"gamma", tp(1, {2})}});
    idx.add_doc(2, {{"beta", tp(1, {0})}, {"gamma", tp(1, {1})}});
    FakeLiveChecker live;
    live.doc_lens[0] = 3;
    live.doc_lens[1] = 3;
    live.doc_lens[2] = 2;

    const std::vector<std::string> one{"alpha"};
    const std::vector<std::string> two{"alpha", "beta"};
    const auto flat = bitcask::bm25::parse_query("+alpha beta");
    const auto tree = bitcask::bm25::parse_query_tree("+alpha (beta gamma)");
    const bool was_maxscore = InvertedIndex::topk_use_maxscore();
    for (bool maxscore : {false, true}) {
        InvertedIndex::set_topk_use_maxscore(maxscore);
        const char* tag = maxscore ? "maxscore" : "wand";
        // 先确认 k = 1 有结果（这些查询本身会命中），k = 0 才有意义。
        EXPECT_FALSE(idx.search(two, 1, live).empty()) << tag;
        EXPECT_TRUE(idx.search(one, 0, live).empty()) << "search(1 词) " << tag;
        EXPECT_TRUE(idx.search(two, 0, live).empty()) << "search(2 词) " << tag;
    }
    InvertedIndex::set_topk_use_maxscore(was_maxscore);
    EXPECT_FALSE(idx.search_phrase(two, 1, live).empty());
    EXPECT_TRUE(idx.search_phrase(two, 0, live).empty());
    EXPECT_TRUE(idx.search_near(two, 0, 2, live).empty());
    EXPECT_FALSE(idx.bool_search(flat, 1, live).empty());
    EXPECT_TRUE(idx.bool_search(flat, 0, live).empty());
    EXPECT_FALSE(idx.bool_search_tree(tree, 1, live).empty());
    EXPECT_TRUE(idx.bool_search_tree(tree, 0, live).empty());
    EXPECT_FALSE(idx.search_fuzzy({"alphx"}, 1, 1, live).empty());
    EXPECT_TRUE(idx.search_fuzzy({"alphx"}, 0, 1, live).empty());
    EXPECT_FALSE(idx.search_wildcard("alp*", 1, live).empty());
    EXPECT_TRUE(idx.search_wildcard("alp*", 0, live).empty());
}

}  // namespace
