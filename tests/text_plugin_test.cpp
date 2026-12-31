// TextPlugin 插件级测试（S18-11）：覆盖 S18 新表面——flush/open 自治、
// replay 路由、base/delta 决策。查询语义的全量覆盖仍由 search_layer_test
// （经 shim）与 Cask 集成测试承担。
#include <gtest/gtest.h>

#include <atomic>
#include <filesystem>
#include <map>
#include <string>

#include "bitcask/index.hpp"
#include "bitcask/text_plugin.hpp"

using namespace bitcask;
namespace fs = std::filesystem;

namespace {

text::TextPluginConfig make_cfg() {
    text::TextPluginConfig c;
    c.analyzer_config = text::AnalyzerConfig{};
    c.bm25_params = bm25::Bm25Params{1.2F, 0.75F};
    return c;
}

void host_put_row(index::Index& idx, const std::string& key,
                  std::uint64_t ord) {
    idx.put_doc(key, ord,
                index::DocSlot{index::DocLoc{.offset   = ord * 100,
                                             .file_id  = 1,
                                             .total_sz = 50},
                               static_cast<std::uint32_t>(1000 + ord), 0});
}

}  // namespace

// flush（base）→ 新插件按链状态提示 open → watermark 续接 + 查询命中。
TEST(TextPlugin, FlushOpenRoundTrip) {
    const fs::path dir = fs::temp_directory_path() / "bitcask_textplugin_rt";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string dir_s = dir.string();

    index::Index idx;
    text::TextPlugin a(make_cfg(), idx, idx, idx);
    ASSERT_TRUE(a.has_analyzer());
    plugin::OpenContext ctx;
    ctx.dir = dir_s;
    ASSERT_EQ(a.open(ctx), plugin::PluginStatus::kOk);
    EXPECT_EQ(a.watermark(), 0u);  // 新目录：降级自建

    for (std::uint64_t ord = 0; ord < 3; ++ord) {
        const std::string key = "k" + std::to_string(ord);
        host_put_row(idx, key, ord);  // 宿主先落 docmap 行（S16-2 同构）
        a.apply_text(key, ord, "hello world " + std::to_string(ord));
    }
    plugin::FlushRequest req;
    req.watermark = 3;
    auto fr = a.flush(req);  // open 降级 → rebase 置位 → 首次 flush 恒 base
    ASSERT_EQ(fr.status, plugin::PluginStatus::kOk);
    EXPECT_EQ(fr.covered_ord, 3u);
    EXPECT_TRUE(fs::exists(dir / "bm25.ckpt"));

    // 新插件（新 docmap——宿主职责重建行，查询翻译需要）。
    const auto st = a.chain_state();
    index::Index idx2;
    for (std::uint64_t ord = 0; ord < 3; ++ord) {
        host_put_row(idx2, "k" + std::to_string(ord), ord);
    }
    text::TextPlugin b(make_cfg(), idx2, idx2, idx2);
    plugin::OpenContext c2;
    c2.dir = dir_s;
    c2.committed_base_watermark = st.base_gen;
    c2.committed_chain_watermark = st.chain_wm;
    c2.committed_chain_seq = st.next_seq - 1;
    ASSERT_EQ(b.open(c2), plugin::PluginStatus::kOk);
    EXPECT_EQ(b.watermark(), 3u);
    auto r = b.search_text("hello", 10);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->size(), 3u);
    fs::remove_all(dir);
}

// 恢复全量重放后可能形成「旧封口段全死 + 新 building 全活」视图。
// v2 段的 BM25 全局统计是封口快照；全死段若仍进入查询视图，会把死文档的
// N/sum_dl/df 再次注入聚合，导致同文档同查询分数漂移。回归锁定：
// 重放前后命中键、顺序与 BM25 分数必须一致。
TEST(TextPlugin, RecoveryReplayFullyDeadSegmentKeepsScoresStable) {
    const fs::path dir = fs::temp_directory_path() /
                         "bitcask_textplugin_replay_dead_scores";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string dir_s = dir.string();

    constexpr std::size_t N = 5;
    text::TextPlugin::ChainState st{};
    {
        index::Index idx;
        text::TextPlugin a(make_cfg(), idx, idx, idx);
        plugin::OpenContext ctx;
        ctx.dir = dir_s;
        ASSERT_EQ(a.open(ctx), plugin::PluginStatus::kOk);
        for (std::uint64_t ord = 0; ord < N; ++ord) {
            const std::string key = "k" + std::to_string(ord);
            host_put_row(idx, key, ord);
            a.apply_text(key, ord, "shared term " + std::to_string(ord));
        }
        plugin::FlushRequest req;
        req.watermark = N;
        auto fr = a.flush(req);
        ASSERT_EQ(fr.status, plugin::PluginStatus::kOk);
        st = a.chain_state();
    }

    index::Index idx2;
    for (std::uint64_t ord = 0; ord < N; ++ord) {
        host_put_row(idx2, "k" + std::to_string(ord), ord);
    }
    text::TextPlugin b(make_cfg(), idx2, idx2, idx2);
    plugin::OpenContext c2;
    c2.dir = dir_s;
    c2.committed_base_watermark = st.base_gen;
    c2.committed_chain_watermark = st.chain_wm;
    c2.committed_chain_seq = st.next_seq - 1;
    ASSERT_EQ(b.open(c2), plugin::PluginStatus::kOk);

    auto baseline = b.search_text("shared", 10);
    ASSERT_TRUE(baseline.has_value());
    ASSERT_EQ(baseline->size(), N);

    // S45-2：同 (key, ord) 重放是幂等 no-op（LSN 守卫 ≥）——旧段保持全活、
    // building_ 不新增任何行。
    for (std::uint64_t ord = 0; ord < N; ++ord) {
        const std::string key = "k" + std::to_string(ord);
        b.apply_text(key, ord, "shared term " + std::to_string(ord));
    }
    const auto* sset = b.segment_set();
    ASSERT_NE(sset, nullptr);
    ASSERT_EQ(sset->segment_count(), 1u);
    ASSERT_NE(sset->segment(0), nullptr);
    EXPECT_EQ(sset->segment(0)->live_doc_count(), N);
    const auto* bld = b.building_segment();
    ASSERT_NE(bld, nullptr);
    EXPECT_EQ(bld->doc_count(), 0u) << "同版本重放不得重建文档";

    // 原回归意图（7.0.3）：「旧封口段全死 + 新 building 全活」视图下分数
    // 不漂移。改用**更新版本**同文本覆盖写构造该视图（同 LSN 重放已不再
    // 产生它）：全死段不得把死文档统计注入聚合。
    for (std::uint64_t ord = 0; ord < N; ++ord) {
        const std::string key = "k" + std::to_string(ord);
        host_put_row(idx2, key, ord + N);
        b.apply_text(key, ord + N, "shared term " + std::to_string(ord));
    }
    EXPECT_EQ(sset->segment(0)->live_doc_count(), 0u);
    EXPECT_EQ(b.building_segment()->live_doc_count(), N);

    auto replayed = b.search_text("shared", 10);
    ASSERT_TRUE(replayed.has_value());
    ASSERT_EQ(replayed->size(), baseline->size());
    for (std::size_t i = 0; i < baseline->size(); ++i) {
        EXPECT_EQ((*replayed)[i].key, (*baseline)[i].key);
        EXPECT_EQ((*replayed)[i].ord, (*baseline)[i].ord + N);
        EXPECT_DOUBLE_EQ((*replayed)[i].score, (*baseline)[i].score);
    }

    fs::remove_all(dir);
}

// S18-8：replay 路由——单文本活写 prepare 返回 nullptr（reducer 内分析），
// 重放批则走 prepare 并行分析（kDefaultField 包装），on_put 消费产物。
TEST(TextPlugin, ReplayPrepareRouting) {
    index::Index idx;
    text::TextPlugin p(make_cfg(), idx, idx, idx);
    ASSERT_TRUE(p.has_analyzer());

    plugin::DocView dv;
    dv.text = "hello replay";
    plugin::PutEvent live;
    live.ord = 0;
    live.key = "k0";
    live.doc = &dv;
    live.loc = plugin::RecordLoc{1, 0, 50};
    live.tstamp = 1000;
    EXPECT_EQ(p.prepare(live), nullptr);  // 活写单文本：reducer 内分析

    plugin::PutEvent rep = live;
    rep.replay = true;
    auto prep = p.prepare(rep);
    ASSERT_NE(prep, nullptr);  // 重放批：prepare 并行分析

    host_put_row(idx, "k0", 0);
    p.on_put(rep, std::move(prep));
    auto r = p.search_text("replay", 10);
    ASSERT_TRUE(r.has_value());
    ASSERT_EQ(r->size(), 1u);
    EXPECT_EQ((*r)[0].key, "k0");
}

// S27-3 Slice C：FlushDeltaThenForcedBase + OrphanDeltaNotReplayedWhenChainSeqZero
// 退役——delta 链已删除，相关测试不再适用。

// ===========================================================================
// S27-3 Slice B1：Building 段镜像（fields_ 权威 / building_ 影子）单元测试。
// 验证 apply_* 同时写 fields_ + building_、flush 触发段封口、on_delete 段级
// 删除双路径（in_building / in_segment_set）。零行为变化：B1 阶段查询仍走
// fields_，building_ 是为 B2 切换查询路径预埋的影子。
// ===========================================================================

// 镜像一致性：apply_job 多字段后，fields_（权威）与 building_（影子）的
// doc_count / df / live_doc_count 一致。
TEST(TextPlugin, BuildingMirrorApplyJobConsistent) {
    const fs::path dir = fs::temp_directory_path() / "bitcask_textplugin_b1_mirror";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string dir_s = dir.string();

    index::Index idx;
    text::TextPlugin p(make_cfg(), idx, idx, idx);
    plugin::OpenContext ctx;
    ctx.dir = dir_s;
    ASSERT_EQ(p.open(ctx), plugin::PluginStatus::kOk);

    constexpr std::size_t N = 5;
    for (std::uint64_t ord = 0; ord < N; ++ord) {
        const std::string key = "k" + std::to_string(ord);
        host_put_row(idx, key, ord);
        // owning 字符串保活 —— `"x" + std::to_string(ord)` 是 prvalue 临时,
        // 借给 string_view 后立即析构 → UAF(TSan 下暴露为乱码 token)。
        const std::string title_str = "alpha " + std::to_string(ord);
        const std::string body_str = "beta gamma " + std::to_string(ord);
        const std::pair<std::string_view, std::string_view> fields[] = {
            {"title", title_str},
            {"body",  body_str},
        };
        auto job = p.map_analyze(key, ord, fields,
                                 /*file_id=*/1, /*offset=*/ord * 100,
                                 /*total_sz=*/50, /*tstamp=*/1000);
        p.apply_job(job);
    }

    const auto* bld = p.building_segment();
    const auto* sset = p.segment_set();
    ASSERT_NE(bld, nullptr);
    ASSERT_NE(sset, nullptr);

    EXPECT_EQ(bld->doc_count(), N);
    EXPECT_EQ(bld->live_doc_count(), N);

    // 默认字段 df：title "alpha" + body "beta"/"gamma" 都走 catch-all 进入
    // 默认字段 → df == N。注：SealedSegment 的默认字段在 inv_（非 fields_ map），
    // 用 inverted() 取。Ngram 在 min_n=2/max_n=3/min_token_length=1 下对 4-5 字符
    // 拉丁词稳定 emit 为整词（Slice A 测试已验证）。
    const auto& bld_default = bld->inverted();
    EXPECT_EQ(bld_default.doc_freq("alpha"), N)
        << "building_ 影子：'alpha' df == N（catch-all 合并入默认字段）";
    EXPECT_EQ(bld_default.doc_freq("beta"), N)
        << "building_ 影子：'beta' df == N（body 经 catch-all 合并入默认字段）";
    EXPECT_EQ(bld_default.doc_freq("gamma"), N)
        << "building_ 影子：'gamma' df == N（body 经 catch-all 合并入默认字段）";

    // 未触发 flush → 段集仍空。
    EXPECT_EQ(sset->segment_count(), 0u);

    fs::remove_all(dir);
}

// Flush：apply_job → flush_building_now() → building_ 空、segment_set_ 1 段。
TEST(TextPlugin, FlushBuildingToSegmentSet) {
    const fs::path dir = fs::temp_directory_path() / "bitcask_textplugin_b1_flush";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string dir_s = dir.string();

    index::Index idx;
    text::TextPlugin p(make_cfg(), idx, idx, idx);
    plugin::OpenContext ctx;
    ctx.dir = dir_s;
    ASSERT_EQ(p.open(ctx), plugin::PluginStatus::kOk);

    constexpr std::size_t N = 3;
    for (std::uint64_t ord = 0; ord < N; ++ord) {
        const std::string key = "k" + std::to_string(ord);
        host_put_row(idx, key, ord);
        const std::pair<std::string_view, std::string_view> fields[] = {
            {"title", "alpha"},
            {"body",  "beta gamma"},
        };
        auto job = p.map_analyze(key, ord, fields, 1, ord * 100, 50, 1000);
        p.apply_job(job);
    }

    // 显式触发 flush（不依赖 64K 阈值）。
    p.flush_building_now();

    EXPECT_EQ(p.building_segment()->doc_count(), 0u);
    const auto* sset = p.segment_set();
    ASSERT_NE(sset, nullptr);
    ASSERT_EQ(sset->segment_count(), 1u);

    const auto* seg = sset->segment(0);
    ASSERT_NE(seg, nullptr);
    EXPECT_EQ(seg->doc_count(), N);
    EXPECT_EQ(seg->live_doc_count(), N);

    fs::remove_all(dir);
}

// on_delete（building_ 内删除）：docid 在 building_ → mark_dead 翻位。
TEST(TextPlugin, OnDeleteFromBuilding) {
    const fs::path dir = fs::temp_directory_path() / "bitcask_textplugin_b1_del_bld";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string dir_s = dir.string();

    index::Index idx;
    text::TextPlugin p(make_cfg(), idx, idx, idx);
    plugin::OpenContext ctx;
    ctx.dir = dir_s;
    ASSERT_EQ(p.open(ctx), plugin::PluginStatus::kOk);

    constexpr std::size_t N = 4;
    for (std::uint64_t ord = 0; ord < N; ++ord) {
        const std::string key = "k" + std::to_string(ord);
        host_put_row(idx, key, ord);
        const std::string title_str = "alpha " + std::to_string(ord);  // owning 保活
        const std::pair<std::string_view, std::string_view> fields[] = {
            {"title", title_str},
            {"body",  "beta"},
        };
        auto job = p.map_analyze(key, ord, fields, 1, ord * 100, 50, 1000);
        p.apply_job(job);
    }

    const auto* bld = p.building_segment();
    ASSERT_NE(bld, nullptr);
    EXPECT_EQ(bld->doc_count(), N);
    EXPECT_EQ(bld->live_doc_count(), N);

    // 删第 2 篇（ord=1 → building_ 段内 docid=1）。
    p.on_delete("k1", /*tomb_ord=*/100, /*prior_ord=*/1);

    EXPECT_FALSE(bld->is_live(1)) << "OnDelete 应翻 live_[1]=0";
    EXPECT_TRUE(bld->is_live(0));
    EXPECT_TRUE(bld->is_live(2));
    EXPECT_TRUE(bld->is_live(3));
    EXPECT_EQ(bld->live_doc_count(), N - 1);

    EXPECT_EQ(p.segment_set()->segment_count(), 0u)
        << "building_ 内删除不触发 flush";

    fs::remove_all(dir);
}

// on_delete（segment_set_ 内删除）：flush 后删 → 走 segment_set_->segment 路径。
TEST(TextPlugin, OnDeleteFromSegmentSet) {
    const fs::path dir = fs::temp_directory_path() / "bitcask_textplugin_b1_del_seg";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string dir_s = dir.string();

    index::Index idx;
    text::TextPlugin p(make_cfg(), idx, idx, idx);
    plugin::OpenContext ctx;
    ctx.dir = dir_s;
    ASSERT_EQ(p.open(ctx), plugin::PluginStatus::kOk);

    constexpr std::size_t N = 3;
    for (std::uint64_t ord = 0; ord < N; ++ord) {
        const std::string key = "k" + std::to_string(ord);
        host_put_row(idx, key, ord);
        const std::string title_str = "alpha " + std::to_string(ord);  // owning 保活
        const std::pair<std::string_view, std::string_view> fields[] = {
            {"title", title_str},
        };
        auto job = p.map_analyze(key, ord, fields, 1, ord * 100, 50, 1000);
        p.apply_job(job);
    }
    EXPECT_EQ(p.building_segment()->doc_count(), N);

    p.flush_building_now();

    const auto* sset = p.segment_set();
    ASSERT_NE(sset, nullptr);
    ASSERT_EQ(sset->segment_count(), 1u);
    const auto* seg = sset->segment(0);
    ASSERT_NE(seg, nullptr);
    EXPECT_EQ(seg->doc_count(), N);
    EXPECT_EQ(seg->live_doc_count(), N);

    // 删第 2 篇（ord=1 → 已封口段内 docid=1）。
    p.on_delete("k1", /*tomb_ord=*/100, /*prior_ord=*/1);

    EXPECT_FALSE(seg->is_live(1)) << "段级删除应翻 live_[1]=0";
    EXPECT_TRUE(seg->is_live(0));
    EXPECT_TRUE(seg->is_live(2));
    EXPECT_EQ(seg->live_doc_count(), N - 1);

    EXPECT_EQ(p.building_segment()->doc_count(), 0u);
    EXPECT_EQ(p.building_segment()->live_doc_count(), 0u);

    fs::remove_all(dir);
}

// ---- S27-3 B2b 步骤 4:段集 recovery round-trip ----
// 覆盖三件事:① flush 先封口 building → kSegManifest 进 bm25.ckpt,新插件
// open 从**内嵌清单**开段集(单一 commit point 主路径);② 封口后、ckpt 前
// 的 mark_dead 经脏段重存持久化——reopen 无幽灵;③ key_to_location_ 从段集
// 重建——reopen 后对 ckpt 前文档的删除仍能段级定位。
TEST(TextPlugin, SegmentSetRecoveryRoundTrip) {
    const fs::path dir = fs::temp_directory_path() / "bitcask_textplugin_seg_rt";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string dir_s = dir.string();

    constexpr std::size_t N = 5;
    text::TextPlugin::ChainState st{};
    {
        index::Index idx;
        text::TextPlugin a(make_cfg(), idx, idx, idx);
        plugin::OpenContext ctx;
        ctx.dir = dir_s;
        ASSERT_EQ(a.open(ctx), plugin::PluginStatus::kOk);
        for (std::uint64_t ord = 0; ord < N; ++ord) {
            const std::string key = "k" + std::to_string(ord);
            host_put_row(idx, key, ord);
            a.apply_text(key, ord, "common word" + std::to_string(ord));
        }
        a.flush_building_now();  // 先封口:随后的删除走「封口段 mark_dead」路径
        ASSERT_EQ(a.segment_set()->segment_count(), 1u);
        // 封口后、checkpoint 前删除 k1——live_ 位只翻内存,依赖脏段重存持久化。
        a.on_delete("k1", /*tomb_ord=*/100, /*prior_ord=*/1);
        ASSERT_EQ(a.segment_set()->segment(0)->live_doc_count(), N - 1);

        plugin::FlushRequest req;
        req.watermark = N;
        auto fr = a.flush(req);
        ASSERT_EQ(fr.status, plugin::PluginStatus::kOk);
        st = a.chain_state();
    }

    // 抹掉过渡期 segments.manifest——强制走 bm25.ckpt 内嵌 kSegManifest 主路径。
    fs::remove(dir / "bm25_segments" / "segments.manifest");

    index::Index idx2;
    for (std::uint64_t ord = 0; ord < N; ++ord) {
        host_put_row(idx2, "k" + std::to_string(ord), ord);
    }
    text::TextPlugin b(make_cfg(), idx2, idx2, idx2);
    plugin::OpenContext c2;
    c2.dir = dir_s;
    c2.committed_base_watermark = st.base_gen;
    c2.committed_chain_watermark = st.chain_wm;
    c2.committed_chain_seq = st.next_seq - 1;
    ASSERT_EQ(b.open(c2), plugin::PluginStatus::kOk);

    // ① 段集从内嵌清单恢复。
    const auto* sset = b.segment_set();
    ASSERT_NE(sset, nullptr);
    ASSERT_EQ(sset->segment_count(), 1u);
    const auto* seg = sset->segment(0);
    ASSERT_NE(seg, nullptr);
    EXPECT_EQ(seg->doc_count(), N);
    // ② ckpt 前的删除已持久化(无幽灵)。
    EXPECT_EQ(seg->live_doc_count(), N - 1) << "封口后 ckpt 前的删除复活成幽灵";
    EXPECT_FALSE(seg->is_live(1));
    // 查询侧:k1 专属词不可命中,其余命中。
    auto r_dead = b.search_text("word1", 10);
    ASSERT_TRUE(r_dead.has_value());
    EXPECT_TRUE(r_dead->empty()) << "已删除文档不应命中";
    auto r_live = b.search_text("word2", 10);
    ASSERT_TRUE(r_live.has_value());
    EXPECT_EQ(r_live->size(), 1u);
    // ③ key_to_location_ 已重建:对 ckpt 前文档的删除能段级定位。
    b.on_delete("k2", /*tomb_ord=*/101, /*prior_ord=*/2);
    EXPECT_FALSE(seg->is_live(2)) << "reopen 后 mark_dead 落空(key 定位未重建)";
    EXPECT_EQ(seg->live_doc_count(), N - 2);

    fs::remove_all(dir);
}

// ---- S27-3 步骤 5:段生命周期 vs 查询并发(pin 机制定向压力)----
// 写者线程(模拟 reducer):apply → 周期性封口(flush_building_now)→ 删除
// 制造全死段 → compact 触发 drop;读者线程并发 search/explain。段封口切换、
// 列表增删、段对象析构全部与查询交叠——pin(shared_ptr 钉住)+ snapshot
// (列表锁)+ building 原子 shared_ptr 保证无 UAF/race(TSan/ASan 树跑本例)。
#include <thread>

TEST(TextPlugin, SegmentLifecycleVsQueryStress) {
    const fs::path dir =
        fs::temp_directory_path() / "bitcask_textplugin_seg_stress";
    fs::remove_all(dir);
    fs::create_directories(dir);

    index::Index idx;
    auto cfg = make_cfg();
    cfg.auto_compact_dead_ratio = 0.3;  // 开启:删除堆积触发段压实/drop
    text::TextPlugin p(cfg, idx, idx, idx);
    const std::string dir_s = dir.string();  // string_view 指向须存活
    plugin::OpenContext ctx;
    ctx.dir = dir_s;
    ASSERT_EQ(p.open(ctx), plugin::PluginStatus::kOk);

    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> anomalies{0};

    std::thread writer([&] {
        std::uint64_t ord = 0;
        int round = 0;
        while (!stop.load(std::memory_order_relaxed)) {
            // 一批文档 → 封口成段 → 全部删除(制造全死段) → 下一轮
            // compact(经 apply 内 maybe_auto_compact)可 drop 之。
            const int base = round * 8;
            for (int i = 0; i < 8; ++i) {
                const std::string key = "k" + std::to_string(base + i);
                host_put_row(idx, key, ord);
                p.apply_text(key, ord, "stress common word" + std::to_string(i));
                ++ord;
            }
            p.flush_building_now();
            for (int i = 0; i < 8; ++i) {
                p.on_delete("k" + std::to_string(base + i), ord + 100,
                            ord - 8 + static_cast<std::uint64_t>(i));
            }
            ++round;
        }
    });

    std::vector<std::thread> readers;
    for (int t = 0; t < 3; ++t) {
        readers.emplace_back([&] {
            while (!stop.load(std::memory_order_relaxed)) {
                auto r = p.search_text("common", 20);
                if (!r.has_value()) anomalies.fetch_add(1);
                (void)p.search_text("word3", 5);
                (void)p.explain("stress", "k1");
            }
        });
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    stop.store(true);
    writer.join();
    for (auto& r : readers) r.join();

    EXPECT_EQ(anomalies.load(), 0u);
    fs::remove_all(dir);
}

// ===========================================================================
// S27-4 P2:BuilderPool(B=1,串行等价)。on_put 路由派发 → builder 线程
// apply;drain() 补 read-your-writes;flush 前置 drain;LSN 守卫仲裁
// 在途 put vs 删除。
// ===========================================================================

// 基本可见性 + 覆盖 + 删除:全部经 on_put 事件路由(builder 派发),drain
// 后查询结果与内联模式逐点一致。
TEST(TextPlugin, BuilderModeVisibilityOverwriteDelete) {
    const fs::path dir = fs::temp_directory_path() / "bitcask_tp_builder_vis";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string dir_s = dir.string();

    index::Index idx;
    auto cfg = make_cfg();
    cfg.builder_threads = 1;
    text::TextPlugin p(cfg, idx, idx, idx);
    plugin::OpenContext ctx;
    ctx.dir = dir_s;
    ASSERT_EQ(p.open(ctx), plugin::PluginStatus::kOk);

    for (std::uint64_t ord = 0; ord < 3; ++ord) {
        const std::string key = "k" + std::to_string(ord);
        host_put_row(idx, key, ord);
        plugin::DocView dv;
        const std::string text = "hello world " + std::to_string(ord);
        dv.text = text;
        plugin::PutEvent e;
        e.ord = ord;
        e.key = key;
        e.doc = &dv;
        e.loc = plugin::RecordLoc{1, ord * 100, 50};
        e.tstamp = static_cast<std::uint32_t>(1000 + ord);
        p.on_put(e, nullptr);  // 单文本活写:prep 为空 → raw 路径派发
    }
    p.drain();
    {
        auto r = p.search_text("hello", 10);
        ASSERT_TRUE(r.has_value());
        EXPECT_EQ(r->size(), 3u);
    }

    // 覆盖 k1(ord=3):旧版本 mark_dead,新词可查、旧独有词消失。
    {
        host_put_row(idx, "k1", 3);
        plugin::DocView dv;
        dv.text = "banana split";
        plugin::PutEvent e;
        e.ord = 3;
        e.key = "k1";
        e.doc = &dv;
        e.loc = plugin::RecordLoc{1, 300, 50};
        e.tstamp = 2000;
        p.on_put(e, nullptr);
        p.drain();
        auto rb = p.search_text("banana", 10);
        ASSERT_TRUE(rb.has_value());
        ASSERT_EQ(rb->size(), 1u);
        EXPECT_EQ((*rb)[0].key, "k1");
        auto rh = p.search_text("hello", 10);
        ASSERT_TRUE(rh.has_value());
        EXPECT_EQ(rh->size(), 2u);  // k0/k2
    }

    // 删除 vs 在途 put(LSN 守卫):k9 的 put(ord=9)入队后立刻删(tomb=10,
    // reducer 内联)——无论 apply 先后,墓碑 ord 胜出,drain 后不可见。
    {
        host_put_row(idx, "k9", 9);
        plugin::DocView dv;
        dv.text = "zebra quark";
        plugin::PutEvent e;
        e.ord = 9;
        e.key = "k9";
        e.doc = &dv;
        e.loc = plugin::RecordLoc{1, 900, 50};
        e.tstamp = 3000;
        p.on_put(e, nullptr);
        p.on_delete("k9", /*tomb_ord=*/10, /*prior_ord=*/9);
        p.drain();
        auto r = p.search_text("zebra", 10);
        ASSERT_TRUE(r.has_value());
        EXPECT_TRUE(r->empty());
    }
    ASSERT_EQ(p.close(), plugin::PluginStatus::kOk);
    fs::remove_all(dir);
}

// 多字段 job 路径:prepare(map 阶段分析)产物经 on_put 派发 builder,
// search_fields 命中。
TEST(TextPlugin, BuilderModeMultiFieldJobDispatch) {
    const fs::path dir = fs::temp_directory_path() / "bitcask_tp_builder_mf";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string dir_s = dir.string();

    index::Index idx;
    auto cfg = make_cfg();
    cfg.builder_threads = 1;
    text::TextPlugin p(cfg, idx, idx, idx);
    plugin::OpenContext ctx;
    ctx.dir = dir_s;
    ASSERT_EQ(p.open(ctx), plugin::PluginStatus::kOk);

    const std::vector<plugin::FieldKV> fields = {{"title", "quantum leap"},
                                                 {"body", "engine room"}};
    plugin::DocView dv;
    dv.fields = fields;
    plugin::PutEvent e;
    e.ord = 0;
    e.key = "doc0";
    e.doc = &dv;
    e.loc = plugin::RecordLoc{1, 0, 80};
    e.tstamp = 1000;
    auto prep = p.prepare(e);
    ASSERT_NE(prep, nullptr);
    host_put_row(idx, "doc0", 0);
    p.on_put(e, std::move(prep));
    p.drain();

    auto rt = p.search_fields("title:quantum", 10);
    ASSERT_TRUE(rt.has_value());
    ASSERT_EQ(rt->size(), 1u);
    EXPECT_EQ((*rt)[0].key, "doc0");
    auto rc = p.search_text("engine", 10);  // catch-all 合并
    ASSERT_TRUE(rc.has_value());
    EXPECT_EQ(rc->size(), 1u);
    ASSERT_EQ(p.close(), plugin::PluginStatus::kOk);
    fs::remove_all(dir);
}

// flush 前置 drain(在途 job 计入 ckpt)+ 跨模式重开:B=1 写入 → flush →
// B=0 重开查询命中(段格式与模式无关)。
TEST(TextPlugin, BuilderModeFlushRoundTrip) {
    const fs::path dir = fs::temp_directory_path() / "bitcask_tp_builder_rt";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string dir_s = dir.string();

    index::Index idx;
    auto cfg = make_cfg();
    cfg.builder_threads = 1;
    text::TextPlugin a(cfg, idx, idx, idx);
    plugin::OpenContext ctx;
    ctx.dir = dir_s;
    ASSERT_EQ(a.open(ctx), plugin::PluginStatus::kOk);

    for (std::uint64_t ord = 0; ord < 5; ++ord) {
        const std::string key = "k" + std::to_string(ord);
        host_put_row(idx, key, ord);
        plugin::DocView dv;
        const std::string text = "gamma ray " + std::to_string(ord);
        dv.text = text;
        plugin::PutEvent e;
        e.ord = ord;
        e.key = key;
        e.doc = &dv;
        e.loc = plugin::RecordLoc{1, ord * 100, 50};
        e.tstamp = static_cast<std::uint32_t>(1000 + ord);
        a.on_put(e, nullptr);
    }
    // 不显式 drain——flush 自身必须先排干(否则 covered_ord 撒谎)。
    plugin::FlushRequest req;
    req.watermark = 5;
    auto fr = a.flush(req);
    ASSERT_EQ(fr.status, plugin::PluginStatus::kOk);
    EXPECT_EQ(fr.covered_ord, 5u);
    const auto st = a.chain_state();
    ASSERT_EQ(a.close(), plugin::PluginStatus::kOk);

    index::Index idx2;
    for (std::uint64_t ord = 0; ord < 5; ++ord) {
        host_put_row(idx2, "k" + std::to_string(ord), ord);
    }
    text::TextPlugin b(make_cfg(), idx2, idx2, idx2);  // B=0 内联模式重开
    plugin::OpenContext c2;
    c2.dir = dir_s;
    c2.committed_base_watermark = st.base_gen;
    c2.committed_chain_watermark = st.chain_wm;
    c2.committed_chain_seq = st.next_seq - 1;
    ASSERT_EQ(b.open(c2), plugin::PluginStatus::kOk);
    EXPECT_EQ(b.watermark(), 5u);
    auto r = b.search_text("gamma", 10);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->size(), 5u);
    fs::remove_all(dir);
}

// 并发面:writer 经 on_put 持续派发(builder 线程 apply)+ 2 个查询线程
// 不 drain 直查(refresh 语义:结果可滞后,不可崩/不可见异常计数)。
TEST(TextPlugin, BuilderModeConcurrentQueryStress) {
    const fs::path dir = fs::temp_directory_path() / "bitcask_tp_builder_stress";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string dir_s = dir.string();

    index::Index idx;
    auto cfg = make_cfg();
    cfg.builder_threads = 1;
    text::TextPlugin p(cfg, idx, idx, idx);
    plugin::OpenContext ctx;
    ctx.dir = dir_s;
    ASSERT_EQ(p.open(ctx), plugin::PluginStatus::kOk);

    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> anomalies{0};
    std::vector<std::thread> readers;
    readers.reserve(2);
    for (int t = 0; t < 2; ++t) {
        readers.emplace_back([&] {
            while (!stop.load(std::memory_order_relaxed)) {
                auto r = p.search_text("stress", 5);
                if (!r.has_value()) anomalies.fetch_add(1);
            }
        });
    }
    constexpr std::uint64_t kDocs = 2000;
    for (std::uint64_t ord = 0; ord < kDocs; ++ord) {
        const std::string key = "s" + std::to_string(ord);
        host_put_row(idx, key, ord);
        plugin::DocView dv;
        const std::string text = "stress doc " + std::to_string(ord);
        dv.text = text;
        plugin::PutEvent e;
        e.ord = ord;
        e.key = key;
        e.doc = &dv;
        e.loc = plugin::RecordLoc{1, ord * 100, 50};
        e.tstamp = static_cast<std::uint32_t>(1000 + ord);
        p.on_put(e, nullptr);
        if (ord % 7 == 0) {  // 混入删除(reducer 内联,LSN 守卫仲裁)
            p.on_delete(key, ord + kDocs, ord);
        }
    }
    p.drain();
    stop.store(true);
    for (auto& r : readers) r.join();
    EXPECT_EQ(anomalies.load(), 0u);

    auto r = p.search_text("stress", static_cast<std::size_t>(kDocs));
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->size(), kDocs - (kDocs + 6) / 7);  // 删除的 ord%7==0 不可见
    ASSERT_EQ(p.close(), plugin::PluginStatus::kOk);
    fs::remove_all(dir);
}

// ===========================================================================
// S27-4 P3:B>1(每 builder 一个 building 段)。round-robin 使同 key 各版本
// 落不同 builder/段,乱序 apply 由 LSN 守卫仲裁;查询归并 [段集 + B 个
// building];ckpt 封口全部 builder 段。
// ===========================================================================

// 跨 builder 覆盖链:同 key 20 个版本轮转落 2 个 builder,drain 后恰好
// 最新版本可见(旧版本无论 apply 先后均被 mark_dead / 守卫跳过)。
TEST(TextPlugin, BuilderModeB2CrossBuilderOverwriteChain) {
    const fs::path dir = fs::temp_directory_path() / "bitcask_tp_b2_chain";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string dir_s = dir.string();

    index::Index idx;
    auto cfg = make_cfg();
    cfg.builder_threads = 2;
    text::TextPlugin p(cfg, idx, idx, idx);
    plugin::OpenContext ctx;
    ctx.dir = dir_s;
    ASSERT_EQ(p.open(ctx), plugin::PluginStatus::kOk);

    constexpr std::uint64_t kVersions = 20;
    for (std::uint64_t ord = 0; ord < kVersions; ++ord) {
        host_put_row(idx, "hotkey", ord);
        plugin::DocView dv;
        const std::string text = "version v" + std::to_string(ord) + " common";
        dv.text = text;
        plugin::PutEvent e;
        e.ord = ord;
        e.key = "hotkey";
        e.doc = &dv;
        e.loc = plugin::RecordLoc{1, ord * 100, 50};
        e.tstamp = static_cast<std::uint32_t>(1000 + ord);
        p.on_put(e, nullptr);
    }
    p.drain();

    // 最新版本词可见,且 common 词只 1 hit(旧 19 版全死)。
    auto rl = p.search_text("v" + std::to_string(kVersions - 1), 10);
    ASSERT_TRUE(rl.has_value());
    ASSERT_EQ(rl->size(), 1u);
    EXPECT_EQ((*rl)[0].key, "hotkey");
    EXPECT_EQ((*rl)[0].ord, kVersions - 1);
    auto rc = p.search_text("common", 10);
    ASSERT_TRUE(rc.has_value());
    ASSERT_EQ(rc->size(), 1u);
    EXPECT_EQ((*rc)[0].ord, kVersions - 1);
    // 旧版本词不可见。
    auto ro = p.search_text("v0", 10);
    ASSERT_TRUE(ro.has_value());
    EXPECT_TRUE(ro->empty());
    ASSERT_EQ(p.close(), plugin::PluginStatus::kOk);
    fs::remove_all(dir);
}

// B=2 flush round-trip:ckpt 封口**两个** builder 段 → 重开(B=0)全量可见。
TEST(TextPlugin, BuilderModeB2FlushSealsAllBuilders) {
    const fs::path dir = fs::temp_directory_path() / "bitcask_tp_b2_rt";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string dir_s = dir.string();

    index::Index idx;
    auto cfg = make_cfg();
    cfg.builder_threads = 2;
    text::TextPlugin a(cfg, idx, idx, idx);
    plugin::OpenContext ctx;
    ctx.dir = dir_s;
    ASSERT_EQ(a.open(ctx), plugin::PluginStatus::kOk);

    constexpr std::uint64_t kN = 10;  // round-robin → 两 builder 各 ~5
    for (std::uint64_t ord = 0; ord < kN; ++ord) {
        const std::string key = "k" + std::to_string(ord);
        host_put_row(idx, key, ord);
        plugin::DocView dv;
        const std::string text = "delta wing " + std::to_string(ord);
        dv.text = text;
        plugin::PutEvent e;
        e.ord = ord;
        e.key = key;
        e.doc = &dv;
        e.loc = plugin::RecordLoc{1, ord * 100, 50};
        e.tstamp = static_cast<std::uint32_t>(1000 + ord);
        a.on_put(e, nullptr);
    }
    plugin::FlushRequest req;
    req.watermark = kN;
    auto fr = a.flush(req);
    ASSERT_EQ(fr.status, plugin::PluginStatus::kOk);
    EXPECT_EQ(fr.covered_ord, kN);
    const auto st = a.chain_state();
    ASSERT_EQ(a.close(), plugin::PluginStatus::kOk);

    index::Index idx2;
    for (std::uint64_t ord = 0; ord < kN; ++ord) {
        host_put_row(idx2, "k" + std::to_string(ord), ord);
    }
    text::TextPlugin b(make_cfg(), idx2, idx2, idx2);
    plugin::OpenContext c2;
    c2.dir = dir_s;
    c2.committed_base_watermark = st.base_gen;
    c2.committed_chain_watermark = st.chain_wm;
    c2.committed_chain_seq = st.next_seq - 1;
    ASSERT_EQ(b.open(c2), plugin::PluginStatus::kOk);
    EXPECT_EQ(b.watermark(), kN);
    auto r = b.search_text("delta", kN + 5);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->size(), static_cast<std::size_t>(kN));
    fs::remove_all(dir);
}

// B=4 并发压力:4 builder 并行 apply(4 段并发建)+ 覆盖 + 删除 + 2 查询
// 线程不 drain 直查。终态计数逐点校验。
TEST(TextPlugin, BuilderModeB4ConcurrentStress) {
    const fs::path dir = fs::temp_directory_path() / "bitcask_tp_b4_stress";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string dir_s = dir.string();

    index::Index idx;
    auto cfg = make_cfg();
    cfg.builder_threads = 4;
    text::TextPlugin p(cfg, idx, idx, idx);
    plugin::OpenContext ctx;
    ctx.dir = dir_s;
    ASSERT_EQ(p.open(ctx), plugin::PluginStatus::kOk);

    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> anomalies{0};
    std::vector<std::thread> readers;
    readers.reserve(2);
    for (int t = 0; t < 2; ++t) {
        readers.emplace_back([&] {
            while (!stop.load(std::memory_order_relaxed)) {
                auto r = p.search_text("mesh", 5);
                if (!r.has_value()) anomalies.fetch_add(1);
            }
        });
    }
    // 每 key 两版本(ord, ord+kDocs):第二版应恒胜;ord%5==0 再删。
    constexpr std::uint64_t kDocs = 1500;
    for (std::uint64_t i = 0; i < kDocs; ++i) {
        const std::string key = "m" + std::to_string(i);
        for (int v = 0; v < 2; ++v) {
            const std::uint64_t ord = i + (v ? kDocs : 0);
            host_put_row(idx, key, ord);
            plugin::DocView dv;
            const std::string text =
                (v ? "mesh new " : "mesh old ") + std::to_string(i);
            dv.text = text;
            plugin::PutEvent e;
            e.ord = ord;
            e.key = key;
            e.doc = &dv;
            e.loc = plugin::RecordLoc{1, ord * 100, 50};
            e.tstamp = static_cast<std::uint32_t>(1000 + ord);
            p.on_put(e, nullptr);
        }
        if (i % 5 == 0) p.on_delete(key, i + 2 * kDocs, i + kDocs);
    }
    p.drain();
    stop.store(true);
    for (auto& r : readers) r.join();
    EXPECT_EQ(anomalies.load(), 0u);

    constexpr std::uint64_t kDeleted = (kDocs + 4) / 5;
    auto rn = p.search_text("new", kDocs + 10);
    ASSERT_TRUE(rn.has_value());
    EXPECT_EQ(rn->size(), kDocs - kDeleted);  // 新版本存活(除被删)
    auto ro = p.search_text("old", kDocs + 10);
    ASSERT_TRUE(ro.has_value());
    EXPECT_TRUE(ro->empty());  // 旧版本全死
    ASSERT_EQ(p.close(), plugin::PluginStatus::kOk);
    fs::remove_all(dir);
}

// ===========================================================================
// S30-P2 Slice B:v2 mmap 封口写路径。
// ===========================================================================

namespace {

// 读段目录下 seg 文件的头 4 字节 magic(0x42534732='BSG2' ⇒ v2)。
std::uint32_t seg_file_magic(const fs::path& p) {
    std::uint32_t m = 0;
    std::FILE* f = std::fopen(p.string().c_str(), "rb");
    if (f) {
        (void)!std::fread(&m, 1, 4, f);
        std::fclose(f);
    }
    return m;
}

std::vector<fs::path> seg_files(const fs::path& dir) {
    std::vector<fs::path> out;
    const fs::path sd = dir / "bm25_segments";
    if (!fs::exists(sd)) return out;
    for (const auto& e : fs::directory_iterator(sd)) {
        const auto name = e.path().filename().string();
        if (name.rfind("seg-", 0) == 0 && name.find(".live") == std::string::npos &&
            name.find(".tmp") == std::string::npos && name.find("manifest") == std::string::npos) {
            out.push_back(e.path());
        }
    }
    return out;
}

}  // namespace

// RAM 预算封口:小预算 → 多段自动生成(不等 ckpt);写后立即可查
// (read-your-writes);段文件为 v2 magic;删除跨越「预算封口换入」仍生效
// (key 定位重指正确性);ckpt→重开全量还原。
TEST(TextPlugin, S30BudgetSealV2EndToEnd) {
    const fs::path dir = fs::temp_directory_path() / "bitcask_tp_s30_budget";
    fs::remove_all(dir);
    fs::create_directories(dir);

    index::Index idx;
    auto cfg = make_cfg();
    cfg.seal_ram_budget_bytes = 4096;  // 极小预算:几篇文档即封口
    const std::string dir_s = dir.string();
    text::TextPlugin a(cfg, idx, idx, idx);
    plugin::OpenContext ctx;
    ctx.dir = dir_s;
    ASSERT_EQ(a.open(ctx), plugin::PluginStatus::kOk);

    constexpr std::uint64_t kDocs = 60;
    for (std::uint64_t ord = 0; ord < kDocs; ++ord) {
        const std::string key = "k" + std::to_string(ord);
        host_put_row(idx, key, ord);
        a.apply_text(key, ord,
                     "budget seal stream doc payload word" +
                         std::to_string(ord) + " filler alpha beta gamma");
    }
    // 预算封口应已产生多个段文件(无 ckpt),且全部 v2。
    auto files = seg_files(dir);
    ASSERT_GE(files.size(), 2u) << "预算封口未触发";
    for (const auto& f : files) {
        EXPECT_EQ(seg_file_magic(f), 0x42534732u) << f;
    }
    // read-your-writes:全部可查。
    {
        auto r = a.search_text("budget", kDocs);
        ASSERT_TRUE(r.has_value());
        EXPECT_EQ(r->size(), kDocs);
    }
    // 删除一个「已被预算封口进段」的早期文档——验证 key 定位重指到
    // mmap 背衬对象后 mark_dead 正确路由。
    a.on_delete("k1", kDocs + 1, 1);
    a.on_delete("k2", kDocs + 2, 2);
    {
        auto r = a.search_text("budget", kDocs);
        ASSERT_TRUE(r.has_value());
        EXPECT_EQ(r->size(), kDocs - 2);
        for (const auto& h : *r) {
            EXPECT_NE(h.key, "k1");
            EXPECT_NE(h.key, "k2");
        }
    }

    // ckpt(死位落 sidecar)→ 新插件重开 → 计数/删除全还原。
    plugin::FlushRequest req;
    req.watermark = kDocs + 3;
    ASSERT_EQ(a.flush(req).status, plugin::PluginStatus::kOk);
    const auto st = a.chain_state();

    index::Index idx2;
    for (std::uint64_t ord = 0; ord < kDocs; ++ord) {
        host_put_row(idx2, "k" + std::to_string(ord), ord);
    }
    text::TextPlugin b(cfg, idx2, idx2, idx2);
    plugin::OpenContext c2;
    c2.dir = dir_s;
    c2.committed_base_watermark = st.base_gen;
    c2.committed_chain_watermark = st.chain_wm;
    c2.committed_chain_seq = st.next_seq - 1;
    ASSERT_EQ(b.open(c2), plugin::PluginStatus::kOk);
    auto r = b.search_text("budget", kDocs);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->size(), kDocs - 2);  // 删除经 sidecar 持久化,无幽灵
    fs::remove_all(dir);
}

// v1→v2 混合段集:v1 关闭封口的既有段 + 换 v2 配置后的新段共存于同一
// 清单,双格式恢复(load_any 探 magic)、查询归并无差别。
TEST(TextPlugin, S30MixedV1V2Segments) {
    const fs::path dir = fs::temp_directory_path() / "bitcask_tp_s30_mixed";
    fs::remove_all(dir);
    fs::create_directories(dir);

    index::Index idx;
    const std::string dir_s = dir.string();
    auto cfg1 = make_cfg();
    cfg1.seal_v2_segments = false;  // 先用 v1 封口
    {
        text::TextPlugin a(cfg1, idx, idx, idx);
        plugin::OpenContext ctx;
        ctx.dir = dir_s;
        ASSERT_EQ(a.open(ctx), plugin::PluginStatus::kOk);
        for (std::uint64_t ord = 0; ord < 3; ++ord) {
            const std::string key = "v1k" + std::to_string(ord);
            host_put_row(idx, key, ord);
            a.apply_text(key, ord, "legacy corpus " + std::to_string(ord));
        }
        plugin::FlushRequest req;
        req.watermark = 3;
        ASSERT_EQ(a.flush(req).status, plugin::PluginStatus::kOk);
    }
    auto files1 = seg_files(dir);
    ASSERT_EQ(files1.size(), 1u);
    EXPECT_NE(seg_file_magic(files1[0]), 0x42534732u);  // v1

    // v2 配置重开:老 v1 段可读;新增文档 → 新段 v2。
    const auto st = [&] {
        text::TextPlugin probe(cfg1, idx, idx, idx);
        return probe.chain_state();
    }();
    (void)st;
    index::Index idx2;
    for (std::uint64_t ord = 0; ord < 3; ++ord) {
        host_put_row(idx2, "v1k" + std::to_string(ord), ord);
    }
    auto cfg2 = make_cfg();  // seal_v2 默认 true
    text::TextPlugin b(cfg2, idx2, idx2, idx2);
    plugin::OpenContext c2;
    c2.dir = dir_s;
    c2.committed_base_watermark = 3;
    c2.committed_chain_watermark = 3;
    c2.committed_chain_seq = 0;
    ASSERT_EQ(b.open(c2), plugin::PluginStatus::kOk);
    {
        auto r = b.search_text("legacy", 10);
        ASSERT_TRUE(r.has_value());
        EXPECT_EQ(r->size(), 3u);  // v1 段照常可查
    }
    for (std::uint64_t ord = 3; ord < 6; ++ord) {
        const std::string key = "v2k" + std::to_string(ord);
        host_put_row(idx2, key, ord);
        b.apply_text(key, ord, "legacy fresh " + std::to_string(ord));
    }
    plugin::FlushRequest req2;
    req2.watermark = 6;
    ASSERT_EQ(b.flush(req2).status, plugin::PluginStatus::kOk);
    auto files2 = seg_files(dir);
    ASSERT_EQ(files2.size(), 2u);
    std::size_t v2n = 0;
    for (const auto& f : files2) {
        if (seg_file_magic(f) == 0x42534732u) ++v2n;
    }
    EXPECT_EQ(v2n, 1u);  // 混合:一 v1 一 v2
    auto r = b.search_text("legacy", 10);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->size(), 6u);  // 跨格式归并
    fs::remove_all(dir);
}

// 崩溃语义:预算封口产生段文件但 ckpt 未提交 → 段文件是孤儿;按旧链状态
// 重开 → 孤儿忽略(清单里没有),不重不漏(文档由宿主 WAL 重放补,此处
// 只验插件侧:open 不拒收、不吞孤儿)。
TEST(TextPlugin, S30OrphanSegmentIgnoredOnReopen) {
    const fs::path dir = fs::temp_directory_path() / "bitcask_tp_s30_orphan";
    fs::remove_all(dir);
    fs::create_directories(dir);

    index::Index idx;
    auto cfg = make_cfg();
    cfg.seal_ram_budget_bytes = 2048;
    const std::string dir_s = dir.string();
    // 第一阶段:写 3 篇 + ckpt(清单含段 A)。
    std::uint64_t base_wm = 0;
    {
        text::TextPlugin a(cfg, idx, idx, idx);
        plugin::OpenContext ctx;
        ctx.dir = dir_s;
        ASSERT_EQ(a.open(ctx), plugin::PluginStatus::kOk);
        for (std::uint64_t ord = 0; ord < 3; ++ord) {
            const std::string key = "k" + std::to_string(ord);
            host_put_row(idx, key, ord);
            a.apply_text(key, ord, "orphan committed " + std::to_string(ord));
        }
        plugin::FlushRequest req;
        req.watermark = 3;
        ASSERT_EQ(a.flush(req).status, plugin::PluginStatus::kOk);
        base_wm = 3;
        // 第二阶段:继续狂写触发预算封口(段文件落盘)但**不 ckpt** → 孤儿。
        for (std::uint64_t ord = 3; ord < 40; ++ord) {
            const std::string key = "k" + std::to_string(ord);
            host_put_row(idx, key, ord);
            a.apply_text(key, ord,
                         "orphan uncommitted payload filler words " +
                             std::to_string(ord));
        }
        // 析构不 flush(模拟崩溃:段文件在,清单没更新)。
    }
    const auto files = seg_files(dir);
    ASSERT_GE(files.size(), 2u);  // 已提交段 + ≥1 孤儿

    index::Index idx2;
    for (std::uint64_t ord = 0; ord < 3; ++ord) {
        host_put_row(idx2, "k" + std::to_string(ord), ord);
    }
    text::TextPlugin b(cfg, idx2, idx2, idx2);
    plugin::OpenContext c2;
    c2.dir = dir_s;
    c2.committed_base_watermark = base_wm;
    c2.committed_chain_watermark = base_wm;
    c2.committed_chain_seq = 0;
    ASSERT_EQ(b.open(c2), plugin::PluginStatus::kOk);
    EXPECT_EQ(b.watermark(), 3u);  // 只认已提交清单
    auto r = b.search_text("orphan", 50);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->size(), 3u);  // 孤儿段不被吞入(ord>=3 由宿主重放走正常写路径)
    fs::remove_all(dir);
}

// S30-P3:tiered merge e2e——预算封口产生的碎段在 flush 收敛;删除跨
// merge 换入仍生效(key 重指);死点经 merge 物理回收;重开全量还原。
TEST(TextPlugin, S30MergeConvergesAndReclaims) {
    const fs::path dir = fs::temp_directory_path() / "bitcask_tp_s30_merge";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string dir_s = dir.string();

    index::Index idx;
    auto cfg = make_cfg();
    cfg.seal_ram_budget_bytes = 2048;  // 碎段制造机
    cfg.merge_fan_in = 4;
    text::TextPlugin a(cfg, idx, idx, idx);
    plugin::OpenContext ctx;
    ctx.dir = dir_s;
    ASSERT_EQ(a.open(ctx), plugin::PluginStatus::kOk);

    constexpr std::uint64_t kDocs = 120;
    for (std::uint64_t ord = 0; ord < kDocs; ++ord) {
        const std::string key = "k" + std::to_string(ord);
        host_put_row(idx, key, ord);
        a.apply_text(key, ord,
                     "merge converge corpus payload filler word" +
                         std::to_string(ord) + " tail piece");
    }
    const auto before = a.segment_set()->segment_count();
    ASSERT_GE(before, 4u);  // 预算封口产生了 ≥fan_in 个碎段

    plugin::FlushRequest req;
    req.watermark = kDocs;
    ASSERT_EQ(a.flush(req).status, plugin::PluginStatus::kOk);
    const auto after = a.segment_set()->segment_count();
    EXPECT_LT(after, before);  // 同层收敛发生

    // 查询完好 + 删除(命中已被 merge 换入的文档 → key 重指正确性)。
    {
        auto r = a.search_text("merge", kDocs + 5);
        ASSERT_TRUE(r.has_value());
        EXPECT_EQ(r->size(), kDocs);
    }
    a.on_delete("k3", kDocs + 1, 3);
    a.on_delete("k77", kDocs + 2, 77);
    {
        auto r = a.search_text("merge", kDocs + 5);
        ASSERT_TRUE(r.has_value());
        EXPECT_EQ(r->size(), kDocs - 2);
    }

    // 死点回收:删掉前 90 篇 → 某段死占比 >1/2 → 下次 flush 触发回收组;
    // 合并后段集总 doc_count 物理缩水(死行不进输出)。
    for (std::uint64_t ord = 0; ord < 90; ++ord) {
        if (ord == 3 || ord == 77) continue;
        a.on_delete("k" + std::to_string(ord), kDocs + 10 + ord, ord);
    }
    const auto docs_before = a.segment_set()->total_docs();
    plugin::FlushRequest req2;
    req2.watermark = kDocs + 300;
    ASSERT_EQ(a.flush(req2).status, plugin::PluginStatus::kOk);
    EXPECT_LT(a.segment_set()->total_docs(), docs_before);  // 物理回收
    {
        auto r = a.search_text("merge", kDocs + 5);
        ASSERT_TRUE(r.has_value());
        EXPECT_EQ(r->size(), kDocs - 90);
    }
    const auto st = a.chain_state();

    // 重开:合并后清单 + sidecar 全还原。
    index::Index idx2;
    for (std::uint64_t ord = 0; ord < kDocs; ++ord) {
        host_put_row(idx2, "k" + std::to_string(ord), ord);
    }
    text::TextPlugin b(cfg, idx2, idx2, idx2);
    plugin::OpenContext c2;
    c2.dir = dir_s;
    c2.committed_base_watermark = st.base_gen;
    c2.committed_chain_watermark = st.chain_wm;
    c2.committed_chain_seq = st.next_seq - 1;
    ASSERT_EQ(b.open(c2), plugin::PluginStatus::kOk);
    auto r = b.search_text("merge", kDocs + 5);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->size(), kDocs - 90);
    for (const auto& h : *r) {
        EXPECT_NE(h.key, "k5");  // 已删示例
    }
    fs::remove_all(dir);
}

// ===========================================================================
// S31(下游反馈 libbitcask.md):超长 term 静默炸段——三层修复的端到端复现。
// ===========================================================================

// wiser 形态:文本含 >1024B 连续 token(长 URL/模板块)。修复后:
// ① 分析器源头过滤(max_token_bytes)——段内不再有超长 term;
// ② v1 封口 + 重开:正常词照常命中(修复前:整段拒载 → 高水位 + 空集 →
//    全库查询永久静默 0 命中);③ v2 模式同样健康。
TEST(TextPlugin, S31OversizedTokenDoesNotKillSegment) {
    for (const bool v2 : {false, true}) {
        const fs::path dir = fs::temp_directory_path() /
                             (v2 ? "bitcask_tp_s31_v2" : "bitcask_tp_s31_v1");
        fs::remove_all(dir);
        fs::create_directories(dir);
        const std::string dir_s = dir.string();

        index::Index idx;
        auto cfg = make_cfg();
        cfg.seal_v2_segments = v2;
        std::uint64_t wm = 0;
        {
            text::TextPlugin a(cfg, idx, idx, idx);
            plugin::OpenContext ctx;
            ctx.dir = dir_s;
            ASSERT_EQ(a.open(ctx), plugin::PluginStatus::kOk);
            const std::string monster(1500, 'x');  // >1024B 连续 token
            for (std::uint64_t ord = 0; ord < 5; ++ord) {
                const std::string key = "k" + std::to_string(ord);
                host_put_row(idx, key, ord);
                a.apply_text(key, ord,
                             "normal words here " + monster + " tail" +
                                 std::to_string(ord));
            }
            // 源头过滤:超长 token 不进倒排(负查询),正常词照常。
            {
                auto r = a.search_text("normal", 10);
                ASSERT_TRUE(r.has_value());
                EXPECT_EQ(r->size(), 5u);
                auto rm = a.search_text(monster, 10);
                ASSERT_TRUE(rm.has_value());
                EXPECT_TRUE(rm->empty());
            }
            plugin::FlushRequest req;
            req.watermark = 5;
            ASSERT_EQ(a.flush(req).status, plugin::PluginStatus::kOk);
            wm = 5;
        }
        // 重开(修复前 v1 模式在此静默死亡:tlen>1024 → 整段拒载)。
        index::Index idx2;
        for (std::uint64_t ord = 0; ord < 5; ++ord) {
            host_put_row(idx2, "k" + std::to_string(ord), ord);
        }
        text::TextPlugin b(cfg, idx2, idx2, idx2);
        plugin::OpenContext c2;
        c2.dir = dir_s;
        c2.committed_base_watermark = wm;
        c2.committed_chain_watermark = wm;
        c2.committed_chain_seq = 0;
        ASSERT_EQ(b.open(c2), plugin::PluginStatus::kOk);
        EXPECT_EQ(b.watermark(), wm) << (v2 ? "v2" : "v1");
        auto r = b.search_text("normal", 10);
        ASSERT_TRUE(r.has_value());
        EXPECT_EQ(r->size(), 5u) << (v2 ? "v2" : "v1");
        fs::remove_all(dir);
    }
}

// A3b:段文件损坏 → 重开必须**响亮降级**(watermark 0 → 宿主全量重放
// 重建/自愈),绝不允许「高水位 + 空段集」的永久静默空索引。
TEST(TextPlugin, S31SegmentLoadFailureDegradesLoudly) {
    const fs::path dir = fs::temp_directory_path() / "bitcask_tp_s31_loud";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string dir_s = dir.string();

    index::Index idx;
    auto cfg = make_cfg();
    std::uint64_t wm = 0;
    {
        text::TextPlugin a(cfg, idx, idx, idx);
        plugin::OpenContext ctx;
        ctx.dir = dir_s;
        ASSERT_EQ(a.open(ctx), plugin::PluginStatus::kOk);
        for (std::uint64_t ord = 0; ord < 4; ++ord) {
            const std::string key = "k" + std::to_string(ord);
            host_put_row(idx, key, ord);
            a.apply_text(key, ord, "loud corpus " + std::to_string(ord));
        }
        plugin::FlushRequest req;
        req.watermark = 4;
        ASSERT_EQ(a.flush(req).status, plugin::PluginStatus::kOk);
        wm = 4;
    }
    // 把段文件截断成垃圾(清单仍声明它)。
    bool truncated = false;
    for (const auto& e :
         fs::directory_iterator(dir / "bm25_segments")) {
        const auto name = e.path().filename().string();
        if (name.rfind("seg-", 0) == 0 && name.find("manifest") == std::string::npos &&
            name.find(".live") == std::string::npos) {
            std::filesystem::resize_file(e.path(), 8);
            truncated = true;
        }
    }
    ASSERT_TRUE(truncated);

    index::Index idx2;
    for (std::uint64_t ord = 0; ord < 4; ++ord) {
        host_put_row(idx2, "k" + std::to_string(ord), ord);
    }
    text::TextPlugin b(cfg, idx2, idx2, idx2);
    plugin::OpenContext c2;
    c2.dir = dir_s;
    c2.committed_base_watermark = wm;
    c2.committed_chain_watermark = wm;
    c2.committed_chain_seq = 0;
    ASSERT_EQ(b.open(c2), plugin::PluginStatus::kOk);
    // 关键断言:watermark 必须归 0(触发宿主全量重放重建),而非高水位+空集。
    EXPECT_EQ(b.watermark(), 0u);
    fs::remove_all(dir);
}

// ===========================================================================
// S40(docs/design/s40-key-single-instance.md):key_to_location_ 键改 view。
// 长 key(>15B)确保键字节在堆/段存储上,ASan 下任何悬垂 view 都会被抓到。
// ===========================================================================

namespace {
std::string s40_key(std::uint64_t i) {
    return "s40-key-with-a-long-prefix-to-defeat-sso-" + std::to_string(i);
}
}  // namespace

// 墓碑键背衬:删 → 旧 put 被拒、新 put 生效;tomb_keys_ 占用恒等于存活墓碑数
// (删后再写回收,反复删写不增长)。
TEST(TextPlugin, S40TombKeyLifecycle) {
    const fs::path dir = fs::temp_directory_path() / "bitcask_tp_s40_tomb";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string dir_s = dir.string();  // OpenContext::dir 是 view

    index::Index idx;
    text::TextPlugin p(make_cfg(), idx, idx, idx);
    plugin::OpenContext ctx;
    ctx.dir = dir_s;
    ASSERT_EQ(p.open(ctx), plugin::PluginStatus::kOk);

    const std::string k = s40_key(0);
    host_put_row(idx, k, 1);
    p.apply_text(k, 1, "alpha original");

    p.on_delete(k, /*tomb_ord=*/2, /*prior_ord=*/1);
    auto st = p.key_location_stats();
    EXPECT_EQ(st.entries, 1u);
    EXPECT_EQ(st.tombs, 1u);
    EXPECT_EQ(st.tomb_keys, 1u);

    // 重复/过期删除不重复入墓碑背衬。
    p.on_delete(k, /*tomb_ord=*/2, /*prior_ord=*/1);
    p.on_delete(k, /*tomb_ord=*/1, /*prior_ord=*/1);
    EXPECT_EQ(p.key_location_stats().tomb_keys, 1u);

    // 墓碑前的旧版本乱序到达:被 LSN 守卫拒绝(不入段)。
    const auto before = p.building_segment()->doc_count();
    p.apply_text(k, 0, "stale ghost");
    EXPECT_EQ(p.building_segment()->doc_count(), before);

    // 新版本生效,墓碑背衬随之回收。
    host_put_row(idx, k, 3);
    p.apply_text(k, 3, "gamma fresh");
    st = p.key_location_stats();
    EXPECT_EQ(st.entries, 1u);
    EXPECT_EQ(st.tombs, 0u);
    EXPECT_EQ(st.tomb_keys, 0u);
    {
        auto r = p.search_text("gamma", 10);
        ASSERT_TRUE(r.has_value());
        ASSERT_EQ(r->size(), 1u);
        EXPECT_EQ((*r)[0].key, k);
    }

    // 反复删写:墓碑背衬有界(≤ 1)。
    std::uint64_t ord = 4;
    for (int i = 0; i < 50; ++i) {
        p.on_delete(k, ord, ord - 1);
        ++ord;
        st = p.key_location_stats();
        EXPECT_EQ(st.tomb_keys, st.tombs);
        EXPECT_LE(st.tomb_keys, 1u);
        host_put_row(idx, k, ord);
        p.apply_text(k, ord, "delta cycle");
        ++ord;
        EXPECT_EQ(p.key_location_stats().tomb_keys, 0u);
    }
    fs::remove_all(dir);
}

// 换键闭环:多轮覆盖写 × 预算封口(v1→v2 换对象)× merge(输入段 drop)。
// 若任一写点只改 value 不换键,键会指向已 drop 段的存储——后续 find/explain/
// on_delete 的键比较即读已释放内存(ASan 报错),或定位错乱(断言失败)。
TEST(TextPlugin, S40RekeyAcrossSealMergeNoDangling) {
    const fs::path dir = fs::temp_directory_path() / "bitcask_tp_s40_rekey";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string dir_s = dir.string();

    index::Index idx;
    auto cfg = make_cfg();
    cfg.seal_ram_budget_bytes = 2048;  // 碎段:频繁 v2 封口换对象
    cfg.merge_fan_in = 4;
    text::TextPlugin a(cfg, idx, idx, idx);
    plugin::OpenContext ctx;
    ctx.dir = dir_s;
    ASSERT_EQ(a.open(ctx), plugin::PluginStatus::kOk);

    constexpr std::uint64_t kKeys = 40;
    const char* rounds[] = {"roundzero", "roundone", "roundtwo"};
    std::uint64_t ord = 0;
    for (const char* word : rounds) {
        for (std::uint64_t i = 0; i < kKeys; ++i) {
            const auto k = s40_key(i);
            host_put_row(idx, k, ord);
            a.apply_text(k, ord, std::string(word) + " payload filler text");
            ++ord;
        }
        plugin::FlushRequest req;
        req.watermark = ord;
        ASSERT_EQ(a.flush(req).status, plugin::PluginStatus::kOk);  // 封口 + merge
    }
    EXPECT_EQ(a.key_location_stats().entries, kKeys);

    auto count = [](const text::TextPlugin& p, std::string_view q) {
        auto r = p.search_text(q, 1000);
        return r.has_value() ? r->size() : std::size_t{9999};
    };
    EXPECT_EQ(count(a, "roundtwo"), kKeys);
    EXPECT_EQ(count(a, "roundzero"), 0u);
    for (std::uint64_t i = 0; i < kKeys; ++i) {
        EXPECT_TRUE(a.explain("roundtwo", s40_key(i)).has_value()) << i;
    }

    // 删一半(命中经封口/merge 换入的定位)。
    for (std::uint64_t i = 0; i < kKeys; i += 2) {
        a.on_delete(s40_key(i), ord, /*prior_ord=*/0);
        ++ord;
    }
    EXPECT_EQ(count(a, "roundtwo"), kKeys / 2);

    // 再 flush(merge 回收死行、drop 输入段)后,所有定位仍可用。
    plugin::FlushRequest req;
    req.watermark = ord;
    ASSERT_EQ(a.flush(req).status, plugin::PluginStatus::kOk);
    for (std::uint64_t i = 1; i < kKeys; i += 2) {
        EXPECT_TRUE(a.explain("roundtwo", s40_key(i)).has_value()) << i;
    }
    const auto st = a.chain_state();

    // 重开:rebuild_key_locations 以段存储为键(不构造 string),墓碑消失。
    index::Index idx2;
    for (std::uint64_t i = 1; i < kKeys; i += 2) {
        host_put_row(idx2, s40_key(i), 2 * kKeys + i);
    }
    text::TextPlugin b(cfg, idx2, idx2, idx2);
    plugin::OpenContext c2;
    c2.dir = dir_s;
    c2.committed_base_watermark = st.base_gen;
    c2.committed_chain_watermark = st.chain_wm;
    c2.committed_chain_seq = st.next_seq - 1;
    ASSERT_EQ(b.open(c2), plugin::PluginStatus::kOk);
    const auto bst = b.key_location_stats();
    EXPECT_EQ(bst.entries, kKeys / 2);
    EXPECT_EQ(bst.tomb_keys, 0u);
    EXPECT_EQ(count(b, "roundtwo"), kKeys / 2);
    b.on_delete(s40_key(1), ord + 1, 2 * kKeys + 1);
    EXPECT_EQ(count(b, "roundtwo"), kKeys / 2 - 1);
    fs::remove_all(dir);
}

// ===========================================================================
// S93:段数收敛(下游 Astrolabe CL-31:15.4.3 预算封口后 5 万篇 62 段、只增不减)。
// 无宿主(standalone)时写入期不投递合并,收敛全在 flush——这里验 flush 一次就收敛到
// 「每层 < fan_in 段」(层 = floor(log_fan_in(doc_count))),以及不写的库 flush 也会收敛。
// ===========================================================================
namespace {

unsigned s93_tier(std::size_t docs, std::size_t fan_in) {
    unsigned t = 0;
    for (; docs >= fan_in; docs /= fan_in) ++t;
    return t;
}

// 每层段数 < fan_in ⇒ 返回空串;否则返回违例描述。
std::string s93_unconverged(const search::SegmentSet& set, std::size_t fan_in) {
    std::map<unsigned, std::size_t> tiers;
    for (const auto& seg : set.snapshot()) {
        if (seg->doc_count() > 0) ++tiers[s93_tier(seg->doc_count(), fan_in)];
    }
    std::string bad;
    for (const auto& [t, n] : tiers) {
        if (n >= fan_in) bad += "tier " + std::to_string(t) + " has " + std::to_string(n) + "; ";
    }
    return bad;
}

std::size_t s93_seg_files(const fs::path& dir) {
    std::size_t n = 0;
    for (const auto& e : fs::directory_iterator(dir / "bm25_segments")) {
        const auto name = e.path().filename().string();
        if (name.starts_with("seg-") && name.ends_with(".seg")) ++n;
    }
    return n;
}

void s93_write(text::TextPlugin& p, index::Index& idx, std::uint64_t from, std::uint64_t to) {
    for (std::uint64_t ord = from; ord < to; ++ord) {
        const std::string key = "k" + std::to_string(ord);
        host_put_row(idx, key, ord);
        p.apply_text(key, ord, "converge corpus payload filler word" + std::to_string(ord));
    }
}

}  // namespace

// 预算碎段:旧实现每次 flush 只合一组(且 2 倍一层),一次 flush 后仍有满层;S93 一次收敛。
TEST(TextPlugin, S93FlushConvergesInOnePass) {
    const fs::path dir = fs::temp_directory_path() / "bitcask_tp_s93_one_pass";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string dir_s = dir.string();  // OpenContext::dir 是 view
    index::Index idx;
    auto cfg = make_cfg();
    cfg.seal_ram_budget_bytes = 2048;  // 每段几篇
    cfg.merge_fan_in = 4;
    text::TextPlugin a(cfg, idx, idx, idx);
    plugin::OpenContext ctx;
    ctx.dir = dir_s;
    ASSERT_EQ(a.open(ctx), plugin::PluginStatus::kOk);

    constexpr std::uint64_t kDocs = 2000;
    s93_write(a, idx, 0, kDocs);
    const auto before = a.segment_set()->segment_count();
    ASSERT_GE(before, 64u) << "预算封口应产生大量碎段(无宿主:写入期不合并)";

    plugin::FlushRequest req;
    req.watermark = kDocs;
    ASSERT_EQ(a.flush(req).status, plugin::PluginStatus::kOk);
    EXPECT_EQ(s93_unconverged(*a.segment_set(), cfg.merge_fan_in), "");
    // 段数上界:(fan_in − 1) × 层数,层数 ≤ log4(2000) + 1 = 6。
    EXPECT_LE(a.segment_set()->segment_count(), 3u * 6u) << "before=" << before;
    // 被合并掉的段文件随本次提交删除:盘上段文件数 = 段数。
    EXPECT_EQ(s93_seg_files(dir), a.segment_set()->segment_count());
    auto r = a.search_text("converge", kDocs + 5);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->size(), kDocs);
    fs::remove_all(dir);
}

// 没有新写入(dirty 为假)的库:flush 仍要收敛并提交——15.4.3 留下的碎段库开着反复
// checkpoint 原先是空操作,段数永远降不下来。
TEST(TextPlugin, S93IdleFlushConvergesLegacyFragments) {
    const fs::path dir = fs::temp_directory_path() / "bitcask_tp_s93_idle";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string dir_s = dir.string();  // OpenContext::dir 是 view
    constexpr std::uint64_t kDocs = 600;
    auto cfg = make_cfg();
    cfg.seal_ram_budget_bytes = 2048;
    text::TextPlugin::ChainState st;
    std::size_t fragments = 0;
    {
        index::Index idx;
        auto legacy = cfg;
        legacy.merge_fan_in = 0;  // 造一个「不合并」留下的碎段库
        text::TextPlugin a(legacy, idx, idx, idx);
        plugin::OpenContext ctx;
        ctx.dir = dir_s;
        ASSERT_EQ(a.open(ctx), plugin::PluginStatus::kOk);
        s93_write(a, idx, 0, kDocs);
        plugin::FlushRequest req;
        req.watermark = kDocs;
        ASSERT_EQ(a.flush(req).status, plugin::PluginStatus::kOk);
        fragments = a.segment_set()->segment_count();
        st = a.chain_state();
    }
    ASSERT_GE(fragments, 32u);

    cfg.merge_fan_in = 4;
    auto reopen = [&](text::TextPlugin& p, index::Index& idx) {
        for (std::uint64_t ord = 0; ord < kDocs; ++ord) {
            host_put_row(idx, "k" + std::to_string(ord), ord);
        }
        plugin::OpenContext c2;
        c2.dir = dir_s;
        c2.committed_base_watermark = st.base_gen;
        c2.committed_chain_watermark = st.chain_wm;
        c2.committed_chain_seq = st.next_seq - 1;
        return p.open(c2);
    };
    {
        index::Index idx;
        text::TextPlugin b(cfg, idx, idx, idx);
        ASSERT_EQ(reopen(b, idx), plugin::PluginStatus::kOk);
        ASSERT_EQ(b.segment_set()->segment_count(), fragments);
        ASSERT_FALSE(b.dirty());
        plugin::FlushRequest req;
        req.watermark = st.chain_wm;
        ASSERT_EQ(b.flush(req).status, plugin::PluginStatus::kOk);
        EXPECT_EQ(s93_unconverged(*b.segment_set(), cfg.merge_fan_in), "");
        EXPECT_LT(b.segment_set()->segment_count(), fragments);
        st = b.chain_state();
    }
    // 收敛结果已提交:再开就是收敛后的段集,文档一篇不少。
    index::Index idx;
    text::TextPlugin c(cfg, idx, idx, idx);
    ASSERT_EQ(reopen(c, idx), plugin::PluginStatus::kOk);
    EXPECT_EQ(s93_unconverged(*c.segment_set(), cfg.merge_fan_in), "");
    EXPECT_EQ(s93_seg_files(dir), c.segment_set()->segment_count());
    auto r = c.search_text("converge", kDocs + 5);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->size(), kDocs);
    fs::remove_all(dir);
}

// 合并换入与查询并发:查询快照里不能同时出现输入段与输出段(否则同一批文档算两份,
// N / df 翻倍、分数整体偏低、结果重复)。S93 之前换入分两步(先登记输出、再逐个摘输入),
// 只在 checkpoint 时做,窗口难撞;S93 起写入期随时合并,改为一把锁内原子换。
TEST(TextPlugin, S93MergeSwapIsAtomicForQueries) {
    const fs::path dir = fs::temp_directory_path() / "bitcask_tp_s93_swap";
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string dir_s = dir.string();
    index::Index idx;
    auto cfg = make_cfg();
    cfg.seal_ram_budget_bytes = 2048;
    cfg.merge_fan_in = 2;  // 合并组最多、换入窗口最多
    text::TextPlugin a(cfg, idx, idx, idx);
    plugin::OpenContext ctx;
    ctx.dir = dir_s;
    ASSERT_EQ(a.open(ctx), plugin::PluginStatus::kOk);
    constexpr std::uint64_t kDocs = 3000;
    for (std::uint64_t ord = 0; ord < kDocs; ++ord) {
        const std::string key = "k" + std::to_string(ord);
        host_put_row(idx, key, ord);
        a.apply_text(key, ord, "swap");  // 全部同分:分数只随全局 N / df 变
    }
    // 先封掉 building:flush 里的封口有「先切空槽再登记」的微秒级不可见窗口(NRT 语义,
    // 与本条无关),不让它混进来。
    a.flush_building_now();
    ASSERT_GE(a.segment_set()->segment_count(), 64u);
    const auto base = a.search_text("swap", kDocs * 2);
    ASSERT_TRUE(base.has_value());
    ASSERT_EQ(base->size(), kDocs);
    const double score = base->front().score;

    std::atomic<bool> done{false};
    std::atomic<std::size_t> bad{0};
    std::atomic<std::size_t> queries{0};
    std::thread reader([&] {
        while (!done.load(std::memory_order_acquire)) {
            auto r = a.search_text("swap", kDocs * 2);
            queries.fetch_add(1, std::memory_order_relaxed);
            if (!r.has_value() || r->size() != kDocs || r->front().score != score) {
                bad.fetch_add(1, std::memory_order_relaxed);
            }
        }
    });
    plugin::FlushRequest req;
    req.watermark = kDocs;
    const auto st = a.flush(req).status;  // 一次收敛 ≈ 数百组合并,与查询并发
    done.store(true, std::memory_order_release);
    reader.join();
    ASSERT_EQ(st, plugin::PluginStatus::kOk);
    EXPECT_EQ(bad.load(), 0u) << "queries=" << queries.load();
    EXPECT_GT(queries.load(), 0u);
    fs::remove_all(dir);
}
