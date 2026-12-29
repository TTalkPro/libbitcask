// HNSW V3.2 验收:召回对拍(vs 暴力 KNN)+ 边界语义。
// 红线(hnsw-design §6 V3.2):recall@10 ≥ 0.95(ef=64)/ 0.99(ef=256)。

#include <gtest/gtest.h>
#include "support/test_paths.hpp"


#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <random>
#include <thread>
#include <vector>

#include "bitcask/detail/int8_kernels.hpp"  // P3c：落盘 int8 量化召回测量
#include "bitcask/detail/cpu_features.hpp"  // S37-4：BITCASK_TSAN_ENABLED
#include "bitcask/hnsw.hpp"

using bitcask::vec::HnswConfig;
using bitcask::vec::HnswIndex;
using bitcask::vec::HnswMetric;

namespace {

// 固定种子合成数据:N 个归一化高斯向量(cosine 场景的标准合成形态)。
std::vector<float> make_vectors(std::size_t n, std::size_t dim,
                                std::uint64_t seed) {
    std::mt19937_64 rng(seed);
    std::normal_distribution<float> g(0.0f, 1.0f);
    std::vector<float> out(n * dim);
    for (std::size_t i = 0; i < n; ++i) {
        float* v = out.data() + i * dim;
        double sq = 0.0;
        for (std::size_t d = 0; d < dim; ++d) {
            v[d] = g(rng);
            sq += static_cast<double>(v[d]) * v[d];
        }
        const auto inv = static_cast<float>(1.0 / std::sqrt(sq));
        for (std::size_t d = 0; d < dim; ++d) v[d] *= inv;
    }
    return out;
}

// 暴力 top-k(内积),返回 ord 集。
std::vector<std::uint64_t> brute_topk(const std::vector<float>& base,
                                      std::size_t n, std::size_t dim,
                                      const float* q, std::size_t k) {
    std::vector<std::pair<float, std::uint64_t>> all;
    all.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        const float* v = base.data() + i * dim;
        float dot = 0.0f;
        for (std::size_t d = 0; d < dim; ++d) dot += v[d] * q[d];
        all.push_back({dot, static_cast<std::uint64_t>(i)});
    }
    std::partial_sort(all.begin(), all.begin() + static_cast<long>(k),
                      all.end(), std::greater<>());
    std::vector<std::uint64_t> ids;
    ids.reserve(k);
    for (std::size_t i = 0; i < k; ++i) ids.push_back(all[i].second);
    return ids;
}

double measure_recall(std::size_t n, std::size_t dim, std::size_t nq,
                      std::size_t k, std::size_t ef) {
    auto base = make_vectors(n, dim, 0xBA5E);
    auto queries = make_vectors(nq, dim, 0xC0DE);

    HnswConfig cfg;
    cfg.dim = static_cast<std::uint16_t>(dim);
    cfg.metric = HnswMetric::kDot;
    HnswIndex idx(cfg);
    for (std::size_t i = 0; i < n; ++i) {
        idx.insert(i, std::span<const float>(base.data() + i * dim, dim));
    }

    std::size_t hit = 0;
    for (std::size_t qi = 0; qi < nq; ++qi) {
        const float* q = queries.data() + qi * dim;
        auto truth = brute_topk(base, n, dim, q, k);
        auto got = idx.search(std::span<const float>(q, dim), k, ef);
        for (const auto& h : got) {
            if (std::find(truth.begin(), truth.end(), h.ord) != truth.end()) {
                ++hit;
            }
        }
    }
    return static_cast<double>(hit) / static_cast<double>(nq * k);
}

// P3c：落盘 int8 量化对召回的影响。brute-force f32 余弦 top-k 为真值，
// 对比「dequant-int8 库（模拟落盘 int8 读回）vs f32 query」的 top-k。
// 隔离量化误差对召回的影响（与 HNSW 近似性无关）。复用 vec::int8 的
// per-vector 对称量化（= 落盘码字的同一方案）。
double measure_quant_recall(std::size_t n, std::size_t dim,
                            std::size_t nq, std::size_t k) {
    auto base = make_vectors(n, dim, 0xBA5E);
    auto queries = make_vectors(nq, dim, 0xC0DE);

    std::vector<float> baseq(n * dim);  // dequant-int8 副本
    for (std::size_t i = 0; i < n; ++i) {
        auto qv = bitcask::vec::int8::quantize(base.data() + i * dim, dim);
        const float s = qv.scale / 127.0f;
        for (std::size_t d = 0; d < dim; ++d) {
            baseq[i * dim + d] = static_cast<float>(qv.codes[d]) * s;
        }
    }

    std::size_t hit = 0;
    for (std::size_t qi = 0; qi < nq; ++qi) {
        const float* q = queries.data() + qi * dim;
        auto truth = brute_topk(base, n, dim, q, k);
        auto got   = brute_topk(baseq, n, dim, q, k);
        for (auto id : got) {
            if (std::find(truth.begin(), truth.end(), id) != truth.end()) ++hit;
        }
    }
    return static_cast<double>(hit) / static_cast<double>(nq * k);
}

// 聚簇向量：nc 个随机单位中心，每点 = normalize(center + 噪声)。均匀随机高维
// 向量近乎正交、无有意义最近邻（HNSW 召回退化为噪声）；真实 embedding 有聚簇
// 结构，这里用聚簇合成逼近，让 top-k 有定义、召回可解释。
// 中心由 seed_centers 决定（base 与 queries 传同一个 → 同一聚簇空间）；
// 点由 seed_points 决定。spread 是「簇内扰动总范数」(已除 sqrt(dim)，避免高维下
// per-component 噪声 ×sqrt(dim) 淹没单位中心)。spread < 中心间距(~1.4) 才有簇结构。
std::vector<float> make_clustered(std::size_t n, std::size_t dim, std::size_t nc,
                                  float spread, std::uint64_t seed_centers,
                                  std::uint64_t seed_points) {
    auto unit = [dim](std::mt19937_64& rng, float* v) {
        std::normal_distribution<float> g(0.0f, 1.0f);
        double sq = 0.0;
        for (std::size_t d = 0; d < dim; ++d) { v[d] = g(rng); sq += double(v[d]) * v[d]; }
        const auto inv = static_cast<float>(1.0 / std::sqrt(sq));
        for (std::size_t d = 0; d < dim; ++d) v[d] *= inv;
    };
    std::mt19937_64 crng(seed_centers);
    std::vector<float> centers(nc * dim);
    for (std::size_t c = 0; c < nc; ++c) unit(crng, centers.data() + c * dim);

    const float sigma = spread / static_cast<float>(std::sqrt(double(dim)));
    std::mt19937_64 prng(seed_points);
    std::normal_distribution<float> g(0.0f, 1.0f);
    std::vector<float> out(n * dim);
    for (std::size_t i = 0; i < n; ++i) {
        const float* ctr = centers.data() + (i % nc) * dim;
        float* v = out.data() + i * dim;
        double sq = 0.0;
        for (std::size_t d = 0; d < dim; ++d) {
            v[d] = ctr[d] + sigma * g(prng);
            sq += double(v[d]) * v[d];
        }
        const auto inv = static_cast<float>(1.0 / std::sqrt(sq));
        for (std::size_t d = 0; d < dim; ++d) v[d] *= inv;
    }
    return out;
}

// int8-only 内存模式建模：在 build_db 上建图+搜索，真值始终用 f32 truth_db 的
// brute-force top-k。build_db=base → 现行 f32 精排模式召回；build_db=dequant-int8
// → int8-only 召回（所有数据都是 int8 精度，连「f32 精排」也只有 int8 精度）。
double hnsw_recall_vs_truth(const std::vector<float>& build_db,
                            const std::vector<float>& truth_db,
                            const std::vector<float>& queries,
                            std::size_t n, std::size_t dim,
                            std::size_t nq, std::size_t k, std::size_t ef) {
    HnswConfig cfg;
    cfg.dim = static_cast<std::uint16_t>(dim);
    cfg.metric = HnswMetric::kDot;
    HnswIndex idx(cfg);
    for (std::size_t i = 0; i < n; ++i) {
        idx.insert(i, std::span<const float>(build_db.data() + i * dim, dim));
    }
    std::size_t hit = 0;
    for (std::size_t qi = 0; qi < nq; ++qi) {
        const float* q = queries.data() + qi * dim;
        auto truth = brute_topk(truth_db, n, dim, q, k);
        auto got = idx.search(std::span<const float>(q, dim), k, ef);
        for (const auto& h : got) {
            if (std::find(truth.begin(), truth.end(), h.ord) != truth.end()) ++hit;
        }
    }
    return static_cast<double>(hit) / static_cast<double>(nq * k);
}

}  // namespace

// int8-only 内存模式实测：省多少内存 + 召回掉多少。
// 内存账是按 NodeChunk 字段精确推算（向量存储部分；邻接表两模式相同，不计入差值）。
TEST(VectorQuant, Int8OnlyMemoryAndRecall) {
    const std::size_t n = 3000, dim = 2560, nq = 40, k = 10, ef = 64, nc = 50;
    // 同一簇空间（中心 seed 相同）；base/queries 点不同（point seed 不同）。
    // spread=0.5：簇内总范数 0.5 < 中心间距 ~1.4 → 簇可分、top-k 有定义。
    auto base    = make_clustered(n,  dim, nc, 0.5f, /*centers*/0xCE57, /*points*/0xBA5E);
    auto queries = make_clustered(nq, dim, nc, 0.5f, /*centers*/0xCE57, /*points*/0xC0DE);
    std::vector<float> baseq(n * dim);  // dequant-int8 副本 = int8-only 存储
    for (std::size_t i = 0; i < n; ++i) {
        auto qv = bitcask::vec::int8::quantize(base.data() + i * dim, dim);
        const float s = qv.scale / 127.0f;
        for (std::size_t d = 0; d < dim; ++d) {
            baseq[i * dim + d] = static_cast<float>(qv.codes[d]) * s;
        }
    }
    const double r_f32  = hnsw_recall_vs_truth(base,  base, queries, n, dim, nq, k, ef);
    const double r_int8 = hnsw_recall_vs_truth(baseq, base, queries, n, dim, nq, k, ef);

    // 向量存储/向量字节：现行 dot 模式 = f32(4d) + int8(d) + scale(4) + sum(4)；
    // int8-only = int8(d) + scale(4) + sum(4)（丢掉常驻 f32 vecs）。
    const double cur = 5.0 * dim + 8.0;
    const double i8o = 1.0 * dim + 8.0;
    std::printf("[int8-only] recall@10 ef64: f32-rerank=%.4f  int8-only=%.4f  (Δ=%.4f)\n",
                r_f32, r_int8, r_f32 - r_int8);
    std::printf("[int8-only] vec mem/vector (dim=%zu): cur(f32+int8)=%.0fB  int8-only=%.0fB"
                "  → %.2fx, 省 %.1f%%\n",
                dim, cur, i8o, cur / i8o, 100.0 * (cur - i8o) / cur);
    std::printf("[int8-only] 1M 向量(仅向量存储): %.2f GB → %.2f GB\n",
                cur * 1e6 / 1e9, i8o * 1e6 / 1e9);
    RecordProperty("recall_f32", std::to_string(r_f32));
    RecordProperty("recall_int8only", std::to_string(r_int8));
    EXPECT_GT(r_int8, 0.90) << "int8-only recall@10 = " << r_int8;  // 实测 0.9675
}

// P5a:真实 inmem_int8 模式(非模拟)——用 cfg.inmem_int8 建图 + 查询,
// 召回须接近模拟预期;并验证 BCVS save/load round-trip 后结果一致。
TEST(VectorQuant, Int8OnlyRealModeRecallAndRoundtrip) {
    const std::size_t n = 3000, dim = 768, nq = 40, k = 10, ef = 64, nc = 50;
    auto base    = make_clustered(n,  dim, nc, 0.5f, 0xCE57, 0xBA5E);
    auto queries = make_clustered(nq, dim, nc, 0.5f, 0xCE57, 0xC0DE);

    auto build = [&](bool inmem_int8) {
        HnswConfig cfg;
        cfg.dim = static_cast<std::uint16_t>(dim);
        cfg.metric = HnswMetric::kDot;
        cfg.inmem_int8 = inmem_int8;
        auto idx = std::make_unique<HnswIndex>(cfg);
        for (std::size_t i = 0; i < n; ++i) {
            idx->insert(i, std::span<const float>(base.data() + i * dim, dim));
        }
        return idx;
    };
    auto recall_of = [&](HnswIndex& idx) {
        std::size_t hit = 0;
        for (std::size_t qi = 0; qi < nq; ++qi) {
            const float* q = queries.data() + qi * dim;
            auto truth = brute_topk(base, n, dim, q, k);
            auto got = idx.search(std::span<const float>(q, dim), k, ef);
            for (const auto& h : got) {
                if (std::find(truth.begin(), truth.end(), h.ord) != truth.end()) {
                    ++hit;
                }
            }
        }
        return static_cast<double>(hit) / static_cast<double>(nq * k);
    };

    auto f32  = build(false);
    auto i8o  = build(true);
    const double r_f32 = recall_of(*f32);
    const double r_i8o = recall_of(*i8o);
    std::printf("[int8-only real] recall@10 ef64: f32=%.4f  inmem_int8=%.4f\n",
                r_f32, r_i8o);
    RecordProperty("recall_inmem_int8_real", std::to_string(r_i8o));
    // 真实 int8-only 还量化 query(模拟测试未含),召回略低于 0.9675;红线 0.85。
    EXPECT_GT(r_i8o, 0.85) << "real inmem_int8 recall@10 = " << r_i8o;

    // BCVS round-trip:save int8-only 图 → load 进新的 int8-only 图 → 结果一致。
    const auto path =
        (std::filesystem::temp_directory_path() / "bitcask_i8o_roundtrip.bcvs")
            .string();
    ASSERT_TRUE(i8o->save(path));
    HnswConfig cfg;
    cfg.dim = static_cast<std::uint16_t>(dim);
    cfg.metric = HnswMetric::kDot;
    cfg.inmem_int8 = true;
    HnswIndex reloaded(cfg);
    ASSERT_TRUE(reloaded.load(path));
    EXPECT_EQ(reloaded.size(), i8o->size());
    const double r_reload = recall_of(reloaded);
    EXPECT_NEAR(r_reload, r_i8o, 0.02)
        << "reload recall " << r_reload << " vs in-mem " << r_i8o;
    std::filesystem::remove(path);
    std::filesystem::remove(path + ".qc8");  // int8 码字旁车（S14-8）
}

// P5c：召回 gate（部署维度 dim=2560，与 qwen3-embedding 同维）。真实
// inmem_int8 模式（含 query 量化，区别于模拟版的 f32 query × dequant 库），
// 是定 opt-in 默认前的回归红线。
// 诚实边界：合成簇 ≠ 真实 qwen3 语料——本环境无 embedding 端点，用合成
// 数据作代理；真实语料召回须在部署侧（qwen3 endpoint）复测后才定推荐默认。
TEST(VectorQuant, Int8OnlyRecallGate_Dim2560) {
    const std::size_t n = 2000, dim = 2560, nq = 40, k = 10, ef = 64, nc = 50;
    auto base    = make_clustered(n,  dim, nc, 0.5f, 0xCE57, 0xBA5E);
    auto queries = make_clustered(nq, dim, nc, 0.5f, 0xCE57, 0xC0DE);

    HnswConfig cfg;
    cfg.dim = static_cast<std::uint16_t>(dim);
    cfg.metric = HnswMetric::kDot;
    cfg.inmem_int8 = true;
    HnswIndex idx(cfg);
    for (std::size_t i = 0; i < n; ++i) {
        idx.insert(i, std::span<const float>(base.data() + i * dim, dim));
    }
    std::size_t hit = 0;
    for (std::size_t qi = 0; qi < nq; ++qi) {
        const float* q = queries.data() + qi * dim;
        auto truth = brute_topk(base, n, dim, q, k);
        auto got = idx.search(std::span<const float>(q, dim), k, ef);
        for (const auto& h : got) {
            if (std::find(truth.begin(), truth.end(), h.ord) != truth.end()) {
                ++hit;
            }
        }
    }
    const double r = static_cast<double>(hit) / static_cast<double>(nq * k);
    std::printf("[P5c gate] inmem_int8 real recall@10 ef64 (dim=2560, n=%zu) "
                "= %.4f\n", n, r);
    RecordProperty("recall_inmem_int8_dim2560", std::to_string(r));
    // 红线:真实 int8-only(含 query 量化)recall@10 ≥ 0.90。低于此说明实现
    // 回归或量化误差超预期,须查。合成簇实测见上方打印。
    EXPECT_GE(r, 0.90) << "inmem_int8 recall@10 (dim=2560) = " << r;
}

// P3c 召回测量（dim=2560，与部署 qwen3-embedding 同维）。阈值是回归红线，
// 设在实测值之下；实测数 + 决策见 doc/vector-ondisk-quant-design-zh.md §6。
TEST(VectorQuant, OnDiskInt8RecallAt10) {
    const double r = measure_quant_recall(2000, 2560, 30, 10);
    RecordProperty("recall_int8_at10", std::to_string(r));
    std::printf("[P3c] on-disk int8 recall@10 (dim=2560, n=2000) = %.4f\n", r);
    EXPECT_GE(r, 0.95) << "int8 recall@10 = " << r;
}

TEST(VectorQuant, OnDiskInt8RecallAt100) {
    const double r = measure_quant_recall(2000, 2560, 30, 100);
    RecordProperty("recall_int8_at100", std::to_string(r));
    std::printf("[P3c] on-disk int8 recall@100 (dim=2560, n=2000) = %.4f\n", r);
    EXPECT_GE(r, 0.95) << "int8 recall@100 = " << r;
}

// 红线:10k 库 recall@10。
TEST(Hnsw, RecallAt10_Ef64) {
    const double r = measure_recall(10000, 32, 50, 10, 64);
    RecordProperty("recall", std::to_string(r));
    EXPECT_GE(r, 0.95) << "recall@10 ef=64 = " << r;
}

TEST(Hnsw, RecallAt10_Ef256) {
    const double r = measure_recall(10000, 32, 50, 10, 256);
    EXPECT_GE(r, 0.99) << "recall@10 ef=256 = " << r;
}

// 高维一档(384,真实 embedding 维度;库小控时长)。
// 标定说明:纯随机高斯在 d=384 是距离集中下的 ANN 最坏形态——实测
// 本实现 M=16 时 ef:64/128/256/512 → 0.824/0.960/0.996/1.000(干净
// 收敛,实现健康);0.95@ef64 红线只对低维/真实流形数据成立。
// 本档按 ef=128/256 标定,留安全边际。
TEST(Hnsw, RecallAt10_Dim384) {
    EXPECT_GE(measure_recall(2000, 384, 25, 10, 128), 0.93);
    EXPECT_GE(measure_recall(2000, 384, 25, 10, 256), 0.98);
}

// 精确性兜底:k=1 自查询(库内向量查自己必须命中自己)。
TEST(Hnsw, SelfQueryTop1) {
    const std::size_t n = 1000, dim = 16;
    auto base = make_vectors(n, dim, 0x5E1F);
    HnswConfig cfg;
    cfg.dim = dim;
    HnswIndex idx(cfg);
    for (std::size_t i = 0; i < n; ++i) {
        idx.insert(i, std::span<const float>(base.data() + i * dim, dim));
    }
    std::size_t ok = 0;
    for (std::size_t i = 0; i < n; i += 37) {
        auto got = idx.search(
            std::span<const float>(base.data() + i * dim, dim), 1, 64);
        ASSERT_EQ(got.size(), 1u);
        if (got[0].ord == i) ++ok;
        EXPECT_FLOAT_EQ(got[0].score, 1.0f);  // 归一化向量自内积 = 1
    }
    EXPECT_GE(ok * 37, n - 37);  // 允许极少数并列向量擦边
}

// S45:ord 不再要求单调、图本身不判重——乱序到达的向量必须全部入图(旧
// 单调水位门会静默丢掉 ord 3)。幂等由向量插件的 key+LSN 裁决承担。
TEST(Hnsw, OutOfOrderInsertsAreAllKept) {
    HnswConfig cfg;
    cfg.dim = 4;
    HnswIndex idx(cfg);
    const float a[4] = {1, 0, 0, 0};
    const float b[4] = {0, 1, 0, 0};
    idx.insert(5, a);
    idx.insert(3, b);
    EXPECT_EQ(idx.size(), 2u);
    EXPECT_EQ(idx.max_inserted_ord(), 5u);
    auto got = idx.search(std::span<const float>(b, 4), 1, 16);
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].ord, 3u);
}

// live 过滤:结果侧滤死,死节点仍可作路标。
TEST(Hnsw, LiveFilterExcludesDead) {
    const std::size_t n = 500, dim = 8;
    auto base = make_vectors(n, dim, 0xDEAD);
    HnswConfig cfg;
    cfg.dim = dim;
    HnswIndex idx(cfg);
    for (std::size_t i = 0; i < n; ++i) {
        idx.insert(i, std::span<const float>(base.data() + i * dim, dim));
    }
    std::function<bool(std::uint64_t)> live = [](std::uint64_t ord) {
        return ord % 2 == 0;  // 奇数全死
    };
    for (std::size_t qi = 0; qi < n; qi += 61) {
        auto got = idx.search(
            std::span<const float>(base.data() + qi * dim, dim), 10, 128,
            &live);
        for (const auto& h : got) EXPECT_EQ(h.ord % 2, 0u);
        EXPECT_GT(got.size(), 0u);
    }
}

// 空图/k=0 边界。
TEST(Hnsw, EmptyAndZeroK) {
    HnswConfig cfg;
    cfg.dim = 4;
    HnswIndex idx(cfg);
    const float q[4] = {1, 0, 0, 0};
    EXPECT_TRUE(idx.search(std::span<const float>(q, 4), 5, 16).empty());
    idx.insert(0, q);
    EXPECT_TRUE(idx.search(std::span<const float>(q, 4), 0, 16).empty());
}

// V3.3 并发协议验收:1 写者顺序插入 + 4 读者并发搜索(TSan 主战场)。
// 断言:读者全程无越界 ord(可达节点必已发布)、写完后召回抽查 ≥0.9。
TEST(Hnsw, ConcurrentReadersWithSingleWriter) {
    // TSan 下缩规模不缩协议:happens-before 验证与节点数无关,
    // 但自旋锁 × TSan 插桩是乘法减速(实测 20k 档 ~110s)。
    // MSVC Debug（调试堆 + 迭代器检查）与 TSan 一样是乘法减速
    // （实测 20k 档 ~400s，ctest 300s 超时），同档缩规模。
#if BITCASK_TSAN_ENABLED || defined(_DEBUG)   // S37-4：见 detail/cpu_features.hpp
    const std::size_t n = 5000;
#else
    const std::size_t n = 20000;
#endif
    const std::size_t dim = 16;
    auto base = make_vectors(n, dim, 0xC0FFEE);
    HnswConfig cfg;
    cfg.dim = static_cast<std::uint16_t>(dim);
    HnswIndex idx(cfg);

    std::atomic<bool> done{false};
    std::atomic<bool> bound_violated{false};
    std::atomic<std::uint64_t> reader_queries{0};

    std::vector<std::thread> readers;
    readers.reserve(4);
    for (int t = 0; t < 4; ++t) {
        readers.emplace_back([&, t]() {
            std::mt19937_64 rng(0xFEED0000ULL + static_cast<unsigned>(t));
            while (!done.load(std::memory_order_acquire)) {
                const std::size_t qi = rng() % n;
                auto got = idx.search(
                    std::span<const float>(base.data() + qi * dim, dim), 10,
                    64);
                // 任何返回 ord 必 < 搜索之后的已发布数(本测试 ord == 插入序)。
                const std::uint64_t bound = idx.size();
                for (const auto& h : got) {
                    if (h.ord >= bound) {
                        bound_violated.store(true, std::memory_order_relaxed);
                    }
                }
                reader_queries.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }

    for (std::size_t i = 0; i < n; ++i) {
        idx.insert(i, std::span<const float>(base.data() + i * dim, dim));
    }
    done.store(true, std::memory_order_release);
    for (auto& th : readers) th.join();

    EXPECT_FALSE(bound_violated.load());
    EXPECT_GT(reader_queries.load(), 0u);
    EXPECT_EQ(idx.size(), n);

    // 写完后的召回抽查(brute 对拍,阈值 0.9 留并发余量;16d 实测远高)。
    auto queries = make_vectors(30, dim, 0xD1CE);
    std::size_t hit = 0;
    for (std::size_t qi = 0; qi < 30; ++qi) {
        const float* q = queries.data() + qi * dim;
        auto truth = brute_topk(base, n, dim, q, 10);
        auto got = idx.search(std::span<const float>(q, dim), 10, 64);
        for (const auto& h : got) {
            if (std::find(truth.begin(), truth.end(), h.ord) != truth.end()) {
                ++hit;
            }
        }
    }
    const double recall = static_cast<double>(hit) / (30.0 * 10.0);
    RecordProperty("recall", std::to_string(recall));
    EXPECT_GE(recall, 0.9) << "post-concurrency recall = " << recall;
}

// L2 度量基本语义。
TEST(Hnsw, L2MetricBasic) {
    HnswConfig cfg;
    cfg.dim = 2;
    cfg.metric = HnswMetric::kL2;
    HnswIndex idx(cfg);
    const float pts[3][2] = {{0, 0}, {1, 0}, {5, 5}};
    for (std::uint64_t i = 0; i < 3; ++i) idx.insert(i, pts[i]);
    const float q[2] = {0.9f, 0.1f};
    auto got = idx.search(std::span<const float>(q, 2), 3, 16);
    ASSERT_EQ(got.size(), 3u);
    EXPECT_EQ(got[0].ord, 1u);  // 最近 (1,0)
    EXPECT_EQ(got[2].ord, 2u);  // 最远 (5,5)
}

// S7-6：int8 路径 f32 精排距离批算的并行护栏（found.size() ≥
// kRerankParallelThreshold=512 触发 tbb::parallel_for）。
// 触发条件：kDot + dim≥64 + 有 VNNI（int8_dot_ 非空）+ ef≥512。无 VNNI 的机器
// 走纯 f32 路径（不触发并行），本测试仍作为正确性护栏通过。
// 断言：① 自匹配向量（query=base[42]，f32 内积=1.0 为最大）稳居 top-1
// ② 分数严格降序 ③ 连跑两次 (ord,score) 序列逐字节一致——并行批算不破坏
// 确定性（各 task 写互异 found[i].first，partial_sort 仍串行 → 与串行同果）。
TEST(Hnsw, Int8RerankParallelPathDeterministic) {
    const std::size_t n = 2000, dim = 128, k = 10, ef = 600;  // ef>512 → 并行精排
    auto base = make_vectors(n, dim, 0xBA5E);

    HnswConfig cfg;
    cfg.dim = static_cast<std::uint16_t>(dim);
    cfg.metric = HnswMetric::kDot;  // 默认 f32+int8（非 inmem_int8 → 走 f32 精排）
    HnswIndex idx(cfg);
    for (std::size_t i = 0; i < n; ++i) {
        idx.insert(i, std::span<const float>(base.data() + i * dim, dim));
    }

    const float* q = base.data() + 42 * dim;  // 自匹配：ord 42 内积=1.0
    auto r1 = idx.search(std::span<const float>(q, dim), k, ef);
    ASSERT_EQ(r1.size(), k);
    EXPECT_EQ(r1[0].ord, 42u) << "自匹配向量应为 top-1";
    for (std::size_t i = 1; i < r1.size(); ++i) {
        EXPECT_GE(r1[i - 1].score, r1[i].score) << "结果未按分数降序";
    }

    // 确定性：再跑一次，(ord, score) 逐项一致。
    auto r2 = idx.search(std::span<const float>(q, dim), k, ef);
    ASSERT_EQ(r2.size(), r1.size());
    for (std::size_t i = 0; i < r1.size(); ++i) {
        EXPECT_EQ(r1[i].ord, r2[i].ord);
        EXPECT_FLOAT_EQ(r1[i].score, r2[i].score);
    }
}

// ── S14-2：.vec 增量追加 ─────────────────────────────────────────────────

// 追加轮回：首次 save 全量重写（v1）；再插入后二次 save 走追加（inode 不变、
// 尺寸精确增长、header 升 v2）；reload 语义与全量重写等价（逐样本 self-top1）。
// 另验前缀契约：旧代 ckpt + 被追加过的 .vec（header.count > ckpt.n）可装载
// （.prev 回退等价场景）；.vec 截短到前缀不足则拒载（退 fold 重建的安全门）。
TEST(HnswVecAppend, AppendRoundTripPrefixContract) {
    namespace fs = std::filesystem;
    const std::size_t dim = 8;
    HnswConfig cfg;
    cfg.dim = static_cast<std::uint16_t>(dim);
    cfg.metric = HnswMetric::kDot;

    auto vec_i = [&](std::size_t i) {
        // 按 i 播种的随机单位向量——方向充分分散（确定性伪随机；线性构造的
        // 向量族会近平行，int8 量化相位分不开 self 与近邻）。
        std::mt19937 rng(static_cast<std::uint32_t>(i * 2654435761u + 7));
        std::normal_distribution<float> nd(0.0f, 1.0f);
        std::vector<float> v(dim);
        double sq = 0;
        for (std::size_t j = 0; j < dim; ++j) {
            v[j] = nd(rng);
            sq += static_cast<double>(v[j]) * v[j];
        }
        const float inv = 1.0f / static_cast<float>(std::sqrt(sq));
        for (auto& x : v) x *= inv;  // 归一化 → kDot 下 self 即最近邻
        return v;
    };

    HnswIndex idx(cfg);
    for (std::size_t i = 0; i < 100; ++i) {
        auto v = vec_i(i);
        idx.insert(i, std::span<const float>(v.data(), dim));
    }
    const auto base =
        (fs::temp_directory_path() / "bitcask_vec_append_test.bcvs").string();
    const std::string vec_path = base + ".vec";
    ASSERT_TRUE(idx.save(base));  // 全量重写世代（v1）

    // S37-2：身份 + 大小改用可移植 helper（原 struct stat / st_ino / st_size）。
    const auto id1 = bitcask::test::identity_of(vec_path);
    const auto sz1 = bitcask::test::file_size_of(vec_path);
    ASSERT_TRUE(id1.has_value());
    ASSERT_TRUE(sz1.has_value());
    // 留存旧代 ckpt（模拟 .prev）供前缀契约验证。
    const std::string old_ckpt = base + ".gen1";
    fs::copy_file(base, old_ckpt, fs::copy_options::overwrite_existing);

    for (std::size_t i = 100; i < 150; ++i) {
        auto v = vec_i(i);
        idx.insert(i, std::span<const float>(v.data(), dim));
    }
    ASSERT_TRUE(idx.save(base));  // 应走追加

    const auto id2 = bitcask::test::identity_of(vec_path);
    const auto sz2 = bitcask::test::file_size_of(vec_path);
    ASSERT_TRUE(id2.has_value());
    ASSERT_TRUE(sz2.has_value());
    if constexpr (bitcask::test::kPayloadAppendsInPlace) {
        EXPECT_EQ(*id1, *id2) << "二次 save 应追加（无 tmp+rename）";
        EXPECT_EQ(static_cast<std::size_t>(*sz2 - *sz1),
                  50 * dim * sizeof(float))
            << "尺寸应精确增长 50 个向量";
    } else {  // S89-9：OpenBSD 恒全量重写
        EXPECT_NE(*id1, *id2) << "OpenBSD 上二次 save 应 tmp+rename 换新文件";
    }
    {
        std::FILE* f = std::fopen(vec_path.c_str(), "rb");
        ASSERT_NE(f, nullptr);
        std::uint8_t h[8];
        ASSERT_EQ(std::fread(h, 1, 8, f), 8u);
        std::fclose(f);
        std::uint32_t ver;
        std::memcpy(&ver, h + 4, 4);
        if constexpr (bitcask::test::kPayloadAppendsInPlace) {
            EXPECT_EQ(ver, 2u) << "追加后 header 应升 v2";
        } else {  // S89-9：OpenBSD 恒全量重写，写的是全量格式的 v1 头
            EXPECT_EQ(ver, 1u) << "OpenBSD 上全量重写应写 v1 头";
        }
    }

    // reload 与全量语义等价。
    {
        HnswIndex r(cfg);
        ASSERT_TRUE(r.load(base));
        EXPECT_EQ(r.size(), 150u);
        for (std::size_t i : {0u, 99u, 100u, 149u}) {
            auto q = vec_i(i);
            auto hits = r.search(std::span<const float>(q.data(), dim), 1, 64);
            ASSERT_FALSE(hits.empty());
            EXPECT_EQ(hits[0].ord, i) << "向量 " << i << " 追加后内容错位";
        }
    }

    // 前缀契约：旧代 ckpt（n=100）+ 追加过的 .vec（count=150）→ 可装载。
    {
        fs::copy_file(old_ckpt, base, fs::copy_options::overwrite_existing);
        HnswIndex r(cfg);
        ASSERT_TRUE(r.load(base)) << ".prev 回退等价场景应可装载";
        EXPECT_EQ(r.size(), 100u);
        auto q = vec_i(42);
        auto hits = r.search(std::span<const float>(q.data(), dim), 1, 64);
        ASSERT_FALSE(hits.empty());
        EXPECT_EQ(hits[0].ord, 42u);
    }

    // 安全门：.vec 截短到前缀不足（新代 ckpt 要 150，只留 120 个向量的字节）
    // → 拒载（调用方回退 fold 重建）。
    {
        // 恢复新代 ckpt：base 现在是旧代——用 idx 重存一次新代
        // （.vec 身份未变，追加路径 no-op）。
        ASSERT_TRUE(idx.save(base));
        const auto szv = bitcask::test::file_size_of(vec_path);
        ASSERT_TRUE(szv.has_value());
        const auto cut =
            *szv - static_cast<std::uintmax_t>(30 * dim * sizeof(float));
        std::error_code trunc_ec;
        fs::resize_file(vec_path, cut, trunc_ec);  // S37-2：原 ::truncate
        ASSERT_FALSE(trunc_ec);
        HnswIndex r(cfg);
        EXPECT_FALSE(r.load(base)) << "前缀不足必须拒载";
    }

    fs::remove(base);
    fs::remove(old_ckpt);
    fs::remove(vec_path);
    fs::remove(base + ".qc8");  // int8 码字旁车（S14-8）
}

// ── S14-8：int8 码字外置（search.qc8）─────────────────────────────────────

// inmem_int8（无 .vec，码字即全部向量数据）下验证：v3 双文件轮回、二次 save
// 追加（inode 不变、尺寸精确增长）、payload 代号守卫——模拟「rebuild 全量
// 重写 payload 后 .prev 回退」：旧代 ckpt 配新代 qc8（node id 已重映射且
// count 满足前缀长度检查），没有 gen 配对会被错误接受，有则拒载。
TEST(HnswQc8Append, AppendGenGuardRoundTrip) {
    namespace fs = std::filesystem;
    const std::size_t dim = 32;
    HnswConfig cfg;
    cfg.dim = static_cast<std::uint16_t>(dim);
    cfg.metric = HnswMetric::kDot;
    cfg.inmem_int8 = true;

    auto vec_i = [&](std::size_t i, std::uint32_t salt) {
        std::mt19937 rng(static_cast<std::uint32_t>(i) * 2654435761u + salt);
        std::normal_distribution<float> nd(0.0f, 1.0f);
        std::vector<float> v(dim);
        double sq = 0;
        for (auto& x : v) { x = nd(rng); sq += static_cast<double>(x) * x; }
        const float inv = 1.0f / static_cast<float>(std::sqrt(sq));
        for (auto& x : v) x *= inv;
        return v;
    };

    HnswIndex idx(cfg);
    for (std::size_t i = 0; i < 100; ++i) {
        auto v = vec_i(i, 7);
        idx.insert(i, std::span<const float>(v.data(), dim));
    }
    const auto base =
        (fs::temp_directory_path() / "bitcask_qc8_append_test.bcvs").string();
    const std::string qc_path = base + ".qc8";
    ASSERT_TRUE(idx.save(base));  // 首存：qc8 全量（收养 inode）
    ASSERT_TRUE(fs::exists(qc_path));
    // 留存旧代 ckpt 字节（gen A）。
    const std::string old_ckpt = base + ".genA";
    fs::copy_file(base, old_ckpt, fs::copy_options::overwrite_existing);
    const auto qid1 = bitcask::test::identity_of(qc_path);
    const auto qsz1 = bitcask::test::file_size_of(qc_path);
    ASSERT_TRUE(qid1.has_value());
    ASSERT_TRUE(qsz1.has_value());

    for (std::size_t i = 100; i < 150; ++i) {
        auto v = vec_i(i, 7);
        idx.insert(i, std::span<const float>(v.data(), dim));
    }
    ASSERT_TRUE(idx.save(base));  // 二存：qc8 应追加
    const auto qid2 = bitcask::test::identity_of(qc_path);
    const auto qsz2 = bitcask::test::file_size_of(qc_path);
    ASSERT_TRUE(qid2.has_value());
    ASSERT_TRUE(qsz2.has_value());
    if constexpr (bitcask::test::kPayloadAppendsInPlace) {
        EXPECT_EQ(*qid1, *qid2) << "二次 save 应追加 qc8 而非重写";
    } else {  // S89-9：OpenBSD 恒全量重写
        EXPECT_NE(*qid1, *qid2) << "OpenBSD 上二次 save 应 tmp+rename 换新 qc8";
    }
    // qc8 全量重写与追加的布局相同（头 + n × stride），两种路径尺寸增量都精确。
    EXPECT_EQ(static_cast<std::size_t>(*qsz2 - *qsz1),
              50 * (dim + 8)) << "尺寸应精确增长 50 条码字记录";

    // 轮回：v3 段 + qc8 载入，int8 检索语义完好。
    {
        HnswIndex r(cfg);
        ASSERT_TRUE(r.load(base));
        EXPECT_EQ(r.size(), 150u);
        for (std::size_t i : {0u, 99u, 100u, 149u}) {
            auto q = vec_i(i, 7);
            auto hits = r.search(std::span<const float>(q.data(), dim), 1, 64);
            ASSERT_FALSE(hits.empty());
            EXPECT_EQ(hits[0].ord, i) << "码字 " << i << " 外置后内容错位";
        }
    }

    // gen 守卫：另一个索引对象（模拟 rebuild——id 重映射、数据不同、
    // count(200) ≥ 旧代 n(150) 使前缀长度检查通过）全量重写 payload，
    // 然后把旧代 ckpt 恢复回来 → load 必须拒载（gen 不匹配）。
    {
        HnswIndex other(cfg);
        for (std::size_t i = 0; i < 200; ++i) {
            auto v = vec_i(i, 99);  // 不同数据
            other.insert(i, std::span<const float>(v.data(), dim));
        }
        ASSERT_TRUE(other.save(base));  // 新 gen 全量重写 qc8 + 新 ckpt
        fs::copy_file(old_ckpt, base, fs::copy_options::overwrite_existing);
        HnswIndex r2(cfg);
        EXPECT_FALSE(r2.load(base))
            << "旧代 ckpt 配重建后的 qc8 必须被 gen 守卫拒载";
    }

    fs::remove(base);
    fs::remove(old_ckpt);
    fs::remove(qc_path);
}

// S32-M2:qc8 mmap 化后的 boundary chunk 热插入——load 后 chunk 无堆
// qcodes(容量 0,码字在 mmap),继续 insert 走懒分配;新旧节点检索、
// 追加保存(mmap 段 + chunk 段聚合)、重载全链等价。
TEST(HnswQc8Append, MmapLoadHotInsertAppendReload) {
    namespace fs = std::filesystem;
    const std::size_t dim = 32;
    HnswConfig cfg;
    cfg.dim = static_cast<std::uint16_t>(dim);
    cfg.metric = HnswMetric::kDot;
    cfg.inmem_int8 = true;  // 无 VNNI 机器上强制 needs_qcodes(标量回退)

    auto vec_i = [&](std::size_t i) {
        std::mt19937 rng(static_cast<std::uint32_t>(i) * 2654435761u + 13);
        std::normal_distribution<float> nd(0.0f, 1.0f);
        std::vector<float> v(dim);
        double sq = 0;
        for (auto& x : v) { x = nd(rng); sq += static_cast<double>(x) * x; }
        const float inv = 1.0f / static_cast<float>(std::sqrt(sq));
        for (auto& x : v) x *= inv;
        return v;
    };
    const auto base =
        (fs::temp_directory_path() / "bitcask_qc8_mmap_hot.bcvs").string();

    // 建 120 条 → save → 新对象 load(qc8 走 mmap,chunk 无堆码字)。
    {
        HnswIndex idx(cfg);
        for (std::size_t i = 0; i < 120; ++i) {
            auto v = vec_i(i);
            idx.insert(i, std::span<const float>(v.data(), dim));
        }
        ASSERT_TRUE(idx.save(base));
    }
    HnswIndex r(cfg);
    ASSERT_TRUE(r.load(base));
    ASSERT_EQ(r.size(), 120u);

    // mmap 段检索等价(码字全在页缓存,不在堆)。
    for (std::size_t i : {0u, 63u, 119u}) {
        auto q = vec_i(i);
        auto hits = r.search(std::span<const float>(q.data(), dim), 1, 64);
        ASSERT_FALSE(hits.empty());
        EXPECT_EQ(hits[0].ord, i);
    }

    // 热插入 boundary chunk(懒分配堆 qcodes;已发布节点仍走 mmap)。
    for (std::size_t i = 120; i < 180; ++i) {
        auto v = vec_i(i);
        r.insert(i, std::span<const float>(v.data(), dim));
    }
    for (std::size_t i : {5u, 119u, 120u, 179u}) {  // 新旧混查
        auto q = vec_i(i);
        auto hits = r.search(std::span<const float>(q.data(), dim), 1, 64);
        ASSERT_FALSE(hits.empty());
        EXPECT_EQ(hits[0].ord, i) << "mmap/堆两段路由错位 @ " << i;
    }

    // 追加保存(源 = mmap 段之后的 chunk 段)→ 重载 → 全段等价。
    ASSERT_TRUE(r.save(base));
    HnswIndex r2(cfg);
    ASSERT_TRUE(r2.load(base));
    EXPECT_EQ(r2.size(), 180u);
    for (std::size_t i : {0u, 119u, 120u, 179u}) {
        auto q = vec_i(i);
        auto hits = r2.search(std::span<const float>(q.data(), dim), 1, 64);
        ASSERT_FALSE(hits.empty());
        EXPECT_EQ(hits[0].ord, i);
    }

    fs::remove(base);
    fs::remove(base + ".vec");
    fs::remove(base + ".qc8");
}

// S32-M2b:clone_live payload 外溢——活集数据不进 fresh 堆,直接流盘 +
// mmap attach;后续 save 收养文件身份走追加(inode 不变);重载等价。
// 两种模式各验一遍:int8-only(qc8 外溢)与 f32(vec 外溢,本机无 VNNI →
// needs_qcodes=false)。
// S29-11-②:int8 内核对拍——pick 出的 SIMD 内核(本机 AVX2/VNNI)与标量
// 参照在**整数域**精确一致(契约即此;全值域随机 + 奇数维尾部路径)。
// float 侧允许 ≤4 ULP:target 属性函数内编译器可做 FMA contraction,
// 缩放乘除的舍入路径与 baseline 标量不同(实测 1 ULP;top-k 排序不受
// 影响,由三引擎穷举对拍另行守护)。饱和防护的回归红线:vpmaddubsw
// 偏置法会在大值域静默饱和(错出整数域,远超 4 ULP),sign 技巧不会。
TEST(Int8Kernel, SimdMatchesScalarExactly) {
    namespace i8 = bitcask::vec::int8;
    i8::Int8DotFn kern = i8::pick_int8_dot_kernel();
    if (kern == nullptr) GTEST_SKIP() << "无 SIMD int8 内核（非 x86/无 AVX2）";
    std::mt19937_64 rng(0xC0DE);
    // 全值域（±127 极值优先——饱和最易触发处）+ 奇数维尾部。
    for (const std::size_t dim : {3u, 31u, 32u, 33u, 96u, 384u, 1000u, 2560u}) {
        for (int it = 0; it < 20; ++it) {
            std::vector<std::int8_t> a(dim), b(dim);
            std::int32_t sum_b = 0;
            for (std::size_t j = 0; j < dim; ++j) {
                // 1/4 概率取 ±127 极值,其余均匀。
                const int r = static_cast<int>(rng() % 4);
                a[j] = static_cast<std::int8_t>(
                    r == 0 ? (rng() % 2 ? 127 : -127)
                           : static_cast<int>(rng() % 255) - 127);
                b[j] = static_cast<std::int8_t>(
                    r == 1 ? (rng() % 2 ? 127 : -127)
                           : static_cast<int>(rng() % 255) - 127);
                sum_b += b[j];
            }
            const float ref = i8::dot_scalar_raw(a.data(), b.data(), sum_b,
                                                 0.5f, 0.25f, dim);
            const float got = kern(a.data(), b.data(), sum_b, 0.5f, 0.25f,
                                   dim);
            // ≤4 ULP 判定（float 逐位步进）。
            float lo = ref, hi = ref;
            for (int u = 0; u < 4; ++u) {
                lo = std::nextafterf(lo, -3.4e38f);
                hi = std::nextafterf(hi, 3.4e38f);
            }
            ASSERT_TRUE(got >= lo && got <= hi)
                << "SIMD 超出 4 ULP @ dim=" << dim << " iter=" << it
                << " ref=" << ref << " got=" << got;
        }
    }
}

// S89-6：ARM 的 SDOT 内核**不在缺省派发里**（没有 v8.2+ 真机验过之前不进），上面那条测不到它；
// 这里绕开派发直接调。整数域精确 + 缩放公式相同 ⇒ 与 scalar 逐位相同。没有 dotprod 的机器
// （如树莓派 4 的 Cortex-A72）SKIP——**这条在真机上绿过之前，dot_dotprod 不得进派发**。
#if BITCASK_AARCH64
TEST(Int8Kernel, ArmDotprodMatchesScalarExactly) {
    namespace i8 = bitcask::vec::int8;
    if (!bitcask::simd::have_dotprod()) GTEST_SKIP() << "本机没有 ARMv8.2 dotprod";
    std::mt19937_64 rng(0xD07);
    for (const std::size_t dim : {3u, 15u, 16u, 17u, 31u, 32u, 33u, 96u, 384u, 1000u, 2560u}) {
        for (int it = 0; it < 20; ++it) {
            std::vector<std::int8_t> a(dim), b(dim);
            for (std::size_t j = 0; j < dim; ++j) {
                a[j] = static_cast<std::int8_t>(static_cast<int>(rng() % 255) - 127);
                b[j] = static_cast<std::int8_t>(it % 4 == 0 ? (rng() % 2 ? 127 : -127)
                                                            : static_cast<int>(rng() % 255) - 127);
            }
            const float ref = i8::dot_scalar_raw(a.data(), b.data(), 0, 0.5f, 0.25f, dim);
            const float got = i8::dot_dotprod(a.data(), b.data(), 0, 0.5f, 0.25f, dim);
            ASSERT_EQ(got, ref) << "dim=" << dim << " iter=" << it;
        }
    }
}
#endif

TEST(HnswCloneSpill, SpillAttachAdoptAndReload) {
    namespace fs = std::filesystem;
    const std::size_t dim = 32;

    auto vec_i = [&](std::size_t i) {
        std::mt19937 rng(static_cast<std::uint32_t>(i) * 2654435761u + 29);
        std::normal_distribution<float> nd(0.0f, 1.0f);
        std::vector<float> v(dim);
        double sq = 0;
        for (auto& x : v) { x = nd(rng); sq += static_cast<double>(x) * x; }
        const float inv = 1.0f / static_cast<float>(std::sqrt(sq));
        for (auto& x : v) x *= inv;
        return v;
    };
    const auto live_even = [](std::uint64_t ord) { return ord % 2 == 0; };

    for (const bool int8_only : {true, false}) {
        HnswConfig cfg;
        cfg.dim = static_cast<std::uint16_t>(dim);
        cfg.metric = HnswMetric::kDot;
        cfg.inmem_int8 = int8_only;

        HnswIndex idx(cfg);
        for (std::size_t i = 0; i < 200; ++i) {
            auto v = vec_i(i);
            idx.insert(i, std::span<const float>(v.data(), dim));
        }

        const auto base = (fs::temp_directory_path() /
                           (int8_only ? "bitcask_clone_spill_i8.bcvs"
                                      : "bitcask_clone_spill_f32.bcvs"))
                              .string();
        const std::string vec_path = base + ".vec";
        const std::string qc_path  = base + ".qc8";

        // 外溢克隆:偶数 ord 存活(100 个)。
        auto fresh = idx.clone_live(live_even, vec_path, qc_path);
        ASSERT_EQ(fresh->size(), 100u);

        // 外溢文件已落盘且尺寸精确(int8-only 无 .vec;f32 无 VNNI 无 .qc8)。
        if (int8_only) {
            ASSERT_TRUE(fs::exists(qc_path));
            EXPECT_EQ(fs::file_size(qc_path), 64u + 100u * (dim + 8));
        } else {
            ASSERT_TRUE(fs::exists(vec_path));
        }

        // fresh 检索等价(数据在 mmap,非堆拷贝)。
        for (std::size_t i : {0u, 98u, 198u}) {
            auto q = vec_i(i);
            auto hits = fresh->search(std::span<const float>(q.data(), dim),
                                      1, 64);
            ASSERT_FALSE(hits.empty());
            EXPECT_EQ(hits[0].ord, i) << "外溢后检索错位 @ " << i
                                      << " int8=" << int8_only;
        }

        // save:身份已收养 → 追加路径(inode 不变)。
        const std::string adopt_path = int8_only ? qc_path : vec_path;
        const auto aid1 = bitcask::test::identity_of(adopt_path);
        ASSERT_TRUE(aid1.has_value());
        ASSERT_TRUE(fresh->save(base));
        const auto aid2 = bitcask::test::identity_of(adopt_path);
        ASSERT_TRUE(aid2.has_value());
        if constexpr (bitcask::test::kPayloadAppendsInPlace) {
            EXPECT_EQ(*aid1, *aid2)
                << "外溢文件身份未被收养(save 走了全量重写)";
        } else {  // S89-9：OpenBSD 恒全量重写
            EXPECT_NE(*aid1, *aid2) << "OpenBSD 上 save 应 tmp+rename 换新文件";
        }

        // 重载等价。
        HnswIndex r(cfg);
        ASSERT_TRUE(r.load(base));
        EXPECT_EQ(r.size(), 100u);
        for (std::size_t i : {0u, 98u, 198u}) {
            auto q = vec_i(i);
            auto hits = r.search(std::span<const float>(q.data(), dim), 1, 64);
            ASSERT_FALSE(hits.empty());
            EXPECT_EQ(hits[0].ord, i);
        }

        fs::remove(base);
        fs::remove(vec_path);
        fs::remove(qc_path);
    }
}

// ---- S50：clone_live 高死比后的连通性与召回（反馈 2026-11-19）----
//
// 旧实现只滤死邻（仅「邻居全死」才补边）：死比一高，0 层出度塌缩、图被
// 撕成互不连通的分量，merge 后检索静默返回错 key / 命中数不足。

namespace {

float dot_of(const float* a, const float* b, std::size_t dim) {
    float s = 0.0f;
    for (std::size_t d = 0; d < dim; ++d) s += a[d] * b[d];
    return s;
}

// 活集上的暴力 top-k（kDot：内积大者近），返回 ord。
std::vector<std::uint64_t> brute_topk(
    const float* q, const std::vector<float>& vecs,
    const std::vector<std::uint64_t>& ords, std::size_t dim, std::size_t k) {
    std::vector<std::pair<float, std::uint64_t>> all;
    all.reserve(ords.size());
    for (std::size_t i = 0; i < ords.size(); ++i) {
        all.push_back({-dot_of(q, vecs.data() + i * dim, dim), ords[i]});
    }
    k = std::min(k, all.size());
    std::partial_sort(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(k),
                      all.end());
    std::vector<std::uint64_t> out;
    for (std::size_t i = 0; i < k; ++i) out.push_back(all[i].second);
    return out;
}

}  // namespace

// 下游给的最小回归：200 key × 4 轮版本（ord % 4 == 3 活，死比 3/4），clone
// 后对全部 200 个查询做 top-3 全量暴力比对。两种覆盖写形态都测：每轮写
// 同一向量（纯重写）与每轮写不同向量。
TEST(HnswCloneConnectivity, RepairAfterHeavyDeadFilter) {
    const std::size_t dim = 32, keys = 200, rounds = 4, k = 3;
    const auto live = [](std::uint64_t ord) { return ord % 4 == 3; };

    for (const bool int8_only : {false, true}) {
        for (const bool same_vec : {true, false}) {
            SCOPED_TRACE(std::string(int8_only ? "int8-only" : "f32") +
                         (same_vec ? " / 同向量覆盖" : " / 异向量覆盖"));
            HnswConfig cfg;
            cfg.dim = static_cast<std::uint16_t>(dim);
            cfg.metric = HnswMetric::kDot;
            cfg.inmem_int8 = int8_only;
            HnswIndex idx(cfg);

            const auto all = make_vectors(keys * rounds, dim, 20261119);
            std::vector<float> live_vecs;
            std::vector<std::uint64_t> live_ords;
            for (std::size_t key = 0; key < keys; ++key) {
                for (std::size_t r = 0; r < rounds; ++r) {
                    const std::size_t src = same_vec ? key : key * rounds + r;
                    const float* v = all.data() + src * dim;
                    const std::uint64_t ord = key * rounds + r;
                    idx.insert(ord, std::span<const float>(v, dim));
                    if (live(ord)) {
                        live_vecs.insert(live_vecs.end(), v, v + dim);
                        live_ords.push_back(ord);
                    }
                }
            }

            auto fresh = idx.clone_live(live);
            ASSERT_EQ(fresh->size(), keys);

            std::size_t matched = 0;
            for (std::size_t key = 0; key < keys; ++key) {
                const float* q = live_vecs.data() + key * dim;
                const std::span<const float> qs(q, dim);
                // 命中数不足 = 落点所在分量太小（旧实现 K=3 只回 1 条）。
                const auto hits = fresh->search(qs, k, 64);
                ASSERT_EQ(hits.size(), k) << "key=" << key;
                // 查询就是库内向量：top-1 必须是它自己。
                EXPECT_EQ(hits[0].ord, live_ords[key]) << "key=" << key;
                const auto truth = brute_topk(q, live_vecs, live_ords, dim, k);
                for (const auto& h : hits) {
                    matched += std::find(truth.begin(), truth.end(), h.ord) !=
                               truth.end();
                }
                // 0 层连通：ef = 全量时从任一落点都应遍历到全部活节点。
                EXPECT_EQ(fresh->search(qs, keys, keys).size(), keys)
                    << "key=" << key;
            }
            // f32 与暴力逐条一致；int8-only 的距离是量化近似，边界名次
            // 可与 f32 真值相差个别条。
            const double recall =
                static_cast<double>(matched) / static_cast<double>(keys * k);
            EXPECT_GE(recall, int8_only ? 0.95 : 1.0);
        }
    }
}

// 分档召回门：clone 后的图质量不得明显低于「只用活节点从零建」的图。
// 死比 < 50% 走结构化拷贝 + 路径收缩，≥ 50% 走全量重连，两路都覆盖。
TEST(HnswCloneConnectivity, RecallHoldsAcrossDeadRatios) {
    // 规模按 sanitizer 构建的耗时收着（建图是主要开销）。
    const std::size_t dim = 32, n_live = 500, k = 10, ef = 64, n_query = 100;

    for (const bool int8_only : {false, true}) {
        for (const double dead : {0.30, 0.45, 0.75}) {
            SCOPED_TRACE(std::string(int8_only ? "int8-only" : "f32") +
                         " 死比=" + std::to_string(dead));
            const auto total = static_cast<std::size_t>(
                static_cast<double>(n_live) / (1.0 - dead));
            HnswConfig cfg;
            cfg.dim = static_cast<std::uint16_t>(dim);
            cfg.metric = HnswMetric::kDot;
            cfg.inmem_int8 = int8_only;

            // 随机挑 n_live 个活。
            std::vector<char> is_live(total, 0);
            {
                std::vector<std::size_t> perm(total);
                for (std::size_t i = 0; i < total; ++i) perm[i] = i;
                std::mt19937 rng(7);
                std::shuffle(perm.begin(), perm.end(), rng);
                for (std::size_t i = 0; i < n_live; ++i) is_live[perm[i]] = 1;
            }
            const auto live = [&](std::uint64_t ord) {
                return is_live[ord] != 0;
            };

            const auto all = make_vectors(total, dim, 4242);
            HnswIndex idx(cfg);      // 全量图（含将死节点）
            HnswIndex scratch(cfg);  // 对照：只插活节点
            std::vector<float> live_vecs;
            std::vector<std::uint64_t> live_ords;
            for (std::size_t i = 0; i < total; ++i) {
                const std::span<const float> v(all.data() + i * dim, dim);
                idx.insert(i, v);
                if (is_live[i]) {
                    scratch.insert(i, v);
                    live_vecs.insert(live_vecs.end(), v.begin(), v.end());
                    live_ords.push_back(i);
                }
            }

            auto fresh = idx.clone_live(live);
            ASSERT_EQ(fresh->size(), n_live);

            const auto queries = make_vectors(n_query, dim, 99);
            std::size_t hit_clone = 0, hit_scratch = 0;
            for (std::size_t qi = 0; qi < n_query; ++qi) {
                const float* q = queries.data() + qi * dim;
                const std::span<const float> qs(q, dim);
                const auto truth = brute_topk(q, live_vecs, live_ords, dim, k);
                const auto count = [&](const std::vector<HnswIndex::Hit>& hs) {
                    std::size_t c = 0;
                    for (const auto& h : hs) {
                        c += std::find(truth.begin(), truth.end(), h.ord) !=
                             truth.end();
                    }
                    return c;
                };
                const auto hc = fresh->search(qs, k, ef);
                ASSERT_EQ(hc.size(), k) << "qi=" << qi;
                hit_clone += count(hc);
                hit_scratch += count(scratch.search(qs, k, ef));
                EXPECT_EQ(fresh->search(qs, n_live, n_live).size(), n_live)
                    << "qi=" << qi;
            }
            const double denom = static_cast<double>(n_query * k);
            const double r_clone = static_cast<double>(hit_clone) / denom;
            const double r_scratch = static_cast<double>(hit_scratch) / denom;
            EXPECT_GE(r_clone, r_scratch - 0.03)
                << "clone=" << r_clone << " scratch=" << r_scratch;
        }
    }
}

// ---- S51：遍历期过滤（死文档多 / filter 选择性高时仍回满 k）----
//
// 旧实现在结果侧过滤：0 层先取 ef 个候选再滤，活比一低就回不满 k；int8
// 粗筛路径还先截到 3k 再滤，活比 < 1/3 时调大 ef 也无效。

TEST(HnswFilteredSearch, FillsKWhenMostNodesRejected) {
    const std::size_t n_live = 300, k = 10, ef = 64, n_query = 50;
    const double dead = 0.875;  // 通过率 1/8：旧实现 ef=64 只剩 ~8 个活候选
    const auto total =
        static_cast<std::size_t>(static_cast<double>(n_live) / (1.0 - dead));

    struct Case {
        const char* name;
        std::size_t dim;
        bool int8_only;
        double min_recall;
    };
    // dim 64 默认配置在有 VNNI 的机器上走 int8 粗筛 + f32 精排（先截 3k 的
    // 那条路径），否则退纯 f32；两种情况断言都成立。
    const Case cases[] = {
        {"f32 dim32", 32, false, 0.95},
        {"default dim64", 64, false, 0.90},
        {"int8-only dim64", 64, true, 0.85},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.name);
        HnswConfig cfg;
        cfg.dim = static_cast<std::uint16_t>(c.dim);
        cfg.metric = HnswMetric::kDot;
        cfg.inmem_int8 = c.int8_only;
        HnswIndex idx(cfg);

        std::vector<char> is_live(total, 0);
        {
            std::vector<std::size_t> perm(total);
            for (std::size_t i = 0; i < total; ++i) perm[i] = i;
            std::mt19937 rng(11);
            std::shuffle(perm.begin(), perm.end(), rng);
            for (std::size_t i = 0; i < n_live; ++i) is_live[perm[i]] = 1;
        }
        const auto all = make_vectors(total, c.dim, 5151);
        std::vector<float> live_vecs;
        std::vector<std::uint64_t> live_ords;
        for (std::size_t i = 0; i < total; ++i) {
            const std::span<const float> v(all.data() + i * c.dim, c.dim);
            idx.insert(i, v);
            if (is_live[i]) {
                live_vecs.insert(live_vecs.end(), v.begin(), v.end());
                live_ords.push_back(i);
            }
        }
        const std::function<bool(std::uint64_t)> live =
            [&](std::uint64_t ord) { return is_live[ord] != 0; };

        const auto queries = make_vectors(n_query, c.dim, 77);
        std::size_t matched = 0;
        for (std::size_t qi = 0; qi < n_query; ++qi) {
            const float* q = queries.data() + qi * c.dim;
            const auto hits =
                idx.search(std::span<const float>(q, c.dim), k, ef, &live);
            ASSERT_EQ(hits.size(), k) << "qi=" << qi;  // 回满
            const auto truth = brute_topk(q, live_vecs, live_ords, c.dim, k);
            for (const auto& h : hits) {
                ASSERT_TRUE(is_live[h.ord]) << "返回了被过滤的 ord=" << h.ord;
                matched += std::find(truth.begin(), truth.end(), h.ord) !=
                           truth.end();
            }
        }
        const double recall = static_cast<double>(matched) /
                              static_cast<double>(n_query * k);
        EXPECT_GE(recall, c.min_recall) << "recall=" << recall;
    }
}

// 预算：图遍历的距离计算（也就约束了回调次数）封顶在 ef × kFilterBudgetMul。
// S67：预算耗尽且不足 k 时，节点数不超过 kExactFallbackMaxNodes 的图再做一遍精确
// 扫描（每个节点恰好再问一次过滤器）——过滤全拒时仍返回空，总回调次数有界。
TEST(HnswFilteredSearch, BudgetBoundsWorkWhenNothingPasses) {
    const std::size_t dim = 16, n = 4000, k = 2, ef = 4;
    HnswConfig cfg;
    cfg.dim = static_cast<std::uint16_t>(dim);
    cfg.metric = HnswMetric::kDot;
    HnswIndex idx(cfg);
    const auto all = make_vectors(n, dim, 31);
    for (std::size_t i = 0; i < n; ++i) {
        idx.insert(i, std::span<const float>(all.data() + i * dim, dim));
    }
    std::size_t calls = 0;
    const std::function<bool(std::uint64_t)> reject_all =
        [&](std::uint64_t) { ++calls; return false; };
    const auto hits =
        idx.search(std::span<const float>(all.data(), dim), k, ef, &reject_all);
    EXPECT_TRUE(hits.empty());
    // 预算在展开一个节点之前检查，最多超出一张邻接表（L0 容量 2M）；之后精确扫描
    // 把 n 个节点各问一次。
    const std::size_t budget = ef * HnswIndex::kFilterBudgetMul;
    ASSERT_LE(n, HnswIndex::kExactFallbackMaxNodes);
    EXPECT_LE(calls, budget + 2 * cfg.M + n);
    EXPECT_GE(calls, n);   // 兜底扫描确实跑了（结论「没有通过者」是穷尽得出的）
    EXPECT_GT(calls, ef);  // 确实是遍历期过滤在继续找，而非取 ef 个就停

    // 只有一个节点通过：预算内找得到就返回它，且只返回它。
    const std::uint64_t only = 0;  // 查询向量自身
    const std::function<bool(std::uint64_t)> one =
        [&](std::uint64_t ord) { return ord == only; };
    const auto h1 =
        idx.search(std::span<const float>(all.data(), dim), k, ef, &one);
    ASSERT_EQ(h1.size(), 1u);
    EXPECT_EQ(h1[0].ord, only);
}

// S67（feedbacks/2026-11-23-filtered-vector-search-incomplete-no-candidate-scoring.md）：
// 过滤很严（通过率千分之一点五）时，图遍历在预算耗尽前只碰到零星几个通过者。此前
// 带着不足 k 条返回；现在退到精确扫描，回满 k 且就是通过者里真正最近的 k 个。
TEST(HnswFilteredSearch, SelectiveFilterFallsBackToExactScan) {
    const std::size_t n = 20000, n_pass = 30, k = 10, ef = 16, n_query = 20;
    struct Case {
        const char* name;
        std::size_t dim;
        bool int8_only;
    };
    for (const Case& c : {Case{"f32 dim32", 32, false}, Case{"int8-only dim64", 64, true}}) {
        SCOPED_TRACE(c.name);
        HnswConfig cfg;
        cfg.dim = static_cast<std::uint16_t>(c.dim);
        cfg.metric = HnswMetric::kDot;
        cfg.inmem_int8 = c.int8_only;
        HnswIndex idx(cfg);
        const auto all = make_vectors(n, c.dim, 9090);
        std::vector<char> pass(n, 0);
        std::vector<float> pass_vecs;
        std::vector<std::uint64_t> pass_ords;
        std::mt19937 rng(67);
        for (std::size_t i = 0; i < n; ++i) {
            idx.insert(i, std::span<const float>(all.data() + i * c.dim, c.dim));
        }
        while (pass_ords.size() < n_pass) {
            const std::size_t i = rng() % n;
            if (pass[i]) continue;
            pass[i] = 1;
            pass_ords.push_back(i);
            pass_vecs.insert(pass_vecs.end(), all.begin() + static_cast<std::ptrdiff_t>(i * c.dim),
                             all.begin() + static_cast<std::ptrdiff_t>((i + 1) * c.dim));
        }
        const std::function<bool(std::uint64_t)> live =
            [&](std::uint64_t ord) { return pass[ord] != 0; };
        const auto queries = make_vectors(n_query, c.dim, 4242);
        std::size_t matched = 0;
        for (std::size_t qi = 0; qi < n_query; ++qi) {
            const float* q = queries.data() + qi * c.dim;
            const auto hits = idx.search(std::span<const float>(q, c.dim), k, ef, &live);
            ASSERT_EQ(hits.size(), k) << "qi=" << qi;  // 回满
            const auto truth = brute_topk(q, pass_vecs, pass_ords, c.dim, k);
            for (const auto& h : hits) {
                ASSERT_TRUE(pass[h.ord]) << "返回了被过滤的 ord=" << h.ord;
                matched += std::find(truth.begin(), truth.end(), h.ord) != truth.end();
            }
            // 降序。
            for (std::size_t i = 1; i < hits.size(); ++i) {
                EXPECT_GE(hits[i - 1].score, hits[i].score);
            }
        }
        if (!c.int8_only) {
            EXPECT_EQ(matched, n_query * k) << "f32 精确扫描应与暴力结果逐条相同";
        } else {
            EXPECT_GE(static_cast<double>(matched) / static_cast<double>(n_query * k), 0.85);
        }
        // 通过者不足 k：全部返回，不多不少。
        std::vector<char> few(n, 0);
        few[17] = few[4321] = few[19999] = 1;
        const std::function<bool(std::uint64_t)> live3 =
            [&](std::uint64_t ord) { return few[ord] != 0; };
        const auto h3 = idx.search(std::span<const float>(queries.data(), c.dim), k, ef, &live3);
        EXPECT_EQ(h3.size(), 3u);
    }
}

// 批量过滤接口：结果与逐个回调版一致；每展开一个节点至多调一次（批次数
// 远少于被判的 ord 数——这是它存在的理由：一批一把锁）。
TEST(HnswFilteredSearch, BatchFilterMatchesPerOrdAndBatches) {
    const std::size_t dim = 32, n = 2000, k = 10, ef = 64;
    HnswConfig cfg;
    cfg.dim = static_cast<std::uint16_t>(dim);
    cfg.metric = HnswMetric::kDot;
    HnswIndex idx(cfg);
    const auto all = make_vectors(n, dim, 606);
    for (std::size_t i = 0; i < n; ++i) {
        idx.insert(i, std::span<const float>(all.data() + i * dim, dim));
    }
    const auto pass = [](std::uint64_t ord) { return ord % 4 == 0; };
    const std::function<bool(std::uint64_t)> one = pass;
    std::size_t batches = 0, judged = 0;
    const HnswIndex::BatchFilter batch =
        [&](std::span<const std::uint64_t> ords, std::span<char> out) {
            ASSERT_EQ(ords.size(), out.size());
            ASSERT_FALSE(ords.empty());
            ++batches;
            judged += ords.size();
            for (std::size_t i = 0; i < ords.size(); ++i) {
                out[i] = static_cast<char>(pass(ords[i]));
            }
        };
    const auto queries = make_vectors(20, dim, 707);
    for (std::size_t qi = 0; qi < 20; ++qi) {
        const std::span<const float> q(queries.data() + qi * dim, dim);
        const auto a = idx.search(q, k, ef, &one);
        const auto b = idx.search_filtered(q, k, ef, batch);
        ASSERT_EQ(a.size(), k);
        ASSERT_EQ(b.size(), k);
        for (std::size_t i = 0; i < k; ++i) {
            EXPECT_EQ(a[i].ord, b[i].ord) << "qi=" << qi << " i=" << i;
            EXPECT_EQ(b[i].ord % 4, 0u);
        }
    }
    EXPECT_LT(batches * 3, judged) << "batches=" << batches
                                   << " judged=" << judged;

    // 空 BatchFilter = 不过滤。
    const std::span<const float> q0(queries.data(), dim);
    const auto u1 = idx.search(q0, k, ef);
    const auto u2 = idx.search_filtered(q0, k, ef, {});
    ASSERT_EQ(u1.size(), u2.size());
    for (std::size_t i = 0; i < u1.size(); ++i) EXPECT_EQ(u1[i].ord, u2[i].ord);
}
