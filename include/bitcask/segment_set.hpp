// 段集 / 段管理器（SegmentSet，S27-2 Slice 4）。见 doc/segment-index-design-zh.md §3.1/§3.2/§8。
//
// 管理一个目录下的一批活跃 SealedSegment + 活跃段清单（segments.manifest）。
// 清单是唯一原子提交点（复用 SearchCheckpoint 的 tmp+rename + 段级 CRC）。
// 段生命周期（Building→Flushed→Merging→Dropped）中，本类负责 Flushed 段的
// 登记/查询/drop；Building 与 merge 编排留待 S27-3/4 接线到 live 路径。
//
// 本阶段为**隔离基础设施**（header-only，独立测试），未接入 Cask/IndexPool/plugin。

#pragma once

#include "bitcask/search_checkpoint.hpp"
#include "bitcask/segment.hpp"
#include "bitcask/segment_query.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>
#include "bitcask/detail/path_utf8.hpp"

namespace bitcask::search {

class SegmentSet {
public:
    struct Entry {
        std::string   filename;   // basename（join(dir_) 得全路径）
        std::uint64_t seg_id;
        std::uint64_t hi_lsn;     // 段覆盖的最高 LSN
        std::uint64_t doc_count;
    };

    SegmentSet() = default;
    SegmentSet(const SegmentSet&) = delete;
    SegmentSet& operator=(const SegmentSet&) = delete;

    // 打开目录：读 manifest → 载入各活跃段。无 manifest → 空集。
    // manifest CRC 坏 / 任一段载入失败 → nullptr（保守：退全量重建）。
    [[nodiscard]] static std::unique_ptr<SegmentSet> open(
        const std::string& dir, bool verify_crc = true) {
        auto set = std::make_unique<SegmentSet>();
        set->dir_ = dir;
        set->verify_crc_ = verify_crc;
        auto lc = SearchCheckpoint::read(manifest_path(dir));
        if (!lc) return set;  // 无清单 = 空段集（首次 open）
        set->next_seg_id_ = lc->watermark;
        set->committed_below_id_ = set->next_seg_id_;  // S93:载入的段都算已提交
        bool decoded = false;
        for (const auto& s : lc->sections) {
            if (!s.crc_ok) return nullptr;
            if (static_cast<CkptSectionType>(s.type) != CkptSectionType::kSegManifest)
                continue;
            if (!set->decode_manifest(
                    std::span<const std::byte>(s.payload.data(), s.payload.size())))
                return nullptr;
            decoded = true;
        }
        if (!decoded) return nullptr;
        for (const auto& e : set->entries_) {
            std::shared_ptr<SealedSegment> seg =
                SealedSegment::load_any(join(dir, e.filename),
                                        set->verify_crc_);  // v1/v2 双格式
            if (!seg) return nullptr;  // 段损坏 → 整体拒收
            set->segments_.push_back(std::move(seg));
        }
        return set;
    }

    // S52：旧段集打不开（`open` / `open_from_payload` 回 nullptr：段载不进、清单坏）时的
    // 「从零重建」空集。⛔ 拿默认构造当回退——`dir_` 为空 ⇒ 之后 `join(dir_, "seg-N.seg")`
    // 是相对路径，新段与清单写进**进程当前目录**（feedbacks/2026-11-19-old-segments-
    // fallback-writes-cwd.md）。这里：
    //  ① 落在 `dir`；
    //  ② seg_id 从目录里已有 `seg-<n>.seg[.live]` 的最大号之后起——⛔ 与旧文件同名：全活段
    //     `save_v2` 不写 `.live` 旁车、也不删同名旧旁车 ⇒ 旧段留下的 `seg-<n>.seg.live` 会在
    //     下次 `open_v2` 时套到新段上，把活文档标成已删（静默少返回）；
    //  ③ 目录里原有的段文件与旁车排进 `pending_unlink_`，首次 `commit`（可写 checkpoint）
    //     时清掉——只读 / 从不 commit 的句柄不动盘。open 期单线程，此刻目录里没有进行中
    //     merge 预留的文件，全部都是旧的。
    // `stale_segments`（可空）回填原有段文件个数（不计旁车），宿主据此记日志。
    [[nodiscard]] static std::unique_ptr<SegmentSet> fresh(
        const std::string& dir, bool verify_crc = true,
        std::size_t* stale_segments = nullptr) {
        auto set = std::make_unique<SegmentSet>();
        set->dir_ = dir;
        set->verify_crc_ = verify_crc;
        std::size_t stale = 0;
        std::uint64_t next = 0;
        std::error_code ec;
        for (std::filesystem::directory_iterator
                 it(bitcask::detail::from_utf8(dir), ec), end;
             !ec && it != end; it.increment(ec)) {
            const std::string name =
                bitcask::detail::to_utf8(it->path().filename());
            std::uint64_t id = 0;
            bool sidecar = false;
            if (!parse_seg_file_name(name, id, sidecar)) continue;
            set->pending_unlink_.push_back(name);
            if (!sidecar) ++stale;
            if (id + 1 > next) next = id + 1;
        }
        set->next_seg_id_ = next;
        set->committed_below_id_ = set->next_seg_id_;  // S93:载入的段都算已提交
        if (stale_segments != nullptr) *stale_segments = stale;
        return set;
    }

    // ---- S27-3 B2b 步骤 1:持久化解耦(设计 s27-3-b2b-recovery-design §3) ----
    // add/drop 拆为 pending(段文件落盘 + 内存登记,**不提交清单**)与
    // commit(清单提交)。过渡期 TextPlugin 在 checkpoint(save_component_base)
    // 统一 commit + 把清单写入 bm25.ckpt(kSegManifest);recovery 重写(步骤 4)
    // 后 segments.manifest 退役,index.manifest 成为唯一 commit point。

    // 落盘段文件 + 内存登记。契约(S30-P2 修订):
    // - 成功:`seg` 变为**已登记对象**——v1 = 原对象(身份不变);v2 =
    //   换入的 mmap 背衬对象(caller 据此重指 key 定位,见 TextPlugin
    //   flush_building_slot)。失败:`seg` 不变,caller 回滚(原契约保留)。
    // - seg_id 在 list_mu_ 下分配(S30-P2 顺带修复:原先锁外读
    //   next_seg_id_,B>1 时两 builder 阈值封口并发 → 同 id 同文件名,
    //   后者 tmp+rename 覆盖前者 = 静默丢段)。
    // - v2 路径:save_v2(流式,含 dead 位 sidecar)→ open_v2 换入 mmap
    //   背衬 → **内存副本随 caller 释放**(封口即出内存,S30 主目标)。
    [[nodiscard]] bool add_pending(std::shared_ptr<SealedSegment>& seg,
                                   std::uint64_t hi_lsn) {
        std::uint64_t id = 0;
        {
            std::unique_lock lk(list_mu_);
            id = next_seg_id_++;  // 失败留空洞,无害(id 只需单调唯一)
        }
        const std::string fname = "seg-" + std::to_string(id) + ".seg";
        std::shared_ptr<SealedSegment> reg = seg;  // 待登记对象(v1=原对象)
        if (seal_v2_) {
            if (!seg->save_v2(join(dir_, fname), id)) return false;
            std::shared_ptr<SealedSegment> m =
                SealedSegment::open_v2(join(dir_, fname));
            if (!m) return false;  // 写成读败(盘错):保守失败,caller 回滚
            reg = std::move(m);
        } else {
            if (!seg->save(join(dir_, fname), hi_lsn)) return false;
        }
        std::unique_lock lk(list_mu_);  // 结构变更 vs 查询 snapshot
        entries_.push_back(Entry{fname, id, hi_lsn, reg->doc_count()});
        segments_.push_back(reg);
        seg = std::move(reg);
        return true;
    }

    // S30-P2:封口格式开关(TextPlugin 按配置设置;默认 v2)。
    void set_seal_v2(bool on) noexcept { seal_v2_ = on; }
    // S21-A6:载入时跳 v2 段 CRC(可信盘 opt-in;默认恒校验)。须在
    // open/open_from_payload **之前**设置(静态工厂场景经参数)。
    void set_verify_crc(bool on) noexcept { verify_crc_ = on; }

    // ---- S30-P3:merge 换入原语 ----
    // 预留 seg_id + 文件名(merge 先写文件后登记;id 锁下分配防并发撞号)。
    [[nodiscard]] std::pair<std::uint64_t, std::string> reserve_seg_file() {
        std::unique_lock lk(list_mu_);
        const auto id = next_seg_id_++;
        return {id, "seg-" + std::to_string(id) + ".seg"};
    }
    // 登记已写好的段文件(merge 产物;文件由 caller 经 reserve_seg_file 命名
    // 并已 tmp+rename 落盘)。清单提交仍延后到 commit(孤儿语义不变)。
    void add_prebuilt_pending(std::shared_ptr<SealedSegment> seg,
                              std::string fname, std::uint64_t seg_id,
                              std::uint64_t hi_lsn) {
        std::unique_lock lk(list_mu_);
        entries_.push_back(
            Entry{std::move(fname), seg_id, hi_lsn, seg->doc_count()});
        segments_.push_back(std::move(seg));
    }
    [[nodiscard]] const std::string& dir() const noexcept { return dir_; }

    // 内存态移除;段文件 unlink 延后到 commit **之后**(先清单后删文件——
    // 崩溃窗口只留孤儿段文件,open 忽略;原 drop 反序有「清单仍列已删文件
    // → open 整体拒收 → 退全量重建」窗口,顺带修正)。
    //
    // S93:从未进过任何已提交清单的段(seg_id ≥ committed_below_id_:上次 commit 之后才封口 /
    // 合并出来的)没有清单引用它,崩溃恢复也不会去找它 ⇒ 文件当场删,不等 commit。写入期
    // 封口后马上被合并掉的小段由此不在盘上堆到下一次 checkpoint(下游同步 5 万篇期间没有
    // checkpoint,被合并掉的输入段会一直占盘)。删不掉(Windows 上仍被在途查询映射)就照旧
    // 排进 pending_unlink_,commit 时再删。
    [[nodiscard]] bool drop_pending(std::uint64_t seg_id) {
        std::vector<std::string> unlink_now;
        bool found = false;
        {
            std::unique_lock lk(list_mu_);  // 结构变更 vs 查询 snapshot
            found = drop_locked(seg_id, unlink_now);
        }
        unlink_or_defer(std::move(unlink_now));
        return found;
    }

    // S93:merge 换入——登记输出段并摘除全部输入段,**同一把锁内**完成。分两步(先
    // add_prebuilt_pending、再逐个 drop_pending)时,两步之间拿到的查询快照里输入段与输出段
    // 并存:同一批文档出现两份,N / df 翻倍、分数整体偏低,翻页结果前后不一致(S93 起合并在
    // 写入期随时发生,下游分页查询撞得上;此前只在 checkpoint 时做,窗口难撞)。
    // 返回实际摘除的输入段数(不在集内的 id 忽略)。
    std::size_t replace_pending(std::shared_ptr<SealedSegment> merged, std::string fname,
                                std::uint64_t seg_id, std::uint64_t hi_lsn,
                                std::span<const std::uint64_t> input_ids) {
        std::vector<std::string> unlink_now;
        std::size_t dropped = 0;
        {
            std::unique_lock lk(list_mu_);
            entries_.push_back(Entry{std::move(fname), seg_id, hi_lsn, merged->doc_count()});
            segments_.push_back(std::move(merged));
            for (auto id : input_ids) {
                if (drop_locked(id, unlink_now)) ++dropped;
            }
        }
        unlink_or_defer(std::move(unlink_now));
        return dropped;
    }

    // 提交清单(segments.manifest,过渡期)+ 清理已 drop 的段文件。
    [[nodiscard]] bool commit() {
        if (!commit_manifest()) return false;
        committed_below_id_ = next_seg_id_;  // S93:此前分配的号都可能已被清单引用
        for (const auto& f : pending_unlink_) {
            std::error_code ec;
            std::filesystem::remove(bitcask::detail::from_utf8(join(dir_, f)), ec);
        }
        pending_unlink_.clear();
        return true;
    }

    // 段清单编码(bm25.ckpt 的 kSegManifest section 载荷;与
    // segments.manifest 内容同格式——步骤 4 recovery 从这里读)。
    [[nodiscard]] std::vector<std::byte> manifest_payload() const {
        return encode_manifest();
    }

    // 兼容包装(既有测试/独立使用):pending + 立即 commit。
    [[nodiscard]] bool add(std::shared_ptr<SealedSegment> seg,
                           std::uint64_t hi_lsn) {
        if (!add_pending(seg, hi_lsn)) return false;
        if (!commit()) {  // 提交失败 → 回滚内存态（段文件残留由下次 open 忽略）
            std::unique_lock lk(list_mu_);
            entries_.pop_back();
            segments_.pop_back();
            return false;
        }
        return true;
    }

    // 查询：跨所有活跃段 G-on-the-fly 归并（§3.5）。
    [[nodiscard]] std::vector<SearchHit> search(
        const std::vector<std::string>& terms, std::size_t k,
        const bm25::Bm25Params* params = nullptr) const {
        std::vector<SegmentView> views;
        views.reserve(segments_.size());
        for (const auto& s : segments_) {
            // 全死段不贡献命中，也不贡献持久化 BM25 统计（同
            // TextPlugin::collect_default_segment_views）。
            if (s->live_doc_count() == 0) continue;
            views.push_back(s->view());
        }
        return multi_segment_search(views, terms, k, params);
    }

    // 移除一个段（兼容包装）：pending + 立即 commit（清单先行,再删文件）。
    [[nodiscard]] bool drop(std::uint64_t seg_id) {
        if (!drop_pending(seg_id)) return false;
        return commit();
    }

    [[nodiscard]] std::size_t segment_count() const { return segments_.size(); }
    [[nodiscard]] std::uint64_t next_seg_id() const { return next_seg_id_; }
    [[nodiscard]] std::size_t total_docs() const {
        std::size_t n = 0;
        for (const auto& s : segments_) n += s->doc_count();
        return n;
    }

    // ---- S27-3 Slice B1 接入 ----
    // 按 seg_id 查段（in-memory 访问，O(N) 扫——段集通常 <一二十）；不存在
    // 返回 nullptr。**返回非 const**——caller 可能调 mark_dead（设计 §3.4
    // 允许的封口后 mutation）。
    [[nodiscard]] SealedSegment* segment(std::uint64_t seg_id) {
        for (std::size_t i = 0; i < entries_.size(); ++i) {
            if (entries_[i].seg_id == seg_id) return segments_[i].get();
        }
        return nullptr;
    }
    // const 重载（只读访问）。
    [[nodiscard]] const SealedSegment* segment(std::uint64_t seg_id) const {
        for (std::size_t i = 0; i < entries_.size(); ++i) {
            if (entries_[i].seg_id == seg_id) return segments_[i].get();
        }
        return nullptr;
    }
    // 当前活跃段列表原始视图——**仅限 reducer/单线程上下文**(rebuild/
    // compact/save;查询线程必须走 snapshot(),否则与 add/drop 并发 UAF)。
    [[nodiscard]] std::span<const std::shared_ptr<SealedSegment>>
    segments_view() const { return segments_; }

    // S27-3 步骤 5:查询侧按 seg_id 取段(shared 锁 + shared_ptr 钉住)。
    [[nodiscard]] std::shared_ptr<const SealedSegment>
    segment_ref(std::uint64_t seg_id) const {
        std::shared_lock lk(list_mu_);
        for (std::size_t i = 0; i < entries_.size(); ++i) {
            if (entries_[i].seg_id == seg_id) return segments_[i];
        }
        return nullptr;
    }

    // S27-3 步骤 5:查询侧快照——shared 锁下拷贝 shared_ptr 列表,查询全程
    // 钉住段对象(并发 drop 只摘列表,对象由引用续命)。
    [[nodiscard]] std::vector<std::shared_ptr<const SealedSegment>>
    snapshot() const {
        std::shared_lock lk(list_mu_);
        return std::vector<std::shared_ptr<const SealedSegment>>(
            segments_.begin(), segments_.end());
    }
    // S88:清单条目 + 段对象的成对快照(shared 锁下拷贝;段统计用,任意线程可调)。
    [[nodiscard]] std::vector<std::pair<Entry, std::shared_ptr<const SealedSegment>>>
    snapshot_entries() const {
        std::shared_lock lk(list_mu_);
        std::vector<std::pair<Entry, std::shared_ptr<const SealedSegment>>> out;
        out.reserve(entries_.size());
        for (std::size_t i = 0; i < entries_.size(); ++i) {
            out.emplace_back(entries_[i], segments_[i]);
        }
        return out;
    }
    // 清单条目视图(与 segments_view 平行;key_to_location_ 重建需 seg_id)。
    [[nodiscard]] std::span<const Entry> entries_view() const { return entries_; }

    // ---- S27-3 B2b 步骤 4:recovery 主路径 + 死亡位重存 ----

    // 从 bm25.ckpt 内嵌的 kSegManifest 载荷打开(单一 commit point 语义:
    // 清单随 index.manifest 原子提交)。任一段载入失败 → nullptr(caller
    // 回退:过渡期 segments.manifest → 空集 + fields_ 退化路径)。
    // next_seg_id 取清单内最大 seg_id+1——崩溃残留的孤儿段文件(add_pending
    // 后未 commit)可能与新 id 同名,save 的 tmp+rename 原子覆盖,无害。
    [[nodiscard]] static std::unique_ptr<SegmentSet> open_from_payload(
        const std::string& dir, std::span<const std::byte> payload,
        bool verify_crc = true) {
        auto set = std::make_unique<SegmentSet>();
        set->dir_ = dir;
        set->verify_crc_ = verify_crc;
        if (!set->decode_manifest(payload)) return nullptr;
        for (const auto& e : set->entries_) {
            std::shared_ptr<SealedSegment> seg =
                SealedSegment::load_any(join(dir, e.filename),
                                        set->verify_crc_);  // v1/v2 双格式
            if (!seg) return nullptr;
            set->segments_.push_back(std::move(seg));
        }
        std::uint64_t nid = 0;
        for (const auto& e : set->entries_) nid = std::max(nid, e.seg_id + 1);
        set->next_seg_id_ = nid;
        set->committed_below_id_ = set->next_seg_id_;  // S93:载入的段都算已提交
        return set;
    }

    // 重存有新 mark_dead 的段(live_ 位随 kSegDocStore 持久化,但封口段不
    // 自动重存——不重存则 ckpt 之前的删除在 recovery 后复活为幽灵)。
    // tmp+rename 原子替换同名文件;watermark 沿用该段 hi_lsn。
    [[nodiscard]] bool resave_dead_dirty() {
        for (std::size_t i = 0; i < segments_.size(); ++i) {
            auto& seg = segments_[i];
            if (!seg->dead_dirty()) continue;
            // S30-P2:mmap 背衬段只落 live sidecar(KB 级,tmp+rename)——
            // 段主文件一次写永不改;v1 段沿用整段重存。
            if (seg->is_mmap_backed()) {
                if (!seg->save_live_sidecar(
                        join(dir_, entries_[i].filename) + ".live")) {
                    return false;
                }
            } else if (!seg->save(join(dir_, entries_[i].filename),
                                  entries_[i].hi_lsn)) {
                return false;
            }
            seg->clear_dead_dirty();
        }
        return true;
    }

private:
    // 持 list_mu_(unique)。摘除 seg_id;要当场删的文件(从未提交的段,见 drop_pending)追加到
    // unlink_now,其余排进 pending_unlink_ 等 commit。不在集内 ⇒ false。
    bool drop_locked(std::uint64_t seg_id, std::vector<std::string>& unlink_now) {
        std::size_t i = 0;
        while (i < entries_.size() && entries_[i].seg_id != seg_id) ++i;
        if (i == entries_.size()) return false;
        const bool never_committed = !dir_.empty() && seg_id >= committed_below_id_;
        auto& sink = never_committed ? unlink_now : pending_unlink_;
        sink.push_back(entries_[i].filename);
        sink.push_back(entries_[i].filename + ".live");  // v2 sidecar(缺失无害)
        entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(i));
        // 段对象由在途查询的 shared_ptr 引用续命(pin),此处只摘列表。
        segments_.erase(segments_.begin() + static_cast<std::ptrdiff_t>(i));
        return true;
    }
    // 锁外删文件(不持 list_mu_ 做 I/O);删不掉的排回 pending_unlink_。
    void unlink_or_defer(std::vector<std::string> files) {
        for (auto& f : files) {
            std::error_code ec;
            if (!std::filesystem::remove(bitcask::detail::from_utf8(join(dir_, f)), ec) && ec) {
                std::unique_lock lk(list_mu_);
                pending_unlink_.push_back(std::move(f));
            }
        }
    }

    static constexpr std::uint32_t kManifestMagic = 0x464D4753;  // 'SGMF'
    static constexpr std::uint32_t kManifestVersion = 1;

    static std::string join(const std::string& dir, const std::string& f) {
        return bitcask::detail::to_utf8(bitcask::detail::from_utf8(dir) / bitcask::detail::from_utf8(f));
    }
    static std::string manifest_path(const std::string& dir) {
        return join(dir, "segments.manifest");
    }

    // S52：`seg-<十进制 id>.seg` 或其旁车 `seg-<id>.seg.live` ⇒ true（回填 id / 是否旁车）。
    // 别的名字（清单、`.tmp`、杂物）⇒ false。
    [[nodiscard]] static bool parse_seg_file_name(std::string_view name,
                                                  std::uint64_t& id,
                                                  bool& sidecar) {
        constexpr std::string_view kPrefix = "seg-";
        constexpr std::string_view kSuffix = ".seg";
        constexpr std::string_view kLive = ".live";
        sidecar = name.ends_with(kLive);
        if (sidecar) name.remove_suffix(kLive.size());
        if (!name.starts_with(kPrefix) || !name.ends_with(kSuffix)) return false;
        name.remove_prefix(kPrefix.size());
        name.remove_suffix(kSuffix.size());
        if (name.empty() || name.size() > 19) return false;  // u64 十进制最多 20 位，留余量防溢出
        std::uint64_t v = 0;
        for (const char c : name) {
            if (c < '0' || c > '9') return false;
            v = v * 10 + static_cast<std::uint64_t>(c - '0');
        }
        id = v;
        return true;
    }

    [[nodiscard]] bool commit_manifest() const {
        SectionWriter sw;
        sw.add(CkptSectionType::kSegManifest, encode_manifest());
        return SearchCheckpoint::write(manifest_path(dir_), next_seg_id_,
                                       sw.sections());
    }

    [[nodiscard]] std::vector<std::byte> encode_manifest() const {
        using namespace detail;
        std::vector<std::byte> b;
        put_u32(b, kManifestMagic);
        put_u32(b, kManifestVersion);
        put_u32(b, static_cast<std::uint32_t>(entries_.size()));
        for (const auto& e : entries_) {
            put_u32(b, static_cast<std::uint32_t>(e.filename.size()));
            b.insert(b.end(),
                     reinterpret_cast<const std::byte*>(e.filename.data()),
                     reinterpret_cast<const std::byte*>(e.filename.data()) +
                         e.filename.size());
            put_u64(b, e.seg_id);
            put_u64(b, e.hi_lsn);
            put_u64(b, e.doc_count);
        }
        return b;
    }

    [[nodiscard]] bool decode_manifest(std::span<const std::byte> in) {
        const std::byte* p = in.data();
        const std::byte* end = p + in.size();
        auto rd_u32 = [&](std::uint32_t& v) {
            if (end - p < 4) return false;
            std::memcpy(&v, p, 4);
            p += 4;
            return true;
        };
        auto rd_u64 = [&](std::uint64_t& v) {
            if (end - p < 8) return false;
            std::memcpy(&v, p, 8);
            p += 8;
            return true;
        };
        std::uint32_t magic = 0, ver = 0, n = 0;
        if (!rd_u32(magic) || magic != kManifestMagic) return false;
        if (!rd_u32(ver) || ver != kManifestVersion) return false;
        if (!rd_u32(n)) return false;
        entries_.clear();
        entries_.reserve(n);
        for (std::uint32_t i = 0; i < n; ++i) {
            std::uint32_t flen = 0;
            if (!rd_u32(flen)) return false;
            if (static_cast<std::size_t>(end - p) < flen) return false;
            Entry e;
            e.filename.assign(reinterpret_cast<const char*>(p), flen);
            p += flen;
            if (!rd_u64(e.seg_id) || !rd_u64(e.hi_lsn) || !rd_u64(e.doc_count))
                return false;
            entries_.push_back(std::move(e));
        }
        return true;
    }

    std::string   dir_;
    std::uint64_t next_seg_id_ = 0;
    bool          seal_v2_ = true;  // S30-P2:封口格式(默认 v2 = mmap 出内存)
    bool          verify_crc_ = true;  // S21-A6:载入校验(false=可信读)
    // S27-3 步骤 5:并发契约——entries_/segments_ 的**结构**变更(add/drop)
    // 由 list_mu_ 保护 vs 查询线程 snapshot;段本体 shared_ptr(查询快照
    // 钉住,drop 后对象由在途查询的引用续命——UAF 防护:flush_building 封口
    // /段压实 drop 都可能与查询并发)。值内操作(mark_dead/compact/add_doc)
    // 是 reducer 单写者,不经此锁。
    mutable std::shared_mutex list_mu_;
    std::vector<Entry> entries_;                              // 与 segments_ 平行
    std::vector<std::shared_ptr<SealedSegment>> segments_;
    std::vector<std::string> pending_unlink_;  // drop_pending → commit 后删
    // S93:seg_id < 它的段可能被已提交清单(segments.manifest / bm25.ckpt 及其 .prev)引用;
    // ≥ 它的段是上次 commit 之后才分配的,drop 时可立即删文件(见 drop_pending)。
    std::uint64_t committed_below_id_ = 0;
};

}  // namespace bitcask::search
