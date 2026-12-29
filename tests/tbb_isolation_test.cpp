// S90-3 / S90-5：查询内并行的执行位置 + TBB 运行时版本比较（C++ 内部接口）。
// 设计：designs/tbb-provider-design-zh.md §3.2 / §4.2 / §4.4。

#include <gtest/gtest.h>

#include <bitcask/detail/tbb_isolate.hpp>
#include <bitcask/search_arena.hpp>
#include <bitcask/thread_limits.hpp>

#include <oneapi/tbb/parallel_for.h>
#include <oneapi/tbb/version.h>

#include <atomic>
#include <chrono>
#include <thread>

namespace {
using Clock = std::chrono::steady_clock;
}

// Search 池被批量查询占满时，一条单查询的查询内并行**不能**排到批量后面：它在调用方
// 当前 arena 里跑，调用线程自己就能把活干完。若有人把 intra_query_parallel 改成
// search_arena().execute(...)，这里会一直等到批量结束（看门狗 3 s 后放行）而判红。
TEST(TbbIsolation, IntraQueryParallelIsNotQueuedBehindBusySearchPool) {
    std::atomic<bool> hold{true};
    std::atomic<int> running{0};
    const std::size_t slots = bitcask::resolve_thread_count(0);
    std::thread batch([&] {
        bitcask::search::parallel_for_queries(slots * 4, [&](std::size_t) {
            running.fetch_add(1);
            while (hold.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        });
    });
    std::thread watchdog([&] {
        const auto deadline = Clock::now() + std::chrono::seconds(3);
        while (hold.load() && Clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        hold.store(false);
    });
    // 等批量真把池子占住（至少调用线程那一槽；worker 能进多少算多少）。
    while (running.load() == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    std::atomic<long> sum{0};
    const auto t0 = Clock::now();
    bitcask::detail::intra_query_parallel([&] {
        tbb::parallel_for(0, 256, [&](int i) { sum.fetch_add(i); });
    });
    const auto ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count();
    const bool still_held = hold.load();

    hold.store(false);
    batch.join();
    watchdog.join();

    EXPECT_EQ(sum.load(), 256L * 255L / 2);
    EXPECT_TRUE(still_held) << "查询内并行一直等到看门狗放行才完成 ⇒ 被排在了批量后面";
    EXPECT_LT(ms, 1000) << "查询内并行耗时 " << ms << " ms，应与空闲时同量级";
}

TEST(TbbIsolation, IntraQueryParallelReturnsTheFunctorResult) {
    const int v = bitcask::detail::intra_query_parallel([] { return 42; });
    EXPECT_EQ(v, 42);
    long total = bitcask::detail::intra_query_parallel([] {
        std::atomic<long> s{0};
        tbb::parallel_for(0, 100, [&](int i) { s.fetch_add(i); });
        return s.load();
    });
    EXPECT_EQ(total, 4950L);
}

TEST(TbbRuntimeVersion, TooOldComparator) {
    EXPECT_FALSE(bitcask::tbb_runtime_too_old(12150, 12150));
    EXPECT_FALSE(bitcask::tbb_runtime_too_old(12140, 12150));  // 运行时更新：可用
    EXPECT_TRUE(bitcask::tbb_runtime_too_old(12150, 12140));   // 运行时更旧：拒
    static_assert(bitcask::tbb_runtime_too_old(2, 1));
}

TEST(TbbRuntimeVersion, ThisProcessIsOkAndInfoMatchesHeaders) {
    EXPECT_TRUE(bitcask::tbb_runtime_ok());
    const auto ri = bitcask::runtime_info();
    EXPECT_EQ(ri.tbb_interface_compiled, TBB_INTERFACE_VERSION);
    EXPECT_EQ(ri.tbb_interface_runtime, TBB_runtime_interface_version());
    EXPECT_EQ(ri.tbb_owner, bitcask::TbbOwner::Library);
}

TEST(TbbRuntimeVersion, CppConfigureMirrorsCApi) {
    const auto ri = bitcask::runtime_info();
    bitcask::RuntimeOptions host;
    host.tbb_owner = bitcask::TbbOwner::Host;
    const auto st = bitcask::configure_runtime(host);
    if (ri.tbb_private) {
        EXPECT_EQ(st, bitcask::RuntimeConfigStatus::HostNeedsSharedTbb);
        EXPECT_EQ(bitcask::tbb_owner(), bitcask::TbbOwner::Library);
    } else {
        EXPECT_EQ(st, bitcask::RuntimeConfigStatus::Ok);
        EXPECT_EQ(bitcask::tbb_owner(), bitcask::TbbOwner::Host);
    }
    (void)bitcask::freeze_thread_limits();
    bitcask::RuntimeOptions lib;
    EXPECT_EQ(bitcask::configure_runtime(lib),
              ri.tbb_private ? bitcask::RuntimeConfigStatus::Ok   // 本来就是 Library
                             : bitcask::RuntimeConfigStatus::Frozen);
}
