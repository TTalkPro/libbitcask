// 向量归一化内核 —— AArch64 NEON 档（S89-4）。
//
// NEON 是 AArch64 基线，bitcask_simd_tu(... neon) 不加选项；门是 simd::have_neon()。
//
// sum_sq 按 vector_plugin.cpp 写明的契约做**真 double 累加**：每 4 个 float 拆成两半各自展宽
// 成 float64x2（vcvt_f64_f32 / vcvt_high_f64_f32）再 vfmaq_f64。与 scalar 的差别只剩求和顺序
// （4 路 × 2 道），远小于 float 累加的误差。
// （AVX2 / AVX-512 版其实是 float 累加、最后才转 double——与契约不符，是 S37 以前就有的；
//  本步不动它，记在 TASK.md S89 遗留。）
// scale 用 float 乘，与 scalar 逐位相同（同一次乘法）。

#include "vector_plugin_kernels.hpp"

#if BITCASK_AARCH64
#include <arm_neon.h>

namespace bitcask::vec::kernels {

double sum_sq_neon(const float* v, std::size_t n) noexcept {
    float64x2_t acc0 = vdupq_n_f64(0.0), acc1 = vdupq_n_f64(0.0);
    float64x2_t acc2 = vdupq_n_f64(0.0), acc3 = vdupq_n_f64(0.0);
    std::size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        const float32x4_t a = vld1q_f32(v + i);
        const float32x4_t b = vld1q_f32(v + i + 4);
        const float64x2_t a_lo = vcvt_f64_f32(vget_low_f32(a));
        const float64x2_t a_hi = vcvt_high_f64_f32(a);
        const float64x2_t b_lo = vcvt_f64_f32(vget_low_f32(b));
        const float64x2_t b_hi = vcvt_high_f64_f32(b);
        acc0 = vfmaq_f64(acc0, a_lo, a_lo);
        acc1 = vfmaq_f64(acc1, a_hi, a_hi);
        acc2 = vfmaq_f64(acc2, b_lo, b_lo);
        acc3 = vfmaq_f64(acc3, b_hi, b_hi);
    }
    double sq = vaddvq_f64(vaddq_f64(vaddq_f64(acc0, acc1), vaddq_f64(acc2, acc3)));
    for (; i < n; ++i) sq += static_cast<double>(v[i]) * v[i];
    return sq;
}

void scale_neon(float* dst, const float* src, float inv, std::size_t n) noexcept {
    std::size_t i = 0;
    for (; i + 4 <= n; i += 4) {
        vst1q_f32(dst + i, vmulq_n_f32(vld1q_f32(src + i), inv));
    }
    for (; i < n; ++i) dst[i] = src[i] * inv;
}

}  // namespace bitcask::vec::kernels

#endif  // BITCASK_AARCH64
