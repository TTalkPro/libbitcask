// int8 点积内核 —— AArch64 dotprod 档（S89-6，SDOT）。
//
// ⚠️ 本 TU 由 bitcask_simd_tu(... dotprod) 施加 -march=armv8.2-a+dotprod（MSVC arm64 不加）。
// 只放门（simd::have_dotprod()）后调用的内核，不得有静态初始化器——在 v8.0 / v8.1 核（例如
// 树莓派 4 的 Cortex-A72）上执行 sdot 是 SIGILL。
//
// ⚠️ **未进缺省派发**（pick_int8_dot_kernel 在 ARM 上只给 dot_neon）：写这一版时手边只有
// Cortex-A72，没有 v8.2+ 的机器能真跑它。int8_kernels_test 在有 dotprod 的机器上直接调它
// 与 scalar 逐位对拍；等那条测试在真机上绿过，再把它放进派发（TASK.md S89-6）。
//
// 每 16 字节一条 vdotq_s32：4 道各收 4 个 s8 积的和，整数域精确，与 dot_scalar_raw 逐位相同。

#include "bitcask/detail/int8_kernels.hpp"

#if BITCASK_AARCH64
#if !defined(__ARM_FEATURE_DOTPROD) && !defined(_MSC_VER)
#  error "int8_kernels_dotprod.cpp 必须带 dotprod 编译（bitcask_simd_tu(... dotprod)）"
#endif
#include <arm_neon.h>

namespace bitcask::vec::int8 {

float dot_dotprod(const std::int8_t* query_codes, const std::int8_t* db_codes,
                  std::int32_t /*sum_db*/, float scale_q, float scale_db,
                  std::size_t dim) noexcept {
    int32x4_t acc0 = vdupq_n_s32(0), acc1 = vdupq_n_s32(0);
    std::size_t i = 0;
    for (; i + 32 <= dim; i += 32) {
        acc0 = vdotq_s32(acc0, vld1q_s8(query_codes + i), vld1q_s8(db_codes + i));
        acc1 = vdotq_s32(acc1, vld1q_s8(query_codes + i + 16), vld1q_s8(db_codes + i + 16));
    }
    if (i + 16 <= dim) {
        acc0 = vdotq_s32(acc0, vld1q_s8(query_codes + i), vld1q_s8(db_codes + i));
        i += 16;
    }
    std::int64_t raw = vaddvq_s32(vaddq_s32(acc0, acc1));
    for (; i < dim; ++i) {
        raw += static_cast<std::int32_t>(query_codes[i]) *
               static_cast<std::int32_t>(db_codes[i]);
    }
    return static_cast<float>(raw) * (scale_q * scale_db) / (127.0f * 127.0f);
}

}  // namespace bitcask::vec::int8

#endif  // BITCASK_AARCH64
