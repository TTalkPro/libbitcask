// BM25 打分内核 —— AArch64 NEON 档（S89-5）。
//
// NEON 是 AArch64 基线，bitcask_simd_tu(... neon) 不加选项；门是 simd::have_neon()。
//
// 运算顺序逐步照抄 bm25_score_avx2（与 bm25_score_scalar 的表达式同序）：
//   denom = (tf + k1(1-b)) + (k1b · dl) · (1/avgdl)；numer = tf · (k1+1)；
//   contrib = idf · (numer / denom + delta)
// 刻意**不用** vfmaq：与 AVX2 版同口径（那边也没用 FMA），在不做浮点收缩的编译下与 scalar
// 逐位相同。clang 在 AArch64 上缺省 -ffp-contract=on，scalar 版那条表达式可能被收成 fmadd，
// 此时二者差最后一个 ulp——检索测试都按相对 1e-6 比，覆盖得住。
// u32 → f32 用 vcvtq_f32_u32（无符号转换；AVX2 版用有符号的 cvtepi32，tf / dl < 2^31 时同值）。

#include "bitcask/bm25_kernels.hpp"

#if BITCASK_AARCH64
#include <arm_neon.h>

namespace bitcask::bm25::detail {

void bm25_score_neon(const std::uint32_t* tfs, const std::uint32_t* dls,
                     float k1_plus_1, float k1_times_1_minus_b, float k1_times_b,
                     float delta, float idf, float inv_avgdl, float* contrib,
                     std::size_t n) noexcept {
    const float32x4_t v_k1p1    = vdupq_n_f32(k1_plus_1);
    const float32x4_t v_k1_1mb  = vdupq_n_f32(k1_times_1_minus_b);
    const float32x4_t v_k1b     = vdupq_n_f32(k1_times_b);
    const float32x4_t v_inv_avg = vdupq_n_f32(inv_avgdl);
    const float32x4_t v_delta   = vdupq_n_f32(delta);
    const float32x4_t v_idf     = vdupq_n_f32(idf);

    std::size_t i = 0;
    // 每轮 8 个（两组 4 宽交错）：vdivq_f32 延迟长（A72 上 ~10 拍），两组独立的除法能重叠。
    for (; i + 8 <= n; i += 8) {
        const float32x4_t tf0 = vcvtq_f32_u32(vld1q_u32(tfs + i));
        const float32x4_t tf1 = vcvtq_f32_u32(vld1q_u32(tfs + i + 4));
        const float32x4_t dl0 = vcvtq_f32_u32(vld1q_u32(dls + i));
        const float32x4_t dl1 = vcvtq_f32_u32(vld1q_u32(dls + i + 4));
        const float32x4_t den0 =
            vaddq_f32(vaddq_f32(tf0, v_k1_1mb), vmulq_f32(vmulq_f32(v_k1b, dl0), v_inv_avg));
        const float32x4_t den1 =
            vaddq_f32(vaddq_f32(tf1, v_k1_1mb), vmulq_f32(vmulq_f32(v_k1b, dl1), v_inv_avg));
        const float32x4_t norm0 = vdivq_f32(vmulq_f32(tf0, v_k1p1), den0);
        const float32x4_t norm1 = vdivq_f32(vmulq_f32(tf1, v_k1p1), den1);
        vst1q_f32(contrib + i, vmulq_f32(v_idf, vaddq_f32(norm0, v_delta)));
        vst1q_f32(contrib + i + 4, vmulq_f32(v_idf, vaddq_f32(norm1, v_delta)));
    }
    for (; i + 4 <= n; i += 4) {
        const float32x4_t tf = vcvtq_f32_u32(vld1q_u32(tfs + i));
        const float32x4_t dl = vcvtq_f32_u32(vld1q_u32(dls + i));
        const float32x4_t den =
            vaddq_f32(vaddq_f32(tf, v_k1_1mb), vmulq_f32(vmulq_f32(v_k1b, dl), v_inv_avg));
        const float32x4_t norm = vdivq_f32(vmulq_f32(tf, v_k1p1), den);
        vst1q_f32(contrib + i, vmulq_f32(v_idf, vaddq_f32(norm, v_delta)));
    }
    for (; i < n; ++i) {
        const auto tf_f = static_cast<float>(tfs[i]);
        const auto dl_f = static_cast<float>(dls[i]);
        const float denom = tf_f + k1_times_1_minus_b + k1_times_b * dl_f * inv_avgdl;
        const float tf_norm = tf_f * k1_plus_1 / denom;
        contrib[i] = idf * (tf_norm + delta);
    }
}

}  // namespace bitcask::bm25::detail

#endif  // BITCASK_AARCH64
