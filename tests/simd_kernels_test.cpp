// SIMD 内核对拍 scalar（S89）：BM25 打分、HNSW 点积 / L2、向量归一化 sum_sq / scale。
//
// 此前这几类内核只靠上层检索测试间接覆盖（排序对了就算对），内核本身没有和 scalar 逐项比过。
// ARM 内核加进来之后统一补上，每个架构测本机有的那几档：
//   - x86-64：AVX2 / AVX-512（本机没有的档 SKIP）；
//   - AArch64：NEON（基线，恒跑）。
// 口径：
//   - BM25：相对误差 ≤ 1e-6（与 s80 / s83 等检索测试同一口径）。源码上 NEON / AVX2 都不写 FMA、
//     与 scalar 同序，但带 -mfma 编的 AVX2 TU 里 GCC 会把 mul + add 收成 FMA（-ffp-contract），
//     .13 实测与 scalar 差 3 ulp（≈ 2e-7 相对）；AArch64 clang 缺省也收缩。逐 ulp 比不稳。
//   - 点积 / L2 / sum_sq：求和顺序不同，按相对误差比（float 1e-5、double 1e-12）；
//   - scale：同一次乘法，逐位相同。
// 维度覆盖每个内核主循环 / 次级循环 / 标量尾的分界（4、8、16、32 的倍数 ± 1）。

#include <gtest/gtest.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <random>
#include <string>
#include <vector>

#include "bitcask/bm25_kernels.hpp"
#include "bitcask/detail/cpu_features.hpp"
#include "search/vector_plugin_kernels.hpp"  // 内部头：本 target 带 src/ include 路径
#include "vector/hnsw_kernels.hpp"

namespace {

namespace simd = bitcask::simd;

const std::size_t kDims[] = {1, 3, 4, 5, 7, 8, 9, 15, 16, 17, 31, 32, 33, 63, 64, 65,
                             96, 127, 128, 129, 384, 1000, 1536};

std::vector<float> randf(std::size_t n, std::mt19937& rng) {
    std::uniform_real_distribution<float> d(-1.0f, 1.0f);
    std::vector<float> v(n);
    for (auto& x : v) x = d(rng);
    return v;
}

void expect_rel(double got, double want, double rel, const char* what, std::size_t n) {
    EXPECT_LE(std::abs(got - want), std::abs(want) * rel + 1e-30)
        << what << " n=" << n << " got=" << got << " want=" << want;
}

using DistFn = float (*)(const float*, const float*, std::size_t);
using SumSqFn = double (*)(const float*, std::size_t) noexcept;
using ScaleFn = void (*)(float*, const float*, float, std::size_t) noexcept;
using Bm25Fn = void (*)(const std::uint32_t*, const std::uint32_t*, float, float, float,
                        float, float, float, float*, std::size_t) noexcept;

struct Tier {
    const char* name;
    bool available;
    DistFn dot;
    DistFn l2;
    SumSqFn sum_sq;
    ScaleFn scale;
    Bm25Fn bm25;
};

std::vector<Tier> host_tiers() {
    namespace vd = bitcask::vec::detail;
    namespace vk = bitcask::vec::kernels;
    namespace bd = bitcask::bm25::detail;
    std::vector<Tier> t;
#if BITCASK_X86_64
    t.push_back({"avx2", simd::have_avx2_fma(), vd::dot_avx2, vd::l2_avx2, vk::sum_sq_avx2,
                 vk::scale_avx2, bd::bm25_score_avx2});
    t.push_back({"avx512", simd::have_avx512(), vd::dot_avx512, vd::l2_avx512,
                 vk::sum_sq_avx512, vk::scale_avx512, bd::bm25_score_avx512});
#endif
#if BITCASK_AARCH64
    t.push_back({"neon", simd::have_neon(), vd::dot_neon, vd::l2_neon, vk::sum_sq_neon,
                 vk::scale_neon, bd::bm25_score_neon});
#endif
    return t;
}

}  // namespace

TEST(SimdKernels, HostHasSomethingToTestOrSaysWhy) {
    const auto tiers = host_tiers();
    int runnable = 0;
    for (const auto& t : tiers) runnable += t.available ? 1 : 0;
    std::printf("[simd_kernels] tiers on this host:");
    for (const auto& t : tiers) std::printf(" %s=%s", t.name, t.available ? "on" : "off");
    std::printf("\n");
    if (runnable == 0) GTEST_SKIP() << "本机（或 BITCASK_SIMD_MAX）没有可测的 SIMD 档";
}

TEST(SimdKernels, DotAndL2MatchScalar) {
    std::mt19937 rng(0xD15);
    for (const auto& t : host_tiers()) {
        if (!t.available) continue;
        SCOPED_TRACE(t.name);
        for (const std::size_t n : kDims) {
            const auto a = randf(n, rng);
            const auto b = randf(n, rng);
            const float dot_ref = bitcask::vec::detail::dot_scalar(a.data(), b.data(), n);
            const float l2_ref = bitcask::vec::detail::l2_scalar(a.data(), b.data(), n);
            // 点积可正可负，按各项绝对值之和定误差尺度（抵消严重时相对误差没有意义）。
            double mag = 0.0;
            for (std::size_t i = 0; i < n; ++i) mag += std::abs(double{a[i]} * b[i]);
            EXPECT_LE(std::abs(double{t.dot(a.data(), b.data(), n)} - dot_ref), mag * 1e-5 + 1e-7)
                << "dot n=" << n;
            expect_rel(t.l2(a.data(), b.data(), n), l2_ref, 1e-5, "l2", n);
        }
    }
}

TEST(SimdKernels, SumSqAndScaleMatchScalar) {
    std::mt19937 rng(0x5C4);
    for (const auto& t : host_tiers()) {
        if (!t.available) continue;
        SCOPED_TRACE(t.name);
        for (const std::size_t n : kDims) {
            const auto v = randf(n, rng);
            double ref = 0.0;
            for (std::size_t i = 0; i < n; ++i) ref += static_cast<double>(v[i]) * v[i];
            // x86 那两档是 float 累加（S89 设计稿 §遗留），误差尺度按 float；NEON 是真 double。
            const double rel = std::string(t.name) == "neon" ? 1e-12 : 1e-5;
            expect_rel(t.sum_sq(v.data(), n), ref, rel, "sum_sq", n);

            std::vector<float> got(n), want(n);
            const float inv = 0.731f;
            t.scale(got.data(), v.data(), inv, n);
            for (std::size_t i = 0; i < n; ++i) want[i] = v[i] * inv;
            EXPECT_EQ(got, want) << "scale n=" << n;
        }
    }
}

TEST(SimdKernels, Bm25MatchesScalar) {
    std::mt19937 rng(0xB25);
    // k1 = 1.2、b = 0.75（Bm25Params 缺省）；delta 取 0 与 BM25+ 的 1 各一遍。
    const float k1 = 1.2f, b = 0.75f;
    for (const float delta : {0.0f, 1.0f}) {
        for (const auto& t : host_tiers()) {
            if (!t.available) continue;
            SCOPED_TRACE(t.name);
            for (const std::size_t n : kDims) {
                std::vector<std::uint32_t> tfs(n), dls(n);
                for (std::size_t i = 0; i < n; ++i) {
                    tfs[i] = static_cast<std::uint32_t>(1 + rng() % 50);
                    dls[i] = static_cast<std::uint32_t>(1 + rng() % 5000);
                }
                std::vector<float> got(n), want(n);
                const float idf = 2.37f, inv_avgdl = 1.0f / 412.5f;
                bitcask::bm25::detail::bm25_score_scalar(tfs.data(), dls.data(), k1 + 1.0f,
                                                         k1 * (1.0f - b), k1 * b, delta, idf,
                                                         inv_avgdl, want.data(), n);
                t.bm25(tfs.data(), dls.data(), k1 + 1.0f, k1 * (1.0f - b), k1 * b, delta, idf,
                       inv_avgdl, got.data(), n);
                for (std::size_t i = 0; i < n; ++i) {
                    ASSERT_LE(std::abs(double{got[i]} - double{want[i]}),
                              std::abs(double{want[i]}) * 1e-6)
                        << "n=" << n << " i=" << i << " got=" << got[i] << " want=" << want[i];
                }
            }
        }
    }
}
