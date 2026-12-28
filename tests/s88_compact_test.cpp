// S88：一次调用的压缩 Cask::compact + bm25 段统计 / 可配阈值的段回收
// （feedbacks/2026-12-28-no-auto-compaction-truth-store-grows-segments-reclaim-gated.md）。
//
// 病因：libbitcask 不自动 merge——下游要自己编排 close_write_file → needs_merge → merge → checkpoint，
// 漏一步就不回收（active 不进候选；退休文件到 checkpoint / 下次 merge / 关库才删）；bm25 段回收只在
// checkpoint 静止点、单段 live ≤ 1/2、每次一组时发生，KV merge 不碰段——不写的库永不回收。
//
// 判据：
//   - 纯 KV 覆盖写后一次 compact 回到接近活数据大小，退休文件当场删除（盘上没有被并掉的文件）；
//   - 策略说不需要时 kPolicy 不并、kAll 照并；
//   - 检索库死 45% 的段：checkpoint 不回收；重开后不写，compact（缺省 0.2）回收；检索结果与回收前一致，
//     回收后的覆盖写 / 删除定位到新段，重开后一致；被回收段的文件从盘上消失；
//   - 阈值可配（0.5 不动、0.4 回收；1 只摘全死段；越界 / NaN 报 kInvalidOption）；
//   - 段统计与盘上文件一致；纯 KV ⇒ kNoIndex；只读 ⇒ kReadOnly；merge_only 旁车只 merge；
//   - compact 与并发写者 / 并发查询同时跑：结束后每个 key 的最终版本可检索、旧版本检索不到（TSan 跑）。

#include <gtest/gtest.h>

#include <bitcask/cask.hpp>
#include <bitcask/data_file.hpp>
#include <bitcask/index_registry.hpp>

#include "support/test_paths.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

namespace fs = std::filesystem;
using bitcask::Cask;
using bitcask::CaskError;
using bitcask::CaskOptions;
using bitcask::CompactOptions;
using bitcask::DocInput;
using bitcask::search::SearchLayerConfig;
using bitcask::text::AnalyzerType;

bitcask::oki::IndexRegistry& test_registry() {
    static bitcask::oki::IndexRegistry reg;
    return reg;
}

std::span<const std::byte> bytes(std::string_view s) {
    return std::as_bytes(std::span<const char>(s.data(), s.size()));
}

fs::path fresh_dir(const std::string& tag) {
    auto p = bitcask::test::scratch_dir() / ("s88_" + tag);
    std::error_code ec;
    fs::remove_all(p, ec);
    fs::create_directories(p, ec);
    return p;
}

std::unique_ptr<Cask> open_kv(const fs::path& dir, std::uint64_t max_file_size = 64 * 1024) {
    CaskOptions o;
    o.read_write = true;
    o.max_file_size = max_file_size;
    auto c = Cask::open(dir.string(), o, &test_registry());
    EXPECT_TRUE(c) << c.error().detail;
    return c ? std::move(*c) : nullptr;
}

std::unique_ptr<Cask> open_idx(const fs::path& dir, bool read_write = true,
                               std::uint64_t max_file_size = 0) {
    CaskOptions o;
    o.read_write = read_write;
    o.enable_search = true;
    if (max_file_size) o.max_file_size = max_file_size;
    SearchLayerConfig cfg;
    cfg.analyzer_config.type = AnalyzerType::Whitespace;
    o.search_config = cfg;
    auto c = Cask::open(dir.string(), o, &test_registry());
    EXPECT_TRUE(c) << c.error().detail;
    return c ? std::move(*c) : nullptr;
}

// 盘上 data 文件（文件名集合）。
std::set<std::string> data_files_in(const fs::path& dir) {
    std::set<std::string> out;
    for (const auto& e : fs::directory_iterator(dir)) {
        const auto name = e.path().filename().string();
        if (bitcask::fileops::parse_data_tstamp(name)) out.insert(e.path().string());
    }
    return out;
}

std::uint64_t data_bytes_in(const fs::path& dir) {
    std::uint64_t n = 0;
    for (const auto& f : data_files_in(dir)) n += fs::file_size(f);
    return n;
}

void put_text(Cask& c, const std::string& key, const std::string& text) {
    DocInput d;
    d.text = bytes(text);
    auto r = c.put_doc(bytes(key), d);
    ASSERT_TRUE(r) << r.error().detail;
}

std::set<std::string> hit_keys(Cask& c, std::string_view q) {
    auto r = c.search_text(q, 100000);
    EXPECT_TRUE(r) << r.error().detail;
    std::set<std::string> out;
    if (r) {
        for (const auto& h : r->hits) out.insert(h.key);
    }
    return out;
}

std::string key_of(int i) {
    char buf[16];
    std::snprintf(buf, sizeof buf, "d%03d", i);
    return buf;
}

// 100 篇（alpha）→ checkpoint（段 A）→ 覆盖写 40 篇（beta）+ 删 5 篇 → checkpoint（段 B）。
// 段 A 死 45%：checkpoint 静止点的 live ≤ 1/2 判据不选它。
void build_dead45_index(const fs::path& dir) {
    auto c = open_idx(dir);
    ASSERT_TRUE(c);
    for (int i = 0; i < 100; ++i) {
        put_text(*c, key_of(i), "alpha common t" + key_of(i));
    }
    ASSERT_TRUE(c->checkpoint());
    for (int i = 0; i < 40; ++i) put_text(*c, key_of(i), "beta common t" + key_of(i));
    for (int i = 40; i < 45; ++i) ASSERT_TRUE(c->remove(bytes(key_of(i))));
    ASSERT_TRUE(c->checkpoint());
    c->close();
}

struct SegTotals {
    std::uint64_t docs = 0, live = 0, bytes = 0, count = 0;
    bool has_dead45 = false;
};
SegTotals seg_totals(Cask& c) {
    SegTotals t;
    auto st = c.segment_stats();
    EXPECT_TRUE(st) << st.error().detail;
    if (!st) return t;
    for (const auto& s : *st) {
        ++t.count;
        t.docs += s.doc_count;
        t.live += s.live_docs;
        t.bytes += s.bytes;
        if (s.doc_count == 100 && s.live_docs == 55) t.has_dead45 = true;
    }
    return t;
}

// ---------------------------------------------------------------------------

TEST(S88Compact, KvOverwriteCompactsToNearLiveSizeAndDeletesRetiredFiles) {
    const auto dir = fresh_dir("kv");
    auto c = open_kv(dir);
    ASSERT_TRUE(c);
    std::string val(500, 'x');
    for (int rev = 0; rev < 20; ++rev) {
        val[0] = static_cast<char>('a' + rev);
        for (int i = 0; i < 200; ++i) {
            ASSERT_TRUE(c->put(bytes("k" + std::to_string(i)), bytes(val)));
        }
    }
    const auto files_before = data_files_in(dir);
    const auto bytes_before = data_bytes_in(dir);
    ASSERT_GT(files_before.size(), 10u);
    ASSERT_GT(bytes_before, 200u * 500u * 18u);

    auto r = c->compact();
    ASSERT_TRUE(r) << r.error().detail;
    EXPECT_TRUE(r->active_sealed);
    EXPECT_EQ(r->files_merged, files_before.size()) << "全部文件都远超碎片阈值（含封口后的 active）";
    EXPECT_EQ(r->files_removed, r->files_merged) << "退休文件当场删除";
    EXPECT_EQ(r->merge.records_kept, 200u);
    EXPECT_EQ(r->data_bytes_before, bytes_before);
    EXPECT_EQ(r->data_files_before, files_before.size());

    const auto files_after = data_files_in(dir);
    for (const auto& f : files_before) {
        EXPECT_EQ(files_after.count(f), 0u) << "被并掉的文件仍在盘上：" << f;
    }
    const auto bytes_after = data_bytes_in(dir);
    EXPECT_EQ(r->data_bytes_after, bytes_after);
    EXPECT_EQ(r->data_files_after, files_after.size());
    // 活数据 200 × 500 B 加记录头 / key；留 30% 余量。
    EXPECT_LT(bytes_after, 200u * 500u * 13u / 10u);
    EXPECT_GT(bytes_after, 200u * 500u);
    EXPECT_LT(r->total_bytes_after, r->total_bytes_before);

    // 值正确；compact 后继续写（新 active）照常。
    for (int i = 0; i < 200; i += 17) {
        auto g = c->get(bytes("k" + std::to_string(i)));
        ASSERT_TRUE(g) << g.error().detail;
        ASSERT_EQ(g->value.size(), 500u);
        EXPECT_EQ(static_cast<char>(g->value[0]), 'a' + 19);
    }
    ASSERT_TRUE(c->put(bytes("k0"), bytes("fresh")));
    // 再 compact 一次：没有可回收的 ⇒ 不并（策略），不报错。
    auto r2 = c->compact();
    ASSERT_TRUE(r2) << r2.error().detail;
    c->close();
    c = open_kv(dir);
    ASSERT_TRUE(c);
    auto g0 = c->get(bytes("k0"));
    ASSERT_TRUE(g0);
    EXPECT_EQ(std::string(reinterpret_cast<const char*>(g0->value.data()), g0->value.size()), "fresh");
    auto g5 = c->get(bytes("k5"));
    ASSERT_TRUE(g5);
    EXPECT_EQ(static_cast<char>(g5->value[0]), 'a' + 19);
    c->close();
}

TEST(S88Compact, PolicySelectionSkipsHealthyFilesAllSelectionMergesThem) {
    const auto dir = fresh_dir("sel");
    auto c = open_kv(dir);
    ASSERT_TRUE(c);
    const std::string val(300, 'v');
    for (int i = 0; i < 600; ++i) ASSERT_TRUE(c->put(bytes("k" + std::to_string(i)), bytes(val)));
    auto r = c->compact();
    ASSERT_TRUE(r) << r.error().detail;
    EXPECT_EQ(r->files_merged, 0u) << "没有死数据：策略不并";
    EXPECT_TRUE(r->active_sealed);

    CompactOptions all;
    all.files = CompactOptions::FileSelection::kAll;
    const auto n_files = data_files_in(dir).size();
    auto ra = c->compact(all);
    ASSERT_TRUE(ra) << ra.error().detail;
    EXPECT_EQ(ra->files_merged, n_files);
    EXPECT_EQ(ra->files_removed, n_files);
    EXPECT_EQ(ra->merge.records_kept, 600u);
    for (int i = 0; i < 600; i += 53) ASSERT_TRUE(c->get(bytes("k" + std::to_string(i))));

    // seal_active = false：active 不动、不进候选。
    ASSERT_TRUE(c->put(bytes("tail"), bytes("x")));
    CompactOptions keep;
    keep.files = CompactOptions::FileSelection::kAll;
    keep.seal_active = false;
    auto rk = c->compact(keep);
    ASSERT_TRUE(rk) << rk.error().detail;
    EXPECT_FALSE(rk->active_sealed);
    ASSERT_TRUE(c->get(bytes("tail")));
    c->close();
}

TEST(S88Compact, DeadSegmentReclaimedWithoutFurtherWrites) {
    const auto dir = fresh_dir("seg");
    build_dead45_index(dir);
    auto c = open_idx(dir);  // 之后只读不写
    ASSERT_TRUE(c);
    const auto t0 = seg_totals(*c);
    ASSERT_EQ(t0.docs, 140u);
    ASSERT_EQ(t0.live, 95u);
    ASSERT_TRUE(t0.has_dead45) << "前提：死 45% 的段在、checkpoint 没回收它";

    const std::vector<std::string> queries = {"alpha", "beta", "common", "td042", "td010", "td077"};
    std::map<std::string, std::set<std::string>> before;
    for (const auto& q : queries) before[q] = hit_keys(*c, q);
    EXPECT_EQ(before["alpha"].size(), 55u);
    EXPECT_EQ(before["beta"].size(), 40u);
    EXPECT_EQ(before["common"].size(), 95u);
    EXPECT_TRUE(before["td042"].empty());

    // KV merge 不碰段（文档化的行为，这里钉住）：重开后没写过 ⇒ 全部 data 文件都已封口，显式全并。
    {
        const auto all = data_files_in(dir);
        auto m = c->merge(std::vector<std::string>(all.begin(), all.end()));
        ASSERT_TRUE(m) << m.error().detail;
        const auto tm = seg_totals(*c);
        EXPECT_TRUE(tm.has_dead45) << "merge 不该回收 bm25 段";
    }

    const auto seg_dir = fs::path(c->text_plugin()->segment_set()->dir());
    std::set<std::string> seg_files_before;
    for (const auto& e : fs::directory_iterator(seg_dir)) seg_files_before.insert(e.path().filename().string());

    auto r = c->compact();
    ASSERT_TRUE(r) << r.error().detail;
    EXPECT_GE(r->segments_reclaimed, 1u);
    EXPECT_GE(r->segments_written, 1u);
    EXPECT_EQ(r->segment_docs_dropped, 45u);
    EXPECT_EQ(r->segments_before, t0.count);
    EXPECT_EQ(r->segment_bytes_before, t0.bytes);
    EXPECT_LT(r->segment_bytes_after, r->segment_bytes_before);

    const auto t1 = seg_totals(*c);
    EXPECT_EQ(t1.docs, 95u);
    EXPECT_EQ(t1.live, 95u);
    EXPECT_EQ(t1.count, r->segments_after);
    EXPECT_EQ(t1.bytes, r->segment_bytes_after);

    // 被回收段的文件当场删除（清单随 compact 内的 checkpoint 提交）。
    std::uint64_t seg_files = 0;
    for (const auto& e : fs::directory_iterator(seg_dir)) {
        const auto name = e.path().filename().string();
        if (name.starts_with("seg-") && name.ends_with(".seg")) ++seg_files;
    }
    EXPECT_EQ(seg_files, t1.count) << "盘上段文件数 ≠ 清单段数（被回收的段文件没删）";

    for (const auto& q : queries) EXPECT_EQ(hit_keys(*c, q), before[q]) << "q=" << q;

    // 回收后的覆盖写 / 删除仍定位正确（key 定位已重指到新段）。
    put_text(*c, key_of(50), "gamma common td050");
    put_text(*c, key_of(10), "delta common td010");
    ASSERT_TRUE(c->remove(bytes(key_of(51))));
    auto expect_after_edits = [&](Cask& cc) {
        auto alpha = hit_keys(cc, "alpha");
        EXPECT_EQ(alpha.size(), 53u);
        EXPECT_EQ(alpha.count(key_of(50)), 0u);
        EXPECT_EQ(alpha.count(key_of(51)), 0u);
        auto beta = hit_keys(cc, "beta");
        EXPECT_EQ(beta.size(), 39u);
        EXPECT_EQ(beta.count(key_of(10)), 0u);
        EXPECT_EQ(hit_keys(cc, "gamma"), std::set<std::string>{key_of(50)});
        EXPECT_EQ(hit_keys(cc, "delta"), std::set<std::string>{key_of(10)});
        EXPECT_TRUE(hit_keys(cc, "td051").empty());
        EXPECT_EQ(hit_keys(cc, "common").size(), 94u);
    };
    expect_after_edits(*c);
    c->close();
    c = open_idx(dir);
    ASSERT_TRUE(c);
    expect_after_edits(*c);
    // 再压一次：新的死文档（d050 / d010 旧版本、d051）落在回收出的新段里，只占 3 / 95 ——
    // 缺省 0.2 不够格，阈值 0 才重写。
    CompactOptions zero;
    zero.segment_dead_ratio = 0.0;
    auto r2 = c->compact(zero);
    ASSERT_TRUE(r2) << r2.error().detail;
    expect_after_edits(*c);
    const auto t2 = seg_totals(*c);
    EXPECT_EQ(t2.docs, t2.live);
    c->close();
}

TEST(S88Compact, SegmentDeadRatioIsConfigurable) {
    const auto dir = fresh_dir("ratio");
    build_dead45_index(dir);
    auto c = open_idx(dir);
    ASSERT_TRUE(c);

    for (double bad : {-0.1, 1.5, std::numeric_limits<double>::quiet_NaN()}) {
        CompactOptions o;
        o.segment_dead_ratio = bad;
        auto r = c->compact(o);
        ASSERT_FALSE(r);
        EXPECT_EQ(r.error().kind, CaskError::kInvalidOption);
    }
    {
        CompactOptions o;
        o.segment_dead_ratio = 0.5;
        auto r = c->compact(o);
        ASSERT_TRUE(r) << r.error().detail;
        EXPECT_EQ(r->segments_reclaimed, 0u);
        EXPECT_TRUE(seg_totals(*c).has_dead45);
    }
    {
        CompactOptions o;
        o.segment_dead_ratio = 1.0;  // 只摘全死段
        auto r = c->compact(o);
        ASSERT_TRUE(r) << r.error().detail;
        EXPECT_EQ(r->segments_reclaimed, 0u);
        EXPECT_TRUE(seg_totals(*c).has_dead45);
    }
    {
        CompactOptions o;
        o.reclaim_segments = false;
        o.segment_dead_ratio = 0.0;
        auto r = c->compact(o);
        ASSERT_TRUE(r) << r.error().detail;
        EXPECT_EQ(r->segments_reclaimed, 0u);
        EXPECT_TRUE(seg_totals(*c).has_dead45);
    }
    {
        CompactOptions o;
        o.segment_dead_ratio = 0.4;
        auto r = c->compact(o);
        ASSERT_TRUE(r) << r.error().detail;
        EXPECT_GE(r->segments_reclaimed, 1u);
        EXPECT_EQ(r->segment_docs_dropped, 45u);
        const auto t = seg_totals(*c);
        EXPECT_FALSE(t.has_dead45);
        EXPECT_EQ(t.docs, 95u);
    }
    // 删光：段全死。checkpoint 静止点的 live ≤ 1/2 判据本就会处理它；ratio = 1 的 compact 之后
    // 无论谁摘的，段里不剩文档、检索为空。
    for (int i = 0; i < 100; ++i) {
        if (i >= 40 && i < 45) continue;
        ASSERT_TRUE(c->remove(bytes(key_of(i))));
    }
    ASSERT_TRUE(c->checkpoint());
    {
        CompactOptions o;
        o.segment_dead_ratio = 1.0;
        auto r = c->compact(o);
        ASSERT_TRUE(r) << r.error().detail;
        EXPECT_EQ(r->segments_written, 0u);
        EXPECT_EQ(seg_totals(*c).docs, 0u);
        EXPECT_TRUE(hit_keys(*c, "common").empty());
    }
    c->close();
}

TEST(S88Compact, SegmentStatsMatchDiskAndErrorKinds) {
    const auto dir = fresh_dir("stats");
    build_dead45_index(dir);
    auto c = open_idx(dir);
    ASSERT_TRUE(c);
    auto st = c->segment_stats();
    ASSERT_TRUE(st) << st.error().detail;
    const auto seg_dir = fs::path(c->text_plugin()->segment_set()->dir());
    for (const auto& s : *st) {
        const auto f = seg_dir / ("seg-" + std::to_string(s.seg_id) + ".seg");
        ASSERT_TRUE(fs::exists(f)) << f;
        std::uint64_t want = fs::file_size(f);
        auto live = f;
        live += ".live";
        if (fs::exists(live)) want += fs::file_size(live);
        EXPECT_EQ(s.bytes, want) << "seg " << s.seg_id;
        EXPECT_LE(s.live_docs, s.doc_count);
    }
    c->close();

    // 只读：segment_stats 可用，compact ⇒ kReadOnly。
    auto ro = open_idx(dir, /*read_write=*/false);
    ASSERT_TRUE(ro);
    ASSERT_TRUE(ro->segment_stats());
    auto rc = ro->compact();
    ASSERT_FALSE(rc);
    EXPECT_EQ(rc.error().kind, CaskError::kReadOnly);
    ro->close();

    // 纯 KV：segment_stats ⇒ kNoIndex；已关 ⇒ kClosed。
    const auto kvdir = fresh_dir("stats_kv");
    auto kv = open_kv(kvdir);
    ASSERT_TRUE(kv);
    auto ks = kv->segment_stats();
    ASSERT_FALSE(ks);
    EXPECT_EQ(ks.error().kind, CaskError::kNoIndex);
    auto kr = kv->compact();
    ASSERT_TRUE(kr) << kr.error().detail;
    EXPECT_EQ(kr->segments_before, 0u);
    kv->close();
    auto closed = kv->compact();
    ASSERT_FALSE(closed);
    EXPECT_EQ(closed.error().kind, CaskError::kClosed);
}

TEST(S88Compact, MergeOnlySidecarOnlyMerges) {
    const auto dir = fresh_dir("mo");
    auto w = open_kv(dir);
    ASSERT_TRUE(w);
    std::string val(400, 'x');
    for (int rev = 0; rev < 8; ++rev) {
        val[0] = static_cast<char>('a' + rev);
        for (int i = 0; i < 150; ++i) ASSERT_TRUE(w->put(bytes("k" + std::to_string(i)), bytes(val)));
    }
    CaskOptions mo;
    mo.merge_only = true;
    auto s = Cask::open(dir.string(), mo, &test_registry());
    ASSERT_TRUE(s) << s.error().detail;
    auto r = (*s)->compact();
    ASSERT_TRUE(r) << r.error().detail;
    EXPECT_FALSE(r->active_sealed);
    EXPECT_GT(r->files_merged, 0u);
    EXPECT_EQ(r->files_removed, r->files_merged);
    EXPECT_LT(r->data_bytes_after, r->data_bytes_before);
    (*s)->close();
    for (int i = 0; i < 150; i += 7) {
        auto g = w->get(bytes("k" + std::to_string(i)));
        ASSERT_TRUE(g) << g.error().detail;
        EXPECT_EQ(static_cast<char>(g->value[0]), 'a' + 7);
    }
    w->close();
}

// compact 与并发写者 / 并发查询同时跑（TSan 覆盖段换入与 key 定位重指的并发面）。
TEST(S88Compact, ConcurrentWithWritersAndQueries) {
    const auto dir = fresh_dir("conc");
    auto c = open_idx(dir, true, 32 * 1024);
    ASSERT_TRUE(c);
    constexpr int kWriters = 2;
    constexpr int kKeysPerWriter = 40;
    constexpr int kOpsPerWriter = 2500;
    constexpr int kMinCompacts = 8;     // 写者至少撑到这么多次 compact 结束（与写 / 查重叠）
    constexpr int kMaxOpsPerWriter = 60000;
    std::atomic<int> compacts{0};
    // final_rev[static_cast<std::size_t>(w)][static_cast<std::size_t>(k)]：-1 = 已删；否则最后写入的版本号。
    std::vector<std::vector<int>> final_rev(kWriters, std::vector<int>(kKeysPerWriter, -2));
    std::atomic<int> writers_done{0};
    std::atomic<bool> failed{false};
    const auto kname = [](int w, int k) { return "w" + std::to_string(w) + "k" + std::to_string(k); };
    const auto token = [&](int w, int k, int rev) { return kname(w, k) + "r" + std::to_string(rev); };

    std::vector<std::thread> ts;
    for (int w = 0; w < kWriters; ++w) {
        ts.emplace_back([&, w] {
            std::uint32_t rng = 12345u + static_cast<std::uint32_t>(w);
            for (int op = 0;
                 op < kOpsPerWriter || (compacts.load() < kMinCompacts && op < kMaxOpsPerWriter);
                 ++op) {
                rng = rng * 1664525u + 1013904223u;
                const int k = static_cast<int>((rng >> 8) % kKeysPerWriter);
                const std::string key = kname(w, k);
                if ((rng >> 20) % 10 == 0) {
                    auto rr = c->remove(bytes(key));
                    if (!rr && rr.error().kind != CaskError::kNotFound) failed = true;
                    final_rev[static_cast<std::size_t>(w)][static_cast<std::size_t>(k)] = -1;
                } else {
                    DocInput d;
                    const std::string text = token(w, k, op) + " common";
                    d.text = bytes(text);
                    if (!c->put_doc(bytes(key), d)) failed = true;
                    final_rev[static_cast<std::size_t>(w)][static_cast<std::size_t>(k)] = op;
                }
            }
            writers_done.fetch_add(1);
        });
    }
    for (int q = 0; q < 2; ++q) {
        ts.emplace_back([&, q] {
            int i = 0;
            while (writers_done.load() < kWriters) {
                auto r = c->search_text(q == 0 ? "common" : ("w0k" + std::to_string(i % kKeysPerWriter) + "r1"), 50);
                if (!r) failed = true;
                ++i;
            }
        });
    }
    std::uint64_t reclaimed = 0, merged_files = 0;
    while (writers_done.load() < kWriters) {
        CompactOptions o;
        o.segment_dead_ratio = 0.0;  // 有死就重写：让段换入尽量多地与写 / 查重叠
        if (compacts.load() % 2 == 1) o.files = CompactOptions::FileSelection::kAll;
        auto r = c->compact(o);
        if (!r) {  // ⛔ ASSERT：线程还在跑，提前返回会让 std::thread 析构 terminate
            ADD_FAILURE() << "compact: " << r.error().detail;
            compacts.store(kMinCompacts);
            break;
        }
        compacts.fetch_add(1);
        reclaimed += r->segments_reclaimed;
        merged_files += r->files_merged;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    for (auto& t : ts) t.join();
    ASSERT_FALSE(failed.load());
    EXPECT_GE(compacts.load(), kMinCompacts);
    std::printf("[ S88 ] concurrent: %d compacts, %llu segments reclaimed, %llu data files merged\n",
                compacts.load(), static_cast<unsigned long long>(reclaimed),
                static_cast<unsigned long long>(merged_files));

    auto verify = [&](Cask& cc, const char* phase) {
        cc.flush_index();
        std::size_t live = 0;
        for (int w = 0; w < kWriters; ++w) {
            for (int k = 0; k < kKeysPerWriter; ++k) {
                const int rev = final_rev[static_cast<std::size_t>(w)][static_cast<std::size_t>(k)];
                if (rev == -2) continue;
                const std::string key = kname(w, k);
                auto g = cc.get(bytes(key));
                if (rev == -1) {
                    EXPECT_FALSE(g) << phase << " " << key << " 应已删除";
                    continue;
                }
                ++live;
                ASSERT_TRUE(g) << phase << " " << key;
                const std::string want = token(w, k, rev) + " common";
                EXPECT_EQ(std::string(reinterpret_cast<const char*>(g->value.data()), g->value.size()), want)
                    << phase << " " << key;
                EXPECT_EQ(hit_keys(cc, token(w, k, rev)), std::set<std::string>{key})
                    << phase << " 最终版本检索不到 " << key;
            }
        }
        EXPECT_EQ(hit_keys(cc, "common").size(), live) << phase;
    };
    verify(*c, "after-concurrency");
    auto r = c->compact();
    ASSERT_TRUE(r) << r.error().detail;
    verify(*c, "after-final-compact");
    {
        auto st = c->segment_stats();
        ASSERT_TRUE(st);
        for (const auto& s : *st) {
            EXPECT_LT(static_cast<double>(s.doc_count - s.live_docs),
                      0.2 * static_cast<double>(s.doc_count))
                << "缺省阈值 0.2 下仍有够格未回收的段 seg-" << s.seg_id;
        }
    }
    c->close();
    c = open_idx(dir);
    ASSERT_TRUE(c);
    verify(*c, "after-reopen");
    c->close();
}

}  // namespace
