// 6.6.0：进程级线程数上限；S90：TBB 所有权约定。语义见 include/bitcask/thread_limits.hpp。

#include "bitcask/thread_limits.hpp"

#include <memory>
#include <mutex>
#include <thread>

#include <oneapi/tbb/global_control.h>
#include <oneapi/tbb/version.h>

// S90：由 CMakeLists.txt 只给本 TU 定义（来源 / 是否私有静态 TBB）。单独编本文件时取保守值。
#ifndef BITCASK_TBB_PRIVATE
#define BITCASK_TBB_PRIVATE 0
#endif
#ifndef BITCASK_TBB_PROVIDER_NAME
#define BITCASK_TBB_PROVIDER_NAME "unknown"
#endif

namespace bitcask {

namespace {

constexpr bool kTbbPrivate = BITCASK_TBB_PRIVATE != 0;

struct State {
    std::mutex   mu;
    ThreadLimits limits;
    TbbOwner     owner = TbbOwner::Library;
    bool         frozen = false;
    // search_slots 非 0 且所有权为 Library 时持有的 TBB 并行度上限。进程生命期内
    // 不析构（见 state() 的泄漏说明）；重设（冻结前）时替换——global_control 析构
    // 即撤销其约束，新实例立即生效。Host 下恒为空：全局上限归宿主。
    std::unique_ptr<tbb::global_control> tbb_cap;
};

// 故意泄漏（never-destroyed）：与 search_arena() 同一理由——规避静态析构
// 与 TBB 运行时拆除（TbbLifetime::finalize）的先后坑。
State& state() {
    static State* s = new State();
    return *s;
}

bool same(const ThreadLimits& a, const ThreadLimits& b) noexcept {
    return a.index_workers == b.index_workers &&
           a.search_slots == b.search_slots;
}

// 冻结前按 (owner, limits) 重建 global_control。调用方持 s.mu。
void apply_unlocked(State& s, TbbOwner owner, const ThreadLimits& limits) {
    const bool want_cap = owner == TbbOwner::Library && limits.search_slots != 0;
    const bool cap_changed = want_cap != static_cast<bool>(s.tbb_cap) ||
                             limits.search_slots != s.limits.search_slots;
    if (cap_changed) {
        s.tbb_cap.reset();
        if (want_cap) {
            s.tbb_cap = std::make_unique<tbb::global_control>(
                tbb::global_control::max_allowed_parallelism,
                limits.search_slots);
        }
    }
    s.owner = owner;
    s.limits = limits;
}

}  // namespace

bool set_thread_limits(const ThreadLimits& limits) {
    auto& s = state();
    std::lock_guard lk(s.mu);
    if (s.frozen) return same(s.limits, limits);
    apply_unlocked(s, s.owner, limits);
    return true;
}

ThreadLimits thread_limits() {
    auto& s = state();
    std::lock_guard lk(s.mu);
    return s.limits;
}

ThreadLimits freeze_thread_limits() {
    auto& s = state();
    std::lock_guard lk(s.mu);
    s.frozen = true;
    return s.limits;
}

std::size_t resolve_thread_count(std::size_t requested) noexcept {
    if (requested != 0) return requested;
    const unsigned hc = std::thread::hardware_concurrency();
    return hc > 1 ? hc : 2;
}

RuntimeConfigStatus configure_runtime(const RuntimeOptions& opts) {
    // 私有静态 TBB：宿主的 global_control / finalize 都管不到这一份 ⇒ Host 无意义，明说。
    if (kTbbPrivate && opts.tbb_owner == TbbOwner::Host) {
        return RuntimeConfigStatus::HostNeedsSharedTbb;
    }
    auto& s = state();
    std::lock_guard lk(s.mu);
    if (s.frozen) {
        return (s.owner == opts.tbb_owner && same(s.limits, opts.limits))
                   ? RuntimeConfigStatus::Ok
                   : RuntimeConfigStatus::Frozen;
    }
    apply_unlocked(s, opts.tbb_owner, opts.limits);
    return RuntimeConfigStatus::Ok;
}

TbbOwner tbb_owner() {
    auto& s = state();
    std::lock_guard lk(s.mu);
    return s.owner;
}

RuntimeInfo runtime_info() {
    RuntimeInfo info;
    info.tbb_provider = BITCASK_TBB_PROVIDER_NAME;
    info.tbb_private = kTbbPrivate;
    info.tbb_interface_compiled = TBB_INTERFACE_VERSION;
    info.tbb_interface_runtime = TBB_runtime_interface_version();
    info.tbb_runtime_version = TBB_runtime_version();
    auto& s = state();
    std::lock_guard lk(s.mu);
    info.tbb_owner = s.owner;
    info.frozen = s.frozen;
    info.limits = s.limits;
    return info;
}

bool tbb_runtime_ok() {
    static const bool ok =
        !tbb_runtime_too_old(TBB_INTERFACE_VERSION, TBB_runtime_interface_version());
    return ok;
}

}  // namespace bitcask
