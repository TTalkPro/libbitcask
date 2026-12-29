// VectorPlugin 实现（S18-3）。函数体自 SearchLayer 向量域与
// Cask::prepare_vector 平移——行为与文件格式逐字节不变，只换持有方。

#include "bitcask/vector_plugin.hpp"

#include <algorithm>
#include "bitcask/detail/cpu_features.hpp"
#include "bitcask/ckpt_chain.hpp"       // S20-2：walk_chain / remove_chain_files
#include "bitcask/search_checkpoint.hpp"

#include <cmath>
#include <cstring>
#include <filesystem>
#include <functional>
#include <system_error>

#include "vector_plugin_kernels.hpp"  // S37-3.b：分 ISA TU
#include "bitcask/detail/path_utf8.hpp"

namespace bitcask::vec {

namespace sc = bitcask::search;

namespace {

constexpr const char* kVecCkptName = "vec.ckpt";

std::string comp_path(std::string_view dir) {
    return bitcask::detail::to_utf8(bitcask::detail::from_utf8(dir) / kVecCkptName);
}


// 归一化两段(SIMD)：sq = Σ v*v 用 double 累加保留标量版精度契约；
// 缩放 v *= inv 用 float 乘。运行时 AVX-512F > AVX2/FMA > 标量三档兜底。
inline double sum_sq(const float* v, std::size_t n) noexcept {
#if BITCASK_X86_64
    if (n >= 16 && simd::have_avx512()) {  // S37-3：整集门
        return kernels::sum_sq_avx512(v, n);
    }
    if (n >= 8 && simd::have_avx2_fma()) {  // S37-3
        return kernels::sum_sq_avx2(v, n);
    }
#endif
#if BITCASK_AARCH64
    if (n >= 8 && simd::have_neon()) return kernels::sum_sq_neon(v, n);  // S89-4
#endif
    double sq = 0.0;
    for (std::size_t i = 0; i < n; ++i) sq += static_cast<double>(v[i]) * v[i];
    return sq;
}

inline void scale_query(float* dst, const float* src, float inv, std::size_t n) noexcept {
#if BITCASK_X86_64
    if (n >= 16 && simd::have_avx512()) {  // S37-3：整集门
        kernels::scale_avx512(dst, src, inv, n);
        return;
    }
    if (n >= 8 && simd::have_avx2_fma()) {  // S37-3
        kernels::scale_avx2(dst, src, inv, n);
        return;
    }
#endif
#if BITCASK_AARCH64
    if (n >= 4 && simd::have_neon()) {  // S89-4
        kernels::scale_neon(dst, src, inv, n);
        return;
    }
#endif
    for (std::size_t i = 0; i < n; ++i) dst[i] = src[i] * inv;
}

}  // namespace

VectorPlugin::VectorPlugin(const VectorPluginConfig& config,
                           const bm25::DocTable& docs)
    : config_(config), docs_(docs) {
    // V3.3：向量配置存在时创建 HNSW。metric 映射：cosine 已在写入端
    // 归一化 → kDot；kDot → kDot；kL2 → kL2。
    if (config_.dim > 0) {
        HnswConfig hc;
        hc.dim = config_.dim;
        hc.metric = config_.metric == meta::VectorMetric::kL2
                        ? HnswMetric::kL2
                        : HnswMetric::kDot;
        hc.inmem_int8 = config_.inmem_int8;  // P5b
        hc.build_nav_int8 = config_.hnsw_build_nav_int8;  // S29-11-②
        // S13-D11：建图参数透传（0 = 保持 HnswConfig 默认）。rebuild
        // 复用 old->config() → 本处设置对重建图同样生效。
        if (config_.hnsw_m > 0) hc.M = config_.hnsw_m;
        if (config_.hnsw_ef_construction > 0) {
            hc.ef_construction = config_.hnsw_ef_construction;
        }
        hnsw_.store(std::make_shared<HnswIndex>(hc),
                    std::memory_order_release);
    }
}

std::expected<std::span<const float>, const char*>
VectorPlugin::normalize_for_write(std::span<const float> input,
                                  std::vector<float>& norm_buf) const {
    // 原 Cask::prepare_vector（V3.1：存储即归一化，merge/恢复不再重算）。
    if (input.empty()) return std::span<const float>{};
    if (config_.dim == 0) {
        return std::unexpected("collection has no vector config");
    }
    if (input.size() != config_.dim) {
        return std::unexpected("vector dim mismatch");
    }
    if (config_.metric == meta::VectorMetric::kCosineNormalized) {
        const double sq = sum_sq(input.data(), input.size());
        if (sq <= 0.0) {
            return std::unexpected("zero vector not allowed under cosine metric");
        }
        const auto inv = static_cast<float>(1.0 / std::sqrt(sq));
        norm_buf.resize(input.size());
        scale_query(norm_buf.data(), input.data(), inv, input.size());
        return std::span<const float>(norm_buf);
    }
    return input;
}

void VectorPlugin::insert(std::uint64_t ord, std::span<const float> v) {
    // 防御：无图 / dim 不符直接忽略（不崩）。正常路径写入端已校验 dim。
    auto hnsw = hnsw_.load(std::memory_order_acquire);
    if (!hnsw || v.size() != config_.dim) return;
    dirty_.store(true, std::memory_order_relaxed);  // S14-3
    // S14-4：窗口插入日志（图无不可变旧段，delta 用插入日志重放）。只记
    // 窗口水位之上的（fold 重叠区的重放向量已在链里，S18-1 门限语义）。
    delta_.record(ord, v);  // 窗口门内建（S32-M0b）
    // S32-M1：按图节点数增量计入 base 窗口（幂等门丢弃的重放不计）。
    const std::size_t before = hnsw->size();
    hnsw->insert(ord, v);
    vec_docs_since_base_ += hnsw->size() - before;
}

std::expected<std::vector<search::SearchHit>, search::SearchError>
VectorPlugin::search(std::span<const float> query, std::size_t k,
                     std::size_t ef, const meta::MetaFilter* filter) const {
    // V3.5：查询开头取一次图快照指针——与 rebuild 的换指针并发安全。
    auto hnsw = hnsw_.load(std::memory_order_acquire);
    if (!hnsw) {
        return std::unexpected(search::SearchError::kNoVectorIndex);
    }
    if (query.size() != config_.dim) {
        return std::unexpected(search::SearchError::kVectorDimMismatch);
    }
    // cosine：查询向量同样入口归一化（hnsw-design §1）；零向量无方向，
    // 返回空结果（写入端零向量被拒，查询端宽容）。
    std::vector<float> qn;
    std::span<const float> q = query;
    if (config_.metric == meta::VectorMetric::kCosineNormalized) {
        const double sq = sum_sq(query.data(), query.size());
        if (sq <= 0.0) return std::vector<search::SearchHit>{};
        const auto inv = static_cast<float>(1.0 / std::sqrt(sq));
        qn.resize(query.size());
        scale_query(qn.data(), query.data(), inv, query.size());
        q = qn;
    }
    // S86：k / ef 夹到图规模（含软删节点，≥ 可能的命中数）：k 极大（含有符号负数转 size_t）
    // 与「k 足够大」同一结果，不再在 reserve(ef) 抛 length_error；夹后的 ef 仍 ≥ 图规模，探索面不变。
    // k = 0 ⇒ 空（参数校验在前，维度不符照旧报错）。
    const std::size_t n = hnsw->size();
    k = std::min(k, n);
    if (k == 0) return std::vector<search::SearchHit>{};
    if (ef == 0) ef = std::max<std::size_t>(k, 64);
    ef = std::min(ef, std::max<std::size_t>(n, 64));

    // V5：filter 与 is_live 组合为 HNSW live callback。S51 起是遍历期过滤：
    // 被拒节点只当导航路标、不进结果集，凑满 ef 个通过者才收敛（此前实为
    // 结果侧过滤，活比低时回不满 k）。空 meta blob 一律不通过。
    // S51：走批量过滤接口——遍历期过滤每查询要判几百到上千个 ord，逐个
    // is_live 是每次一把 shared_lock（并发查询 8 线程 QPS 掉一半以上）；
    // fill_is_live / fill_eval_meta 一批一把锁（后者自带判活，S13-P8 锁内求值）。
    const bm25::DocTable& dt = docs_;
    const HnswIndex::BatchFilter live =
        [&dt, filter](std::span<const std::uint64_t> ords,
                      std::span<char> out) {
            if (filter != nullptr) dt.fill_eval_meta(ords, *filter, out);
            else                   dt.fill_is_live(ords, out);
        };
    auto raw = hnsw->search_filtered(q, k, ef, live);

    std::vector<search::SearchHit> hits;
    hits.reserve(raw.size());
    std::vector<std::uint64_t> seen;  // S45：同 ord 去重（重放边界的重复死/活节点）
    seen.reserve(raw.size());
    for (auto& h : raw) {
        if (std::find(seen.begin(), seen.end(), h.ord) != seen.end()) continue;
        seen.push_back(h.ord);
        auto ext_id = dt.ord_to_ext(h.ord);
        if (!ext_id) continue;
        hits.push_back(search::SearchHit{std::move(*ext_id), h.ord,
                                         static_cast<double>(h.score)});
    }
    return hits;
}

void VectorPlugin::rebuild() {
    auto old = hnsw_.load(std::memory_order_acquire);
    if (!old) return;
    dirty_.store(true, std::memory_order_relaxed);  // S14-3
    // S14-4/S18-6：图重建后旧链插入日志语义不再成立 → 自身 rebase。
    rebase_needed_.store(true, std::memory_order_relaxed);
    // S13-P8：clone_live 结构化拷贝替代从零重插——O(节点+边)，无距离计算。
    // S32-M2b：payload 外溢——活集 f32/码字直接流式写 .vec/.qc8（新 gen）
    // 并 mmap attach，重建期堆峰值不再翻倍。旧图并发读者读旧 mmap（inode
    // 由旧 fd 续命，rename 不影响）；crash 窗口 = 新 payload 已落而新 ckpt
    // 未落 → gen 守卫拒载 → fold 重建（与旧「rebuild 后 flush 全量重写」
    // 同窗口；宿主在 merge 收尾后 FIFO 紧跟成对保存点）。dir_ 未知
    // （standalone 测试未 open）时退堆拷贝旧行为。
    std::string vec_path, qc_path;
    if (!dir_.empty()) {
        const std::string fp = comp_path(dir_);
        vec_path =
            bitcask::detail::to_utf8(bitcask::detail::from_utf8(fp).replace_extension(".vec"));
        qc_path =
            bitcask::detail::to_utf8(bitcask::detail::from_utf8(fp).replace_extension(".qc8"));
    }
    auto fresh = old->clone_live(
        [this](std::uint64_t ord) { return docs_.is_live(ord); },
        vec_path, qc_path);
    hnsw_.store(std::move(fresh), std::memory_order_release);
}

std::size_t VectorPlugin::size() const {
    auto hnsw = hnsw_.load(std::memory_order_acquire);
    return hnsw ? hnsw->size() : 0;
}

VectorNodeStats VectorPlugin::node_stats() const {
    VectorNodeStats st;
    auto hnsw = hnsw_.load(std::memory_order_acquire);
    if (!hnsw) return st;
    // 节点 id 0..size-1 的 ord 在 count_ 发布前已写好（search 同一读法）。
    const auto n = static_cast<std::uint32_t>(hnsw->size());
    st.total_nodes = n;
    st.live_nodes = count_live_ords(docs_, n, [&hnsw](std::uint64_t id) {
        return hnsw->node_ord(static_cast<std::uint32_t>(id));
    });
    return st;
}

void VectorPlugin::serialize_delta_log(std::vector<std::byte>& out) const {
    delta_.serialize(config_.dim, out);  // S32-M0b：格式单一真源
}

bool VectorPlugin::apply_delta_log(std::span<const std::byte> payload) {
    auto hnsw = hnsw_.load(std::memory_order_acquire);
    // S32-M1：链重放同样计入 base 窗口——重放条数就是崩溃恢复的重建图
    // 代价，载入后窗口已"欠账"多少一目了然（继续写入会尽早触发 base）。
    const std::size_t before = hnsw ? hnsw->size() : 0;
    // 直插（不入窗口日志、不标脏——链内容本就已持久化）。insert 自带
    // ord 水位幂等门。解析走 DeltaLog::parse（S32-M0b 格式单一真源）。
    const bool ok = DeltaLog::parse(
        payload, config_.dim,
        [&](std::uint64_t ord, std::span<const float> v) {
            if (hnsw) hnsw->insert(ord, v);
        });
    if (hnsw) vec_docs_since_base_ += hnsw->size() - before;
    return ok;
}

bool VectorPlugin::load_graph_section(std::span<const std::byte> payload,
                                      const std::string& vec_path,
                                      const std::string& qc_path) {
    auto cur = hnsw_.load(std::memory_order_acquire);
    if (!cur) return false;
    auto fresh = std::make_shared<HnswIndex>(cur->config());
    const auto* raw = reinterpret_cast<const std::uint8_t*>(payload.data());
    if (!fresh->deserialize({raw, payload.size()})) return false;
    // V7：mmap vec payload；inmem_int8 无 payload。S14-8：qc8 码字自门。
    if ((fresh->config().inmem_int8 || fresh->load_vec_payload(vec_path)) &&
        fresh->load_qc_payload(qc_path)) {
        hnsw_.store(std::move(fresh), std::memory_order_release);
        return true;
    }
    return false;
}

bool VectorPlugin::save_component_base(std::string_view dir,
                                       std::uint64_t watermark) {
    const std::string fp = comp_path(dir);
    if (config_.dim == 0) {
        // 无 hnsw 配置：清掉残留（防御性，不阻断）。脏位照清——否则 vec
        // 恒脏使 any_dirty 永真，静止后的收尾 ckpt 永远走不到 base 路径
        // （旧 save_components_base 尾部即无条件清）。
        std::error_code ec;
        std::filesystem::remove(bitcask::detail::from_utf8(fp), ec);
        std::filesystem::remove(bitcask::detail::from_utf8(fp + ".prev"), ec);
        std::filesystem::remove(
            bitcask::detail::from_utf8(fp).replace_extension(".vec"), ec);
        std::filesystem::remove(
            bitcask::detail::from_utf8(fp).replace_extension(".qc8"), ec);
        dirty_.store(false, std::memory_order_relaxed);
        return false;
    }
    const std::string prev = fp + ".prev";
    std::error_code ec;
    // .prev 轮转：同 docmap_ckpt.cpp 的 save_docmap_base（P1），经 seam、
    // 尽力而为。完整理由见那处。
    if (std::filesystem::exists(bitcask::detail::from_utf8(fp), ec)) {
        (void)io::atomic_rename(fp, prev);
    }
    std::vector<sc::CkptSection> secs;
    std::vector<std::uint8_t> buf;
    std::vector<std::byte> kbuf;  // S45-A：key 定位表快照
    auto hnsw = hnsw_.load(std::memory_order_acquire);
    if (hnsw) {
        const std::string vec_path =
            bitcask::detail::to_utf8(bitcask::detail::from_utf8(fp).replace_extension(".vec"));
        const std::string qc_path =
            bitcask::detail::to_utf8(bitcask::detail::from_utf8(fp).replace_extension(".qc8"));
        if (hnsw->save_vec_payload(vec_path) &&
            hnsw->save_qc_payload(qc_path)) {
            if (hnsw->serialize(buf)) {
                secs.push_back(sc::CkptSection{
                    static_cast<std::uint16_t>(sc::CkptSectionType::kHnsw), 0,
                    std::span<const std::byte>(
                        reinterpret_cast<const std::byte*>(buf.data()),
                        buf.size())});
                key_loc_.encode_snapshot(kbuf);
                secs.push_back(sc::CkptSection{
                    static_cast<std::uint16_t>(sc::CkptSectionType::kVecKeyLoc),
                    0, std::span<const std::byte>(kbuf.data(), kbuf.size())});
            }
        }
    }
    const bool ok = !secs.empty() &&
        sc::SearchCheckpoint::write(fp, watermark, secs);
    if (!ok) return false;
    sc::remove_chain_files(fp);  // 链坍缩（S20-2 R8）
    chain_ = ChainState{watermark, watermark, 1};
    // S18-1：base 落成——窗口日志全量被 base 覆盖 → 清空；窗口推进。
    delta_.set_window(watermark);
    clear_delta_log();
    key_loc_.set_journal_window(watermark);
    key_loc_.clear_journal();
    dirty_.store(false, std::memory_order_relaxed);
    return true;
}

VectorPlugin::DeltaSaveResult
VectorPlugin::save_component_delta(std::string_view dir,
                                   std::uint64_t watermark) {
    DeltaSaveResult result;
    // 插入日志为空 → 跳过本组件写入（与旧 save_components_delta 一致）。
    // 脏位照清（旧代码 dirty_mask[2] 为真即清，与是否写入无关）——防
    // 空链的 vec 恒脏卡死 any_dirty 决策。
    if (delta_.empty()) {
        dirty_.store(false, std::memory_order_relaxed);
        return result;
    }
    const std::string fp = comp_path(dir);
    const std::uint32_t seq = chain_.next_seq;
    const std::string dpath = fp + ".d" + std::to_string(seq);
    sc::SectionWriter sw;  // S20-1 R4
    // kDeltaInfo：链校验三元组。
    {
        std::vector<std::byte> b;
        sc::detail::put_u64(b, chain_.base_gen);
        sc::detail::put_u64(b, chain_.chain_wm);
        sc::detail::put_u32(b, seq);
        sw.add(sc::CkptSectionType::kDeltaInfo, std::move(b));
    }
    {
        std::vector<std::byte> b;
        serialize_delta_log(b);
        sw.add(sc::CkptSectionType::kHnswDelta, std::move(b));
    }
    {
        std::vector<std::byte> b;  // S45-A：窗口内新登记的 (ord, key)
        key_loc_.encode_journal(b);
        sw.add(sc::CkptSectionType::kVecKeyLocDelta, std::move(b));
    }
    if (!sc::SearchCheckpoint::write(dpath, watermark, sw.sections())) {
        return result;
    }
    chain_.chain_wm = watermark;
    chain_.next_seq = seq + 1;
    delta_.set_window(watermark);
    clear_delta_log();        // S18-1：写入成功才清
    key_loc_.set_journal_window(watermark);
    key_loc_.clear_journal();
    dirty_.store(false, std::memory_order_relaxed);
    result.wrote = true;
    result.new_seq = seq;
    return result;
}

VectorPlugin::LoadResult
VectorPlugin::load_component(std::string_view dir,
                             std::uint64_t expected_base_wm,
                             std::uint32_t chain_seq) {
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
        delta_.set_window(0);
        key_loc_.clear();
        key_loc_.set_journal_window(0);
        key_loc_from_ckpt_ = false;
        return result;
    };
    key_loc_.clear();
    key_loc_from_ckpt_ = false;
    if (!lc) return fail();
    // kHnsw 段应用。
    bool segments_ok = true;
    bool any = false;
    bool keys_ok = false;  // S45-A：base 带 key 段且链上每个 delta 都带
    for (const auto& ls : lc->sections) {
        if (!ls.crc_ok) { segments_ok = false; continue; }
        if (ls.type ==
            static_cast<std::uint16_t>(sc::CkptSectionType::kVecKeyLoc)) {
            keys_ok = key_loc_.load_section(std::span<const std::byte>(
                ls.payload.data(), ls.payload.size()));
            continue;
        }
        if (ls.type ==
            static_cast<std::uint16_t>(sc::CkptSectionType::kHnsw)) {
            const std::string vec_path =
                bitcask::detail::to_utf8(bitcask::detail::from_utf8(fp).replace_extension(".vec"));
            const std::string qc_path =
                bitcask::detail::to_utf8(bitcask::detail::from_utf8(fp).replace_extension(".qc8"));
            if (load_graph_section(
                    std::span<const std::byte>(ls.payload.data(),
                                               ls.payload.size()),
                    vec_path, qc_path)) {
                any = true;
                dirty_.store(false, std::memory_order_relaxed);
            } else {
                segments_ok = false;
            }
        }
    }
    if (config_.dim > 0 && !any) segments_ok = false;
    // 链重放（.prev 回退 = 链不可信，与 SearchLayer 版语义一致）。S20-2 R2：
    // 走读收敛至 sc::walk_chain，仅「应用 kHnswDelta 段」定制。
    std::uint64_t coverage = lc->watermark;
    std::uint32_t next_seq = 1;
    bool chain_ok = true;
    if (segments_ok && !from_prev) {
        const auto w = sc::walk_chain(
            fp, /*base_gen=*/coverage, /*base_coverage=*/coverage, chain_seq,
            /*unbounded=*/false,
            [&](const sc::LoadedCheckpoint& dc) -> bool {
                for (const auto& dls : dc.sections) {
                    if (!dls.crc_ok) return false;
                }
                bool delta_keys = false;
                for (const auto& dls : dc.sections) {
                    if (dls.type ==
                        static_cast<std::uint16_t>(
                            sc::CkptSectionType::kHnswDelta)) {
                        if (!apply_delta_log(std::span<const std::byte>(
                                dls.payload.data(), dls.payload.size()))) {
                            return false;
                        }
                    } else if (dls.type ==
                               static_cast<std::uint16_t>(
                                   sc::CkptSectionType::kVecKeyLocDelta)) {
                        delta_keys = key_loc_.load_section(
                            std::span<const std::byte>(dls.payload.data(),
                                                       dls.payload.size()));
                    }
                }
                if (!delta_keys) keys_ok = false;  // 旧版 delta：回退反查
                return true;
            });
        coverage = w.coverage;
        next_seq = w.next_seq;
        chain_ok = w.ok;
    } else {
        chain_ok = false;
    }
    result.loaded = segments_ok && chain_ok;
    result.watermark = coverage;
    result.from_prev = from_prev;
    result.all_segments_ok = segments_ok && chain_ok;
    if (result.loaded) {
        chain_ = ChainState{expected_base_wm, coverage, next_seq};
        delta_.set_window(coverage);
        clear_delta_log();
        key_loc_.set_journal_window(coverage);
        key_loc_.clear_journal();
        key_loc_from_ckpt_ = keys_ok;
        dirty_.store(false, std::memory_order_relaxed);
    } else {
        return fail();
    }
    return result;
}


// ---- S18-6：CaskPlugin flush/open 实装 ----

plugin::PluginStatus VectorPlugin::open(const plugin::OpenContext& ctx) {
    dir_.assign(ctx.dir);
    host_ = ctx.host;
    auto r = load_component(dir_, ctx.committed_base_watermark,
                            ctx.committed_chain_seq);
    watermark_ = r.loaded ? r.watermark : 0;
    rebase_needed_.store(!r.loaded, std::memory_order_relaxed);
    // S45：key+LSN 定位表——恢复重放与乱序插入的幂等由它承担（HNSW 图无
    // 判重门）。S45-A：首选检查点自带的 key 段（load_component 已载入，不依赖
    // docmap）；旧检查点缺 key 段时回退：图只存 ord——经 docmap 反查当前
    // 存活版本。open 早于任何写入，此刻调用线程即单写者。
    if (key_loc_from_ckpt_) {
        // 已由检查点重建
    } else if (auto h = hnsw_.load(std::memory_order_acquire)) {
        key_loc_.rebuild(
            [&h](const std::function<void(std::uint64_t)>& emit) {
                const auto n = static_cast<std::uint32_t>(h->size());
                for (std::uint32_t id = 0; id < n; ++id) emit(h->node_ord(id));
            },
            docs_);
    }
    return plugin::PluginStatus::kOk;
}

plugin::FlushResult VectorPlugin::flush(const plugin::FlushRequest& req) {
    plugin::FlushResult res;
    // S45：覆盖水位之下的墓碑可修剪（ord < wm 的写都已完成，不会再有更旧的
    // 写到达）。flush 在独占维护上下文执行，串行道暂停，单写者成立。
    key_loc_.prune_tombs_below(req.watermark);
    const bool cap_hit = config_.max_delta_chain > 0 &&
                         chain_.next_seq > config_.max_delta_chain;
    // S32-M1：窗口门——自 base 以来入图向量数达阈值即收链（恢复链重放 =
    // 重新建图，仅靠链长门最坏重放 max_delta_chain × auto 阈值条）。
    const bool window_hit = config_.rebase_min_docs > 0 &&
                            vec_docs_since_base_ >= config_.rebase_min_docs;
    const bool want_base = req.force_rebase ||
                           rebase_needed_.load(std::memory_order_relaxed) ||
                           cap_hit || window_hit;
    if (want_base) {
        const bool ok = save_component_base(dir_, req.watermark);
        if (config_.dim == 0) {
            // 无向量配置：清残留 + no-op 成功（宿主不为空组件记账——
            // covered_ord 停在链水位，与 req.watermark 不等则 entry 不更新）。
            rebase_needed_.store(false, std::memory_order_relaxed);
            res.covered_ord = chain_.chain_wm;
        } else if (ok) {
            rebase_needed_.store(false, std::memory_order_relaxed);
            vec_docs_since_base_ = 0;  // S32-M1：窗口自 base 重新起算
            res.covered_ord = req.watermark;
        } else {
            res.status = plugin::PluginStatus::kFailed;
            res.covered_ord = chain_.chain_wm;
        }
    } else if (!dirty() || delta_.empty()) {
        // 干净或空插入日志：no-op（脏位照清——镜像旧「save 时无条件清」）。
        dirty_.store(false, std::memory_order_relaxed);
        res.covered_ord = chain_.chain_wm;
    } else {
        auto d = save_component_delta(dir_, req.watermark);
        if (d.wrote) {
            res.covered_ord = req.watermark;
        } else {
            res.status = plugin::PluginStatus::kFailed;
            res.covered_ord = chain_.chain_wm;
        }
    }
    // S20-3 B-B2：链回执从 chain_（save 后已更新）统一回传。
    res.generation = chain_.base_gen;
    res.chain_seq  = chain_.next_seq - 1;
    res.chain_wm   = chain_.chain_wm;
    return res;
}


void VectorPlugin::on_merge_commit(const plugin::MergeCommitEvent&) {
    if (!enabled()) return;
    // V4：merge 后同步重建 HNSW（物理清死节点）。重建必须在 reducer 静止
    // 点（单写者）——经 run_serialized 投递（原 Cask 硬编码 RunFn 的插件
    // 自治版）。
    if (host_) {
        host_->run_serialized([this] { rebuild(); });
    } else {
        rebuild();  // 无宿主（standalone 测试）：直跑
    }
}

}  // namespace bitcask::vec
