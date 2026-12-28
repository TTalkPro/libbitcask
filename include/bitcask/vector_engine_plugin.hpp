// VectorEnginePlugin — 向量引擎插件的宿主契约（S32-M3;设计
// doc/vector-dual-engine-selection-zh.md §4.1）。
//
// Cask / HybridSearcher 对向量子系统的**全部**依赖收敛于此:引擎实现
// （VectorPlugin=HNSW、IvfPlugin=IVF 段,S32-M5 预留 DiskANN）在建库时经
// `meta::VectorEngine` 一次性选定、由 Cask 工厂实例化。两实现的
// delta/base 落盘语义真实分叉（插入日志重放建图 vs posting 段重写）,
// 故持久化面**不**进本接口——那是各插件经 CaskPlugin::flush/open 的
// 自治领域;本接口只收宿主的运行期调用面。
//
// 例外:legacy 统一 ckpt 迁移路径（cask_recovery）是 HNSW 纪元的产物,
// 由调用方以 engine==kHnsw 为门 static_cast 到具体类型——IVF 库不存在
// legacy 形态,该路径按构造不可达。

#pragma once

#include "bitcask/live_checker.hpp"
#include "bitcask/meta_filter.hpp"
#include "bitcask/plugin_api.hpp"
#include "bitcask/search_types.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <vector>

namespace bitcask::vec {

// S88：向量索引条目统计（Cask::vector_stats / compact 的向量回收判据）。各引擎以**非虚**成员
// node_stats() 提供（本基类不加虚函数——宿主按 meta.vector_engine 分发到具体类型）。
struct VectorNodeStats {
    std::uint64_t total_nodes = 0;  // 索引里的向量条目（含软删死节点：已删 / 被覆盖写的旧版本）
    std::uint64_t live_nodes  = 0;  // 其中 ord 仍存活（DocTable::is_live）的
};

// S88：Cask::compact 向量回收的缺省死节点阈值——死节点占比 ≥ 此值（且至少一个死）即重建
// （与 bm25 段的 kDefaultSegmentReclaimDeadRatio 同值）。
inline constexpr double kDefaultVectorReclaimDeadRatio = 0.2;

// S88：数 n 个条目里 ord 存活的个数（ord_at(i) 给第 i 个条目的 ord）。批量 fill_is_live——
// 一批一次虚调用 / 一把锁（同 search 的批量过滤）。
template <typename OrdAt>
[[nodiscard]] std::uint64_t count_live_ords(const bm25::LiveChecker& live,
                                            std::uint64_t n, OrdAt&& ord_at) {
    constexpr std::size_t kBatch = 1024;
    std::array<std::uint64_t, kBatch> ords{};
    std::array<char, kBatch> out{};
    std::uint64_t alive = 0;
    for (std::uint64_t i = 0; i < n;) {
        const auto m = static_cast<std::size_t>(
            n - i < kBatch ? n - i : static_cast<std::uint64_t>(kBatch));
        for (std::size_t j = 0; j < m; ++j) ords[j] = ord_at(i + j);
        live.fill_is_live(std::span<const std::uint64_t>(ords.data(), m),
                          std::span<char>(out.data(), m));
        for (std::size_t j = 0; j < m; ++j) alive += out[j] != 0 ? 1u : 0u;
        i += m;
    }
    return alive;
}

class VectorEnginePlugin : public plugin::CaskPlugin {
public:
    // 是否配置了向量域（dim > 0）。
    [[nodiscard]] virtual bool enabled() const noexcept = 0;
    [[nodiscard]] virtual std::uint16_t dim() const noexcept = 0;

    // 写入端归一化（Cask put 路径同步调用;错误为静态消息文本）。
    [[nodiscard]] virtual std::expected<std::span<const float>, const char*>
    normalize_for_write(std::span<const float> input,
                        std::vector<float>& norm_buf) const = 0;

    // 写（串行道单写者;防御:无引擎/dim 不符直接忽略）。S45:ord 到达序任意,
    // 本方法**不判重**——on_put 先经 key+LSN 定位表裁决再调用（重放 / 链载入
    // 等直调场景由调用方保证不重复）。
    virtual void insert(std::uint64_t ord, std::span<const float> v) = 0;

    // S45-4:串行插件(HNSW 单写者),只收带向量的写。删除也要收:不改图
    // (软删经 docmap is_live 过滤),但登记 key+LSN 墓碑——防止更旧的写
    // 乱序后到 / 重放时把已删 key 的向量插回(见 detail/vector_key_loc.hpp)。
    [[nodiscard]] Concurrency concurrency() const override {
        return Concurrency::kSerial;
    }
    [[nodiscard]] bool accepts_put(const plugin::PutEvent& e) const override {
        return e.doc != nullptr && !e.doc->vec.empty();
    }

    // 查询（线程安全,多读者）。ef 是「搜索宽度」旋钮:HNSW = ef,IVF =
    // nprobe（各实现自行映射;0 = 引擎默认）。
    [[nodiscard]] virtual std::expected<std::vector<search::SearchHit>,
                                        search::SearchError>
    search(std::span<const float> query, std::size_t k, std::size_t ef,
           const meta::MetaFilter* filter) const = 0;

    // merge 收尾清死（单写者上下文;实现可 no-op 若清死延迟到下次 base）。
    // S88：Cask::compact 的向量回收（死节点占比达阈值）同样调它——在 checkpoint 的独占闭包里、
    // 成对保存之前，故同一次保存即走 base（HNSW：clone_live 换图；IVF / DiskANN：置 rebase，
    // base 只收活条目重建封口段）。
    virtual void rebuild() = 0;

    // 索引规模（观测用;含软删）。
    [[nodiscard]] virtual std::size_t size() const = 0;

    // 记账面（宿主 flush 决策/统计用）。
    [[nodiscard]] virtual bool dirty() const noexcept = 0;
    virtual void force_rebase() noexcept = 0;
};

}  // namespace bitcask::vec
