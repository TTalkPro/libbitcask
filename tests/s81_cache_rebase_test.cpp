// S81：统计重定基准时查询缓存整体失效。
//
// 查询缓存按「改动的词」选择性失效；但封口、段合并、删除使某段全死这几件事改变的是**全局** N / Σdl / df，
// 影响所有条目的分。S81 之前它们不让缓存失效 ⇒ 同一个查询（同一个 k ⇒ 命中缓存）回的是旧统计算出的分。
//
// 判据（每种事件一条）：
//   - 查询词与被删文档的词不相交（选择性失效碰不到它，只有 S81 的整体失效能让它失效）；
//   - 事件后：同一个 k 的检索（走缓存）== 换一个 k 的检索（现算）；
//   - 且事件前后现算的分确实变了（否则判据没有区分度）。
// 只走 C API（链 bitcask_shared）；临时目录用 support/test_paths.hpp 的 scratch_dir()。

#include <gtest/gtest.h>

#include "bitcask_c.h"
#include "support/test_paths.hpp"

#include <atomic>
#include <cmath>
#include <filesystem>
#include <map>
#include <string>

namespace {

namespace fs = std::filesystem;

constexpr std::size_t kCached = 1000;  // 固定 k：第二次起命中缓存

fs::path fresh_dir(const std::string& tag) {
    auto p = bitcask::test::scratch_dir() / ("s81_" + tag);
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

void del(bitcask_t* c, const std::string& key) {
    bitcask_fault_t f{};
    ASSERT_EQ(bitcask_delete(c, {key.data(), key.size()}, 0, &f), BITCASK_OK) << f.detail;
}

void checkpoint(bitcask_t* c) {
    bitcask_fault_t f{};
    ASSERT_EQ(bitcask_checkpoint(c, &f), BITCASK_OK) << f.detail;
}

std::map<std::string, double> search(bitcask_t* c, const std::string& q, std::size_t k) {
    bitcask_search_result_t* r = nullptr;
    bitcask_fault_t f{};
    std::map<std::string, double> m;
    EXPECT_EQ(bitcask_search_text(c, q.c_str(), k, &r, &f), BITCASK_OK) << f.detail;
    if (!r) return m;
    for (size_t i = 0; i < r->count; ++i) m[r->hits[i].key] = r->hits[i].score;
    bitcask_search_result_free(r);
    return m;
}

// 每次换一个没用过的 k ⇒ 一定现算
std::size_t fresh_k() {
    static std::atomic<std::size_t> salt{0};
    return kCached + 1 + salt.fetch_add(1);
}

void expect_same(const std::map<std::string, double>& cached, const std::map<std::string, double>& fresh,
                 const char* phase) {
    ASSERT_EQ(cached.size(), fresh.size()) << phase;
    for (const auto& [k, v] : fresh) {
        auto it = cached.find(k);
        ASSERT_NE(it, cached.end()) << phase << " key=" << k;
        EXPECT_NEAR(it->second, v, std::abs(v) * 1e-12 + 1e-15)
            << phase << " key=" << k << "：命中缓存的分来自旧统计";
    }
}

void expect_changed(const std::map<std::string, double>& before, const std::map<std::string, double>& after,
                    const std::string& key, const char* phase) {
    ASSERT_TRUE(before.count(key) && after.count(key)) << phase;
    EXPECT_GT(std::abs(before.at(key) - after.at(key)), 1e-6)
        << phase << "：事件前后分没变，判据没有区分度";
}

}  // namespace

// ① 封口：building 段封口时只写活文档 ⇒ N / Σdl 归正。删的是不含 alpha 的文档 ⇒ 选择性失效碰不到 alpha。
TEST(S81CacheRebase, SealInvalidatesCache) {
    const auto dir = fresh_dir("seal");
    bitcask_t* c = open_ws(dir);
    ASSERT_NE(c, nullptr);
    for (int i = 0; i < 20; ++i) put_text(c, "a" + std::to_string(i), "alpha x" + std::to_string(i));
    for (int i = 0; i < 10; ++i) put_text(c, "b" + std::to_string(i), "beta gamma delta");

    const auto before = search(c, "alpha", kCached);  // 进缓存
    ASSERT_EQ(before.size(), 20u);
    for (int i = 0; i < 6; ++i) del(c, "b" + std::to_string(i));
    expect_same(search(c, "alpha", kCached), search(c, "alpha", fresh_k()), "deleted");

    checkpoint(c);  // 封口
    const auto fresh = search(c, "alpha", fresh_k());
    expect_changed(before, fresh, "a0", "sealed");
    expect_same(search(c, "alpha", kCached), fresh, "sealed");
    bitcask_close(c);
}

// ④ 删除使某个封口段全死 ⇒ 该段立即退出统计视图。
TEST(S81CacheRebase, SegmentEmptiedByDeleteInvalidatesCache) {
    const auto dir = fresh_dir("emptied");
    bitcask_t* c = open_ws(dir);
    ASSERT_NE(c, nullptr);
    for (int i = 0; i < 10; ++i) put_text(c, "b" + std::to_string(i), "beta gamma delta");
    checkpoint(c);  // b 全在第一个封口段
    for (int i = 0; i < 20; ++i) put_text(c, "a" + std::to_string(i), "alpha x" + std::to_string(i));
    checkpoint(c);  // a 在第二个封口段（文档数不同层，不会被同层收敛并掉）

    const auto before = search(c, "alpha", kCached);  // 进缓存
    ASSERT_EQ(before.size(), 20u);
    for (int i = 0; i < 10; ++i) del(c, "b" + std::to_string(i));  // 第一个段全死

    const auto fresh = search(c, "alpha", fresh_k());
    expect_changed(before, fresh, "a0", "emptied");
    expect_same(search(c, "alpha", kCached), fresh, "emptied");
    bitcask_close(c);
}

// ③ 段合并：checkpoint 时死占比过半的封口段被重写 ⇒ N / Σdl / df 归正。查 beta，删的是 alpha 文档。
TEST(S81CacheRebase, SegmentMergeInvalidatesCache) {
    const auto dir = fresh_dir("merge");
    bitcask_t* c = open_ws(dir);
    ASSERT_NE(c, nullptr);
    for (int i = 0; i < 20; ++i) put_text(c, "a" + std::to_string(i), "alpha x" + std::to_string(i));
    for (int i = 0; i < 10; ++i) put_text(c, "b" + std::to_string(i), "beta gamma delta");
    checkpoint(c);  // 全部进封口段

    const auto before = search(c, "beta", kCached);  // 进缓存
    ASSERT_EQ(before.size(), 10u);
    for (int i = 0; i < 16; ++i) del(c, "a" + std::to_string(i));  // 16 / 30 > 1/2
    expect_same(search(c, "beta", kCached), search(c, "beta", fresh_k()), "deleted");

    checkpoint(c);  // 段合并重写
    const auto fresh = search(c, "beta", fresh_k());
    expect_changed(before, fresh, "b0", "merged");
    expect_same(search(c, "beta", kCached), fresh, "merged");
    bitcask_close(c);
}
