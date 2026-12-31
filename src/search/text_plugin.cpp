// TextPlugin 实现（S18-4）。函数体自 SearchLayer 文本域平移——行为与文件
// 格式逐字节不变，只换持有方：index_ 的读面 → docs_（DocTable）、doc_len
// 回填 → doc_len_writer_（S18-1 窄接口）、压实统计 → stats_（S18-4 窄接口）。

#include "bitcask/text_plugin.hpp"

#include "bitcask/segment_merge.hpp"  // S30-P3:k-way 段合并
#include "bitcask/ckpt_chain.hpp"       // S20-2：walk_chain / remove_chain_files
#include "bitcask/search_checkpoint.hpp"
#include "bitcask/text_utils.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <limits>
#include <map>
#include <system_error>
#include <tuple>
#include "bitcask/detail/path_utf8.hpp"

namespace bitcask::text {

namespace sc = bitcask::search;
using search::kDefaultField;
using search::CacheKey;
using search::ReduceJob;
using search::SearchError;
using search::SearchHit;
using search::SearchHitEx;
using search::HighlightOptions;
using search::Snippet;

namespace {

constexpr const char* kBm25CkptName = "bm25.ckpt";

std::string comp_path(std::string_view dir) {
    return bitcask::detail::to_utf8(bitcask::detail::from_utf8(dir) / kBm25CkptName);
}

// S12-2：自动压实的节流下限（与原 SearchLayer 常量一致）。
constexpr std::uint64_t kAutoCompactMinDeaths = 1024;

// 下游反馈 2026-10-06 第 1 条：后过滤补取。首轮候选数：filter 非空多取
// K'=max(k×4, 64)（V5 原值），无 filter 按 k。
std::size_t initial_k_req(std::size_t k, const meta::MetaFilter* filter) {
    if (!filter) return k;
    constexpr auto kMax = std::numeric_limits<std::size_t>::max();
    const std::size_t kx4 = k > kMax / 4 ? kMax : k * 4;
    return std::max<std::size_t>(kx4, 64);
}

// 一轮取数的结果：候选数、物化后命中（≤k）。
struct FetchOut {
    std::size_t n_cand = 0;
    std::vector<SearchHit> hits;
};

FetchOut make_out(const std::vector<bm25::SearchResult>& results,
                  std::vector<SearchHit> hits) {
    return {results.size(), std::move(hits)};
}

// fetch(k_req) 取一轮。物化丢掉候选（filter 不过 / 全局判活不过）致命中
// < k 时把 k_req 翻倍重取，直到凑满 k 或候选穷尽。
// 穷尽判据「候选数 < k_req」对各检索路径都成立：候选集是逐段（或全局）
// top-k_req 的并集再截到 k_req——任一路取满 k_req，并集必满。
// 无 filter 时首轮通常即满足，成本不变。缓存键含 k_req，各轮各占一条。
// 同分并列由内核全序 (分数降序, 段内 docid 升序) + 跨段稳定排序决定
// （反馈第 5 条，见 sort_truncate），补取各轮的候选都是同一全序的前缀。
template <class Fetch>
std::vector<SearchHit> refetch_until_k(std::size_t k, std::size_t k_req,
                                       Fetch&& fetch) {
    for (;;) {
        auto out = fetch(k_req);
        if (out.hits.size() >= k || out.n_cand < k_req ||
            k_req > std::numeric_limits<std::size_t>::max() / 2) {
            return std::move(out.hits);
        }
        k_req *= 2;
    }
}

// 逐段并集的公共收尾：按分数**稳定**排序，截到 k_req。各段结果已是内核
// 全序 (分数降序, 段内 docid 升序)、按视图次序拼接，稳定排序即得全序
// (分数降序, 段次序, 段内 docid 升序)——小 k 结果恒为大 k 的前缀（下游
// 反馈 2026-10-06 第 5 条；此前并列按 ord 降序重排，与内核取舍不一致）。
void sort_truncate(std::vector<bm25::SearchResult>& results, std::size_t k_req) {
    std::stable_sort(results.begin(), results.end(),
                     [](const bm25::SearchResult& a, const bm25::SearchResult& b) {
                         return a.score > b.score;
                     });
    if (results.size() > k_req) results.resize(k_req);
}

}  // namespace

TextPlugin::TextPlugin(const TextPluginConfig& config,
                       const bm25::DocTable& docs,
                       bm25::DocLenWriter& doc_len,
                       bm25::CompactionStats& stats)
    : config_(config)
    , docs_(docs)
    , doc_len_writer_(doc_len)
    , stats_(stats)
    , analyzer_(AnalyzerFactory::create(config.analyzer_config))
    , cache_(config.cache_max_entries)
    , doc_texts_(config.doc_text_cache_max)
    , synonym_map_(config.synonym_map) {
    // S27-3 步骤 3:building_ 在构造期即建——fields_ 退役后它是唯一写入
    // 目标,独立用法(shim/单测,不走 plugin open)也必须可写。
    building_.store(std::make_shared<search::SealedSegment>(),
                    std::memory_order_release);
}

TextPlugin::TextPlugin(const TextPluginConfig& config,
                       const bm25::DocTable& docs,
                       bm25::DocLenWriter& doc_len,
                       bm25::CompactionStats& stats,
                       std::unique_ptr<Analyzer> injected_analyzer)
    : TextPlugin(config, docs, doc_len, stats) {
    if (injected_analyzer) analyzer_ = std::move(injected_analyzer);
}

// S27-3 步骤 3:field_index/fields_ 退役(段集是唯一索引载体)。

std::string_view TextPlugin::intern_field_name(std::string_view name) {
    // S10-A4:双检。常态(字段名已 intern)只共享锁;首次出现升级独占 emplace。
    {
        std::shared_lock lk(field_names_intern_mu_);
        auto it = field_names_intern_.find(name);
        if (it != field_names_intern_.end()) return std::string_view(*it);
    }
    std::unique_lock lk(field_names_intern_mu_);
    auto [it, _] = field_names_intern_.emplace(name);
    return std::string_view(*it);
}

void TextPlugin::apply_text(std::string_view key, std::uint64_t ord,
                            std::string_view text) {
    apply_text_in(building_, key, ord, text);  // inline/历史路径:目标恒 building_
}

void TextPlugin::apply_text_in(BuildingSlot& slot, std::string_view key,
                               std::uint64_t ord,
                            std::string_view text) {
    (void)key;
    // docmap 脏位由 Index 自记账（宿主 put_doc/set_doc_len 内部置位）。
    // 默认域倒排仅在真有词项时标脏（向量-only 文档 text 为空，不碰 bm25）。
    auto term_data = analyzer_->analyze_with_positions(text);

    std::uint32_t doc_len = 0;
    // S21-1：借用 term_data 的 key（本函数内存活到 invalidate_terms 之后），
    // 免每词一次 owning string 深拷。
    std::vector<std::string_view> changed_terms;
    changed_terms.reserve(term_data.size());
    for (auto& [term, data] : term_data) {
        doc_len += data.first;
        changed_terms.push_back(term);
    }
    doc_len_writer_.set_doc_len(ord, doc_len);  // S18-1：经窄接口回填

    // S45-2 补遗：原文 LRU 与倒排同受 LSN 守卫——put 必须在同 LSN 判重**之后**。
    // 原先 put 在前：恢复重放的重复文档照样进 LRU ⇒ 每次 open 把重放窗口内的正文
    // 深拷一遍，重开后本应冷的文档变热、去留取决于分片线程调度。
    // feedbacks/2026-11-23-reopen-replay-refills-doc-text-lru-cold-test-flaky.md
    auto put_doc_text = [&] { doc_texts_.put(ord, std::string(text)); };

    // S27-3 B2b 步骤 3:fields_ 退役——building_/段集是唯一写入目标。
    // 覆盖写先 mark_dead 旧 docid（段级 is_live 不知道宿主覆盖,B2a）。
    // 重放幂等:恢复重放 = 同 key 重加——rebuild_key_locations(步骤 4)
    // 使旧副本可定位,mark_dead 后恒一份 live,无需 ord 显式门。
    auto bld = slot.load(std::memory_order_acquire);
    if (bld && !term_data.empty()) {
        seg_dirty_.store(true, std::memory_order_relaxed);
        // S27-4 P1/P3:LSN 守卫 upsert(任意到达序安全,设计 §2)。早读仅作
        // 跳过**优化**(已见更高版本则免 add);正确性全由下方终检承担。
        {
            std::shared_lock lk(key_loc_mu_);
            // S45-2:≥(而非 >)——同 LSN = 重放/重复投递,已索引即跳过(幂等;
            // 原「同 key 重加 + 标死旧副本」每次重开全量重分析)。
            if (auto it = key_to_location_.find(key);
                it != key_to_location_.end() && it->second.ord >= ord) {
                lk.unlock();
                cache_.invalidate_terms(changed_terms);
                return;  // 乱序到达的旧版本 / 重放的同版本,不索引
            }
        }
        put_doc_text();  // 过了判重 = 本版本胜出,原文才进 LRU
        const TermPositionsMap* borrowed = &term_data;
        const search::SealedSegment::FieldInput fin{search::kDefaultField,
                                                     borrowed};
        const DocId docid = bld->add(
            std::string(key), ord,
            std::span<const search::SealedSegment::FieldInput>(&fin, 1),
            doc_len);
        // 终检登记 = 唯一 mark_dead 责任点(S27-4 P3):B>1 时「读 prior →
        // 标死 prior → 登记」三步间隙可被并发 put/delete 插入——早标死会
        // 漏掉间隙登记的中间版本,终检败者若不自标则成无人指向的幽灵。
        // unique 锁内裁决:胜 → 捕获被顶替者锁外标死;败 → 自标刚 add 行。
        KeyLocation displaced{};
        bool lost = false;
        {
            std::unique_lock lk(key_loc_mu_);
            auto it = key_to_location_.find(key);
            if (it == key_to_location_.end() || it->second.ord < ord) {
                if (it != key_to_location_.end()) displaced = it->second;
                // S40:换键到本段存储(不变量 K)——不可只改 value。
                k2l_assign_locked(it, bld->key_at(docid),
                                  KeyLocation{bld, docid, ord, false});
            } else {
                lost = true;
            }
        }
        if (lost) {
            (void)bld->mark_dead(docid);
        } else if (!displaced.tomb && displaced.seg) {
            (void)displaced.seg->mark_dead(displaced.docid);
        }
        if (building_needs_seal(*bld)) {
            flush_building_slot(slot);  // S30-P2 / S92:RAM 预算就地封口
            schedule_segment_merge();   // S93:封出的小段尽早合并,不等 checkpoint
        }
    } else {
        // 无在建段 / 无可索引词项(向量-only、全停用词):没有 LSN 守卫可查,原文照进 LRU。
        put_doc_text();
    }

    // S9.2：只失效查询词与本文档词集有交集的缓存条目。
    cache_.invalidate_terms(changed_terms);
    maybe_auto_compact();  // S12-2
}

// S6 索引流水线的 **Map 阶段**（设计稿 §3）。**纯 const 函数**：只读
// analyzer_（const 配置态，cppjieba Cut 亦 const 线程安全），对每个字段跑
// NFKC + 分词 + 位置，**不碰任何共享可变态** → 可在 N 个 map worker 上对不同
// 文档**并发**调用（F7 不变量，TSan 已验证）。产出 owning `ReduceJob`，由
// reducer 线程按 ord 序串行 apply。catch-all 合并见下方注释。
ReduceJob TextPlugin::map_analyze(
    std::string_view key, std::uint64_t ord,
    std::span<const std::pair<std::string_view, std::string_view>> fields,
    std::uint32_t file_id, std::uint64_t offset,
    std::uint32_t total_sz, std::uint64_t tstamp) const {
    ReduceJob job;
    job.key      = std::string(key);
    job.ord      = ord;
    job.file_id  = file_id;
    job.offset   = offset;
    job.total_sz = total_sz;
    job.tstamp   = tstamp;

    // catch-all（S8.6 + O5）：把非默认字段词项合并进默认字段，使
    // search_text/phrase/near（只查默认字段）也能命中多字段文档。O5：直接
    // 合并各字段分词结果（免整体重新分词），position 按字段顺序平移
    // ca_pos_base。字段内相对位置不变（phrase/near 字段内语义不变）；跨字段
    // 间隔取「字段最大 position + 1」。
    TermPositionsMap ca_data;
    std::uint32_t ca_pos_base = 0;
    job.fields.reserve(fields.size());  // S26-3b：免逐字段扩容

    for (auto& [fname, ftext] : fields) {
        const std::string_view field = fname.empty() ? kDefaultField : fname;
        auto term_data = analyzer_->analyze_with_positions(ftext);
        std::uint32_t flen = 0;
        for (auto& [_, data] : term_data) flen += data.first;

        const bool is_default = (field == kDefaultField);

        if (is_default && !config_.index_catch_all) {
            // catch-all 关闭:kDefaultField 走直接写入(保持 S26-2 语义)
            job.wrote_default = true;
        } else if (config_.index_catch_all && !term_data.empty()) {
            // S28-1 + S8.6:catch-all 合并(kDefaultField + 命名字段统一进 ca_data)。
            // S28-1 修复:catch-all 开启时 kDefaultField 词项(doc.text)也合并进
            // ca_data → apply_job_impl 单次 add_doc(kDefaultField, ca_data) 写入
            // 全部词项(doc.text + 命名字段),避免水位幂等保护冲突。
            std::uint32_t field_max_pos = 0;
            for (auto& [term, data] : term_data) {
                auto& [tf, positions] = data;
                auto& [ca_tf, ca_positions] = ca_data[term];
                ca_tf += tf;
                for (auto p : positions) {
                    ca_positions.push_back(p + ca_pos_base);
                    if (p > field_max_pos) field_max_pos = p;
                }
            }
            job.ca_len += flen;
            ca_pos_base += field_max_pos + 1;
        }

        // S28-1:catch-all 开启时 kDefaultField 不 push job.fields(catch-all
        // 统一写 ca_data);否则 push(命名字段直接写入 + catch-all 关闭时
        // kDefaultField 直接写入)。
        if (!(is_default && config_.index_catch_all)) {
            job.fields.push_back(ReduceJob::FieldResult{
                std::string(field), std::move(term_data), flen});
        }
        job.total_doc_len += flen;
    }

    job.ca_data = std::move(ca_data);
    // 高亮：默认字段原文（多字段高亮的精细化留待后续）。
    // S26-3a：高亮 LRU 关闭（doc_text_cache_max==0，apply_job_impl put 恒丢弃）
    // 时跳过整段正文深拷（O(V)/doc）——config 语义本就是「0 → 无高亮片段」。
    job.doc_text = (config_.doc_text_cache_max == 0 || fields.empty())
                       ? std::string{}
                       : std::string(fields.front().second);
    return job;
}

// Reduce 阶段的 BM25 半边（原 reduce_apply 去掉 on_vector；向量半边归
// VectorPlugin，由 SearchLayer shim / S18-5 起的宿主扇出编排）。reducer
// 单写者、严格 ord 序（reorder buffer 保证）。
// 步骤：① 侧表 ord_field_lens_ 记字段长 ② 各字段 add_doc 进倒排 ③ catch-all
// 合并默认字段 ④ doc_len 回填（docmap 行本体与 meta 由宿主先落）⑤ 高亮原文
// ⑥ 失效查询缓存。
// S23-M4：双入口共享 impl——生产流水线（on_put 持有可变 TextPrepared::job）
// 走非 const 版把 doc_text move 进原文 LRU（每文档省一次全文深拷）；shim/
// 空 job 降级走 const 版，仅 doc_text 付一次拷贝，其余行为零差异。
void TextPlugin::apply_job(ReduceJob& job) {
    apply_job_impl_in(building_, job, std::move(job.doc_text));
}

void TextPlugin::apply_job(const ReduceJob& job) {
    apply_job_impl_in(building_, job, std::string(job.doc_text));
}

void TextPlugin::apply_job_in(BuildingSlot& slot, ReduceJob& job) {
    apply_job_impl_in(slot, job, std::move(job.doc_text));
}

void TextPlugin::apply_job_impl_in(BuildingSlot& slot, const ReduceJob& job,
                                   std::string&& doc_text) {
    // S6-P2: 空 job 守卫（prepare 抛异常时 adapter 送来空 job）。
    // key+fields 都空 = map_analyze 未产出，跳过 apply；reducer 仍推进 ord。
    if (job.key.empty() && job.fields.empty()) return;
    // S27-3 B2b 步骤 3:fields_/ord_field_lens_ 退役——building_/段集是唯一
    // 写入目标(倒排 + 字段统计都在段内 InvertedIndex 自含)。

    // S16-2：docmap 行与 meta 由宿主（流水线）/caller（standalone・recover）
    // 先落；分析产物 doc_len 在此回填（宿主不做分析拿不到 token 数）。
    doc_len_writer_.set_doc_len(job.ord, job.total_doc_len);
    // S45-2 补遗：原文 LRU 与倒排同受 LSN 守卫——put 必须在同 LSN 判重**之后**
    // （同 apply_text_in；重放的重复文档不再深拷进 LRU）。
    auto put_doc_text = [&] {
        if (!doc_text.empty()) doc_texts_.put(job.ord, std::move(doc_text));
    };
    // S13-P1：S9.2 选择性失效——job 已物化本文档全部词集（各字段 terms +
    // catch-all）。BM25 全局统计漂移是 S9.2 已接受的 near-real-time 近似。
    // S21-1：借用 job 的 term key（job 存活覆盖本调用），免 owning 深拷。
    std::vector<std::string_view> changed_terms;
    {
        std::size_t est = job.ca_data.size();
        for (const auto& f : job.fields) est += f.terms.size();
        changed_terms.reserve(est);
    }
    for (const auto& f : job.fields) {
        for (const auto& [term, data] : f.terms) changed_terms.push_back(term);
    }
    for (const auto& [term, data] : job.ca_data) changed_terms.push_back(term);

    // S27-3 步骤 3:唯一写入路径(原 B1「镜像」转正)+ B2a:覆盖写先 mark_dead。
    auto bld = slot.load(std::memory_order_acquire);
    if (bld) {
        seg_dirty_.store(true, std::memory_order_relaxed);
        // S27-4 P1/P3:LSN 守卫 upsert(同 apply_text_in——早读纯优化,
        // 终检 = 唯一 mark_dead 责任点,论证见彼处)。
        {
            std::shared_lock lk(key_loc_mu_);
            if (auto it = key_to_location_.find(job.key);
                it != key_to_location_.end() && it->second.ord >= job.ord) {
                lk.unlock();
                cache_.invalidate_terms(changed_terms);
                return;  // 乱序到达的旧版本 / 重放的同版本,不索引(S45-2)
            }
        }
        put_doc_text();  // 过了判重 = 本版本胜出,原文才进 LRU
        std::vector<search::SealedSegment::FieldInput> fin;
        fin.reserve(job.fields.size() + 1);
        for (const auto& f : job.fields) {
            if (!f.terms.empty()) {
                fin.push_back({intern_field_name(f.field_name), &f.terms});
            }
        }
        if (!job.wrote_default && !job.ca_data.empty()) {
            fin.push_back({search::kDefaultField, &job.ca_data});
        }
        if (!fin.empty()) {
            const DocId docid = bld->add(std::string(job.key), job.ord,
                                          fin, job.total_doc_len);
            KeyLocation displaced{};
            bool lost = false;
            {
                std::unique_lock lk(key_loc_mu_);
                auto it = key_to_location_.find(job.key);
                if (it == key_to_location_.end() || it->second.ord < job.ord) {
                    if (it != key_to_location_.end()) displaced = it->second;
                    // S40:换键到本段存储(不变量 K)。
                    k2l_assign_locked(it, bld->key_at(docid),
                                      KeyLocation{bld, docid, job.ord, false});
                } else {
                    lost = true;
                }
            }
            if (lost) {
                (void)bld->mark_dead(docid);
            } else if (!displaced.tomb && displaced.seg) {
                (void)displaced.seg->mark_dead(displaced.docid);
            }
            if (building_needs_seal(*bld)) {
                flush_building_slot(slot);  // S30-P2 / S92:RAM 预算就地封口
                schedule_segment_merge();   // S93:封出的小段尽早合并,不等 checkpoint
            }
        }
    } else {
        // 无在建段(shim / 空 job 降级路径):没有 LSN 守卫可查,原文照进 LRU。
        put_doc_text();
    }

    cache_.invalidate_terms(changed_terms);
    maybe_auto_compact();  // S12-2：本 reducer 线程内，达阈值则压实死 posting
}

void TextPlugin::on_delete(std::string_view key, std::uint64_t tomb_ord,
                           std::uint64_t prior_ord) {
    (void)key;
    (void)tomb_ord;
    // 前置条件：docmap 行已删（宿主或 SearchLayer 二参版）。doc_len 经
    // prior_ord 从 SoA 读取——Index::remove 只翻 live/ext2ord，不清 SoA，
    // 删除后仍可读（S16-2 侦查坐实）。
    (void)prior_ord;
    // S27-3 步骤 3:fields_ 退役——删除只走段级 mark_dead(下方);段内
    // N/sum_dl 统计经 LiveChecker 排除死文档,df 高估由 merge 自愈(§3.4)。
    seg_dirty_.store(true, std::memory_order_relaxed);

    // S9.2：取被删文档词集做选择性失效。原文 LRU 命中则精确 analyze；
    // miss（冷文档被挤出）则降级为整缓存失效（安全但粗粒度）。
    // S13-P8.5：缓存本就为空时跳过整个「LRU 拷原文 + NFKC + 分词」。
    // S21-1：changed_terms 借用 tf 的 key——tf 须提出块外，存活覆盖下方
    // invalidate_terms 调用（块内声明会让 view 悬垂）。
    text::TermFreqMap tf;
    std::vector<std::string_view> changed_terms;
    bool have_terms = false;
    if (cache_.size() > 0) {
        auto text = doc_texts_.get(prior_ord);  // 拷贝(C1:并发安全)
        if (text) {
            tf = analyzer_->analyze(*text);
            changed_terms.reserve(tf.size());
            for (auto& [term, _] : tf) changed_terms.push_back(term);
            have_terms = true;
        }
    } else {
        have_terms = true;  // 空缓存：invalidate_terms(空) 即 no-op，语义等价
    }

    doc_texts_.erase(prior_ord);
    // S45-6：缓存失效挪到 mark_dead 之后（见下）——先失效后标死时，失效与
    // 标死之间开始的查询会把「仍含被删文档」的结果以新代号写回缓存。
    auto invalidate_cache = [&] {
        if (have_terms) {
            cache_.invalidate_terms(changed_terms);  // 空缓存时仅推进代号
        } else {
            cache_.invalidate();  // 原文 LRU miss：降级整缓存失效（S9.2）
        }
    };

    // S27-3 Slice B1：段级删除镜像（fields_ remove_doc 上面已做）。
    // S27-4 P1:墓碑保留 + LSN 守卫(erase 会让乱序到达的旧 put 复活;
    // 墓碑条目重启随 rebuild_key_locations 消失,设计 §2)。
    KeyLocation prior{};
    bool have_prior = false;
    {
        std::unique_lock lk(key_loc_mu_);
        auto it = key_to_location_.find(key);
        if (it != key_to_location_.end()) {
            if (it->second.ord > tomb_ord) {
                lk.unlock();
                invalidate_cache();
                return;  // 已有更新版本(put/墓碑),本删除过期
            }
            prior = it->second;
            have_prior = (prior.seg != nullptr || prior.tomb);
        }
        const KeyLocation tomb{nullptr, 0, tomb_ord, true};
        if (it != key_to_location_.end() && it->second.tomb) {
            it->second = tomb;  // 键已在 tomb_keys_(不变量 K),只改 value
        } else {
            // S40 §5.3:墓碑无段背衬 → 键字节落 tomb_keys_(node-based,地址稳定)。
            const auto& owned = *tomb_keys_.emplace(key).first;
            k2l_assign_locked(it, owned, tomb);
        }
    }
    bool seg_emptied = false;
    if (have_prior && !prior.tomb && prior.seg) {
        (void)prior.seg->mark_dead(prior.docid);
        // S81:这一删让整段全死 ⇒ 该段立即退出统计视图(N / Σdl / df 全局变了),
        // 选择性失效只碰被删文档的词,不够 ⇒ 整缓存失效。
        seg_emptied = prior.seg->live_doc_count() == 0;
    }
    if (seg_emptied) {
        cache_.invalidate();
    } else {
        invalidate_cache();
    }

    maybe_auto_compact();  // S12-2(S45-4:有宿主时投递独占维护)
}

void TextPlugin::rebuild_index(
    const std::function<void(
        const std::function<void(std::uint64_t, const std::string&)>&)>&
        for_each_doc) {
    // S27-3 步骤 3:重建目标从 fields_ 换为段世界——丢弃全部旧段(文件在
    // 下一次 checkpoint commit 时删)+ 全新 building_,回调喂入的文档进
    // building_(key 经 docmap ord→ext 反查——回调只给 (ord, text))。
    rebase_needed_.store(true, std::memory_order_relaxed);  // S18-6/S14-4
    // 契约：独占维护上下文（无并发应用）。弃各分片在建段（重建喂入走
    // inline building_）。
    for (auto& b : shard_slots_) {
        b->building.store(std::make_shared<search::SealedSegment>(),
                          std::memory_order_release);
    }
    doc_texts_.clear();
    {
        std::unique_lock lk(key_loc_mu_);
        k2l_clear_locked();
    }
    if (segment_set_) {
        std::vector<std::uint64_t> ids;
        for (const auto& e : segment_set_->entries_view()) ids.push_back(e.seg_id);
        for (auto id : ids) (void)segment_set_->drop_pending(id);
    }
    building_.store(std::make_shared<search::SealedSegment>(),
                    std::memory_order_release);
    seg_dirty_.store(true, std::memory_order_relaxed);

    for_each_doc([&](std::uint64_t ord, const std::string& text) {
        auto term_data = analyzer_->analyze_with_positions(text);
        if (term_data.empty()) return;
        auto key = docs_.ord_to_ext(ord);
        if (!key) return;  // docmap 无行(理论不可达:caller 遍历 docmap)
        std::uint32_t doc_len = 0;
        for (const auto& [t, d] : term_data) doc_len += d.first;
        const TermPositionsMap* borrowed = &term_data;
        const search::SealedSegment::FieldInput fin{search::kDefaultField,
                                                     borrowed};
        auto bld = building_.load(std::memory_order_acquire);
        const DocId docid = bld->add(
            *key, ord,
            std::span<const search::SealedSegment::FieldInput>(&fin, 1),
            doc_len);
        {
            std::unique_lock lk(key_loc_mu_);
            // S40:键取段存储(*key 是 ord_to_ext 的临时串,不可作 view 背衬)。
            k2l_assign_locked(key_to_location_.find(*key), bld->key_at(docid),
                              KeyLocation{bld, docid, ord, false});
        }
        doc_texts_.put(ord, text);
        if (bld->doc_count() >= kBuildingFlushDocThreshold) {
            flush_building();
            schedule_segment_merge();  // S93
        }
    });

    cache_.invalidate();
}

// S27-3 步骤 5:段世界压实——① building 原地删死 posting;② 全死段整段
// drop(posting 全量回收;文件在下一次 checkpoint commit 删);③ 带死段原地
// 压实(dead_dirty → 下次 checkpoint 重存)。跨段合并(Lucene consolidation,
// 段数收敛)与 legacy 段化迁移留待 S27-4 era(需 InvertedIndex 词表遍历原语)。
// 调用契约:reducer 静止点(compact 遍历 tbb map 与并发 add_doc 不兼容——
// on_merge_commit 经 run_serialized、auto 路径在 apply 内,均满足)。
std::size_t TextPlugin::compact(double dead_ratio_threshold) {
    std::size_t total = 0;
    if (auto bld = building_.load(std::memory_order_acquire)) {
        total += bld->compact_postings(dead_ratio_threshold);
    }
    // S45-4：各分片 building 段（调用契约：独占维护上下文，无并发应用）。
    for (auto& b : shard_slots_) {
        if (auto bld = b->building.load(std::memory_order_acquire)) {
            total += bld->compact_postings(dead_ratio_threshold);
        }
    }
    if (segment_set_) {
        std::vector<std::uint64_t> dead_ids;
        const auto entries = segment_set_->entries_view();
        const auto segs = segment_set_->segments_view();  // reducer 上下文
        for (std::size_t i = 0; i < entries.size(); ++i) {
            if (segs[i]->live_doc_count() == 0) {
                total += segs[i]->default_total_postings();
                dead_ids.push_back(entries[i].seg_id);
            } else {
                total += segs[i]->compact_postings(dead_ratio_threshold);
            }
        }
        for (auto id : dead_ids) {
            (void)segment_set_->drop_pending(id);  // 清单/文件随下次 ckpt commit
        }
    }
    if (total > 0) {
        rebase_needed_.store(true, std::memory_order_relaxed);
        seg_dirty_.store(true, std::memory_order_relaxed);
        cache_.invalidate();
    }
    return total;
}

std::size_t TextPlugin::total_postings() const {
    // 步骤 3:统计源换段集 + building(默认字段口径,与旧 fields_ 相当)。
    std::size_t n = 0;
    if (segment_set_) {
        for (const auto& s : segment_set_->segments_view()) {
            n += s->default_total_postings();
        }
    }
    if (auto bld = building_.load(std::memory_order_acquire)) {
        n += bld->default_total_postings();
    }
    for (const auto& b : shard_slots_) {
        if (auto bld = b->building.load(std::memory_order_acquire)) {
            n += bld->default_total_postings();
        }
    }
    return n;
}

void TextPlugin::maybe_auto_compact() {
    // S27-3 步骤 5:复活(S12-2 原节流逻辑,目标换段世界 compact)。
    // S45-4:应用在分片线程并发进行,压实(遍历段内倒排)不能在应用路径内联
    // ——有宿主时经 run_serialized 投递独占维护(compact_pending_ 防重复投递);
    // 无宿主(standalone 单线程)直跑。
    const double thr = config_.auto_compact_dead_ratio;
    if (thr <= 0.0) return;  // opt-in 关（默认）→ 零开销

    const std::uint64_t retired = stats_.retired_since_compact();
    if (retired < kAutoCompactMinDeaths) return;      // 常态早退
    if (retired < stats_.live_docs() / 2) return;     // 随 live 规模缩放

    if (!host_) {
        compact(thr);
        stats_.reset_retired_since_compact();
        return;
    }
    if (compact_pending_.exchange(true, std::memory_order_acq_rel)) return;
    host_->run_serialized([this, thr] {
        compact(thr);
        stats_.reset_retired_since_compact();
        compact_pending_.store(false, std::memory_order_release);
    });
}

// ---- 查询面（自 SearchLayer 平移，S18-4）----

// D2：bm25 结果集 → SearchHit 物化骨架。filter 非空时按 meta_blob 后过滤；
// k>0 时截断。S27-3 Slice B2a：加全局 is_live 兜底（段级 is_live 不知道宿主墓碑）。
// k = 0 = 不截断：公开入口在 S86 起已先把 k = 0 早退成空，此前带过滤的 k = 0 会走到这里、回全部命中。
std::vector<SearchHit> TextPlugin::materialize_hits(
    const std::vector<bm25::SearchResult>& results,
    const bm25::DocTable& doc_table,
    const meta::MetaFilter* filter, std::size_t k) const {
    std::vector<SearchHit> hits;
    hits.reserve(k > 0 ? std::min(k, results.size()) : results.size());
    for (auto& r : results) {
        if (!doc_table.is_live(r.ord)) continue;  // B2a：全局兜底（S18-8 段级盲区）
        if (filter) {
            if (!doc_table.eval_meta(r.ord, *filter)) continue;
        }
        auto ext_id = doc_table.ord_to_ext(r.ord);
        if (!ext_id) continue;
        hits.push_back(SearchHit{std::move(*ext_id), r.ord, r.score});
        if (k > 0 && hits.size() == k) break;  // 补取轮候选多，够 k 即停
    }
    return hits;
}

// ---- S27-3 Slice B2a：[SegmentSet + Building] 多段视图收集 ----
std::vector<search::SegmentView>
TextPlugin::collect_default_segment_views() const {
    // S27-3 步骤 5:查询侧走 snapshot(shared 锁下拷 shared_ptr)+ pin——
    // 段封口(building 切换)/段压实 drop 与查询并发,对象由 pin 续命。
    std::vector<search::SegmentView> views;
    if (segment_set_) {
        auto snap = segment_set_->snapshot();
        views.reserve(snap.size() + 1);
        for (auto& sp : snap) {
            // 全死段不进入查询视图。v2 段的 N/sum_dl/df 是封口时持久化
            // 快照，mark_dead 只翻 live 位；若全死段仍参与 G-on-the-fly
            // 聚合，会把死文档统计注入全局 BM25。恢复全量重放重建同一
            // 文档时正是「旧段全死 + 新 building 全活」形态。
            if (sp->live_doc_count() == 0) continue;
            const search::SealedSegment* seg = sp.get();
            views.push_back(search::SegmentView{
                &seg->default_term_index(), &seg->default_checker(),
                [seg](DocId d) { return std::string(seg->key_at(d)); },
                [seg](DocId d) -> Lsn { return seg->lsn_at(d); },
                sp});
        }
    }
    if (auto bld = building_.load(std::memory_order_acquire);
        bld && bld->live_doc_count() > 0) {
        const search::SealedSegment* seg = bld.get();
        views.push_back(search::SegmentView{
            &seg->default_term_index(), &seg->default_checker(),
            [seg](DocId d) { return std::string(seg->key_at(d)); },
            [seg](DocId d) -> Lsn { return seg->lsn_at(d); },
            std::move(bld)});
    }
    // S45-4:各分片 building 段(shard_slots_ 结构 open 后不变,
    // 查询线程只读遍历安全;段内容并发读契约同 building_)。
    for (const auto& b : shard_slots_) {
        if (auto bld = b->building.load(std::memory_order_acquire);
            bld && bld->live_doc_count() > 0) {
            const search::SealedSegment* seg = bld.get();
            views.push_back(search::SegmentView{
                &seg->default_term_index(), &seg->default_checker(),
                [seg](DocId d) { return std::string(seg->key_at(d)); },
                [seg](DocId d) -> Lsn { return seg->lsn_at(d); },
                std::move(bld)});
        }
    }
    return views;
}

std::vector<search::MultiFieldSegmentView>
TextPlugin::collect_multi_field_segment_views() const {
    // S27-3 步骤 5:同 collect_default_segment_views——snapshot + pin。
    std::vector<search::MultiFieldSegmentView> views;
    if (segment_set_) {
        for (auto& sp : segment_set_->snapshot()) {
            // 语义同 collect_default_segment_views：全死段不污染多字段聚合。
            if (sp->live_doc_count() == 0) continue;
            auto v = sp->multi_view();
            v.pin = sp;
            views.push_back(std::move(v));
        }
    }
    if (auto bld = building_.load(std::memory_order_acquire);
        bld && bld->live_doc_count() > 0) {
        auto v = bld->multi_view();
        v.pin = std::move(bld);
        views.push_back(std::move(v));
    }
    // S45-4:各分片 building 段(同 collect_default_segment_views)。
    for (const auto& b : shard_slots_) {
        if (auto bld = b->building.load(std::memory_order_acquire);
            bld && bld->live_doc_count() > 0) {
            auto v = bld->multi_view();
            v.pin = std::move(bld);
            views.push_back(std::move(v));
        }
    }
    return views;
}

// D2：phrase/near 共用——analyze_with_positions 还原 query 词序。
std::vector<std::string> TextPlugin::ordered_query_terms(
    std::string_view query) const {
    auto tpm = analyzer_->analyze_with_positions(query);
    std::vector<std::pair<std::uint32_t, std::string>> ordered;  // (position, term)
    for (auto& [term, data] : tpm) {
        for (auto pos : data.second) ordered.push_back({pos, term});
    }
    std::sort(ordered.begin(), ordered.end());
    std::vector<std::string> terms;
    terms.reserve(ordered.size());
    for (auto& [_, term] : ordered) terms.push_back(std::move(term));
    return terms;
}

std::expected<std::vector<SearchHit>, SearchError>
TextPlugin::search_text(std::string_view query, std::size_t k,
                         const bm25::Bm25Params* params_override,
                         const meta::MetaFilter* filter) const {
    if (k == 0) return std::vector<SearchHit>{};  // S86：k = 0 ⇒ 空，不进内核
    // S10-A1:缓存检查前置以跳过 ~20µs NLP analyze（详见 TASK.md）。
    // 安全前提:CacheKey 仅依赖 (query_type, query, k_req),不依赖 analyze 结果。
    if (query.empty()) return std::vector<SearchHit>{};

    // 分词惰性且只做一次：首轮缓存命中不付 analyze，补取轮复用。
    std::optional<std::vector<std::string>> terms;
    auto fetch = [&](std::size_t k_req) -> FetchOut {
        auto cache_key = CacheKey::make("text", query, k_req);
        // S45-6：先取缓存代号再计算——计算期间若有写入失效，put 拒收（防
        // 「旧快照结果在失效之后写回缓存」的 TOCTOU）。
        const std::uint64_t cache_gen = cache_.generation();
        auto cached = params_override
                          ? std::optional<std::vector<bm25::SearchResult>>{}
                          : cache_.get(cache_key);

        std::vector<bm25::SearchResult> results;
        if (cached) {
            results = std::move(*cached);
        } else {
            if (!terms) {
                auto term_freqs = analyzer_->analyze(query);
                terms.emplace();
                terms->reserve(term_freqs.size());
                for (auto& [term, _] : term_freqs) {
                    terms->push_back(term);
                }
                if (synonym_map_ && !terms->empty()) {
                    *terms = synonym_map_->expand_terms(*terms);
                }
            }
            if (terms->empty()) return FetchOut{};

            // S27-3 Slice B2a：走 [SegmentSet + Building] 多段 G-on-the-fly 归并。
            auto views = collect_default_segment_views();
            if (!views.empty()) {
                const auto hits = search::multi_segment_search(
                    views, *terms, k_req, params_override);
                results.reserve(hits.size());
                for (const auto& h : hits) {
                    results.push_back({h.ord, static_cast<float>(h.score)});
                }
                // multi_segment_search 已按全序给出（见 sort_truncate 注释），
                // 不再重排（S29-5 的「并列 ord 降序」重排已撤，反馈第 5 条）。
            }  // S27-3 步骤 3:fields_ 回退删除(段集唯一源)
            if (!params_override) cache_.put(cache_key, results, *terms, cache_gen);
        }
        // D2：filter 后过滤（空 meta 不通过）+ 截断到 k。
        return make_out(results, materialize_hits(results, docs_, filter, k));
    };
    // V5:filter 非空时首轮 overfetch K'=max(k×4, 64)；仍不够则翻倍补取。
    return refetch_until_k(k, initial_k_req(k, filter), fetch);
}

std::expected<std::vector<SearchHit>, SearchError>
TextPlugin::search_phrase(std::string_view query, std::size_t k,
                           const bm25::Bm25Params* params_override,
                           const meta::MetaFilter* filter) const {
    if (k == 0) return std::vector<SearchHit>{};  // S86：k = 0 ⇒ 空，不进内核
    // S10-A1:缓存检查前置（同 search_text）。
    if (query.empty()) return std::vector<SearchHit>{};

    std::optional<std::vector<std::string>> terms;
    auto fetch = [&](std::size_t k_req) -> FetchOut {
        auto cache_key = CacheKey::make("phrase", query, k_req);
        // S45-6：先取缓存代号再计算——计算期间若有写入失效，put 拒收（防
        // 「旧快照结果在失效之后写回缓存」的 TOCTOU）。
        const std::uint64_t cache_gen = cache_.generation();
        auto cached = params_override
                          ? std::optional<std::vector<bm25::SearchResult>>{}
                          : cache_.get(cache_key);

        std::vector<bm25::SearchResult> results;
        if (cached) {
            results = std::move(*cached);
        } else {
            // S9.28：短语匹配依赖查询词序——用 analyze_with_positions 还原（D2 helper）。
            if (!terms) terms = ordered_query_terms(query);
            if (terms->empty()) return FetchOut{};

            // S27-3 Slice B2a：走 [SegmentSet + Building] 逐段并集。
            auto views = collect_default_segment_views();
            if (!views.empty()) {
                // S82：各段用同一份全局 N / avgdl / df 打分（同 search_text），封口前分片 building 段的分才可比。
                const auto ext = search::global_ext_stats(views);
                for (const auto& s : views) {
                    auto seg_hits = s.inv->search_phrase(*terms, k_req, *s.live,
                                                         params_override, &ext);
                    for (auto& h : seg_hits) {
                        results.push_back({s.lsn_of(h.ord), h.score});
                    }
                }
                sort_truncate(results, k_req);
            }  // S27-3 步骤 3:fields_ 回退删除(段集唯一源)
            if (!params_override) cache_.put(cache_key, results, *terms, cache_gen);
        }
        return make_out(results, materialize_hits(results, docs_, filter, k));
    };
    return refetch_until_k(k, initial_k_req(k, filter), fetch);
}

std::expected<std::vector<SearchHit>, SearchError>
TextPlugin::search_near(std::string_view query, std::uint32_t slop, std::size_t k,
                         const bm25::Bm25Params* params_override,
                         const meta::MetaFilter* filter) const {
    if (k == 0) return std::vector<SearchHit>{};  // S86：k = 0 ⇒ 空，不进内核
    // 近邻依赖查询词序——用 analyze_with_positions 还原（D2 helper，同 phrase）。
    const auto terms = ordered_query_terms(query);
    if (terms.empty()) return std::vector<SearchHit>{};

    auto fetch = [&](std::size_t k_req) -> FetchOut {
        std::vector<bm25::SearchResult> results;
        // S27-3 Slice B2a：走 [SegmentSet + Building] 逐段并集。
        auto views = collect_default_segment_views();
        if (!views.empty()) {
            const auto ext = search::global_ext_stats(views);  // S82：同 search_phrase
            for (const auto& s : views) {
                auto seg_hits = s.inv->search_near(terms, k_req, slop, *s.live,
                                                   params_override, &ext);
                for (auto& h : seg_hits) {
                    results.push_back({s.lsn_of(h.ord), h.score});
                }
            }
            sort_truncate(results, k_req);
        }  // S27-3 步骤 3:fields_ 回退删除(段集唯一源)
        return make_out(results, materialize_hits(results, docs_, filter, k));
    };
    return refetch_until_k(k, initial_k_req(k, filter), fetch);
}

std::expected<std::vector<SearchHit>, SearchError>
TextPlugin::search_fuzzy(std::string_view query, std::size_t k, std::uint32_t max_edit_distance,
                          const bm25::Bm25Params* params_override,
                          const meta::MetaFilter* filter) const {
    if (k == 0) return std::vector<SearchHit>{};  // S86：k = 0 ⇒ 空，不进内核
    auto term_freqs = analyzer_->analyze(query);
    if (term_freqs.empty()) return std::vector<SearchHit>{};

    std::vector<std::string> terms;
    terms.reserve(term_freqs.size());
    for (auto& [term, _] : term_freqs) {
        terms.push_back(term);
    }

    auto fetch = [&](std::size_t k_req) -> FetchOut {
        std::vector<bm25::SearchResult> results;
        // S27-3 Slice B2a：走 [SegmentSet + Building] 逐段并集。
        auto views = collect_default_segment_views();
        if (!views.empty()) {
            // S82：展开出的词的 df 经 ext.df_fn 跨段求和（各段展开的词集可能不同）。
            const auto ext = search::global_ext_stats(views);
            for (const auto& s : views) {
                auto seg_hits = s.inv->search_fuzzy(terms, k_req, max_edit_distance,
                                                    *s.live, params_override, &ext);
                for (auto& h : seg_hits) {
                    results.push_back({s.lsn_of(h.ord), h.score});
                }
            }
            sort_truncate(results, k_req);
        }  // S27-3 步骤 3:fields_ 回退删除(段集唯一源)
        return make_out(results, materialize_hits(results, docs_, filter, k));
    };
    return refetch_until_k(k, initial_k_req(k, filter), fetch);
}

std::expected<std::vector<SearchHit>, SearchError>
TextPlugin::bool_search(std::string_view query, std::size_t k,
                         const bm25::Bm25Params* params_override,
                         const meta::MetaFilter* filter) const {
    if (k == 0) return std::vector<SearchHit>{};  // S86：k = 0 ⇒ 空，不进内核
    // S10-A1:缓存检查前置（同 search_text）。
    if (query.empty()) return std::vector<SearchHit>{};

    // S13-D9：含 '(' 或 '"' 的查询走树路径（递归下降 + 集合求值）；
    // 其余仍走扁平路径——既有查询行为位级不变。
    const bool tree_syntax =
        query.find('(') != std::string_view::npos ||
        query.find('"') != std::string_view::npos;
    // 解析惰性且只做一次（同 search_text 的 terms）。
    std::optional<bm25::QueryNode> query_node;
    auto fetch = [&](std::size_t k_req) -> FetchOut {
        auto cache_key = CacheKey::make("bool", query, k_req);
        // S45-6：先取缓存代号再计算——计算期间若有写入失效，put 拒收（防
        // 「旧快照结果在失效之后写回缓存」的 TOCTOU）。
        const std::uint64_t cache_gen = cache_.generation();
        auto cached = params_override
                          ? std::optional<std::vector<bm25::SearchResult>>{}
                          : cache_.get(cache_key);

        std::vector<bm25::SearchResult> results;
        if (cached) {
            results = std::move(*cached);
        } else {
            if (!query_node) {
                query_node = tree_syntax ? bitcask::bm25::parse_query_tree(query)
                                         : bitcask::bm25::parse_query(query);
                if (tree_syntax) {
                    // 短语叶子：analyzer 切词填 phrase_terms（有序）。
                    std::function<void(bm25::QueryNode&)> fill =
                        [&](bm25::QueryNode& node) {
                        if (node.is_phrase) {
                            node.phrase_terms = ordered_query_terms(node.term);
                            return;
                        }
                        for (auto& c : node.children) fill(c);
                    };
                    fill(*query_node);
                }
            }
            if (query_node->term.empty() && query_node->children.empty()) {
                return FetchOut{};
            }

            // S27-3 Slice B2a：走 [SegmentSet + Building] 逐段并集。
            auto views = collect_default_segment_views();
            if (!views.empty()) {
                // S82：各段用同一份全局 N / avgdl / df 打分（同 search_text）。此前逐段用段内统计，
                // 封口前分片 building 段之间分数不可比：同样的正文分不同、可选叶子的加分被淹没。
                const auto ext = search::global_ext_stats(views);
                for (const auto& s : views) {
                    auto seg_hits =
                        tree_syntax
                            ? s.inv->bool_search_tree(*query_node, k_req, *s.live,
                                                      params_override, &ext)
                            : s.inv->bool_search(*query_node, k_req, *s.live,
                                                 params_override, &ext);
                    for (auto& h : seg_hits) {
                        results.push_back({s.lsn_of(h.ord), h.score});
                    }
                }
                sort_truncate(results, k_req);
            }  // S27-3 步骤 3:fields_ 回退删除(段集唯一源)
            if (!params_override && !results.empty()) {
                // 收集 MUST/SHOULD/MUST_NOT 全部叶子词，作为该缓存条目的词集。
                std::vector<std::string> must, should, must_not;
                bm25::collect_terms(*query_node, must, should, must_not);
                std::vector<std::string> cterms = std::move(must);
                cterms.insert(cterms.end(), should.begin(), should.end());
                cterms.insert(cterms.end(), must_not.begin(), must_not.end());
                cache_.put(cache_key, results, std::move(cterms), cache_gen);
            }
        }
        return make_out(results, materialize_hits(results, docs_, filter, k));
    };
    return refetch_until_k(k, initial_k_req(k, filter), fetch);
}

std::optional<bm25::ScoreExplanation>
TextPlugin::explain(std::string_view query, std::string_view key,
                     const bm25::Bm25Params* params_override) const {
    auto ord = docs_.ord_of(key);
    if (!ord) return std::nullopt;

    auto term_freqs = analyzer_->analyze(query);
    std::vector<std::string> terms;
    terms.reserve(term_freqs.size());
    for (auto& [term, _] : term_freqs) terms.push_back(term);

    // S27-3 Slice B2a：段级 explain（用 key_to_location_ 找段，段内 LiveChecker）。
    // drain_plugins 提供 HB（reducer 写 key_to_location_ 先于查询读）。
    // S27-3 步骤 5:key_loc_mu_ shared 下取定位快照 + shared_ptr 钉住段
    // 对象(查询线程 vs reducer 写表/封口/drop 全并发安全)。
    KeyLocation loc{};
    bool have_loc = false;
    {
        std::shared_lock lk(key_loc_mu_);
        if (auto it = key_to_location_.find(key);
            it != key_to_location_.end()) {
            loc = it->second;
            have_loc = true;
        }
    }
    if (have_loc && !loc.tomb && loc.seg) {
        // S27-4 P1:loc.seg 即段对象 shared_ptr(天然 pin)。
        const auto& seg = *loc.seg;
        return seg.default_term_index().explain(terms, loc.docid,
                                                 seg.default_checker(),
                                                 params_override);
    }
    // S27-3 步骤 3:fields_ fallback 删除——key_to_location_ 由 recovery
    // 重建(步骤 4),未命中即该 key 无文本索引。
    return bm25::ScoreExplanation{};
}

std::expected<std::vector<SearchHit>, SearchError>
TextPlugin::search_wildcard(std::string_view pattern, std::size_t k,
                             const bm25::Bm25Params* params_override,
                             const meta::MetaFilter* filter) const {
    if (k == 0) return std::vector<SearchHit>{};  // S86：k = 0 ⇒ 空，不进内核
    const std::string pat(pattern);
    auto fetch = [&](std::size_t k_req) -> FetchOut {
        std::vector<bm25::SearchResult> results;
        // S27-3 Slice B2a：走 [SegmentSet + Building] 逐段并集。
        auto views = collect_default_segment_views();
        if (!views.empty()) {
            const auto ext = search::global_ext_stats(views);  // S82：同 search_fuzzy
            for (const auto& s : views) {
                auto seg_hits = s.inv->search_wildcard(pat, k_req, *s.live,
                                                       params_override, &ext);
                for (auto& h : seg_hits) {
                    results.push_back({s.lsn_of(h.ord), h.score});
                }
            }
            sort_truncate(results, k_req);
        }  // S27-3 步骤 3:fields_ 回退删除(段集唯一源)
        return make_out(results, materialize_hits(results, docs_, filter, k));
    };
    return refetch_until_k(k, initial_k_req(k, filter), fetch);
}

std::expected<std::vector<SearchHit>, SearchError>
TextPlugin::search_fields(std::string_view query, std::size_t k,
                           const bm25::Bm25Params* params_override,
                           const meta::MetaFilter* filter) const {
    auto attributed = search_fields_attributed(query, k, params_override, filter);
    if (!attributed) return std::unexpected(attributed.error());
    std::vector<SearchHit> hits;
    hits.reserve(attributed->size());
    for (auto& h : *attributed) hits.push_back(SearchHit{std::move(h.key), h.ord, h.score});
    return hits;
}

std::expected<std::vector<search::SearchFieldHit>, SearchError>
TextPlugin::search_fields_attributed(std::string_view query, std::size_t k,
                                     const bm25::Bm25Params* params_override,
                                     const meta::MetaFilter* filter) const {
    if (k == 0) return std::vector<search::SearchFieldHit>{};  // S86：k = 0 ⇒ 空，不进内核
    auto qnode = bitcask::bm25::parse_query(query);

    std::vector<const bm25::QueryNode*> leaves;
    std::function<void(const bm25::QueryNode&)> walk = [&](const bm25::QueryNode& n) {
        if (!n.term.empty()) { leaves.push_back(&n); return; }
        for (auto& c : n.children) walk(c);
    };
    walk(qnode);
    if (leaves.empty()) return std::vector<search::SearchFieldHit>{};

    std::unordered_map<std::string, std::vector<std::pair<std::string,float>>> by_field;
    for (auto* leaf : leaves) {
        std::string field = leaf->field.empty() ? std::string(kDefaultField) : leaf->field;
        auto tf = analyzer_->analyze(leaf->term);
        for (auto& [norm_term, _] : tf) {
            by_field[field].push_back({norm_term, leaf->boost});
        }
    }

    // 归属版 fetch：FetchOut 是 SearchHit 形状，这里单独写一轮取数 +
    // 补取循环（同 refetch_until_k 的判据；候选计数语义一致）。
    struct Acc {
        double score = 0.0;
        std::size_t seg = 0;
        std::uint64_t docid = 0;
        std::vector<std::string> fields;  // 首次命中序，去重
    };
    // 每字段的 boost 分组（同义词展开后）——与段无关，算一次。
    std::unordered_map<std::string, std::map<float, std::vector<std::string>>,
                       StringHash, std::equal_to<>>
        field_groups;
    for (auto& [field, tbs] : by_field) {
        auto& groups = field_groups[field];
        for (auto& [t, boost] : tbs) {
            auto expanded = synonym_map_ ? synonym_map_->expand(t)
                                         : std::span<const std::string>{};
            if (expanded.empty()) expanded = {&t, 1};
            auto& g = groups[boost];
            g.insert(g.end(), expanded.begin(), expanded.end());
        }
    }

    auto fetch = [&](std::size_t k_req)
        -> std::pair<std::size_t, std::vector<search::SearchFieldHit>> {
        // S27-3 Slice B2a：逐段逐字段 + boost 累加（同 fields_ 逻辑，换段集源）。
        // 按 LSN 累加（一个文档只在一个段）；记其 (段次序, 段内 docid) 作全序的
        // 平局键——与 sort_truncate 同序（反馈第 5 条）。
        std::unordered_map<std::uint64_t, Acc> acc;
        auto seg_views = collect_multi_field_segment_views();

        // S56（反馈 2026-11-19 search-fields-local-stats ①）：每字段跨段聚合
        // N / sum_dl / df（G-on-the-fly，同 multi_segment_search /
        // multi_field_segment_search），各段用同一 idf / avgdl 打分。此前逐段
        // 用本段本地统计——S45-4 后新文档按 key 哈希散在各分片 building 段，
        // 各算各的 idf，同一查询重开（合并落盘）前后分数与顺序都变，且默认
        // 字段查询与 search_text 对不上。
        struct FieldExt {
            std::vector<std::pair<std::string, std::uint64_t>> df;
            bm25::ExtStats ext;
        };
        std::unordered_map<std::string, FieldExt, StringHash, std::equal_to<>>
            field_ext;
        for (const auto& [field, groups] : field_groups) {
            auto& fe = field_ext[field];
            for (const auto& [boost, gterms] : groups) {
                for (const auto& t : gterms) {
                    if (std::none_of(fe.df.begin(), fe.df.end(),
                                     [&t](const auto& p) { return p.first == t; })) {
                        fe.df.emplace_back(t, 0);
                    }
                }
            }
        }
        for (const auto& sv : seg_views) {
            for (const auto& fv : sv.fields) {
                auto it = field_ext.find(fv.field_name);
                if (it == field_ext.end()) continue;
                auto& fe = it->second;
                fe.ext.N += fv.inv->live_doc_count();
                fe.ext.sum_dl += fv.inv->sum_doc_len();
                for (auto& [t, df] : fe.df) df += fv.inv->doc_freq(t);
            }
        }
        for (auto& [_, fe] : field_ext) fe.ext.df = &fe.df;

        for (std::size_t si = 0; si < seg_views.size(); ++si) {
            const auto& sv = seg_views[si];
            for (const auto& fv : sv.fields) {
                auto fgi = field_groups.find(fv.field_name);
                if (fgi == field_groups.end()) continue;
                const bm25::ExtStats* ext = &field_ext.find(fv.field_name)->second.ext;
                // S56 ②：dl 取该字段自身词数（fv.live），与该字段 avgdl 同口径。
                const bm25::LiveChecker& live =
                    fv.live ? *fv.live : static_cast<const bm25::LiveChecker&>(*sv.seg);
                for (const auto& [boost, gterms] : fgi->second) {
                    auto res = fv.inv->search(gterms, k_req, live, params_override, ext);
                    for (auto& r : res) {
                        auto& a = acc[sv.seg->lsn_at(r.ord)];
                        a.score += static_cast<double>(r.score) * boost;
                        a.seg = si;
                        a.docid = r.ord;
                        // 反馈 2026-11-13 #4：记录命中的字段（去重、首次命中序）。
                        std::string fname(fv.field_name);
                        if (fname == kDefaultField) fname.clear();  // 默认字段对外记空串
                        if (std::find(a.fields.begin(), a.fields.end(), fname) ==
                            a.fields.end()) {
                            a.fields.push_back(std::move(fname));
                        }
                    }
                }
            }
        }  // S27-3 步骤 3:fields_ 回退删除(段集唯一源)

        std::vector<std::pair<std::uint64_t, Acc>> ranked(acc.begin(), acc.end());
        std::partial_sort(ranked.begin(),
                          ranked.begin() +
                              static_cast<std::ptrdiff_t>(std::min(k_req, ranked.size())),
                          ranked.end(),
                          [](const auto& a, const auto& b) {
                              // 全序：分数降序, 段次序, 段内 docid 升序。
                              if (a.second.score != b.second.score) {
                                  return a.second.score > b.second.score;
                              }
                              if (a.second.seg != b.second.seg) {
                                  return a.second.seg < b.second.seg;
                              }
                              return a.second.docid < b.second.docid;
                          });
        if (ranked.size() > k_req) ranked.resize(k_req);

        std::vector<search::SearchFieldHit> hits;
        hits.reserve(std::min(k, ranked.size()));
        for (auto& [ord, a] : ranked) {
            const double score = a.score;
            if (hits.size() >= k) break;
            if (!docs_.is_live(ord)) continue;  // B2a：全局兜底（S18-8 段级盲区）
            if (filter && !docs_.eval_meta(ord, *filter)) continue;
            auto ext_id = docs_.ord_to_ext(ord);
            if (!ext_id) continue;
            hits.push_back(search::SearchFieldHit{std::move(*ext_id), ord, score,
                                          std::move(a.fields)});
        }
        return {ranked.size(), std::move(hits)};
    };

    // 同 refetch_until_k：物化丢候选（filter / 判活 / ord_to_ext）致命中 < k
    // 时翻倍重取，直到凑满 k 或候选穷尽（候选数 < k_req）。
    std::size_t k_req = initial_k_req(k, filter);
    for (;;) {
        auto [n_cand, hits] = fetch(k_req);
        if (hits.size() >= k || n_cand < k_req ||
            k_req > std::numeric_limits<std::size_t>::max() / 2) {
            return hits;
        }
        k_req *= 2;
    }
}

// ---- S83：BM25F 多字段检索（契约见头文件）----

std::optional<std::string>
TextPlugin::bm25f_check(std::string_view query, std::span<const search::FieldWeight> fields) {
    if (fields.empty()) return std::string("bm25f: fields is empty");
    std::vector<std::string_view> seen;
    seen.reserve(fields.size());
    for (const auto& f : fields) {
        if (!std::isfinite(f.weight) || f.weight <= 0.0) {
            return std::string("bm25f: field weight must be finite and > 0");
        }
        if (!std::isfinite(f.b) || f.b > 1.0) {
            return std::string("bm25f: field b must be in [0, 1] (or < 0 for the default)");
        }
        const std::string_view name = f.field.empty() ? kDefaultField : std::string_view(f.field);
        if (std::find(seen.begin(), seen.end(), name) != seen.end()) {
            return std::string("bm25f: duplicate field");
        }
        seen.push_back(name);
    }
    const auto q = bm25::parse_query(query);
    std::optional<std::string> bad;
    std::function<void(const bm25::QueryNode&)> walk = [&](const bm25::QueryNode& n) {
        if (bad) return;
        if (!n.term.empty()) {
            if (n.op != bm25::QueryOp::SHOULD) bad = "bm25f: query must not use + / - (bag of words only)";
            else if (!n.field.empty()) bad = "bm25f: query must not use field: (fields come from the field list)";
            else if (!std::isfinite(n.boost) || n.boost <= 0.0F) bad = "bm25f: term boost must be finite and > 0";
            return;
        }
        for (const auto& c : n.children) walk(c);
    };
    walk(q);
    return bad;
}

std::expected<std::vector<SearchHit>, SearchError>
TextPlugin::search_fields_bm25f(std::string_view query,
                                std::span<const search::FieldWeight> fields,
                                std::size_t k,
                                const bm25::Bm25Params* params_override,
                                const meta::MetaFilter* filter) const {
    if (k == 0 || fields.empty()) return std::vector<SearchHit>{};
    // 段的打分参数一律是 Bm25Params{}（见 segment.hpp 字段倒排的构造），这里同口径。
    const bm25::Bm25Params params = params_override ? *params_override : bm25::Bm25Params{};
    const double k1 = static_cast<double>(params.k1);

    // 1) 查询词：词袋叶子 → 分析器 → 同义词展开；同词取最大 boost（同 bool_tree_impl 的去重口径）。
    //    不合法的叶子（+ / - / field:，前置条件由 bm25f_check 保证）跳过，不抛。
    std::vector<std::pair<std::string, float>> terms;
    std::function<void(const bm25::QueryNode&)> walk = [&](const bm25::QueryNode& n) {
        if (!n.term.empty()) {
            if (n.op != bm25::QueryOp::SHOULD || !n.field.empty() || !(n.boost > 0.0F)) return;
            for (auto& [norm, _] : analyzer_->analyze(n.term)) {
                auto expanded = synonym_map_ ? synonym_map_->expand(norm) : std::span<const std::string>{};
                if (expanded.empty()) expanded = {&norm, 1};
                for (const auto& t : expanded) terms.emplace_back(t, n.boost);
            }
            return;
        }
        for (const auto& c : n.children) walk(c);
    };
    walk(bm25::parse_query(query));
    std::sort(terms.begin(), terms.end(), [](const auto& a, const auto& b) {
        return a.first < b.first || (a.first == b.first && a.second > b.second);
    });
    terms.erase(std::unique(terms.begin(), terms.end(),
                            [](const auto& a, const auto& b) { return a.first == b.first; }),
                terms.end());
    if (terms.empty()) return std::vector<SearchHit>{};

    // 2) 参与字段 + 全局统计（一次视图收集；N 另取默认字段，同 term_stats）。
    struct Fld {
        std::string_view name;
        double w = 1.0;
        double b = 0.75;
        std::uint64_t n = 0;
        std::uint64_t sum_dl = 0;
        double avgdl = 1.0;
    };
    std::vector<Fld> flds;
    flds.reserve(fields.size());
    for (const auto& f : fields) {
        if (!(f.weight > 0.0) || !std::isfinite(f.weight)) continue;
        Fld x;
        x.name = f.field.empty() ? kDefaultField : std::string_view(f.field);
        x.w = f.weight;
        x.b = f.b < 0.0 ? static_cast<double>(params.b) : std::min(f.b, 1.0);
        flds.push_back(x);
    }
    auto find_fld = [&flds](std::string_view name) -> const Fld* {
        for (const auto& f : flds) if (f.name == name) return &f;
        return nullptr;
    };
    auto seg_views = collect_multi_field_segment_views();
    for (const auto& sv : seg_views) {
        for (const auto& fv : sv.fields) {
            for (auto& f : flds) {
                if (f.name != fv.field_name) continue;
                f.n += fv.inv->live_doc_count();
                f.sum_dl += fv.inv->sum_doc_len();
            }
        }
    }
    std::uint64_t N = 0;
    for (const auto& s : collect_default_segment_views()) N += s.inv->live_doc_count();
    for (auto& f : flds) {
        f.avgdl = (f.n > 0 && f.sum_dl > 0) ? static_cast<double>(f.sum_dl) / static_cast<double>(f.n) : 1.0;
        N = std::max(N, f.n);
    }

    // 3) 逐词：跨段跨字段按文档（LSN）合成 tf̃，df = 合成后 tf̃ > 0 的文档数，再饱和一次累加到分数。
    struct Acc {
        double score = 0.0;
        std::size_t seg = 0;
        std::uint64_t docid = 0;
    };
    struct Tf {
        double tf = 0.0;
        std::size_t seg = 0;
        std::uint64_t docid = 0;
    };
    std::unordered_map<Lsn, Acc> acc;
    std::unordered_map<Lsn, Tf> tfm;
    bm25::FlatPostings fp;
    std::vector<char> live_buf;
    std::vector<std::uint32_t> dls;
    for (const auto& [term, boost] : terms) {
        tfm.clear();
        for (std::size_t si = 0; si < seg_views.size(); ++si) {
            const auto& sv = seg_views[si];
            for (const auto& fv : sv.fields) {
                const Fld* f = find_fld(fv.field_name);
                if (f == nullptr) continue;
                if (!fv.inv->term_postings(term, fp) || fp.ords.empty()) continue;
                // S56 口径：存活走段、dl 取该字段自身词数（fv.live）；手搭视图没有就退回段本身。
                const bm25::LiveChecker& live =
                    fv.live ? *fv.live : static_cast<const bm25::LiveChecker&>(*sv.seg);
                live_buf.resize(fp.ords.size());
                live.fill_is_live(fp.ords, live_buf);
                dls.resize(fp.ords.size());
                live.fill_doc_lens(fp.ords, dls);
                for (std::size_t i = 0; i < fp.ords.size(); ++i) {
                    if (!live_buf[i] || fp.tfs[i] == 0) continue;
                    const double norm = 1.0 - f->b + f->b * static_cast<double>(dls[i]) / f->avgdl;
                    const double c = f->w * static_cast<double>(fp.tfs[i]) / (norm > 1e-12 ? norm : 1e-12);
                    auto& e = tfm[sv.seg->lsn_at(fp.ords[i])];
                    e.tf += c;
                    e.seg = si;
                    e.docid = fp.ords[i];
                }
            }
        }
        if (tfm.empty()) continue;
        const double df = static_cast<double>(tfm.size());
        const double idf = std::log(1.0 + (static_cast<double>(N) - df + 0.5) / (df + 0.5));
        const double wt = static_cast<double>(boost) * idf;
        for (const auto& [lsn, e] : tfm) {
            auto& a = acc[lsn];
            a.score += wt * (e.tf * (k1 + 1.0) / (k1 + e.tf) + static_cast<double>(params.delta));
            a.seg = e.seg;
            a.docid = e.docid;
        }
    }

    // 4) 排序（全序：分数降序、段次序、段内 docid 升序）后物化：判活 / filter / 外部 key，凑满 k。
    std::vector<std::pair<Lsn, Acc>> ranked(acc.begin(), acc.end());
    std::sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) {
        if (a.second.score != b.second.score) return a.second.score > b.second.score;
        if (a.second.seg != b.second.seg) return a.second.seg < b.second.seg;
        return a.second.docid < b.second.docid;
    });
    std::vector<SearchHit> hits;
    hits.reserve(std::min(k, ranked.size()));
    for (const auto& [lsn, a] : ranked) {
        if (hits.size() >= k) break;
        if (!docs_.is_live(lsn)) continue;
        if (filter && !docs_.eval_meta(lsn, *filter)) continue;
        auto ext_id = docs_.ord_to_ext(lsn);
        if (!ext_id) continue;
        hits.push_back(SearchHit{std::move(*ext_id), lsn, a.score});
    }
    return hits;
}

std::expected<std::vector<SearchHitEx>, SearchError>
TextPlugin::search_text_highlight(std::string_view query, std::size_t k,
                                   const HighlightOptions& opts) const {
    if (k == 0) return std::vector<SearchHitEx>{};  // S86：k = 0 ⇒ 空，不进内核
    auto term_freqs = analyzer_->analyze(query);
    if (term_freqs.empty()) return std::vector<SearchHitEx>{};

    auto cache_key = CacheKey::make("highlight", query, k);
    const std::uint64_t cache_gen = cache_.generation();  // S45-6（同上）
    auto cached = cache_.get(cache_key);

    std::vector<bm25::SearchResult> results;
    if (cached) {
        results = std::move(*cached);
    } else {
        std::vector<std::string> terms;
        terms.reserve(term_freqs.size());
        for (auto& [term, _] : term_freqs) {
            terms.push_back(term);
        }

        // S27-3 Slice B2a：走 [SegmentSet + Building] 多段归并（同 search_text）。
        auto views = collect_default_segment_views();
        if (!views.empty()) {
            const auto hh = search::multi_segment_search(views, terms, k);
            results.reserve(hh.size());
            for (const auto& h : hh) {
                results.push_back({h.ord, static_cast<float>(h.score)});
            }
            // 已按全序给出，不重排（同 search_text）。
        }  // S27-3 步骤 3:fields_ 回退删除(段集唯一源)
        cache_.put(cache_key, results, terms, cache_gen);
    }

    std::vector<SearchHitEx> hits;
    hits.reserve(results.size());
    for (auto& r : results) {
        auto ext_id = docs_.ord_to_ext(r.ord);
        if (!ext_id) continue;

        // S9.3：原文 LRU 命中才生成高亮片段；冷文档被挤出（miss）时降级为
        // 无片段的 hit，而非整条丢弃——保证结果集不因 LRU 容量而缩水。
        // S53：冷文档要片段 ⇒ 宿主读回正文后调 highlight_snippets（Cask ColdText::kLoad）。
        auto doc_text = doc_texts_.get(r.ord);  // 拷贝(C1)
        std::vector<Snippet> snippets;
        if (doc_text) snippets = snippets_for(term_freqs, *doc_text, opts);

        hits.push_back(SearchHitEx{
            std::move(*ext_id),
            r.ord,
            r.score,
            std::move(snippets)
        });
    }
    return hits;
}

std::vector<Snippet> TextPlugin::snippets_for(const TermFreqMap& query_terms,
                                              std::string_view text,
                                              const HighlightOptions& opts) const {
    // S9.19：analyze_with_offsets 产出的 byte offset 相对「归一化文本」，
    // 故 highlight 也必须在归一化文本上切片，否则非规范文本（全角/组合
    // 字符等）会因坐标系不一致切出乱码。NFKC 幂等，传 norm 再归一化无害。
    std::string norm = text::detail::nfkc_fold(text);
    auto token_offsets = analyzer_->analyze_with_offsets(norm);
    std::unordered_map<std::string, std::vector<text::TokenInfo>> query_token_offsets;
    for (const auto& [term, _] : query_terms) {
        auto it_token = token_offsets.find(term);
        if (it_token != token_offsets.end()) {
            query_token_offsets[term] = it_token->second;
        }
    }
    return highlight(norm, query_token_offsets, opts).snippets;
}

std::vector<std::pair<std::string, TermFreqMap>>
TextPlugin::field_query_terms(std::string_view query) const {
    // 解析与 search_fields_attributed 一致：叶子的 field 为空 ⇒ 默认字段；叶子词过
    // 分析器；同义词展开（命中可能来自同义词，片段也该标出它）。
    auto qnode = bitcask::bm25::parse_query(query);
    std::vector<const bm25::QueryNode*> leaves;
    std::function<void(const bm25::QueryNode&)> walk = [&](const bm25::QueryNode& n) {
        if (!n.term.empty()) { leaves.push_back(&n); return; }
        for (auto& c : n.children) walk(c);
    };
    walk(qnode);
    std::vector<std::pair<std::string, TermFreqMap>> out;
    auto slot = [&out](const std::string& f) -> TermFreqMap& {
        for (auto& [name, terms] : out) {
            if (name == f) return terms;
        }
        out.emplace_back(f, TermFreqMap{});
        return out.back().second;
    };
    for (auto* leaf : leaves) {
        auto& terms = slot(leaf->field);  // 空串 = 默认字段（对外口径）
        for (auto& [t, tf] : analyzer_->analyze(leaf->term)) {
            terms[t] += tf;
            if (synonym_map_) {
                for (const auto& syn : synonym_map_->expand(t)) terms.try_emplace(syn, 1);
            }
        }
    }
    return out;
}

// S80：本库分析器切词（契约见头文件）。索引侧 = apply_text_in / map_analyze 的同一次
// analyze（原文直接进分析器，分析器内部 NFKC 归一化——jieba 切的也是原文）；偏移落在
// nfkc_fold(text) 上，与分析器内部坐标系同一份（NFKC 幂等，同 snippets_for）。
AnalyzedText TextPlugin::analyze_tokens(std::string_view text,
                                        bool query_side) const {
    AnalyzedText out;
    if (!analyzer_ || text.empty()) return out;
    out.normalized = text::detail::nfkc_fold(text);
    auto ttm = analyzer_->analyze_with_offsets(text);
    std::size_t n = 0;
    for (const auto& [term, infos] : ttm) n += infos.size();
    out.tokens.reserve(n);
    for (auto& [term, infos] : ttm) {
        for (const auto& ti : infos) out.tokens.push_back(AnalyzedToken{term, ti, false});
    }
    // 查询侧：search_text 对查询词做 synonym_map_->expand_terms——每个词换成所在组
    // （组恒含该词自身）。这里逐个出现位展开，组内其它词标 synonym、偏移沿用源词。
    if (query_side && synonym_map_) {
        const std::size_t base = out.tokens.size();
        for (std::size_t i = 0; i < base; ++i) {
            for (const auto& syn : synonym_map_->expand(out.tokens[i].term)) {
                if (syn == out.tokens[i].term) continue;
                out.tokens.push_back(AnalyzedToken{syn, out.tokens[i].info, true});
            }
        }
    }
    auto key = [](const AnalyzedToken& t) {
        return std::tie(t.info.position, t.info.start_byte, t.info.end_byte,
                        t.synonym, t.term);
    };
    std::sort(out.tokens.begin(), out.tokens.end(),
              [&key](const AnalyzedToken& a, const AnalyzedToken& b) {
                  return key(a) < key(b);
              });
    // 同位同区间同词只留一条（同义词恰与同位原词相同时；原词排在前，留原词）。
    out.tokens.erase(
        std::unique(out.tokens.begin(), out.tokens.end(),
                    [](const AnalyzedToken& a, const AnalyzedToken& b) {
                        return a.term == b.term &&
                               a.info.position == b.info.position &&
                               a.info.start_byte == b.info.start_byte &&
                               a.info.end_byte == b.info.end_byte;
                    }),
        out.tokens.end());
    return out;
}

// S80：BM25 统计（契约见头文件）。累加口径逐行同 multi_segment_search 阶段 1（默认
// 字段）与 search_fields_attributed 的 field_ext（命名字段）——一次视图收集内取齐
// N / Σdl / df，不跨视图拼数。
TermStats TextPlugin::term_stats(std::optional<std::string_view> field,
                                 std::span<const std::string_view> terms) const {
    TermStats st;
    st.df.assign(terms.size(), 0);
    if (!field || field->empty() || *field == kDefaultField) {
        for (const auto& s : collect_default_segment_views()) {
            st.doc_count += s.inv->live_doc_count();
            st.sum_doc_len += s.inv->sum_doc_len();
            for (std::size_t i = 0; i < terms.size(); ++i) {
                st.df[i] += s.inv->doc_freq(terms[i]);
            }
        }
        return st;
    }
    for (const auto& sv : collect_multi_field_segment_views()) {
        for (const auto& fv : sv.fields) {
            if (fv.field_name != *field) continue;
            st.doc_count += fv.inv->live_doc_count();
            st.sum_doc_len += fv.inv->sum_doc_len();
            for (std::size_t i = 0; i < terms.size(); ++i) {
                st.df[i] += fv.inv->doc_freq(terms[i]);
            }
        }
    }
    return st;
}

std::vector<Snippet> TextPlugin::highlight_snippets(std::string_view query,
                                                    std::string_view text,
                                                    const HighlightOptions& opts) const {
    const auto query_terms = analyzer_->analyze(query);
    if (query_terms.empty() || text.empty()) return {};
    return snippets_for(query_terms, text, opts);
}


// ---- ckpt 原语（legacy 统一容器与 bm25 组件共用；S18-4）----
// 小端字节编码统一用 sc::detail::put_u*（S20-1 R7：删除本文件的转发层）。

// S27-3 步骤 3:fields_ 序列化/反序列化/delta 家族退役——bm25.ckpt 只剩
// kSegManifest(段自含 kBm25Default/kSegFields/kSegDocStore,见 segment.hpp)。

// ---- bm25 组件 checkpoint（bm25.ckpt 文件族；S17 格式不变）----

bool TextPlugin::save_component_base(std::string_view dir,
                                     std::uint64_t watermark) {
    const std::string fp = comp_path(dir);
    const std::string prev = fp + ".prev";
    // 同 docmap_ckpt.cpp 的 save_docmap_base：.prev 是崩溃恢复的回退源，
    // 轮转经 io::atomic_rename 收进 seam（纪律，非语义——fs::rename 与
    // MoveFileExW 在 Windows 上实测行为一致），失败尽力而为。完整理由见那处。
    std::error_code ec;
    if (std::filesystem::exists(bitcask::detail::from_utf8(fp), ec)) {
        (void)io::atomic_rename(fp, prev);
    }
    sc::SectionWriter sw;  // S20-1 R4
    // S27-3 步骤 3:kBm25Default/kBm25Fields 退役——倒排数据在各段文件内
    // 自含,bm25.ckpt 只承载段清单(kSegManifest)。
    // S27-3 B2b 步骤 1:段清单进 bm25.ckpt(kSegManifest,recovery 重写
    // 步骤 4 的读取源;先于 index.manifest 提交,单一 commit point 不变量
    // 见设计 §4.1)。过渡期仍提交 segments.manifest(SegmentSet::open 兼容,
    // 步骤 4 后退役)。commit 失败 → 本次 base 保存失败(盘错误,flush 上报)。
    if (segment_set_) {
        // 步骤 4:先重存有新 mark_dead 的段(live_ 位持久化——否则 ckpt 前
        // 的删除在 recovery 后复活为幽灵),再提交清单。
        if (!segment_set_->resave_dead_dirty()) return false;
        if (!segment_set_->commit()) return false;
        sw.add(sc::CkptSectionType::kSegManifest,
               segment_set_->manifest_payload());
    }
    const bool ok = !sw.empty() &&
        sc::SearchCheckpoint::write(fp, watermark, sw.sections());
    if (!ok) return false;
    sc::remove_chain_files(fp);  // 链坍缩（S20-2 R8）
    chain_ = ChainState{watermark, watermark, 1};
    clear_dirty();
    return true;
}

// S27-3 步骤 3:save_component_delta 退役(Slice C 已停用 delta 链,
// fields_ 删除后 delta 序列化源不复存在)。

// chain_seq 刻意不使用：S27-3 步骤 3 停用了 text 的 delta 链（fields_ 删除后
// delta 序列化源不复存在），本插件只读 base ckpt，没有「续到第几号 delta」可言。
// 参数保留是因为 text/vector/docmap 三个插件的 load_component 是**同一形态的
// 签名**（ckpt_chain 按统一形状驱动），vector 侧仍在用它。
TextPlugin::LoadResult
TextPlugin::load_component(std::string_view dir,
                           std::uint64_t expected_base_wm,
                           [[maybe_unused]] std::uint32_t chain_seq) {
    LoadResult result;
    const std::string fp = comp_path(dir);
    const std::string prev_path = fp + ".prev";
    auto lc = sc::SearchCheckpoint::read(fp);
    bool from_prev = false;
    if (lc && lc->watermark != expected_base_wm) lc.reset();
    if (!lc) {
        lc = sc::SearchCheckpoint::read(prev_path);
        if (lc && lc->watermark != expected_base_wm) lc.reset();
        if (lc) from_prev = true;
    }
    auto fail = [&]() {
        result.loaded = false;
        result.watermark = 0;
        result.all_segments_ok = false;
        chain_ = ChainState{};
        return result;
    };
    if (!lc) return fail();
    // S27-3 步骤 3:只认 kSegManifest(倒排在段文件内自含)。老格式 ckpt
    // (仅 kBm25Default/kBm25Fields,无 kSegManifest)→ 不认 → 退全量 fold
    // 重建段集(安全慢;legacy 迁移见步骤 5)。
    bool segments_ok = true;
    bool any = false;
    for (const auto& ls : lc->sections) {
        if (!ls.crc_ok) { segments_ok = false; continue; }
        auto st = static_cast<sc::CkptSectionType>(ls.type);
        if (st == sc::CkptSectionType::kSegManifest) {
            // 捕获内嵌段清单,open() 从它开段集(步骤 4 recovery 主路径)。
            pending_seg_manifest_.assign(ls.payload.begin(), ls.payload.end());
            any = true;
        }
    }
    if (!any) segments_ok = false;
    // S27-3 Slice C：delta 链重放退役。只读 base，chain_seq 恒 0。
    const std::uint64_t coverage = lc->watermark;
    const bool chain_ok = segments_ok && !from_prev;
    result.loaded = segments_ok && chain_ok;
    result.watermark = coverage;
    result.from_prev = from_prev;
    result.all_segments_ok = segments_ok && chain_ok;
    if (result.loaded) {
        chain_ = ChainState{expected_base_wm, coverage, /*next_seq=*/1};
        clear_dirty();
    } else {
        return fail();
    }
    // S27-3 步骤 3:段集装载下沉到此(原在 open())——shim/独立调用
    // load_component 的路径同样恢复段集。dir 为空(纯内存用法)跳过。
    // S31:段载入失败(清单声明了段但载不出)→ **响亮降级**:watermark 0 +
    // rebase,宿主全量重放重建索引(坏库自愈)。原静默空集 + 高水位会让
    // 全库查询永久返回 0 且无任何报错(下游 zhwiki 实测,libbitcask.md)。
    if (!dir.empty() && !init_segment_set(dir, /*loaded=*/true)) {
        return fail();
    }
    return result;
}

// S27-3 步骤 3/4:初始化段集——优先 bm25.ckpt 内嵌 kSegManifest(单一
// commit point 主路径),回退过渡期 segments.manifest,再回退空集。装载后
// 重建 key→(seg_id, docid) 定位。
bool TextPlugin::init_segment_set(std::string_view dir, bool loaded) {
    const std::string segs_dir = std::string(dir) + "/bm25_segments/";
    std::error_code ec;
    std::filesystem::create_directories(bitcask::detail::from_utf8(segs_dir), ec);
    // S31:是否「清单声明了段」——非空 payload 意味着必须载出段,失败要上抛
    // (原实现静默落空集,配合高水位 = 永久静默空索引,下游 zhwiki 实测踩中)。
    const bool expect_segments = loaded && !pending_seg_manifest_.empty();
    std::unique_ptr<search::SegmentSet> opened;
    if (expect_segments) {
        opened = search::SegmentSet::open_from_payload(
            segs_dir, pending_seg_manifest_, config_.mmap_verify_crc);
    }
    if (!opened) {
        opened = search::SegmentSet::open(segs_dir,
                                          config_.mmap_verify_crc);  // 过渡回退
    }
    const bool ok = opened != nullptr || !expect_segments;
    if (opened) {
        segment_set_ = std::move(opened);
    } else {
        // S52：旧段集载不进 ⇒ 从零重建，新段集**落在 segs_dir**（见 SegmentSet::fresh）。
        // 原来是默认构造（dir_ 为空）⇒ 全量重放封出的段与清单写进进程当前目录，库目录的
        // 段永远是旧的，不报错不记日志（feedbacks/2026-11-19-old-segments-fallback-
        // writes-cwd.md）。典型成因：8.1.0 之前封的段默认字段还是旧标识（`\xfa` "ult"），
        // v2 段载入要求 kDefaultField ⇒ 拒载（8.1.0 定的「不迁移、需重建」）；也可能是清单 / 段 CRC 坏。
        std::size_t stale = 0;
        segment_set_ = search::SegmentSet::fresh(segs_dir, config_.mmap_verify_crc, &stale);
        // loaded 路径失败后宿主会以 loaded=false 再调一次（open() 的重建分支）⇒ 只在那次记，⛔ 记两遍。
        if (!loaded && stale > 0 && host_ != nullptr) {
            host_->log(plugin::LogLevel::kWarn,
                       "bm25: " + std::to_string(stale) +
                           " existing segment file(s) in " + segs_dir +
                           " cannot be loaded (segments sealed before 8.1.0 carry the old "
                           "default-field id and are not migrated; or a manifest/segment "
                           "CRC is bad) - rebuilding the full-text index from data; the "
                           "stale files are removed at the next checkpoint");
        }
    }
    segment_set_->set_seal_v2(config_.seal_v2_segments);  // S30-P2
    pending_seg_manifest_.clear();
    pending_seg_manifest_.shrink_to_fit();
    rebuild_key_locations();
    return ok;
}



// S30-P3 / S93:段合并收敛。选组(pick_merge_group):
// ① 死点回收:live ≤ 1/2 doc_count 的段(mmap 段不可原地压实,merge 是
//    唯一物理回收路径;单段自合并也值得);
// ② 同层收敛:层 = floor(log_fan_in(doc_count)),取**最低**的满层(段数 ≥ fan_in)
//    里最老的 fan_in 个(entries 序 = 年龄序)。
// S93 之前每次 flush 只合一组、层按 bit_width(2 倍一层)分,且只在 checkpoint 静止点做:
// S92 的预算封口每 ~预算/分片数 就封一个小段,而自动 checkpoint 要 65536 篇,于是写入期
// 段数线性涨(下游 5 万篇 62 段),每次 checkpoint 只减 fan_in − 1 个;2 倍一层又让段大小
// 稍有参差就散在相邻几层、凑不满 fan_in。现在:① 每次调用循环到收敛(有界);② 层宽 =
// fan_in 倍——fan_in 个同层段之和恰好落在上一层,收敛后每层 < fan_in 段,段数上界
// (fan_in − 1) × 层数;③ 写入期封口后经 run_serialized 投递收敛(schedule_segment_merge),
// 不再等 checkpoint。
// 换入协议:独占维护上下文无并发写/删/封口 → 无死位补拷窗口;查询并发安全(输入段在
// drop_pending 前持续可查,之后由 pin 续命)。清单提交随下一次 checkpoint 的
// save_component_base,崩溃 = 回退到上次提交的清单(输入段文件只在提交后删;从未进过清单的
// 输入段 drop 时即删,见 SegmentSet::drop_pending),输出文件成孤儿被忽略。key 定位批量重指
// O(输出文档),与合并本身同量级。
unsigned TextPlugin::merge_tier(std::size_t doc_count, std::size_t fan_in) noexcept {
    unsigned t = 0;
    if (fan_in < 2) return t;
    for (; doc_count >= fan_in; doc_count /= fan_in) ++t;
    return t;
}

std::vector<std::size_t> TextPlugin::pick_merge_group(std::span<const SegCounts> segs) const {
    const std::size_t fan_in = config_.merge_fan_in;
    std::vector<std::size_t> pick;
    if (fan_in == 0) return pick;
    // ① 死点回收优先。
    for (std::size_t i = 0; i < segs.size() && pick.size() < fan_in; ++i) {
        const auto dc = segs[i].docs;
        if (dc > 0 && segs[i].live * 2 <= dc) pick.push_back(i);
    }
    // fan_in = 1 只做死点回收(同层「合并」一个段不减段数,循环不会收敛)。
    if (!pick.empty() || fan_in < 2) return pick;
    // ② 同层收敛:最低的满层(小段合并便宜,且合出的段可能凑满上一层)。
    std::map<unsigned, std::vector<std::size_t>> tiers;
    for (std::size_t i = 0; i < segs.size(); ++i) {
        if (segs[i].docs == 0) continue;
        tiers[merge_tier(segs[i].docs, fan_in)].push_back(i);
    }
    for (auto& [t, v] : tiers) {
        if (v.size() >= fan_in) {
            v.resize(fan_in);  // 最老 fan_in 个(entries 序)
            return std::move(v);
        }
    }
    return pick;
}

template <class Segs>
std::vector<TextPlugin::SegCounts> TextPlugin::seg_counts_of(const Segs& segs) {
    std::vector<SegCounts> out;
    out.reserve(segs.size());
    for (const auto& s : segs) out.push_back({s->doc_count(), s->live_doc_count()});
    return out;
}

bool TextPlugin::segments_need_merge() const {
    if (!segment_set_ || config_.merge_fan_in == 0) return false;
    // snapshot = shared 锁下拷贝:与分片线程封口(add_pending)并发安全。
    return !pick_merge_group(seg_counts_of(segment_set_->snapshot())).empty();
}

void TextPlugin::schedule_segment_merge() {
    if (read_only_ || !host_ || !segment_set_ || config_.merge_fan_in == 0) return;
    if (merge_pending_.load(std::memory_order_acquire)) return;  // 常态早退,免得每次封口都拷快照
    if (!segments_need_merge()) return;
    if (merge_pending_.exchange(true, std::memory_order_acq_rel)) return;
    // 独占维护上下文:本库应用暂停(无并发写/删/封口),满足 maybe_merge_segments 的契约。
    // 清单不在这里提交(不碰 checkpoint 水位);seg_dirty_ 置位,随下一次 checkpoint / close 提交。
    host_->run_serialized([this] {
        // 合并抛出(bad_alloc 等,宿主吞掉记错)也要清在途位,否则本句柄此后再不投递。
        struct ClearPending {
            std::atomic<bool>& flag;
            ~ClearPending() { flag.store(false, std::memory_order_release); }
        } clear{merge_pending_};
        (void)maybe_merge_segments();
    });
}

std::size_t TextPlugin::maybe_merge_segments() {
    if (!segment_set_ || config_.merge_fan_in == 0 || read_only_) return 0;
    // 全死段直接摘除(同 compact / reclaim_segments ①):不值得重写,合出来也是空段。
    {
        std::vector<std::uint64_t> dead_ids;
        const auto segs = segment_set_->segments_view();
        const auto entries = segment_set_->entries_view();
        for (std::size_t i = 0; i < segs.size(); ++i) {
            if (segs[i]->doc_count() > 0 && segs[i]->live_doc_count() == 0) {
                dead_ids.push_back(entries[i].seg_id);
            }
        }
        for (auto id : dead_ids) (void)segment_set_->drop_pending(id);
        if (!dead_ids.empty()) {
            seg_dirty_.store(true, std::memory_order_relaxed);
            cache_.invalidate();  // 同 merge_segment_group:段集统计变了
        }
    }
    std::size_t rounds = 0;
    while (rounds < kMaxMergeRoundsPerPass) {
        const auto segs = segment_set_->segments_view();  // 独占上下文安全
        const auto entries = segment_set_->entries_view();
        const auto pick = pick_merge_group(seg_counts_of(segs));
        if (pick.empty()) break;
        std::vector<std::shared_ptr<const search::SealedSegment>> inputs;
        std::vector<std::uint64_t> input_ids;
        inputs.reserve(pick.size());
        input_ids.reserve(pick.size());
        for (auto i : pick) {
            inputs.push_back(segs[i]);
            input_ids.push_back(entries[i].seg_id);
        }
        // 失败即停:输入原样保留,下一次封口 / checkpoint 再试(不在同一处反复撞盘错)。
        if (!merge_segment_group(inputs, input_ids)) break;
        ++rounds;
    }
    return rounds;
}

// S88:段组合并 + 换入(原 maybe_merge_segments 尾部原样提出,reclaim_segments 共用)。
bool TextPlugin::merge_segment_group(
    const std::vector<std::shared_ptr<const search::SealedSegment>>& inputs,
    const std::vector<std::uint64_t>& input_ids) {
    if (!segment_set_ || inputs.empty()) return false;
    const auto [new_id, fname] = segment_set_->reserve_seg_file();
    const std::string path =
        bitcask::detail::to_utf8(bitcask::detail::from_utf8(segment_set_->dir()) / bitcask::detail::from_utf8(fname));
    search::MergeResult mr;
    if (!search::merge_segments_v2(path, new_id, inputs, mr)) {
        return false;  // 合并失败:输入原样保留(输出残留 tmp 已由 writer 清理)
    }
    std::shared_ptr<search::SealedSegment> merged =
        search::SealedSegment::open_v2(path);
    if (!merged) {
        std::error_code ec;
        std::filesystem::remove(bitcask::detail::from_utf8(path), ec);
        return false;
    }

    // 换入:key 定位重指 → 登记输出并摘除输入(S93:一把锁内原子换,查询快照里不会同时看到
    // 输入与输出——见 SegmentSet::replace_pending)。重指先做:独占上下文无并发写/删,
    // 读 key 定位的只有 explain,它经定位里的 shared_ptr 直接用段对象,不看段集。
    {
        std::unique_lock lk(key_loc_mu_);
        for (std::size_t si = 0; si < inputs.size(); ++si) {
            const auto& map = mr.docid_map[si];
            for (std::uint32_t od = 0; od < map.size(); ++od) {
                const auto nd = map[od];
                if (nd == search::MergeResult::kDead) continue;
                const auto k = merged->key_at(nd);
                auto it = key_to_location_.find(k);
                if (it != key_to_location_.end() &&
                    it->second.seg == inputs[si] && it->second.docid == od) {
                    // S40:换键到输出段(输入段随后 drop,旧键字节不再被 pin)。
                    k2l_assign_locked(it, k,
                                      KeyLocation{merged, nd, it->second.ord, false});
                }
            }
        }
    }
    (void)segment_set_->replace_pending(merged, fname, new_id, mr.out_hi_lsn, input_ids);
    seg_dirty_.store(true, std::memory_order_relaxed);
    // S81:统计重定基准(N / Σdl / df 变了,影响所有缓存条目的分;选择性失效碰不到)⇒ 整缓存失效。
    // 放在新视图可见之后:进行中的查询拿旧统计算出的结果因失效代号前进(S45-6)不会写回。
    cache_.invalidate();
    return true;
}

// S88(反馈 2026-12-28 no-auto-compaction):Cask::compact 的段回收。与 checkpoint 静止点的
// maybe_merge_segments 的区别:① 判据是「死文档占比 ≥ min_dead_ratio」(可配,compact 缺省 0.2),
// 不是写死的 live ≤ 1/2;② 一次做完所有够格的段(每组至多 fan_in 个),不是每次一组;③ 不做
// 同层收敛(那是段数治理,与回收死文档无关)。全死段直接摘除(posting 全量回收)。
// 调用契约:独占维护上下文(见声明)——宿主在 run_exclusive 闭包里调,随后同一闭包做成对保存,
// 清单提交与输入段文件删除随该次 save_component_base。
SegmentReclaimStats TextPlugin::reclaim_segments(double min_dead_ratio) {
    SegmentReclaimStats st;
    if (!segment_set_) return st;
    const std::size_t fan_in = config_.merge_fan_in == 0 ? 8 : config_.merge_fan_in;

    // ① 全死段:整段摘除(compact() 的同一处理;这里单独做是因为 compact() 还会压实
    // building 段并置 rebase,与段回收无关)。
    {
        std::vector<std::uint64_t> dead_ids;
        std::uint64_t dead_docs = 0;
        const auto segs = segment_set_->segments_view();  // 独占上下文安全
        const auto entries = segment_set_->entries_view();
        for (std::size_t i = 0; i < segs.size(); ++i) {
            const auto dc = segs[i]->doc_count();
            if (dc > 0 && segs[i]->live_doc_count() == 0) {
                dead_ids.push_back(entries[i].seg_id);
                dead_docs += dc;
            }
        }
        for (auto id : dead_ids) {
            if (segment_set_->drop_pending(id)) ++st.segments_reclaimed;
        }
        if (!dead_ids.empty()) {
            st.docs_dropped += dead_docs;
            seg_dirty_.store(true, std::memory_order_relaxed);
            cache_.invalidate();  // 同 merge_segment_group:段集统计变了
        }
    }

    // ② 死文档占比够格的段:按清单序每 fan_in 个一组重写。输出段不含死文档 ⇒ 每轮至少
    // 少一个够格段,循环必然终止;合并失败即停(输入原样保留,下次再试)。
    for (;;) {
        const auto segs = segment_set_->segments_view();
        const auto entries = segment_set_->entries_view();
        std::vector<std::shared_ptr<const search::SealedSegment>> inputs;
        std::vector<std::uint64_t> ids;
        std::uint64_t dead_docs = 0;
        for (std::size_t i = 0; i < segs.size() && inputs.size() < fan_in; ++i) {
            const auto dc = segs[i]->doc_count();
            const auto live = segs[i]->live_doc_count();
            if (dc == 0 || live >= dc) continue;
            const auto dead = dc - live;
            if (static_cast<double>(dead) <
                min_dead_ratio * static_cast<double>(dc)) {
                continue;
            }
            inputs.push_back(segs[i]);
            ids.push_back(entries[i].seg_id);
            dead_docs += dead;
        }
        if (inputs.empty()) break;
        if (!merge_segment_group(inputs, ids)) {
            if (host_) {
                host_->log(plugin::LogLevel::kWarn,
                           "bm25: segment reclaim merge failed (inputs kept; "
                           "will retry at the next compact)");
            }
            break;
        }
        st.segments_reclaimed += inputs.size();
        ++st.segments_written;
        st.docs_dropped += dead_docs;
    }
    return st;
}

std::vector<SegmentStat> TextPlugin::segment_stats() const {
    std::vector<SegmentStat> out;
    if (!segment_set_) return out;
    const auto snap = segment_set_->snapshot_entries();
    out.reserve(snap.size());
    const std::filesystem::path dir = bitcask::detail::from_utf8(segment_set_->dir());
    for (const auto& [e, seg] : snap) {
        SegmentStat s;
        s.seg_id = e.seg_id;
        s.doc_count = seg->doc_count();
        s.live_docs = seg->live_doc_count();
        const std::filesystem::path seg_path = dir / bitcask::detail::from_utf8(e.filename);
        std::filesystem::path live_path = seg_path;
        live_path += ".live";
        std::error_code ec;
        const auto main_sz = std::filesystem::file_size(seg_path, ec);
        if (!ec) s.bytes += main_sz;
        const auto live_sz = std::filesystem::file_size(live_path, ec);
        if (!ec) s.bytes += live_sz;
        out.push_back(s);
    }
    return out;
}

// ---- S18-6：CaskPlugin flush/open 实装 ----

plugin::PluginStatus TextPlugin::open(const plugin::OpenContext& ctx) {
    dir_.assign(ctx.dir);
    read_only_ = ctx.read_only;
    host_ = ctx.host;
    auto r = load_component(dir_, ctx.committed_base_watermark,
                            ctx.committed_chain_seq);
    // 损坏/缺失 → 自行降级：watermark 0（宿主全量重放），rebase 置位
    //（下次 flush 全量 base）。loaded → 续链。
    watermark_ = r.loaded ? r.watermark : 0;
    rebase_needed_.store(!r.loaded, std::memory_order_relaxed);

    // S27-3 步骤 3/4:段集初始化。loaded 情形已由 load_component 完成
    // (内嵌 kSegManifest 主路径);此处兜底未 loaded(ckpt 缺失/损坏 →
    // 空段集 + 全量重放重建)。building_ 已在构造期建好。
    if (!dir_.empty() && !r.loaded) {
        (void)init_segment_set(dir_, /*loaded=*/false);  // 重建路径:空集正确
    }
    building_.store(std::make_shared<search::SealedSegment>(),
                    std::memory_order_release);

    // S45-4：每宿主分片一个 building 段（BuilderPool 退役，分片线程即 builder）。
    set_shards(ctx.shards);
    // S93:载入的段集未收敛(15.4.3 及以前的预算碎段库)⇒ 投递一次收敛。开库期间宿主把
    // run_serialized 暂存到检索载入完成后才执行(Cask::finish_search_load),不拖慢开库。
    if (r.loaded) schedule_segment_merge();
    if (config_.builder_threads > 0 && host_) {
        host_->log(plugin::LogLevel::kWarn,
                   "text: builder_threads is ignored since S45-4 "
                   "(index apply parallelism = index_workers shards)");
    }

    return plugin::PluginStatus::kOk;
}

void TextPlugin::set_shards(unsigned n) {
    if (n <= 1) {
        shard_slots_.clear();  // 单分片 = 直接用 building_
        return;
    }
    if (shard_slots_.size() == n) return;
    shard_slots_.clear();
    shard_slots_.reserve(n);
    for (unsigned i = 0; i < n; ++i) {
        auto ss = std::make_unique<ShardSlot>();
        ss->building.store(std::make_shared<search::SealedSegment>(),
                           std::memory_order_release);
        shard_slots_.push_back(std::move(ss));
    }
}

// S40 D1:key 定位的唯一写入口(不变量 K,见头文件声明处)。
void TextPlugin::k2l_assign_locked(K2LMap::iterator it, std::string_view backing,
                                   const KeyLocation& loc) {
    if (it == key_to_location_.end()) {
        key_to_location_.emplace(backing, loc);
        return;
    }
    const bool was_tomb = it->second.tomb;
    const std::string_view old_key = it->first;
    if (old_key.data() != backing.data()) {
        // node handle 换键:同一节点复用,字节相等 ⇒ hash 相同,不 rehash。
        auto nh = key_to_location_.extract(it);
        nh.key() = backing;
        nh.mapped() = loc;
        key_to_location_.insert(std::move(nh));
    } else {
        it->second = loc;
    }
    // 离开墓碑态 → 回收墓碑背衬(此时已无键指向它)。
    if (was_tomb && !loc.tomb && old_key.data() != backing.data()) {
        if (auto t = tomb_keys_.find(old_key); t != tomb_keys_.end() &&
                                               t->data() == old_key.data()) {
            tomb_keys_.erase(t);
        }
    }
}

void TextPlugin::k2l_clear_locked() noexcept {
    key_to_location_.clear();  // 先清 view,再清背衬
    tomb_keys_.clear();
}

// S27-3 B2b 步骤 4:从段集重建 key_to_location_(open 尾部调,单线程)。
// 只登记 live 文档(dead 槽位无删除/覆盖价值)。
// S45-2:同 key 多份 live 副本按 **LSN** 裁决(高者胜、败者标死)——应用序
// 不再等于 LSN 序,「段序/段内 docid 序 == LSN 序」不再成立。
void TextPlugin::rebuild_key_locations() {
    std::unique_lock lk(key_loc_mu_);
    k2l_clear_locked();
    if (!segment_set_) return;
    const auto segs = segment_set_->segments_view();  // open 单线程上下文
    std::size_t total = 0;
    for (const auto& sp : segs) total += sp->doc_count();
    key_to_location_.reserve(total);  // S40:上界预留,免重建期 rehash
    for (const auto& sp : segs) {
        const auto& seg = *sp;
        const auto n = seg.doc_count();
        for (std::size_t d = 0; d < n; ++d) {
            const auto docid = static_cast<DocId>(d);
            if (!seg.is_live(docid)) continue;
            // 段序=seg_id 升序、段内 docid 升序=LSN 升序 → 直接覆盖即
            // 后写胜;S27-4 P1 起条目带 ord(LSN 守卫)与段对象指针。
            // S40:键直接 view 段存储(不构造 string);同 key 后段覆盖前段
            // 时必须换键(operator[] 会保留前段的键,value 却指后段)。
            const auto k = seg.key_at(docid);
            const Lsn lsn = seg.lsn_at(docid);
            auto it = key_to_location_.find(k);
            if (it != key_to_location_.end()) {
                if (it->second.ord >= lsn) {
                    (void)sp->mark_dead(docid);  // 更旧/重复副本
                    seg_dirty_.store(true, std::memory_order_relaxed);
                    continue;
                }
                if (it->second.seg) {
                    (void)it->second.seg->mark_dead(it->second.docid);
                    seg_dirty_.store(true, std::memory_order_relaxed);
                }
            }
            k2l_assign_locked(it, k, KeyLocation{sp, docid, lsn, false});
        }
    }
}

plugin::FlushResult TextPlugin::flush(const plugin::FlushRequest& req) {
    // S27-3 Slice C：delta 链退役，只走 base（全量序列化 fields_）。
    // S27-3 Slice B2b 步骤 1：同时封口 building_ 到段集（段集持久化源）。
    plugin::FlushResult res;
    // S45-4：flush 在宿主独占维护上下文执行（本库暂停应用）——无需排干。
    // S93:没有新写入但段集未收敛(15.4.3 及以前留下的碎段库、上次合并失败)也要合并并提交,
    // 否则不写的库反复 checkpoint 永远收敛不了。
    if (!dirty() && !req.force_rebase && !segments_need_merge()) {
        res.covered_ord = chain_.chain_wm;
    } else if ((flush_building(), maybe_merge_segments(),
                save_component_base(dir_, req.watermark))) {
        // S27-3 B2b 步骤 4:保存前先封口 building_ → kSegManifest 覆盖到本次
        // watermark 的全部已 apply 文档(否则 recovery 后段集落后 fields_,
        // 查询永久走退化路径)。S45-4:flush 在独占维护上下文执行(应用暂停),
        // 各分片 building 段此刻无写者,直接封口安全。
        res.covered_ord = req.watermark;
    } else {
        res.status = plugin::PluginStatus::kFailed;
        res.covered_ord = chain_.chain_wm;
    }
    res.generation = chain_.base_gen;
    res.chain_seq  = 0;
    res.chain_wm   = chain_.chain_wm;
    return res;
}


void TextPlugin::on_merge_commit(const plugin::MergeCommitEvent&) {
    // S13-F6：compact 遍历 concurrent_hash_map 必须在 reducer 静止点执行
    // （与 add_doc 并发不安全）——经 run_serialized 投递（原 Cask 硬编码
    // RunFn 的插件自治版）。merge 后压实恒 rebase（compact 内自置标志）。
    constexpr double kMergeCompactDeadRatio = 0.2;
    if (host_) {
        // S45-4：独占维护（本库暂停应用）——压实遍历段内倒排与并发 add 不兼容。
        host_->run_serialized([this] { compact(kMergeCompactDeadRatio); });
    } else {
        compact(kMergeCompactDeadRatio);  // 无宿主（standalone 测试）：直跑
    }
}

// S92:apply 路径的就地封口判据——文档数到 kBuildingFlushDocThreshold,或近似 RAM
// 到「预算 / 分片数」(seal_ram_budget_bytes 是全部分片 building 段合计的预算)。
bool TextPlugin::building_needs_seal(const search::SealedSegment& bld) const {
    if (bld.doc_count() >= kBuildingFlushDocThreshold) return true;
    if (config_.seal_ram_budget_bytes == 0) return false;
    // shard_slots_ 的结构 open 后不变(set_shards 只在 open 调),各分片线程读安全。
    // 空 = 单分片(building_)。每段至少 1 字节,免得预算小于分片数时退化成「永不封口」。
    const std::size_t slots = shard_slots_.empty() ? 1 : shard_slots_.size();
    const std::size_t per_slot = std::max<std::size_t>(1, config_.seal_ram_budget_bytes / slots);
    return bld.approx_ram_bytes() >= per_slot;
}

// S27-3 Slice B1：Building 段阈值封口。S27-4 P3 泛化为「槽」:inline 的
// building_ 与各 builder 的 building 同构。
// 契约:槽的**单写者**调用(inline = reducer;builder 槽 = 该 builder 线程
// 自封口,或 ckpt 静止点的 reducer)。add_pending 内部 unique 锁——多 builder
// 并发封口互相安全。空槽 / 无 segment_set_ 直接 no-op。失败兜底:add 失败
// (盘错误等)→ 段物归原主,下次再试;不抛异常(builder/reducer 不能挂)。
void TextPlugin::flush_building_slot(BuildingSlot& slot) {
    if (read_only_) return;  // 不拥有目录：段留在内存（段文件名会与写者的相撞）
    auto sealed = slot.load(std::memory_order_acquire);
    if (!sealed || sealed->doc_count() == 0) return;
    if (!segment_set_) return;

    // S45-2:段内 LSN 不再单调(应用序 ≠ LSN 序)——逐行取最大。
    std::uint64_t hi_lsn = 0;
    for (std::size_t d = 0, n = sealed->doc_count(); d < n; ++d) {
        hi_lsn = std::max<std::uint64_t>(hi_lsn,
                                         sealed->lsn_at(static_cast<DocId>(d)));
    }

    // S27-3 步骤 5 并发序:先切空 building(查询对 sealed 内文档出现微秒级
    // 不可见窗口——NRT 语义可接受;反序会出现「building+段集同现」的双份
    // 命中,更糟)。add_pending 失败回滚恢复可见(槽单写者,无并发 add 丢失)。
    slot.store(std::make_shared<search::SealedSegment>(),
               std::memory_order_release);
    auto pending = sealed;  // add_pending 成功时取走;失败时本地引用仍在
    if (!segment_set_->add_pending(pending, hi_lsn)) {
        slot.store(std::move(sealed), std::memory_order_release);  // 回滚
        return;
    }

    // S27-4 P1(v1 路径):封口零清扫——对象身份不变,定位天然有效。
    // S30-P2(v2 路径):add_pending 把段换入为 mmap 背衬对象(身份变更)——
    // 在 key_loc_mu_ 独占下 ① 补拷 save_v2 之后落在旧对象上的 mark_dead
    // (on_delete 经旧定位打在旧对象,窗口内会丢)② 批量重指本段 key 定位。
    // 锁独占 ⇒ 与 on_delete/upsert 串行:补拷时刻后的删除必经重指后的
    // 新定位路由到新对象,无丢删窗口。v1 路径同指针,零成本短路。
    if (pending != sealed) {
        std::unique_lock lk(key_loc_mu_);
        const auto n = static_cast<DocId>(pending->doc_count());
        for (DocId d = 0; d < n; ++d) {
            if (!sealed->is_live(d) && pending->is_live(d)) {
                (void)pending->mark_dead(d);
            }
            const auto k = pending->key_at(d);
            auto it = key_to_location_.find(k);
            if (it != key_to_location_.end() && it->second.seg == sealed &&
                it->second.docid == d) {
                // S40:换键到 mmap 背衬(sealed 的 keys_ 随局部引用释放)。
                k2l_assign_locked(it, k,
                                  KeyLocation{pending, d, it->second.ord, false});
            }
        }
    }
    seg_dirty_.store(true, std::memory_order_relaxed);
    // S81:统计重定基准(N / Σdl / df 变了,影响所有缓存条目的分;选择性失效碰不到)⇒ 整缓存失效。
    // 放在新视图可见之后:进行中的查询拿旧统计算出的结果因失效代号前进(S45-6)不会写回。
    cache_.invalidate();
}

// 全量封口(checkpoint / close 路径):inline building_ + 各分片段。契约:独占
// 维护上下文(S45-4:本库应用暂停,各段无写者)。
//
// S45-7:分片后每个 checkpoint 会封出 N(分片数)个小段——close 多写 N-1 个
// 文件、查询多归并 N-1 个段。这里先把各分片的 building 段按文档数打包分组
// (每组总数 ≤ kBuildingFlushDocThreshold,即正常阈值封口段的上限),组内
// 经 merge_segments_v2 直接合成一个段文件再登记;单段组走原封口路径。
// 合并失败则该组退回逐段封口,不丢数据。
void TextPlugin::flush_building() {
    if (read_only_) return;  // 同 flush_building_slot
    std::vector<BuildingSlot*> slots;
    slots.reserve(shard_slots_.size() + 1);
    const auto nonempty = [](BuildingSlot& s) {
        auto seg = s.load(std::memory_order_acquire);
        return seg && seg->doc_count() > 0;
    };
    if (nonempty(building_)) slots.push_back(&building_);
    for (auto& b : shard_slots_) {
        if (nonempty(b->building)) slots.push_back(&b->building);
    }
    if (slots.size() <= 1 || !segment_set_) {
        for (auto* s : slots) flush_building_slot(*s);
        return;
    }
    // 小段在前贪心装箱:每组总文档数 ≤ 上限。
    std::sort(slots.begin(), slots.end(), [](BuildingSlot* a, BuildingSlot* b) {
        return a->load(std::memory_order_acquire)->doc_count() <
               b->load(std::memory_order_acquire)->doc_count();
    });
    std::vector<std::vector<BuildingSlot*>> groups;
    std::size_t group_docs = 0;
    for (auto* s : slots) {
        const auto dc = s->load(std::memory_order_acquire)->doc_count();
        if (groups.empty() || group_docs + dc > kBuildingFlushDocThreshold) {
            groups.emplace_back();
            group_docs = 0;
        }
        groups.back().push_back(s);
        group_docs += dc;
    }
    for (auto& g : groups) {
        if (g.size() == 1 || !merge_building_slots(g)) {
            for (auto* s : g) flush_building_slot(*s);
        }
    }
}

// 把若干分片 building 段合成一个段文件并登记(flush_building 的组合并)。
// 失败返回 false,各槽原样未动(调用方退回逐段封口)。
bool TextPlugin::merge_building_slots(const std::vector<BuildingSlot*>& group) {
    std::vector<std::shared_ptr<search::SealedSegment>> owned;
    std::vector<std::shared_ptr<const search::SealedSegment>> inputs;
    owned.reserve(group.size());
    inputs.reserve(group.size());
    for (auto* s : group) {
        owned.push_back(s->load(std::memory_order_acquire));
        inputs.push_back(owned.back());
    }
    const auto [new_id, fname] = segment_set_->reserve_seg_file();
    const std::string path = bitcask::detail::to_utf8(
        bitcask::detail::from_utf8(segment_set_->dir()) /
        bitcask::detail::from_utf8(fname));
    search::MergeResult mr;
    if (!search::merge_segments_v2(path, new_id, inputs, mr)) return false;
    std::shared_ptr<search::SealedSegment> merged =
        search::SealedSegment::open_v2(path);
    if (!merged) {
        std::error_code ec;
        std::filesystem::remove(bitcask::detail::from_utf8(path), ec);
        return false;
    }
    if (mr.out_docs == 0) {  // 组内全是死行:无需登记
        std::error_code ec;
        std::filesystem::remove(bitcask::detail::from_utf8(path), ec);
        for (auto* s : group) {
            s->store(std::make_shared<search::SealedSegment>(),
                     std::memory_order_release);
        }
        cache_.invalidate();  // S81:这些槽的文档(全死)退出统计
        return true;
    }
    // 换入:同 flush_building_slot 的并发序——先切空各槽、再登记合并段
    // (查询对这些文档出现微秒级不可见窗口,而非双份命中)。key 定位在
    // key_loc_mu_ 独占下重指到合并段。
    for (auto* s : group) {
        s->store(std::make_shared<search::SealedSegment>(),
                 std::memory_order_release);
    }
    segment_set_->add_prebuilt_pending(merged, fname, new_id, mr.out_hi_lsn);
    {
        std::unique_lock lk(key_loc_mu_);
        for (std::size_t si = 0; si < inputs.size(); ++si) {
            const auto& map = mr.docid_map[si];
            for (std::uint32_t od = 0; od < map.size(); ++od) {
                const auto nd = map[od];
                if (nd == search::MergeResult::kDead) continue;
                const auto k = merged->key_at(nd);
                auto it = key_to_location_.find(k);
                if (it != key_to_location_.end() &&
                    it->second.seg == inputs[si] && it->second.docid == od) {
                    k2l_assign_locked(it, k,
                                      KeyLocation{merged, nd, it->second.ord, false});
                }
            }
        }
    }
    seg_dirty_.store(true, std::memory_order_relaxed);
    // S81:统计重定基准(N / Σdl / df 变了,影响所有缓存条目的分;选择性失效碰不到)⇒ 整缓存失效。
    // 放在新视图可见之后:进行中的查询拿旧统计算出的结果因失效代号前进(S45-6)不会写回。
    cache_.invalidate();
    return true;
}

}  // namespace bitcask::text
