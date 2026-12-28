// S88：Cask::compact 的向量回收 + 向量统计（Cask::vector_stats）
// （feedbacks/2026-12-28-no-auto-compaction-truth-store-grows-segments-reclaim-gated.md 的向量一侧）。
//
// 病因：向量索引的死节点（已删 / 被覆盖写的旧版本）只在 KV merge 提交时随 on_merge_commit 重建
// 清掉。compact 第 ② 步按 KV 文件碎片策略选文件——选不中就不 merge，向量就不重建，哪怕图里死节点
// 过半；盘上 vec.vec / vec.qc8（IVF：ivf.biv；DiskANN：diskann.bda）一直按全部节点算。
//
// 判据：
//   - KV 策略选不中文件（构造：碎片阈值拉满）时，死节点 ≈ 44% 的 HNSW 库 compact 仍重建：
//     回报 kRatio、清掉的死节点数精确、节点数降到存活数、盘上 vec.vec 与向量组件总字节缩小；
//     top-k key 集合与回收前一致、重开后一致（重开后节点数仍是存活数 ⇒ base 已落盘）；
//   - 阈值可配（0.5 不动、1 不动、0.4 重建；越界 / NaN ⇒ kInvalidOption）；跳过位生效；
//   - 第 ② 步并过文件 ⇒ 回报 kMerge，不重复重建；
//   - IVF / DiskANN 同样回收（rebuild 置 rebase，同一次保存只收活条目重建封口段）；
//   - 与并发写者 / 并发向量查询同时跑不出错（TSan）；
//   - vector_stats：节点 / 存活 / 盘上字节与实际一致；纯 KV ⇒ kNoIndex；无向量配置 ⇒ kInvalidOption；
//     已关 ⇒ kClosed；只读句柄可用。

#include <gtest/gtest.h>

#include <bitcask/cask.hpp>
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
using bitcask::CompactReport;
using bitcask::DocInput;
using bitcask::meta::VectorEngine;
using bitcask::search::SearchLayerConfig;
using bitcask::text::AnalyzerType;

// 维度取真实量级的下限：dim 太小时图邻接（每节点 ~33 个 u32）压过向量本身，加上 `.prev` 保留上一代
// 图，盘上字节的缩小会被掩盖（文档里写明了 `.prev` 的这一代滞后）。
constexpr std::uint16_t kDim = 128;
constexpr std::uint16_t kConcDim = 16;  // 并发用例：插入快，compact 轮次多
constexpr int kDocs = 200;
constexpr int kOverwrites = 120;  // d000..d119 覆盖写
constexpr int kDeletes = 20;      // d120..d139 删除
// 图里：200 + 120 = 320 节点，死 140（≈ 44%），活 180。
constexpr std::uint64_t kTotalNodes = kDocs + kOverwrites;
constexpr std::uint64_t kLiveNodes = kDocs - kDeletes;
constexpr std::uint64_t kDeadNodes = kTotalNodes - kLiveNodes;

bitcask::oki::IndexRegistry& test_registry() {
    static bitcask::oki::IndexRegistry reg;
    return reg;
}

std::span<const std::byte> bytes(std::string_view s) {
    return std::as_bytes(std::span<const char>(s.data(), s.size()));
}

fs::path fresh_dir(const std::string& tag) {
    auto p = bitcask::test::scratch_dir() / ("s88v_" + tag);
    std::error_code ec;
    fs::remove_all(p, ec);
    fs::create_directories(p, ec);
    return p;
}

// 碎片阈值拉满：45% 死数据的 data 文件 kPolicy 选不中（needs_merge 说不需要）。
void no_merge_policy(CaskOptions& o) {
    o.policy.frag_merge_trigger = 100;
    o.policy.frag_threshold = 100;
    o.policy.dead_bytes_merge_trigger = std::numeric_limits<std::uint64_t>::max();
    o.policy.dead_bytes_threshold = std::numeric_limits<std::uint64_t>::max();
    o.policy.small_file_threshold = 0;
}

std::unique_ptr<Cask> open_vec(const fs::path& dir, VectorEngine engine = VectorEngine::kHnsw,
                               bool read_write = true, bool policy_off = true,
                               std::uint64_t max_file_size = 0, std::uint16_t dim = kDim) {
    CaskOptions o;
    o.read_write = read_write;
    o.enable_search = true;
    o.vector_dim = dim;
    // 磁盘档引擎只支持 kDot / cosine；HNSW 用 L2（两种度量都覆盖到）。
    o.vector_metric = engine == VectorEngine::kHnsw ? bitcask::meta::VectorMetric::kL2
                                                    : bitcask::meta::VectorMetric::kCosineNormalized;
    o.vector_engine = engine;
    if (max_file_size) o.max_file_size = max_file_size;
    if (policy_off) no_merge_policy(o);
    SearchLayerConfig cfg;
    cfg.analyzer_config.type = AnalyzerType::Whitespace;
    o.search_config = cfg;
    auto c = Cask::open(dir.string(), o, &test_registry());
    EXPECT_TRUE(c) << c.error().detail;
    return c ? std::move(*c) : nullptr;
}

std::string key_of(int i) {
    char buf[16];
    std::snprintf(buf, sizeof buf, "d%03d", i);
    return buf;
}

// 确定性伪随机向量（rev 区分覆盖写的新版本）。
std::vector<float> vec_of(int i, int rev, std::uint16_t dim = kDim) {
    std::uint32_t s = 2654435761u * static_cast<std::uint32_t>(i + 1) +
                      40503u * static_cast<std::uint32_t>(rev + 7);
    std::vector<float> v(dim);
    for (auto& x : v) {
        s = s * 1664525u + 1013904223u;
        x = static_cast<float>((s >> 8) & 0xFFFF) / 65535.0f - 0.5f;
    }
    return v;
}

void put_vec(Cask& c, const std::string& key, const std::vector<float>& v, const std::string& text) {
    DocInput d;
    d.text = bytes(text);
    d.vector = v;
    auto r = c.put_doc(bytes(key), d);
    ASSERT_TRUE(r) << r.error().detail;
}

// 200 篇 → checkpoint → 覆盖写 120 篇 + 删 20 篇 → checkpoint。不关库（调用方决定）。
void build_dead44(Cask& c) {
    for (int i = 0; i < kDocs; ++i) put_vec(c, key_of(i), vec_of(i, 0), "v0 common");
    ASSERT_TRUE(c.checkpoint());
    for (int i = 0; i < kOverwrites; ++i) put_vec(c, key_of(i), vec_of(i, 1), "v1 common");
    for (int i = kOverwrites; i < kOverwrites + kDeletes; ++i) {
        ASSERT_TRUE(c.remove(bytes(key_of(i))));
    }
    ASSERT_TRUE(c.checkpoint());
    c.flush_index();
}

// 一组查询的 top-k key 集合（ef 拉到远超节点数：结果是精确 top-k，图形状不同也应一致）。
std::vector<std::set<std::string>> topk_sets(Cask& c, std::size_t k = 10) {
    std::vector<std::set<std::string>> out;
    for (int q = 0; q < 12; ++q) {
        const auto qv = vec_of(1000 + q, 9);
        auto r = c.search_vector(qv, k, /*ef=*/2000);
        EXPECT_TRUE(r) << r.error().detail;
        std::set<std::string> s;
        if (r) {
            for (const auto& h : r->hits) s.insert(h.key);
        }
        out.push_back(std::move(s));
    }
    return out;
}

// 各版本向量的自检索：活 key 的最终向量 top-1 是它自己；已删 key / 旧版本不出现。
void expect_self_hits(Cask& c, const char* phase) {
    for (int i = 0; i < kDocs; i += 7) {
        const bool deleted = i >= kOverwrites && i < kOverwrites + kDeletes;
        const int rev = i < kOverwrites ? 1 : 0;
        auto r = c.search_vector(vec_of(i, rev), 1, 2000);
        ASSERT_TRUE(r) << r.error().detail;
        ASSERT_EQ(r->hits.size(), 1u) << phase;
        if (deleted) {
            EXPECT_NE(r->hits[0].key, key_of(i)) << phase << " 已删 key 仍被检出";
        } else {
            EXPECT_EQ(r->hits[0].key, key_of(i)) << phase;
        }
    }
}

std::uint64_t file_size_or_0(const fs::path& p) {
    std::error_code ec;
    const auto n = fs::file_size(p, ec);
    return ec ? 0 : n;
}

// 库目录顶层以 prefix 开头的普通文件字节和（vector_stats::bytes 的独立复算）。
std::uint64_t prefix_bytes(const fs::path& dir, const std::string& prefix) {
    std::uint64_t n = 0;
    for (const auto& e : fs::directory_iterator(dir)) {
        if (!e.is_regular_file()) continue;
        if (e.path().filename().string().starts_with(prefix)) n += e.file_size();
    }
    return n;
}

// 诊断：向量组件文件清单（失败时看 base / .prev / 链 / 侧车各占多少）。
std::string vec_files(const fs::path& dir, const std::string& prefix) {
    std::map<std::string, std::uint64_t> m;
    for (const auto& e : fs::directory_iterator(dir)) {
        const auto name = e.path().filename().string();
        if (e.is_regular_file() && name.starts_with(prefix)) m[name] = e.file_size();
    }
    std::string out;
    for (const auto& [n, sz] : m) out += n + "=" + std::to_string(sz) + " ";
    return out;
}

const char* prefix_of(VectorEngine e) {
    switch (e) {
        case VectorEngine::kIvfRq: return "ivf.";
        case VectorEngine::kDiskann: return "diskann.";
        case VectorEngine::kHnsw: break;
    }
    return "vec.";
}

// ---------------------------------------------------------------------------

TEST(S88VectorReclaim, HnswDeadNodesRebuiltWhenPolicySelectsNoFiles) {
    const auto dir = fresh_dir("hnsw");
    auto c = open_vec(dir);
    ASSERT_TRUE(c);
    build_dead44(*c);
    ASSERT_FALSE(c->needs_merge().needs) << "前提：KV 策略选不中文件";

    auto s0 = c->vector_stats();
    ASSERT_TRUE(s0) << s0.error().detail;
    EXPECT_EQ(s0->engine, VectorEngine::kHnsw);
    EXPECT_EQ(s0->dim, kDim);
    EXPECT_EQ(s0->total_nodes, kTotalNodes);
    EXPECT_EQ(s0->live_nodes, kLiveNodes);
    EXPECT_EQ(s0->bytes, prefix_bytes(dir, "vec."));
    const auto vec_file_before = file_size_or_0(dir / "vec.vec");
    ASSERT_GT(vec_file_before, 0u);
    const auto files_before = vec_files(dir, "vec.");

    const auto before = topk_sets(*c);
    expect_self_hits(*c, "before");

    auto r = c->compact();
    ASSERT_TRUE(r) << r.error().detail;
    EXPECT_EQ(r->files_merged, 0u) << "构造：第 ② 步不并任何文件";
    EXPECT_EQ(r->vector_rebuild, CompactReport::VectorRebuild::kRatio);
    EXPECT_EQ(r->vector_nodes_dropped, kDeadNodes);
    EXPECT_EQ(r->vector_nodes_before, kTotalNodes);
    EXPECT_EQ(r->vector_live_before, kLiveNodes);
    EXPECT_EQ(r->vector_nodes_after, kLiveNodes);
    EXPECT_EQ(r->vector_live_after, kLiveNodes);
    EXPECT_EQ(r->vector_bytes_before, s0->bytes);
    EXPECT_LT(r->vector_bytes_after, r->vector_bytes_before)
        << "before: " << files_before << "\nafter: " << vec_files(dir, "vec.");

    // vec.vec 是上一次 base 的向量 payload（base 时 200 个节点；之后的 120 个在 .d 链里）；
    // 重建后的 base 只有 180 个。
    const auto vec_file_after = file_size_or_0(dir / "vec.vec");
    EXPECT_LT(vec_file_after, vec_file_before) << "盘上 vec.vec 没缩小";
    EXPECT_FALSE(fs::exists(dir / "vec.ckpt.d1")) << "重建后应走 base（链坍缩）";

    auto s1 = c->vector_stats();
    ASSERT_TRUE(s1);
    EXPECT_EQ(s1->total_nodes, kLiveNodes);
    EXPECT_EQ(s1->live_nodes, kLiveNodes);
    EXPECT_EQ(s1->bytes, r->vector_bytes_after);
    EXPECT_EQ(s1->bytes, prefix_bytes(dir, "vec."));

    EXPECT_EQ(topk_sets(*c), before);
    expect_self_hits(*c, "after");

    // 再压一次：没有死节点 ⇒ 不重建（阈值 0 也不：至少要一个死节点）。
    CompactOptions zero;
    zero.vector_dead_ratio = 0.0;
    auto r2 = c->compact(zero);
    ASSERT_TRUE(r2) << r2.error().detail;
    EXPECT_EQ(r2->vector_rebuild, CompactReport::VectorRebuild::kNone);
    EXPECT_EQ(r2->vector_nodes_dropped, 0u);

    c->close();
    c = open_vec(dir);
    ASSERT_TRUE(c);
    auto s2 = c->vector_stats();
    ASSERT_TRUE(s2);
    EXPECT_EQ(s2->total_nodes, kLiveNodes) << "重开后节点数回到 320 ⇒ 重建后的 base 没落盘";
    EXPECT_EQ(s2->live_nodes, kLiveNodes);
    EXPECT_EQ(topk_sets(*c), before);
    expect_self_hits(*c, "reopen");

    // 回收后照常写：新覆盖写 / 删除可见，重开后一致。
    put_vec(*c, key_of(150), vec_of(150, 5), "v5 common");
    ASSERT_TRUE(c->remove(bytes(key_of(151))));
    c->flush_index();
    auto check_edits = [&](Cask& cc) {
        auto h = cc.search_vector(vec_of(150, 5), 1, 2000);
        ASSERT_TRUE(h);
        ASSERT_EQ(h->hits.size(), 1u);
        EXPECT_EQ(h->hits[0].key, key_of(150));
        auto g = cc.search_vector(vec_of(151, 0), 1, 2000);
        ASSERT_TRUE(g);
        ASSERT_EQ(g->hits.size(), 1u);
        EXPECT_NE(g->hits[0].key, key_of(151));
    };
    check_edits(*c);
    c->close();
    c = open_vec(dir);
    ASSERT_TRUE(c);
    check_edits(*c);
    c->close();
}

TEST(S88VectorReclaim, ThresholdAndSkipFlag) {
    const auto dir = fresh_dir("ratio");
    auto c = open_vec(dir);
    ASSERT_TRUE(c);
    build_dead44(*c);

    for (double bad : {-0.1, 1.5, std::numeric_limits<double>::quiet_NaN()}) {
        CompactOptions o;
        o.vector_dead_ratio = bad;
        auto r = c->compact(o);
        ASSERT_FALSE(r);
        EXPECT_EQ(r.error().kind, CaskError::kInvalidOption);
    }
    const auto unchanged = [&](const CompactOptions& o, const char* what) {
        auto r = c->compact(o);
        ASSERT_TRUE(r) << r.error().detail;
        EXPECT_EQ(r->vector_rebuild, CompactReport::VectorRebuild::kNone) << what;
        EXPECT_EQ(r->vector_nodes_dropped, 0u) << what;
        EXPECT_EQ(r->vector_nodes_after, kTotalNodes) << what;
        auto s = c->vector_stats();
        ASSERT_TRUE(s);
        EXPECT_EQ(s->total_nodes, kTotalNodes) << what;
    };
    {
        CompactOptions o;
        o.vector_dead_ratio = 0.5;  // 死 44% 不够格
        unchanged(o, "ratio 0.5");
    }
    {
        CompactOptions o;
        o.vector_dead_ratio = 1.0;  // 只在全死时重建
        unchanged(o, "ratio 1");
    }
    {
        CompactOptions o;
        o.reclaim_vectors = false;  // 跳过位
        o.vector_dead_ratio = 0.0;
        unchanged(o, "skip");
    }
    {
        // 段回收的跳过位与向量回收互不牵连。
        CompactOptions o;
        o.reclaim_segments = false;
        o.vector_dead_ratio = 0.4;
        auto r = c->compact(o);
        ASSERT_TRUE(r) << r.error().detail;
        EXPECT_EQ(r->vector_rebuild, CompactReport::VectorRebuild::kRatio);
        EXPECT_EQ(r->vector_nodes_dropped, kDeadNodes);
        EXPECT_EQ(r->segments_reclaimed, 0u);
        auto s = c->vector_stats();
        ASSERT_TRUE(s);
        EXPECT_EQ(s->total_nodes, kLiveNodes);
    }
    expect_self_hits(*c, "after-0.4");
    c->close();
}

TEST(S88VectorReclaim, MergeInStepTwoIsNotRebuiltTwice) {
    const auto dir = fresh_dir("merge");
    auto c = open_vec(dir);
    ASSERT_TRUE(c);
    build_dead44(*c);
    const auto before = topk_sets(*c);
    CompactOptions all;
    all.files = CompactOptions::FileSelection::kAll;
    auto r = c->compact(all);
    ASSERT_TRUE(r) << r.error().detail;
    ASSERT_GT(r->files_merged, 0u);
    EXPECT_EQ(r->vector_rebuild, CompactReport::VectorRebuild::kMerge);
    EXPECT_EQ(r->vector_nodes_dropped, kDeadNodes);
    EXPECT_EQ(r->vector_nodes_after, kLiveNodes);
    EXPECT_EQ(r->vector_live_after, kLiveNodes);
    EXPECT_LT(r->vector_bytes_after, r->vector_bytes_before) << vec_files(dir, "vec.");
    EXPECT_EQ(topk_sets(*c), before);
    c->close();
    c = open_vec(dir);
    ASSERT_TRUE(c);
    auto s = c->vector_stats();
    ASSERT_TRUE(s);
    EXPECT_EQ(s->total_nodes, kLiveNodes);
    EXPECT_EQ(topk_sets(*c), before);
    c->close();
}

// IVF / DiskANN：rebuild 只置 rebase，同一次 compact 的成对保存走 base、只收活条目重建封口段。
class S88VectorReclaimEngines : public ::testing::TestWithParam<VectorEngine> {};

TEST_P(S88VectorReclaimEngines, DeadEntriesDroppedBySameCheckpoint) {
    const auto engine = GetParam();
    const auto dir = fresh_dir(engine == VectorEngine::kIvfRq ? "ivf" : "dann");
    auto c = open_vec(dir, engine);
    ASSERT_TRUE(c);
    build_dead44(*c);
    auto s0 = c->vector_stats();
    ASSERT_TRUE(s0) << s0.error().detail;
    EXPECT_EQ(s0->engine, engine);
    EXPECT_EQ(s0->total_nodes, kTotalNodes);
    EXPECT_EQ(s0->live_nodes, kLiveNodes);
    EXPECT_EQ(s0->bytes, prefix_bytes(dir, prefix_of(engine)));
    const auto before = topk_sets(*c);
    expect_self_hits(*c, "before");

    auto r = c->compact();
    ASSERT_TRUE(r) << r.error().detail;
    EXPECT_EQ(r->files_merged, 0u);
    EXPECT_EQ(r->vector_rebuild, CompactReport::VectorRebuild::kRatio);
    EXPECT_EQ(r->vector_nodes_dropped, kDeadNodes);
    EXPECT_EQ(r->vector_nodes_after, kLiveNodes);
    EXPECT_EQ(r->vector_live_after, kLiveNodes);
    auto s1 = c->vector_stats();
    ASSERT_TRUE(s1);
    EXPECT_EQ(s1->total_nodes, kLiveNodes);
    EXPECT_EQ(s1->bytes, prefix_bytes(dir, prefix_of(engine)));
    EXPECT_EQ(topk_sets(*c), before);
    expect_self_hits(*c, "after");
    c->close();
    c = open_vec(dir, engine);
    ASSERT_TRUE(c);
    auto s2 = c->vector_stats();
    ASSERT_TRUE(s2);
    EXPECT_EQ(s2->total_nodes, kLiveNodes);
    EXPECT_EQ(topk_sets(*c), before);
    expect_self_hits(*c, "reopen");
    c->close();
}

INSTANTIATE_TEST_SUITE_P(Engines, S88VectorReclaimEngines,
                         ::testing::Values(VectorEngine::kIvfRq, VectorEngine::kDiskann),
                         [](const auto& param_info) {
                             return param_info.param == VectorEngine::kIvfRq ? std::string("Ivf")
                                                                       : std::string("Diskann");
                         });

TEST(S88VectorReclaim, VectorStatsErrorKinds) {
    // 纯 KV ⇒ kNoIndex。
    {
        const auto dir = fresh_dir("kv");
        CaskOptions o;
        o.read_write = true;
        auto c = Cask::open(dir.string(), o, &test_registry());
        ASSERT_TRUE(c);
        auto s = (*c)->vector_stats();
        ASSERT_FALSE(s);
        EXPECT_EQ(s.error().kind, CaskError::kNoIndex);
        auto r = (*c)->compact();
        ASSERT_TRUE(r);
        EXPECT_EQ(r->vector_rebuild, CompactReport::VectorRebuild::kNone);
        EXPECT_EQ(r->vector_nodes_before, 0u);
        (*c)->close();
        auto cl = (*c)->vector_stats();
        ASSERT_FALSE(cl);
        EXPECT_EQ(cl.error().kind, CaskError::kClosed);
    }
    // 检索库没配向量 ⇒ kInvalidOption；compact 的向量字段全零。
    {
        const auto dir = fresh_dir("novec");
        CaskOptions o;
        o.read_write = true;
        o.enable_search = true;
        SearchLayerConfig cfg;
        cfg.analyzer_config.type = AnalyzerType::Whitespace;
        o.search_config = cfg;
        auto c = Cask::open(dir.string(), o, &test_registry());
        ASSERT_TRUE(c);
        DocInput d;
        d.text = bytes("hello world");
        ASSERT_TRUE((*c)->put_doc(bytes("a"), d));
        auto s = (*c)->vector_stats();
        ASSERT_FALSE(s);
        EXPECT_EQ(s.error().kind, CaskError::kInvalidOption);
        auto r = (*c)->compact();
        ASSERT_TRUE(r) << r.error().detail;
        EXPECT_EQ(r->vector_rebuild, CompactReport::VectorRebuild::kNone);
        EXPECT_EQ(r->vector_bytes_after, 0u);
        (*c)->close();
    }
    // 只读句柄可用，数与写句柄关库前一致。
    {
        const auto dir = fresh_dir("ro");
        auto c = open_vec(dir);
        ASSERT_TRUE(c);
        build_dead44(*c);
        c->close();
        auto ro = open_vec(dir, VectorEngine::kHnsw, /*read_write=*/false);
        ASSERT_TRUE(ro);
        auto s = ro->vector_stats();
        ASSERT_TRUE(s) << s.error().detail;
        EXPECT_EQ(s->total_nodes, kTotalNodes);
        EXPECT_EQ(s->live_nodes, kLiveNodes);
        EXPECT_GT(s->bytes, 0u);
        ro->close();
    }
}

// compact（阈值 0：有死就重建）与并发写者（覆盖写 / 删）、并发向量查询同时跑（TSan 覆盖换图的并发面）。
TEST(S88VectorReclaim, ConcurrentWithWritersAndVectorQueries) {
    const auto dir = fresh_dir("conc");
    auto c = open_vec(dir, VectorEngine::kHnsw, true, /*policy_off=*/false, 32 * 1024, kConcDim);
    ASSERT_TRUE(c);
    constexpr int kWriters = 2;
    constexpr int kKeysPerWriter = 30;
    constexpr int kOpsPerWriter = 1500;
    constexpr int kMinCompacts = 4;
    constexpr int kMaxOpsPerWriter = 150000;
    std::atomic<int> compacts{0};
    std::vector<std::vector<int>> final_rev(kWriters, std::vector<int>(kKeysPerWriter, -2));
    std::atomic<int> writers_done{0};
    std::atomic<bool> failed{false};
    const auto kname = [](int w, int k) { return "w" + std::to_string(w) + "k" + std::to_string(k); };
    const auto kid = [](int w, int k) { return 10000 + w * 1000 + k; };

    std::vector<std::thread> ts;
    for (int w = 0; w < kWriters; ++w) {
        ts.emplace_back([&, w] {
            std::uint32_t rng = 777u + static_cast<std::uint32_t>(w);
            for (int op = 0;
                 op < kOpsPerWriter || (compacts.load() < kMinCompacts && op < kMaxOpsPerWriter);
                 ++op) {
                rng = rng * 1664525u + 1013904223u;
                const int k = static_cast<int>((rng >> 8) % kKeysPerWriter);
                const std::string key = kname(w, k);
                if ((rng >> 20) % 8 == 0) {
                    auto rr = c->remove(bytes(key));
                    if (!rr && rr.error().kind != CaskError::kNotFound) failed = true;
                    final_rev[static_cast<std::size_t>(w)][static_cast<std::size_t>(k)] = -1;
                } else {
                    DocInput d;
                    const auto v = vec_of(kid(w, k), op, kConcDim);
                    d.text = bytes("common");
                    d.vector = v;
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
                auto r = c->search_vector(vec_of(5000 + q * 100 + (i % 50), 0, kConcDim), 10, 0);
                if (!r) failed = true;
                if (i % 16 == 0 && !c->vector_stats()) failed = true;
                ++i;
            }
        });
    }
    std::uint64_t rebuilt = 0, dropped = 0;
    while (writers_done.load() < kWriters) {
        CompactOptions o;
        o.vector_dead_ratio = 0.0;
        if (compacts.load() % 3 == 2) o.files = CompactOptions::FileSelection::kAll;
        auto r = c->compact(o);
        if (!r) {  // ⛔ ASSERT：线程还在跑
            ADD_FAILURE() << "compact: " << r.error().detail;
            compacts.store(kMinCompacts);
            break;
        }
        compacts.fetch_add(1);
        if (r->vector_rebuild != CompactReport::VectorRebuild::kNone) ++rebuilt;
        dropped += r->vector_nodes_dropped;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    for (auto& t : ts) t.join();
    ASSERT_FALSE(failed.load());
    EXPECT_GE(compacts.load(), kMinCompacts);
    EXPECT_GT(rebuilt, 0u);
    std::printf("[ S88 ] vector concurrent: %d compacts, %llu rebuilds, %llu dead nodes dropped\n",
                compacts.load(), static_cast<unsigned long long>(rebuilt),
                static_cast<unsigned long long>(dropped));

    std::uint64_t live = 0;
    auto verify = [&](Cask& cc, const char* phase) {
        cc.flush_index();
        live = 0;
        for (int w = 0; w < kWriters; ++w) {
            for (int k = 0; k < kKeysPerWriter; ++k) {
                const int rev = final_rev[static_cast<std::size_t>(w)][static_cast<std::size_t>(k)];
                if (rev == -2) continue;
                const std::string key = kname(w, k);
                if (rev == -1) {
                    EXPECT_FALSE(cc.get(bytes(key))) << phase << " " << key;
                    continue;
                }
                ++live;
                auto h = cc.search_vector(vec_of(kid(w, k), rev, kConcDim), 1, 2000);
                ASSERT_TRUE(h) << h.error().detail;
                ASSERT_EQ(h->hits.size(), 1u) << phase << " " << key;
                EXPECT_EQ(h->hits[0].key, key) << phase << " 最终版本向量检索不到 " << key;
            }
        }
        auto s = cc.vector_stats();
        ASSERT_TRUE(s);
        EXPECT_EQ(s->live_nodes, live) << phase;
    };
    verify(*c, "after-concurrency");
    CompactOptions zero;
    zero.vector_dead_ratio = 0.0;
    auto r = c->compact(zero);
    ASSERT_TRUE(r) << r.error().detail;
    {
        auto s = c->vector_stats();
        ASSERT_TRUE(s);
        EXPECT_EQ(s->total_nodes, s->live_nodes) << "静止后阈值 0 的 compact 应清光死节点";
        EXPECT_EQ(s->total_nodes, live);
    }
    verify(*c, "after-final-compact");
    c->close();
    c = open_vec(dir, VectorEngine::kHnsw, true, false, 32 * 1024, kConcDim);
    ASSERT_TRUE(c);
    verify(*c, "after-reopen");
    c->close();
}

}  // namespace
