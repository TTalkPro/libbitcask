// S90-3：查询内并行段的隔离执行（designs/tbb-provider-design-zh.md §3.2 / §4.2）。
//
// 查询内的短并行（短语评分、HNSW 精排、通配 / 模糊词表扫描）**留在调用方当前所在的
// arena** 里跑——调用方的隐式 arena，或在批量查询的 Search 池任务里时即 Search 池——
// 不进任何共享 arena：arena 满时 execute 的调用方会阻塞排队，实测单查询进一个被批量
// 占满的 arena(2) 要 682 ms，同样的活在当前 arena 里跑 0.7 ms。调用线程总会自己干活
// ⇒ 一定推进，最坏退化成串行；被别的引擎抢走 worker 只影响速度（结果逐字节同果）。
//
// 外面包 this_task_arena::isolate（约 5 ns）：等待 parallel_for 完成的线程会去偷
// **同一 arena** 的别的任务做；宿主若在自己的 TBB 任务里调本库，不隔离就可能偷到宿主
// 的长任务（延迟尖刺），偷到的任务若要同一把锁还会死锁。隔离后只偷本并行段自己的任务。
//
// ⛔ 不要把这里改成 search_arena().execute(...)：那会让单查询排到批量后面
// （tests/tbb_isolation_test.cpp 守着）。
#pragma once

#include <utility>

#include <oneapi/tbb/task_arena.h>

namespace bitcask::detail {

template <class F>
decltype(auto) intra_query_parallel(F&& f) {
    return tbb::this_task_arena::isolate(std::forward<F>(f));
}

}  // namespace bitcask::detail
