// cask_internal.hpp — Cask 各 TU（cask.cpp / cask_iter.cpp / cask_search.cpp /
// cask_recovery.cpp）共用的文件级助手与 checkpoint 文件名常量。S21-3 B1：
// cask.cpp 物理拆分时从其匿名 namespace / 文件级 static 抽出，函数体逐字节
// 不变，仅链接性改为 inline（多 TU 共用，避免 ODR 冲突）。
// 内部头：不进 include/bitcask/，不属公共 API。
#pragma once

#include <time.h>   // ::clock_gettime / CLOCK_REALTIME_COARSE（now_sec_default）

#include <chrono>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "bitcask/cask.hpp"            // CaskFault / CaskError
#include "bitcask/index_manifest.hpp"  // ComponentId（component_of_plugin）

namespace bitcask {

// P14a:搜索 checkpoint 文件名(目录级,与 bitcask.meta 同级)。命名契约
// {kv|search}.{组件}.{ckpt|seg|wal|manifest},见
// doc/recovery-unified-checkpoint-design-zh.md §3。后缀 .ckpt = 可 fold
// 重建的 checkpoint(纯优化);缺失/损坏时首次 open 走全量 fold 重建。
// KV 权威不再有同名旧快照：kv.oki.manifest + kv.oki.seg-* 是唯一提交集。
// P14e:搜索索引统一分段 checkpoint（docmap/bm25/hnsw 单文件，逐段 CRC）。
inline constexpr const char* kSearchCkptName = "search.ckpt";
// S17-2:per-component 段文件名（docmap.ckpt / bm25.ckpt / vec.ckpt）。
// 取代旧的 kSearchCkptName。S17-5 迁移期间旧名仍被读（一次性迁移路径）。
inline constexpr const char* kDocmapCkptName = "docmap.ckpt";
inline constexpr const char* kBm25CkptName   = "bm25.ckpt";
inline constexpr const char* kVecCkptName    = "vec.ckpt";

// S67：恢复判断「哪些 data 文件可能带没写完的尾巴」用的证据（定义在 cask.cpp）。
namespace detail {
// 可写打开：本线程刚回收的陈旧写锁里记的活跃文件 id（nullopt = 没有陈旧锁，
// 即上一个写者正常关闭；0 = 有陈旧锁但还没记活跃文件）。取走后清空。
[[nodiscard]] std::optional<std::uint32_t> take_stale_writer_evidence() noexcept;
// 只读 / merge_only 打开：目录里现存写锁文件记的活跃文件 id（nullopt = 没有写锁
// 文件；0 = 有锁但没记路径）。
[[nodiscard]] std::optional<std::uint32_t>
peek_live_writer_active(const std::string& dirname);
}  // namespace detail

inline CaskFault io_fault(int errnum, std::string detail = {}) {
    return CaskFault{CaskError::kIo, errnum, std::move(detail)};
}
// 写入因合并领走更大的文件号被拒时，换新文件重写的次数上限（单条与原子批共用）。
// 失败的写入其字节已在文件里、重开后可能又出现，所以不能轻易放弃。
inline constexpr int kMergeRaceRetries = 16;

inline CaskFault err(CaskError k, std::string detail = {}) {
    return CaskFault{k, 0, std::move(detail)};
}

// 真实 unix 秒,64 位不截断。过期判定（tstamp+expiry_secs / expiry_at 与
// now 的比较）一律用它,避免 u32 算术 wrap。
inline std::uint64_t now_sec_default() {
#ifdef CLOCK_REALTIME_COARSE
    // 每次 get/put 都要取秒级时间戳:COARSE 时钟走 vDSO 无 syscall,
    // 粒度为内核 tick(1-4ms),对秒级语义无损。
    timespec ts;
    ::clock_gettime(CLOCK_REALTIME_COARSE, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec);
#else
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
#endif
}
inline std::string_view bytes_to_view(std::span<const std::byte> b) {
    return {reinterpret_cast<const char*>(b.data()), b.size()};
}

// S18-6：插件名 → manifest 组件槽的固定映射（P4 期宿主记账仍按 3 组件
// manifest；P5 泛化为按插件名的动态 manifest 再撤）。
inline std::optional<bitcask::ComponentId>
component_of_plugin(std::string_view name) {
    if (name == "bm25") return bitcask::ComponentId::kBm25;
    // kVec 槽 = 向量组件（引擎无关）：每库仅一个向量插件（建库时经
    // meta.vector_engine 选定），HNSW/IVF 共用同一 manifest 槽（S32-M3）。
    if (name == "hnsw" || name == "ivfrq" || name == "diskann") {
        return bitcask::ComponentId::kVec;
    }
    return std::nullopt;
}

}  // namespace bitcask
