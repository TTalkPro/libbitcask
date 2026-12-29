// 6.6.0：进程级线程数上限（feedback 2026-09-23 / keel 转 coxswain：C API
// 收不了线程数，`enable_search` 首次开库起 hardware_concurrency 条线程）。
//
// 形状是**进程级**而非每库：两处线程本来就是进程共享的——
//   · 索引池 IndexPool：挂在 IndexRegistry 上（C API 是进程级单例 registry），
//     首个 search 库 open 时建池、起 index_workers 条 map worker + 1 条 reducer；
//   · Search 池：进程级 static tbb::task_arena（search_arena.cpp）。
// 另外本库经 TBB 全局 arena 跑的并行段（恢复期批内 prepare、查询内短语 /
// 通配 / 模糊 / HNSW 重排的 parallel_for）的 worker 来自 TBB market，数量
// 默认 ≈ hardware_concurrency - 1；search_slots 非 0 时顺带用
// tbb::global_control 把它封到 search_slots - 1——否则「压到 4 条」的宿主
// 在首次恢复或首条大查询后照样看到十几条 TBB worker。
//
// 语义：「第一个开 search 库的人定终身」。set 须在首个 search 库打开之前调；
// 之后（池已按旧值建好）再调且值不同 → 返回 false，**不静默忽略**。与当前
// 生效值相同的重复设置视为成功（幂等）。0 = 缺省（hardware_concurrency，
// 至少 2），即 6.5.0 及以前的行为。
//
// 注意：tbb::global_control 是 TBB 运行时进程级的：宿主若与本库共用同一份
// TBB 动态库，它自己的 TBB 并行也会被同一上限约束。S90：宿主若要自己统一管
// TBB，先 configure_runtime({.tbb_owner = TbbOwner::Host}) ——本库便不再建
// global_control、不再 finalize（见下方 TbbOwner）。
//
// 线程安全：全部函数内部加锁，可并发调用。

#pragma once

#include <cstddef>

namespace bitcask {

struct ThreadLimits {
    std::size_t index_workers = 0;  // 索引池 map worker 数；0 = 缺省
    std::size_t search_slots  = 0;  // Search 池并发槽数（兼 TBB worker 上限）；0 = 缺省
};

// 设置进程级上限。已冻结（首个 search 库已建池）且与生效值不同 → false，
// 不改任何状态。
[[nodiscard]] bool set_thread_limits(const ThreadLimits& limits);

// 当前登记值（原样，0 未解析）。
[[nodiscard]] ThreadLimits thread_limits();

// 线程池建池点调用：冻结并返回登记值（此后 set 只接受相同值）。
[[nodiscard]] ThreadLimits freeze_thread_limits();

// 0 → max(hardware_concurrency, 2)；非 0 原样返回。
[[nodiscard]] std::size_t resolve_thread_count(std::size_t requested) noexcept;

// ---------------------------------------------------------------------------
// S90：TBB 所有权约定（designs/tbb-provider-design-zh.md §4.1）。
//
// oneTBB 的 worker 池、global_control、finalize 都是**进程级**的。本库与宿主共用
// 同一份 TBB（宿主链同一个 libtbb.so.12 / tbb12.dll）时，谁来设全局上限、谁来拆
// 运行时，由宿主在初始化时明说（oneTBB 没有公开接口能查「进程里还有谁在用」，且
// 宿主可能在本库初始化之后才开始用，自动判断靠不住）：
//
//   Library（缺省，与 S90 之前逐字相同）：本库负责。search_slots 非 0 时建
//       global_control 硬限 TBB 线程数；bitcask_shutdown / TbbLifetime 调 finalize。
//       宿主什么都不调时本库不主动碰进程级设置（search_slots 缺省 0 不建
//       global_control；finalize 只在 shutdown 里调，别人还在用时只是立即返回失败）。
//   Host：宿主负责。本库不建 global_control（search_slots 只定 Search 池大小，
//       总上限由宿主设、同样作用到本库的 arena）；shutdown 只停本库自己的线程 /
//       arena，不拿 handle、不 finalize；TbbLifetime 为空操作。
//
// TBB 是**私有静态副本**时（bundled 构建，或找到的 TBB 是静态库）宿主的上限与
// finalize 都管不到它 ⇒ 只认 Library，传 Host 报错（不静默忽略）。
//
// 冻结：与线程上限同一个冻结点（首个 search 库建池）；冻结后再改 → Frozen。
// ---------------------------------------------------------------------------
enum class TbbOwner : int { Library = 0, Host = 1 };

struct RuntimeOptions {
    TbbOwner     tbb_owner = TbbOwner::Library;
    ThreadLimits limits{};
};

enum class RuntimeConfigStatus {
    Ok,                  // 已生效（或冻结后与生效值相同：幂等）
    Frozen,              // 已冻结且与生效值不同：什么都不改
    HostNeedsSharedTbb,  // tbb_owner = Host，但本构建的 TBB 是私有静态副本
};

[[nodiscard]] RuntimeConfigStatus configure_runtime(const RuntimeOptions& opts);

// 当前生效的所有权（未配置 = Library）。
[[nodiscard]] TbbOwner tbb_owner();

struct RuntimeInfo {
    const char*  tbb_provider = "";   // "bundled" / "system" / "prefix" / "parent"（静态字符串）
    bool         tbb_private = false; // 私有静态 TBB：所有权只认 Library
    int          tbb_interface_compiled = 0;  // 编译时 TBB_INTERFACE_VERSION
    int          tbb_interface_runtime = 0;   // TBB_runtime_interface_version()
    const char*  tbb_runtime_version = "";    // TBB_runtime_version()（静态字符串）
    TbbOwner     tbb_owner = TbbOwner::Library;
    bool         frozen = false;
    ThreadLimits limits{};
};

[[nodiscard]] RuntimeInfo runtime_info();

// S90-5：进程里实际装上的 TBB 比编译时用的头旧（预装失败退到发行版的旧
// libtbb.so.12、宿主先装了别人的 tbb12.dll、同名撞库……）。纯比较，便于单测。
[[nodiscard]] constexpr bool tbb_runtime_too_old(int compiled_interface,
                                                 int runtime_interface) noexcept {
    return runtime_interface < compiled_interface;
}

// 对本进程做上面的比较（结果缓存；首次调用会让 TBB 报一次版本，但不初始化调度器）。
[[nodiscard]] bool tbb_runtime_ok();

}  // namespace bitcask
