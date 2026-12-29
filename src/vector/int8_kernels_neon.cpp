// int8 点积内核 —— AArch64 NEON 基线档（S89-6）。
//
// NEON 是 AArch64 基线，bitcask_simd_tu(... neon) 不加选项；门是 simd::have_neon()。
//
// 每 16 字节：vmull_s8 / vmull_high_s8 各出 8 个 s16 积（码字 ∈ [-127, 127]，|积| ≤ 16129，
// s16 装得下），vpadalq_s16 两两相加累进 s32。整数域精确求和，与 dot_scalar_raw 逐位相同
// （最后的缩放公式也一字不差）。
// s32 溢出界：每道每轮最多加 2 × 16129，dim 到 2^31 / 32258 ≈ 6.6 万维才可能溢出；库里向量
// 维度上限远低于此（与 AVX2 版同一前提）。

#include "bitcask/detail/int8_kernels.hpp"

#if BITCASK_AARCH64
#include <arm_neon.h>

namespace bitcask::vec::int8 {

float dot_neon(const std::int8_t* query_codes, const std::int8_t* db_codes,
               std::int32_t /*sum_db*/, float scale_q, float scale_db,
               std::size_t dim) noexcept {
    int32x4_t acc0 = vdupq_n_s32(0), acc1 = vdupq_n_s32(0);
    std::size_t i = 0;
    for (; i + 16 <= dim; i += 16) {
        const int8x16_t q = vld1q_s8(query_codes + i);
        const int8x16_t d = vld1q_s8(db_codes + i);
        acc0 = vpadalq_s16(acc0, vmull_s8(vget_low_s8(q), vget_low_s8(d)));
        acc1 = vpadalq_s16(acc1, vmull_high_s8(q, d));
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
