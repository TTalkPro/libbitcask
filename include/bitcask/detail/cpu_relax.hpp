// cpu_relax / prefetch_t0 —— 自旋等待提示与读预取（S89-2）。
//
// 原先散在 cask.cpp（组提交 follower 自旋）和 hnsw.cpp（seqlock 读者退避、邻居向量预取）里，
// 各自 `#if BITCASK_X86_64` 包一句 _mm_pause / _mm_prefetch，**非 x86 一律空操作**：
//   - 自旋变成纯忙等：AArch64 上没有 yield 提示，SMT 核的另一线程拿不到流水线、也不省电；
//   - HNSW 邻居预取全部丢掉。
// 收到这里，按架构选指令：
//
//   | 架构 / 编译器     | cpu_relax           | prefetch_t0                  |
//   |-------------------|---------------------|------------------------------|
//   | x86-64（任意）    | _mm_pause（SSE2）   | _mm_prefetch(_MM_HINT_T0)    |
//   | AArch64 GCC/Clang | yield               | __builtin_prefetch(p, 0, 3)  |
//   | AArch64 MSVC      | __yield()           | __prefetch(p)                |
//   | 其他              | 空                  | GCC/Clang 用 __builtin_prefetch，否则空 |
//
// x86 只包含 <emmintrin.h>（SSE2 基线，_mm_pause 与 _mm_prefetch 都在里面），不引 <immintrin.h>：
// 本头会被热路径 TU 包含，没必要拖进整套 AVX 声明。

#ifndef BITCASK_DETAIL_CPU_RELAX_HPP
#define BITCASK_DETAIL_CPU_RELAX_HPP

#include "bitcask/detail/cpu_features.hpp"  // BITCASK_X86_64 / BITCASK_AARCH64

#if BITCASK_X86_64
#  include <emmintrin.h>
#elif BITCASK_AARCH64 && defined(_MSC_VER)
#  include <intrin.h>
#endif

namespace bitcask::detail {

// 自旋等待里每轮调一次：告诉 CPU「这是忙等」。不让出线程（那是 std::this_thread::yield）。
BITCASK_FORCE_INLINE void cpu_relax() noexcept {
#if BITCASK_X86_64
    _mm_pause();
#elif BITCASK_AARCH64 && defined(_MSC_VER)
    __yield();
#elif BITCASK_AARCH64
    __asm__ __volatile__("yield" ::: "memory");
#endif
}

// 读预取到各级缓存（T0 / locality 3）。p 可以指向任意地址：预取不触发异常。
BITCASK_FORCE_INLINE void prefetch_t0(const void* p) noexcept {
#if BITCASK_X86_64
    _mm_prefetch(static_cast<const char*>(p), _MM_HINT_T0);
#elif BITCASK_AARCH64 && defined(_MSC_VER)
    __prefetch(p);
#elif defined(__GNUC__) || defined(__clang__)
    __builtin_prefetch(p, 0, 3);
#else
    (void)p;
#endif
}

}  // namespace bitcask::detail

#endif  // BITCASK_DETAIL_CPU_RELAX_HPP
