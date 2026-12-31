// TextPlugin — BM25 文本域插件（S18-4，设计 doc/plugin-arch-split-design-zh.md §6）。
//
// 自 SearchLayer 抽出的文本子系统：per-field 倒排（InvertedIndex）+
// analyzer + 查询缓存 + 高亮原文 LRU + 同义词 + bm25 组件 checkpoint
//（bm25.ckpt 文件族 + delta 链）。S18-5 起实现 plugin::CaskPlugin
//（prepare/on_put/flush/open）；S19 起由 Cask 直持（S18 期经 SearchLayer
// 委托，shim 已降级为测试夹具）——外部 API 面零变化。
//
// === 线程模型（S45-4）===
//   多写者：索引池 N 个分片线程并发 on_put/on_delete（不同 key；同 key 串行），
//   每分片写自己的 building 段（段内单写者）；key 定位表 key_loc_mu_、
//   doc_texts_（内置 mutex）、cache_（自带锁）、段集 list_mu_ 承担共享态。
//   独占维护（flush/compact/段合并/重建）经宿主 run_serialized 在本库应用
//   暂停期执行。多读者（查询线程）经 load+pin 并发读各段。
//
// === 依赖注入 ===
//   const DocTable&：查询面只读身份表（live/翻译/meta 过滤）。
//   DocLenWriter&：doc_len 回填通道（S16-2/S18-1，reducer 单写者可调）。
//   CompactionStats&：S12-2 自动压实的节流统计（宿主 DocMap 的写路径计数）。

#pragma once

#include "bitcask/analyzer.hpp"
#include "bitcask/component_ckpt.hpp"     // S20-1 R6：共用链状态/载入结果类型
#include "bitcask/detail/atomic_shared_ptr.hpp"
#include "bitcask/doc_table.hpp"
#include "bitcask/highlighter.hpp"
#include "bitcask/text_plugin_config.hpp"  // S20-4：TextPluginConfig（轻量头）
#include "bitcask/inverted.hpp"
#include "bitcask/plugin_api.hpp"    // S18-5：实现 CaskPlugin
#include "bitcask/search_cache.hpp"
#include "bitcask/search_types.hpp"
#include "bitcask/segment.hpp"       // S27-3 Slice B1：SealedSegment 镜像
#include "bitcask/segment_set.hpp"   // S27-3 Slice B1：SegmentSet 段集
#include "bitcask/string_hash.hpp"
#include "bitcask/synonym_map.hpp"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace bitcask::text {

// TextPluginConfig 定义已迁 text_plugin_config.hpp（S20-4）。

// prepare 相产物：map_analyze 的 ReduceJob（类型擦除跨线程移交；原
// SearchLayerAdapter::SearchPrepared，S18-5 随 adapter 退役迁入）。
struct TextPrepared final : plugin::Prepared {
    search::ReduceJob job;
};

// S80：TextPlugin::analyze_tokens 的一个词（C API bitcask_analyze 的内核产物）。
struct AnalyzedToken {
    std::string term;
    TokenInfo   info;              // position / start_byte / end_byte（AnalyzedText::normalized 坐标）
    bool        synonym = false;   // 查询侧同义词展开出来的词（info 沿用源词的）
};

// S80：analyze_tokens 的结果。偏移相对 normalized（NFKC + 小写，即分析器内部坐标系，
// 同 TextPlugin::snippets_for）；输入本已规范时 normalized == 原文。
struct AnalyzedText {
    std::string                normalized;
    std::vector<AnalyzedToken> tokens;   // 按 (position, start, end, 原词先于同义词, term) 排
};

// S80：一组已切好的词在某字段上的 BM25 统计（C API bitcask_term_stats 的内核产物）。
struct TermStats {
    // 三者都是段级统计（打分用的同一套）：删除只翻 live 位，全死段立即退出视图；
    // 其余段到封口（building）/ 段合并（封口段）才归正 ⇒ 之前可能高估。
    std::uint64_t              doc_count   = 0;   // N
    std::uint64_t              sum_doc_len = 0;   // Σdl
    std::vector<std::uint64_t> df;                // 与输入 terms 同序（倒排列长，含未合并掉的已删）
};

// S88：段统计（Cask::segment_stats / C bitcask_segment_stats）。一个已封口段一行，按段清单序（≈ 年龄序）；
// 尚未封口的 building 段（内存里、下次 checkpoint 才落盘）不在内。
struct SegmentStat {
    std::uint64_t seg_id    = 0;
    std::uint64_t doc_count = 0;  // 段内文档槽位（含已删、已被覆盖写的旧版本）
    std::uint64_t live_docs = 0;  // 其中仍有效的；doc_count − live_docs = 死文档（posting 仍占盘，段回收才清）
    std::uint64_t bytes     = 0;  // 段文件 + live 旁车（`.live`）的盘上字节；stat 失败的部分记 0
};

// S88：一次段回收（TextPlugin::reclaim_segments）的结果。
struct SegmentReclaimStats {
    std::uint64_t segments_reclaimed = 0;  // 被回收的输入段数（并进新段的 + 全死整段丢弃的）
    std::uint64_t segments_written   = 0;  // 新写出的合并段数
    std::uint64_t docs_dropped       = 0;  // 物理清掉的死文档槽位数
};

// S88：Cask::compact 段回收的缺省死文档阈值——段内死文档占比 ≥ 此值即重写该段（与 merge 收尾
// 死 posting 压实的 0.2 同值）。checkpoint 静止点的自动段回收仍是 live ≤ 1/2，不受影响。
inline constexpr double kDefaultSegmentReclaimDeadRatio = 0.2;

class TextPlugin final : public plugin::CaskPlugin {
public:
    // 构造 analyzer（可能因无效配置失败，caller 须查 has_analyzer()）。
    TextPlugin(const TextPluginConfig& config, const bm25::DocTable& docs,
               bm25::DocLenWriter& doc_len, bm25::CompactionStats& stats);
    // S10-A1：测试专用——注入自定义 analyzer（如计数 wrapper）。
    TextPlugin(const TextPluginConfig& config, const bm25::DocTable& docs,
               bm25::DocLenWriter& doc_len, bm25::CompactionStats& stats,
               std::unique_ptr<Analyzer> injected_analyzer);

    TextPlugin(const TextPlugin&) = delete;
    TextPlugin& operator=(const TextPlugin&) = delete;

    [[nodiscard]] bool has_analyzer() const noexcept {
        return analyzer_ != nullptr;
    }
    // 测试注入通道（SearchLayer 兼容构造用）。
    void replace_analyzer(std::unique_ptr<Analyzer> a) {
        if (a) analyzer_ = std::move(a);
    }

    // ---- plugin::CaskPlugin（S18-5：写路径直连；flush/open 实装在 S18-6）----
    //
    // 语义决定（属于本插件，非宿主约定；原 SearchLayerAdapter 逐条移入）：
    //   - doc == nullptr（纯 KV put）时 text := value——「纯 put 也入全文索引」。
    //   - 多字段路径（doc.fields 非空）走 prepare（map_analyze 纯函数并行）；
    //     单文本路径 prepare 返回 nullptr，分析在 on_put（reducer）内进行。
    [[nodiscard]] std::string_view name() const override { return "bm25"; }
    // S18-6：载入 bm25 组件（base+链，manifest 提示经 ctx）。损坏/缺失自行
    // 降级：watermark() 报 0 → 宿主全量重放重建（接口契约）。恒返回 kOk。
    plugin::PluginStatus open(const plugin::OpenContext& ctx) override;
    [[nodiscard]] std::uint64_t watermark() const override {
        return watermark_;
    }
    plugin::PluginStatus close() override { return plugin::PluginStatus::kOk; }
    // S45-4：分片线程同步应用，无内部异步队列——读屏障钩子为空操作。
    void drain() override {}
    // S45-4：不同 key 的事件在分片线程上并发到达（每分片一个 building 段，
    // 段内单写者）；同 key 串行由宿主保证。
    [[nodiscard]] Concurrency concurrency() const override {
        return Concurrency::kSharded;
    }
    // S45-4：建 n 个分片 building 段（open 时据 OpenContext::shards 调；须早于
    // 任何并发应用；此后结构不变，查询线程只读遍历安全）。
    void set_shards(unsigned n);
    ~TextPlugin() override = default;
    [[nodiscard]] bool wants_prepare() const override { return true; }
    [[nodiscard]] plugin::PreparedPtr
    prepare(const plugin::PutEvent& e) const override {
        if (!e.doc || e.doc->fields.empty()) {
            // 单文本：活写路径在 reducer 内分析（S15-2 路由镜像）。
            // S18-8：**重放批**让单文本也走 prepare 并行分析——镜像原
            // recover_doc 的 kDefaultField 包装（S3 恢复期并行语义）。
            if (!e.replay) return nullptr;
            const std::string_view t = e.doc ? e.doc->text : e.value;
            const std::pair<std::string_view, std::string_view> f{
                search::kDefaultField, t};
            auto p = std::make_unique<TextPrepared>();
            p->job = map_analyze(e.key, e.ord, {&f, 1}, e.loc.file_id,
                                 e.loc.offset, e.loc.total_sz, e.tstamp);
            return p;
        }
        auto p = std::make_unique<TextPrepared>();
        // S28-1: doc.text 非空时前置 kDefaultField,使正文经 catch-all 进默认字段索引。
        // prepare() 是 const + inline;augmented 是局部 vector,map_analyze 内部
        // 已 owning 拷贝 term 数据,vector 在 return 后不需存活。
        if (e.doc && !e.doc->text.empty()) {
            std::vector<std::pair<std::string_view, std::string_view>> augmented;
            augmented.reserve(1 + e.doc->fields.size());
            augmented.emplace_back(search::kDefaultField, e.doc->text);
            for (const auto& fld : e.doc->fields) augmented.push_back(fld);
            p->job = map_analyze(e.key, e.ord, augmented, e.loc.file_id,
                                 e.loc.offset, e.loc.total_sz, e.tstamp);
        } else {
            p->job = map_analyze(e.key, e.ord, e.doc->fields, e.loc.file_id,
                                 e.loc.offset, e.loc.total_sz, e.tstamp);
        }
        return p;
    }
    // S16-2 前置条件：宿主已先 apply docmap——本插件只做 BM25 侧。
    void on_put(const plugin::PutEvent& e, plugin::PreparedPtr prep) override {
        // S45-4：分片线程内联应用到本分片的 building 段（段内单写者）。
        BuildingSlot& slot = slot_for(e.shard);
        if (auto* sp = static_cast<TextPrepared*>(prep.get())) {
            apply_job_in(slot, sp->job);
            return;
        }
        if (e.doc && !e.doc->fields.empty()) {
            // 多字段但 prep 为空 = prepare 抛过异常（宿主已计数）→ 空 job
            // 降级，apply_job 空 job 守卫兜底。
            const search::ReduceJob empty{};
            apply_job_impl_in(slot, empty, std::string{});
            return;
        }
        const std::string_view t = e.doc ? e.doc->text : e.value;
        apply_text_in(slot, e.key, e.ord, t);
    }
    void on_delete(const plugin::DeleteEvent& e) override {
        // kNoPriorOrd = 删不存在的 key：宿主未动 docmap，历史语义为 no-op。
        if (e.prior_ord == plugin::kNoPriorOrd) return;
        on_delete(e.key, e.ord, e.prior_ord);
    }
    // S18-6：落盘到 req.watermark。base/delta 决策下沉：force_rebase ‖ 自身
    // rebase 标志（compact/rebuild_index 置位）‖ 链长达上限 → base；否则
    // 脏才写 delta（干净 = no-op，covered_ord 报当前链水位不推进 manifest）。
    plugin::FlushResult flush(const plugin::FlushRequest& req) override;
    // S18-7（设计 §3.9）：merge 收尾——死 posting 压实经 run_serialized 投递
    // reducer 静止点（先于宿主随后的成对保存点 RunFn，FIFO 顺序涌现 = 旧
    // 「compact 在前、ckpt 在后」硬编码序）。P4 保持无条件提交（阈值 0.2
    // 与旧 kMergeCompactDeadRatio 一致；dead_ratio 决策下沉留 P5）。
    void on_merge_commit(const plugin::MergeCommitEvent&) override;
    // S14-4：强制下次 flush 写全量 base（链坍缩；close/compact/rebuild 后）。
    void force_rebase() noexcept {
        rebase_needed_.store(true, std::memory_order_relaxed);
    }
    [[nodiscard]] bool rebase_needed() const noexcept {
        return rebase_needed_.load(std::memory_order_relaxed);
    }

    // ---- 写（reducer 单写者；docmap 行由宿主先落，本层只写倒排/回填）----
    // 单文本核心：分析 + doc_len 回填 + 默认域倒排 + 高亮原文 + 缓存失效。
    void apply_text(std::string_view key, std::uint64_t ord,
                    std::string_view text);
    // Map 阶段（纯 const 函数，可并发）：analyze 各字段 + catch-all 合并。
    [[nodiscard]] search::ReduceJob map_analyze(
        std::string_view key, std::uint64_t ord,
        std::span<const std::pair<std::string_view, std::string_view>> fields,
        std::uint32_t file_id, std::uint64_t offset,
        std::uint32_t total_sz, std::uint64_t tstamp) const;
    // Reduce 阶段（原 reduce_apply 的 BM25 半边；向量半边归 VectorPlugin）。
    // S23-M4：非 const 版 move doc_text 进原文 LRU（生产流水线路径）；
    // const 版兼容 shim/降级路径（仅 doc_text 多一次拷贝）。
    void apply_job(search::ReduceJob& job);
    void apply_job(const search::ReduceJob& job);
    // 删除的 BM25 统计扣减半边（docmap 删除/日志由宿主 Index 自记账）。
    void on_delete(std::string_view key, std::uint64_t tomb_ord,
                   std::uint64_t prior_ord);

    // ---- 查询面（线程安全，语义与原 SearchLayer 相同）----
    // filter 非空时 meta 后过滤（无 meta 的文档不通过）。后过滤 / 全局判活
    // 丢掉候选致命中不足 k 时**翻倍补取**，直到凑满 k 或候选穷尽——返回
    // 少于 k 条即「满足条件的就这么多」（下游反馈 2026-10-06 第 1 条）。
    [[nodiscard]] std::expected<std::vector<search::SearchHit>,
                                search::SearchError>
    search_text(std::string_view query, std::size_t k,
                const bm25::Bm25Params* params_override = nullptr,
                const meta::MetaFilter* filter = nullptr) const;
    [[nodiscard]] std::expected<std::vector<search::SearchHit>,
                                search::SearchError>
    search_phrase(std::string_view query, std::size_t k,
                  const bm25::Bm25Params* params_override = nullptr,
                  const meta::MetaFilter* filter = nullptr) const;
    [[nodiscard]] std::expected<std::vector<search::SearchHit>,
                                search::SearchError>
    search_near(std::string_view query, std::uint32_t slop, std::size_t k,
                const bm25::Bm25Params* params_override = nullptr,
                const meta::MetaFilter* filter = nullptr) const;
    [[nodiscard]] std::expected<std::vector<search::SearchHit>,
                                search::SearchError>
    bool_search(std::string_view query, std::size_t k,
                const bm25::Bm25Params* params_override = nullptr,
                const meta::MetaFilter* filter = nullptr) const;
    [[nodiscard]] std::expected<std::vector<search::SearchHit>,
                                search::SearchError>
    search_fuzzy(std::string_view query, std::size_t k,
                 std::uint32_t max_edit_distance,
                 const bm25::Bm25Params* params_override = nullptr,
                 const meta::MetaFilter* filter = nullptr) const;
    [[nodiscard]] std::expected<std::vector<search::SearchHit>,
                                search::SearchError>
    search_fields(std::string_view query, std::size_t k,
                  const bm25::Bm25Params* params_override = nullptr,
                  const meta::MetaFilter* filter = nullptr) const;
    // 反馈 2026-11-13 #4：同 search_fields，命中附「命中的字段名列表」
    //（去重、首次命中序；默认字段记空串）。排序与语义同 search_fields。
    [[nodiscard]] std::expected<std::vector<search::SearchFieldHit>,
                                search::SearchError>
    search_fields_attributed(std::string_view query, std::size_t k,
                             const bm25::Bm25Params* params_override = nullptr,
                             const meta::MetaFilter* filter = nullptr) const;
    // S83：BM25F 多字段检索（反馈 2026-12-02 search-fields-per-field-bm25）。与 search_fields 的
    // 「逐字段各算 BM25 再乘权重相加」不同：先按文档把各字段的词频合成
    //   tf̃(t, d) = Σ_f w_f · tf_f(t, d) / (1 − b_f + b_f · dl_f(d) / avgdl_f)
    // 再对每个词饱和一次：score(d) = Σ_t boost_t · idf(t) · (tf̃ · (k1 + 1) / (k1 + tf̃) + δ)。
    //   - df(t) = 在**任一参与字段**含 t 的存活文档数（逐文档并集，精确）；N = 默认字段的存活文档数
    //     （与 term_stats(默认字段) 同口径；小于某个参与字段的文档数时取后者）；avgdl_f = 该字段 Σdl / 文档数。
    //     都是 G-on-the-fly 的全局统计，封口前后分数一致。idf = ln(1 + (N − df + 0.5) / (df + 0.5))（同 search_text）。
    //   - 单字段、权重 1、b_f = b 时与该字段的 BM25 相同（默认字段即 search_text 的分）。
    //   - query：词袋，词可带 `^boost`；不收 `+` / `-` / `field:`（字段由 fields 给）——前置条件，
    //     调用方先用 bm25f_check 校验（Cask 已做）。词过分析器与同义词展开（同 search_fields）。
    //   - 穷举打分（不剪枝）：成本 ∝ 各查询词在各参与字段的 posting 总数；没有逐字段先截 top-k 的近似。
    //   - 平局：分数降序、段次序、段内 docid 升序（同 search_fields）。
    [[nodiscard]] std::expected<std::vector<search::SearchHit>,
                                search::SearchError>
    search_fields_bm25f(std::string_view query,
                        std::span<const search::FieldWeight> fields,
                        std::size_t k,
                        const bm25::Bm25Params* params_override = nullptr,
                        const meta::MetaFilter* filter = nullptr) const;
    // S83：search_fields_bm25f 的参数校验。合法 ⇒ nullopt；否则 ⇒ 原因（英文短句，进 CaskFault）。
    // 不合法：fields 为空 / 字段重名（空串与默认字段同名）/ weight 非有限或 ≤ 0 / b 非有限或 > 1 /
    // query 里有 `+` / `-` / `field:` / boost 非有限或 ≤ 0。
    [[nodiscard]] static std::optional<std::string>
    bm25f_check(std::string_view query, std::span<const search::FieldWeight> fields);
    [[nodiscard]] std::expected<std::vector<search::SearchHit>,
                                search::SearchError>
    search_wildcard(std::string_view pattern, std::size_t k,
                    const bm25::Bm25Params* params_override = nullptr,
                    const meta::MetaFilter* filter = nullptr) const;
    [[nodiscard]] std::optional<bm25::ScoreExplanation>
    explain(std::string_view query, std::string_view key,
            const bm25::Bm25Params* params_override = nullptr) const;
    [[nodiscard]] std::expected<std::vector<search::SearchHitEx>,
                                search::SearchError>
    search_text_highlight(std::string_view query, std::size_t k,
                          const search::HighlightOptions& opts = {}) const;
    // S53：对一段给定的原文按本库分析器切高亮片段——与 `search_text_highlight` 在原文 LRU
    // 命中时**同一条路**（NFKC 归一化 + analyze_with_offsets + highlight），供宿主给冷文档
    // （LRU 未命中，从存储读回正文）补片段（Cask::search_text_highlight 的 ColdText::kLoad）。
    // 查询分不出词 / 原文里没有查询词 ⇒ 空。线程安全：是（const，只读 analyzer_）。
    [[nodiscard]] std::vector<search::Snippet>
    highlight_snippets(std::string_view query, std::string_view text,
                       const search::HighlightOptions& opts = {}) const;
    // S60：把 search_fields 查询按字段拆成「字段 → 该字段的查询词」（与
    // search_fields_attributed 同一套解析：parse_query 叶子 → 分析器 → 同义词展开）。
    // 无字段限定的词归默认字段，键为空串（对外口径）。线程安全：是（const）。
    [[nodiscard]] std::vector<std::pair<std::string, TermFreqMap>>
    field_query_terms(std::string_view query) const;
    // S60：已分好词的查询词 + 原文 ⇒ 片段（同 highlight_snippets 的后半段）。
    [[nodiscard]] std::vector<search::Snippet>
    snippets_for_terms(const TermFreqMap& query_terms, std::string_view text,
                       const search::HighlightOptions& opts = {}) const {
        if (query_terms.empty() || text.empty()) return {};
        return snippets_for(query_terms, text, opts);
    }

    // S80：用本库分析器切 text（analyze_with_offsets 原样）。query_side = false ⇒ 索引侧
    // （写文档时的切法）；true ⇒ 再加查询侧的同义词展开（search_text 对查询串做的那一步：
    // 每个词换成它所在的同义词组，组内其它词 synonym = true、偏移沿用源词）。
    // 去重后的 term 集与 search_text 实际查的词集一致。线程安全：是（const）。
    [[nodiscard]] AnalyzedText analyze_tokens(std::string_view text,
                                              bool query_side) const;
    // S80：terms 在某字段上的 N / Σdl / df——与此刻 BM25 打分（G-on-the-fly：
    // multi_segment_search / search_fields_attributed）用的**同一套数**：一次视图收集
    // （封口段 + 各 building 段，全死段除外）内逐段累加 live_doc_count / sum_doc_len /
    // doc_freq。field 空（nullopt 或 ""）⇒ 默认字段（同 search_text），否则该命名字段
    // （同 search_fields）。删除后的收敛时机见 TermStats。线程安全：是。
    [[nodiscard]] TermStats term_stats(std::optional<std::string_view> field,
                                       std::span<const std::string_view> terms) const;

    // ---- 维护 ----
    // 死点压实（S10.11）。caller 负责 legacy rebase 标志。
    std::size_t compact(double dead_ratio_threshold = 0.5);
    // 从头重建倒排：for_each_doc 回调枚举 (ord, text) 对（宿主提供 docmap
    // 遍历 + 磁盘读回），本层重新分词构建全新倒排并原子替换。
    void rebuild_index(
        const std::function<void(
            const std::function<void(std::uint64_t, const std::string&)>&)>&
            for_each_doc);
    [[nodiscard]] std::size_t total_postings() const;
    [[nodiscard]] std::size_t cache_entries() const { return cache_.size(); }

    // ---- Slice B1 testing-only flush 入口 ----
    // B1 阶段 flush_building 仅由 64K 阈值触发，单测不便写满 64K。
    // 这里暴露显式入口供 Slice B1 单测用；生产路径不会调（仍走阈值）。
    void flush_building_now() { flush_building(); }

    // ---- Slice B1 测试 / 内省访问器 ----
    // building_/segment_set_ 是 fields_ 的**镜像**（B1 阶段查询仍走 fields_，
    // B2 才切换）。测试用只读视图验证镜像一致性、flush 触发、段级删除。
    [[nodiscard]] const search::SealedSegment* building_segment() const {
        // 测试钩子:返回裸指针——对象由成员持有,temp shared_ptr 析构无碍。
        return building_.load(std::memory_order_acquire).get();
    }
    [[nodiscard]] const search::SegmentSet* segment_set() const {
        return segment_set_.get();
    }
    // S88：逐段统计（已封口段；building 段不在内）。线程安全：段清单在 shared 锁下取快照，
    // live 计数是原子读——可与写入 / 查询 / 段回收并发（并发时是某一刻的近似值）。
    [[nodiscard]] std::vector<SegmentStat> segment_stats() const;
    // S88：按死文档占比回收已封口段（Cask::compact 调）。① 全死段整段摘除；② 死文档占比
    // ≥ min_dead_ratio（且至少一篇死）的段按 merge_fan_in 个一组（0 ⇒ 8）重写成新段，循环到没有
    // 够格的段——新段不含死文档，不会再被选中。换入与 maybe_merge_segments 同一路径（登记输出 →
    // key 定位重指 → 摘除输入），清单与输入文件的删除随下一次 checkpoint（save_component_base）提交。
    // 契约：独占维护上下文（宿主 run_serialized / run_exclusive：本库应用暂停，无并发写 / 删）——
    // 与 flush 同一静止点保证；查询并发安全（输入段由 pin 续命）。
    SegmentReclaimStats reclaim_segments(double min_dead_ratio);
    // S40 内省:key 定位条目数 / 墓碑背衬串数(后者应恒等于存活墓碑数)。
    struct KeyLocationStats {
        std::size_t entries = 0;
        std::size_t tombs = 0;       // tomb 态条目
        std::size_t tomb_keys = 0;   // tomb_keys_ 背衬串
    };
    [[nodiscard]] KeyLocationStats key_location_stats() const {
        std::shared_lock lk(key_loc_mu_);
        KeyLocationStats st;
        st.entries = key_to_location_.size();
        for (const auto& [k, loc] : key_to_location_) st.tombs += loc.tomb;
        st.tomb_keys = tomb_keys_.size();
        return st;
    }

    // ---- 记账（S27-3 步骤 3:fields_ 退役,单一段侧脏位）----
    // seg_dirty_:building_ 有新文档 / 段有新 mark_dead / 段集成员变动。
    // reducer 单写者置位;flush(reducer RunFn)读 + save 成功清零。
    [[nodiscard]] bool dirty() const noexcept {
        return seg_dirty_.load(std::memory_order_relaxed);
    }
    void clear_dirty() noexcept {
        seg_dirty_.store(false, std::memory_order_relaxed);
    }

    // ---- bm25 组件 checkpoint（bm25.ckpt 文件族；S18-6 收进 flush/open）----
    [[nodiscard]] bool save_component_base(std::string_view dir,
                                           std::uint64_t watermark);
    // S23-M4：apply_job 双入口的共享实现（doc_text 所有权经右值参数注入）。
    // S27-4 P3:目标槽参数化为 apply_job_impl_in(见 BuilderPool 节)。
    // 三组件同构，收敛至 ckpt:: 共用类型（S20-1 R6）。
    // S27-3 步骤 3:save_component_delta 退役(delta 链 Slice C 已停,
    // fields_ 删除后序列化源不复存在)。
    using LoadResult = ckpt::LoadResult;
    [[nodiscard]] LoadResult load_component(std::string_view dir,
                                            std::uint64_t expected_base_wm,
                                            std::uint32_t chain_seq);

    // 链状态（Cask 转发同步）。
    using ChainState = ckpt::ChainState;
    [[nodiscard]] ChainState chain_state() const { return chain_; }
    void set_chain_state(const ChainState& st) { chain_ = st; }

private:
    // S53：已分好词的查询 + 原文 ⇒ 片段（search_text_highlight 与 highlight_snippets 共用）。
    [[nodiscard]] std::vector<search::Snippet>
    snippets_for(const TermFreqMap& query_terms, std::string_view text,
                 const search::HighlightOptions& opts) const;

    // 高亮原文 LRU（S9.3）：ord → 原文，带容量上限。只服务高亮路径；冷文档
    // 挤出后高亮降级为无片段。C1：内置 mutex（写线程 put 与查询线程 get
    // 并发）；get 返回拷贝而非内部指针，避免锁外被并发淘汰释放（UAF）。
    class DocTextLru {
    public:
        explicit DocTextLru(std::size_t cap) : cap_(cap) {}

        void put(std::uint64_t ord, std::string text) {
            if (cap_ == 0) return;
            std::lock_guard<std::mutex> lk(mu_);
            if (auto it = map_.find(ord); it != map_.end()) {
                it->second->second = std::move(text);
                lru_.splice(lru_.begin(), lru_, it->second);
                return;
            }
            lru_.emplace_front(ord, std::move(text));
            map_[ord] = lru_.begin();
            while (lru_.size() > cap_) {
                map_.erase(lru_.back().first);
                lru_.pop_back();
            }
        }

        // 命中返回原文拷贝并提升为最近使用；未命中返回 nullopt。
        std::optional<std::string> get(std::uint64_t ord) {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = map_.find(ord);
            if (it == map_.end()) return std::nullopt;
            lru_.splice(lru_.begin(), lru_, it->second);
            return it->second->second;
        }

        void erase(std::uint64_t ord) {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = map_.find(ord);
            if (it == map_.end()) return;
            lru_.erase(it->second);
            map_.erase(it);
        }

        void clear() {
            std::lock_guard<std::mutex> lk(mu_);
            lru_.clear();
            map_.clear();
        }

    private:
        std::size_t cap_;
        std::list<std::pair<std::uint64_t, std::string>> lru_;  // front=最近
        std::unordered_map<std::uint64_t,
            std::list<std::pair<std::uint64_t, std::string>>::iterator> map_;
        std::mutex mu_;
    };

    // 取或建某字段的 InvertedIndex（S8.6）。
    // S27-3 步骤 3:field_index/fields_ 退役——段集(SealedSegment 内自含
    // per-field InvertedIndex)是唯一索引载体。
    // S10-A4：字段名 intern（node 稳定 → string_view 安全）。
    std::string_view intern_field_name(std::string_view name);
    // S12-2：写路径末尾的自动 compaction 触发（reducer 线程内）。
    void maybe_auto_compact();
    // S27-3 Slice B1：Building 段阈值封口。空段 / 无 segment_set_ 直接 no-op。
    void flush_building();
    // D2：bm25 结果集 → SearchHit 物化骨架。
    [[nodiscard]] std::vector<search::SearchHit> materialize_hits(
        const std::vector<bm25::SearchResult>& results,
        const bm25::DocTable& doc_table,
        const meta::MetaFilter* filter = nullptr,
        std::size_t k = 0) const;
    // D2：phrase/near 共用——按 position 还原 query 词序。
    [[nodiscard]] std::vector<std::string> ordered_query_terms(
        std::string_view query) const;
    // S27-3 Slice B2a：收集 [SegmentSet 全段 + Building 段] 的默认字段
    // SegmentView 列表，供 search_text/phrase 等走 multi_segment_search。
    [[nodiscard]] std::vector<search::SegmentView>
    collect_default_segment_views() const;
    [[nodiscard]] std::vector<search::MultiFieldSegmentView>
    collect_multi_field_segment_views() const;

    TextPluginConfig       config_;
    const bm25::DocTable&  docs_;
    bm25::DocLenWriter&    doc_len_writer_;
    bm25::CompactionStats& stats_;
    // S10-A4：字段名 intern 池（unordered_set node 稳定）。
    std::unordered_set<std::string, StringHash, std::equal_to<>>
        field_names_intern_;
    mutable std::shared_mutex field_names_intern_mu_;
    std::unique_ptr<Analyzer> analyzer_;
    mutable search::SearchCache cache_;
    mutable DocTextLru doc_texts_;
    std::shared_ptr<const SynonymMap> synonym_map_;
    // S27-3 步骤 3:段侧脏位(初值 true——新 open 后首次 flush 恒 base)。
    // S27-4:原子化(P2 起多 builder 置位)。
    std::atomic<bool> seg_dirty_{true};
    ChainState chain_{};
    // S18-6：flush/open 自治状态。
    std::string dir_;               // open 时记录（flush 复用）
    plugin::PluginHost* host_ = nullptr;  // open 时注入（S18-7 merge 收尾用）
    std::uint64_t watermark_ = 0;   // open 后的覆盖水位（宿主定恢复起点）
    std::atomic<bool> rebase_needed_{true};  // 初值 true：未知状态一律 base

    // ---- Slice B1：Building 段镜像（为 B2 切换查询路径做准备）----
    // building_/segment_set_ 是 fields_ 的**影子**：apply_* 同时写 fields_
    // （权威）+ building_（影子）；查询仍走 fields_（B1 行为零变化），B2 才
    // 切到 [SegmentSet + Building] 归并查询（设计 §3.5）。
    //
    // key_to_location_ 用于 on_delete 段级删除定位（段内 docid 是本地序号，
    // 删除要查到该 key 当前所在的段 + 段内 docid）。在 building_ 内 →
    // building_->mark_dead；已封口入 segment_set_ → segment_set_->segment(...)->
    // mark_dead（设计 §3.4 接受 df 高估，merge 自愈）。
    static constexpr std::size_t kBuildingFlushDocThreshold = 65536;  // 可调

    // S27-4 P1:对象指针化 + LSN 守卫(docs/design/s27-4-dwpt-design.md §2)。
    // seg 统一指向 building/sealed 段对象(封口不改变对象身份 → 封口零清扫;
    // shared_ptr 钉住,全死段 drop 前其 key 必已被覆盖/删除改写,无残留)。
    // ord 用于任意到达序仲裁(旧版本 put/delete 到达即跳过——P2 并行
    // builder 的正确性核心;P1 单 reducer 全局序下为冗余保险)。
    // tomb 墓碑**保留**而非 erase——否则更旧的 put 复活成幽灵;重启随
    // rebuild_key_locations 消失。
    struct KeyLocation {
        std::shared_ptr<search::SealedSegment> seg;  // null ⟺ tomb
        DocId docid = 0;   // 段内本地 docid
        Lsn   ord   = 0;   // 本版本 LSN(仲裁键)
        bool  tomb  = false;
    };

    // S27-3 B2b 步骤 4:recovery 主路径辅件——load_component 捕获 bm25.ckpt
    // 内嵌的 kSegManifest 载荷(open 消费,从中开段集);段集载入后重建
    // key→(seg_id, docid) 定位(否则 recovery 后对 ckpt 前文档的删除/覆盖
    // 找不到段位,mark_dead 落空)。
    std::vector<std::byte> pending_seg_manifest_;
    void rebuild_key_locations();
    // 段集初始化(load_component loaded 情形 / open 未 loaded 兜底共用)。
    // S31:返回 false = 清单声明了段但载入失败(段文件损坏/缺失)——caller
    // (load_component)必须降级 watermark 0 触发全量重放重建;**不得**静默
    // 落空集(下游实测:空集 + 高水位 = 全库查询永久静默 0 命中,
    // libbitcask.md)。清单为空/不存在 → 空集是正确状态,返回 true。
    [[nodiscard]] bool init_segment_set(std::string_view dir, bool loaded);

    // ---- S45-4：分片 building 段（取代 S27-4 BuilderPool）----
    // 每个宿主分片一个 building 段：分片线程是该段的唯一写者；查询经收集器
    // load+pin 并发读（与 building_ 同款契约）。building_ 保留给无宿主的
    // standalone/测试路径与 rebuild_index。
    using BuildingSlot = ::bitcask::detail::AtomicSharedPtr<search::SealedSegment>;
    struct ShardSlot {
        BuildingSlot building;
    };
    std::vector<std::unique_ptr<ShardSlot>> shard_slots_;
    BuildingSlot& slot_for(unsigned shard) {
        return shard_slots_.empty()
                   ? building_
                   : shard_slots_[shard % shard_slots_.size()]->building;
    }
    // 自动压实请求在途（经 run_serialized 独占执行；防每次应用重复投递）。
    std::atomic<bool> compact_pending_{false};
    // S27-4 P3:apply/封口按「目标 building 槽」参数化——inline 路径用
    // building_,builder 线程用自己的槽。公开 apply_* 保持旧签名(恒指
    // building_,既有测试/standalone 语义不变)。
    void apply_text_in(BuildingSlot& slot, std::string_view key,
                       std::uint64_t ord, std::string_view text);
    void apply_job_in(BuildingSlot& slot, search::ReduceJob& job);
    void apply_job_impl_in(BuildingSlot& slot, const search::ReduceJob& job,
                           std::string&& doc_text);
    void flush_building_slot(BuildingSlot& slot);
    // S92:apply 路径的就地封口判据——文档数到 kBuildingFlushDocThreshold,或近似 RAM
    // 到「预算 / 分片数」(seal_ram_budget_bytes 是全部分片合计的预算)。
    [[nodiscard]] bool building_needs_seal(const search::SealedSegment& bld) const;
    // S45-7：flush_building 的组合并（若干分片 building 段 → 一个段文件）。
    bool merge_building_slots(const std::vector<BuildingSlot*>& group);
    // S30-P3 / S93:段合并收敛(策略见 text_plugin_config.hpp merge_fan_in)——反复选组合并,
    // 直到没有死点回收组、每层段数 < merge_fan_in(kMaxMergeRoundsPerPass 只防死循环)。返回合并组数。
    // 契约:独占维护上下文(checkpoint 的 flush、run_serialized 闭包;无宿主的 standalone =
    // 单线程)——合并期间无并发写/删/封口,查询经 pin 并发安全。
    std::size_t maybe_merge_segments();
    // S88：把 inputs 合成一个新段并换入（maybe_merge_segments / reclaim_segments 共用）。
    // 失败 ⇒ 输入原样保留、返回 false。契约同 maybe_merge_segments。
    bool merge_segment_group(
        const std::vector<std::shared_ptr<const search::SealedSegment>>& inputs,
        const std::vector<std::uint64_t>& input_ids);

    // S27-3 步骤 5:building_ 原子 shared_ptr——封口切换(reducer store)与
    // 查询读(load)并发;查询经 pin 钉住段对象跨越切换/drop。
    ::bitcask::detail::AtomicSharedPtr<search::SealedSegment> building_;
    std::unique_ptr<search::SegmentSet>      segment_set_;  // 已封口活跃段集
    // S27-3 步骤 5:key_loc_mu_ 保护 map 结构——写者全在 reducer(unique,
    // 无竞争零代价),explain 在查询线程 find(shared)。search 路径不读此表。
    // S40 读侧纪律:键是 view,只在持 key_loc_mu_ 期间比较/读取,不得带出锁外。
    mutable std::shared_mutex key_loc_mu_;
    // S40 D1(docs/design/s40-key-single-instance.md §5):键为 string_view,
    // 不再 owned。不变量 K——seg 非空 ⇒ 键字节 ∈ *seg(= seg->key_at(docid));
    // tomb ⇒ 键字节 ∈ tomb_keys_。seg 的 pin 因此恒覆盖键的背衬。
    // **改 seg/tomb 的写入只许经 k2l_assign_locked**(只改 value 不换键 =
    // 键指向不再被 pin 的旧段,段 drop 后同桶 find 读已释放内存)。
    using K2LMap = std::unordered_map<std::string_view, KeyLocation,
                                      StringHash, std::equal_to<>>;
    K2LMap key_to_location_;
    // 墓碑键的 owned 背衬(node-based:元素地址稳定)。占用 = 存活墓碑数——
    // 条目离开墓碑态时由 k2l_assign_locked 回收。与 key_to_location_ 同锁同清。
    std::unordered_set<std::string, StringHash, std::equal_to<>> tomb_keys_;
    // 登记/改写 key 定位(持 key_loc_mu_ unique)。it == end → 新插;否则经
    // node handle 换键(零分配、不 rehash)。backing 必须来自
    // loc.seg->key_at(loc.docid) 或 tomb_keys_ 元素,绝不能是调用方临时串。
    void k2l_assign_locked(K2LMap::iterator it, std::string_view backing,
                           const KeyLocation& loc);
    // 清空 key 定位与墓碑背衬(持 key_loc_mu_ unique)。
    void k2l_clear_locked() noexcept;

    // OpenContext::read_only：不封段（封段要写文件）。放在类尾，不挪动既有成员的偏移。
    bool read_only_ = false;

    // ---- S93:段数收敛(类尾追加,不挪动既有成员的偏移)----
    // 一次收敛至多做的合并组数——只防选组逻辑出错时死循环,不是时长预算:收敛欠下的活是确定的
    // (每篇文档每升一层重写一次),写入期每次封口后就还,正常一次只有 0–层数 组;15.4.3 留下的
    // 几十个碎段开库后一次还清(下游 5 万篇 62 段约 10 组)。
    static constexpr std::size_t kMaxMergeRoundsPerPass = 1024;
    // 段所在的层:floor(log_fan_in(doc_count))。fan_in 个同层段之和恰落在上一层,收敛后每层 < fan_in 段
    // ⇒ 段数 ≤ (fan_in − 1) × 层数。
    [[nodiscard]] static unsigned merge_tier(std::size_t doc_count, std::size_t fan_in) noexcept;
    // 段的 (doc_count, live_doc_count),清单序。
    struct SegCounts {
        std::size_t docs = 0;
        std::size_t live = 0;
    };
    // 段集视图(段对象指针 const / 非 const 皆可)→ SegCounts(只在 text_plugin.cpp 实例化)。
    template <class Segs>
    [[nodiscard]] static std::vector<SegCounts> seg_counts_of(const Segs& segs);
    // 从 segs(清单序)里选下一组要合并的段下标;空 = 已收敛。① 死点回收优先;② 最低的满层。
    [[nodiscard]] std::vector<std::size_t> pick_merge_group(std::span<const SegCounts> segs) const;
    // 当前段集是否需要合并。任意线程可调(查段集快照,shared 锁)。
    [[nodiscard]] bool segments_need_merge() const;
    // 写入期封口 / 开库后:需要合并就经 run_serialized 投递一次收敛(去重;无宿主或只读 = 不投递,
    // 留给 checkpoint 的 flush)。任意线程可调。
    void schedule_segment_merge();
    // 合并收敛请求在途(同 compact_pending_)。
    std::atomic<bool> merge_pending_{false};
};

}  // namespace bitcask::text
