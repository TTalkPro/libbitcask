#include <gtest/gtest.h>

#include <bitcask/cask.hpp>
#include <bitcask/index_registry.hpp>
#include <bitcask/thread_pool.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if defined(__GLIBC__)
#include <malloc.h>  // malloc_trim / mallinfo2,仅 glibc
#endif

namespace {

// S6-P0-pre：open() 现强制非空 registry。测试/bench 共享一个进程内 registry——
// 各用例用唯一目录名，互不冲突；同用例内 open→close→reopen 经 refcount 归零
// 重新从盘加载，与旧 nullptr 行为等价。
inline bitcask::oki::IndexRegistry& test_registry() {
    static bitcask::oki::IndexRegistry reg;
    return reg;
}

using bitcask::Cask;
using bitcask::CaskOptions;
using bitcask::search::SearchLayerConfig;
using bitcask::text::AnalyzerType;

class CheckpointRecoveryTest : public ::testing::Test {
 protected:
  void SetUp() override {
    const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
    tmpdir_ = std::filesystem::temp_directory_path() /
              (std::string("bitcask_checkpoint_recovery_test_") + info->name());
    std::error_code ec;
    std::filesystem::remove_all(tmpdir_, ec);
    std::filesystem::create_directories(tmpdir_, ec);
  }

  void TearDown() override {
    std::error_code ec;
    std::filesystem::remove_all(tmpdir_, ec);
  }

  static std::span<const std::byte> sv_bytes(std::string_view s) {
    return std::span<const std::byte>(
        reinterpret_cast<const std::byte*>(s.data()), s.size());
  }

  static std::vector<std::byte> bytes(std::string_view s) {
    const auto* p = reinterpret_cast<const std::byte*>(s.data());
    return std::vector<std::byte>(p, p + s.size());
  }

  static std::string key_for(int i) {
    char buf[16]{};
    std::snprintf(buf, sizeof(buf), "key%04d", i);
    return std::string(buf);
  }

  static std::string value_for(int i) {
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "val%04d_fixed", i);
    return std::string(buf);
  }

  static std::vector<float> vector_for(int i, std::uint16_t dim) {
    std::vector<float> v(static_cast<std::size_t>(dim), 0.0f);
    const std::size_t idx0 = static_cast<std::size_t>(i) % dim;
    const std::size_t idx1 = (static_cast<std::size_t>(i) + 1) % dim;
    v[idx0] = 1.0f;
    v[idx1] = 0.5f;
    return v;
  }

  static void corrupt_file_bytes(const std::filesystem::path& path,
                                 std::size_t offset,
                                 const std::vector<std::byte>& garbage) {
    std::fstream f(path,
                   std::ios::in | std::ios::out | std::ios::binary);
    ASSERT_TRUE(f.is_open()) << "cannot open " << path;
    f.seekp(static_cast<std::streamoff>(offset), std::ios::beg);
    f.write(reinterpret_cast<const char*>(garbage.data()),
            static_cast<std::streamsize>(garbage.size()));
    ASSERT_TRUE(f.good()) << "failed to corrupt " << path;
  }

  static CaskOptions make_search_options(std::uint16_t dim) {
    CaskOptions opts;
    opts.read_write = true;
    opts.enable_search = true;
    SearchLayerConfig cfg;
    cfg.analyzer_config.type = AnalyzerType::Ngram;
    cfg.analyzer_config.min_n = 2;
    cfg.analyzer_config.max_n = 3;
    opts.search_config = cfg;
    opts.vector_dim = dim;
    opts.vector_metric = bitcask::meta::VectorMetric::kCosineNormalized;
    return opts;
  }

  std::filesystem::path tmpdir_;
};

// P14e: search.ckpt corruption (CRC mismatch) must fall back to full fold of
// data files. Open succeeds, all docs remain searchable, and a new checkpoint
// is rewritten on the next close.
// S17-2:per-component split — corrupt the bm25.ckpt (always present) to
// trigger component-level fallback. docmap.ckpt / vec.ckpt are healthy.
TEST_F(CheckpointRecoveryTest, CorruptSearchCheckpointFallsBackToFullFold) {
  namespace fs = std::filesystem;
  constexpr int kN = 10;
  constexpr int kDim = 128;
  const auto bm25_ckpt = tmpdir_ / "bm25.ckpt";
  const auto opts = make_search_options(kDim);

  {
    auto c = Cask::open(tmpdir_.string(), opts, &test_registry());
    ASSERT_TRUE(c) << "initial open failed: " << c.error().detail;

    for (int i = 0; i < kN; ++i) {
      bitcask::DocInput doc;
      doc.text = sv_bytes("hello world foo bar");
      const auto v = vector_for(i, kDim);
      doc.vector = std::span<const float>(v);
      ASSERT_TRUE((*c)->put_doc(sv_bytes(key_for(i)), doc,
                                static_cast<std::uint32_t>(1000 + i)))
          << "put_doc failed for " << i;
    }
    (*c)->flush_index();
    (*c)->close();
  }

  ASSERT_TRUE(fs::exists(bm25_ckpt)) << "bm25.ckpt was not written";

  {
    const auto sz = fs::file_size(bm25_ckpt);
    ASSERT_GT(sz, 8u) << "bm25.ckpt too small to corrupt";
    const std::vector<std::byte> garbage{
        std::byte{0xFF}, std::byte{0xFF}, std::byte{0xFF}, std::byte{0xFF},
        std::byte{0xDE}, std::byte{0xAD}, std::byte{0xBE}, std::byte{0xEF}};
    const std::size_t off = std::max<std::size_t>(4, sz / 2);
    corrupt_file_bytes(bm25_ckpt, off, garbage);
  }

  {
    auto c = Cask::open(tmpdir_.string(), opts, &test_registry());
    ASSERT_TRUE(c) << "reopen with corrupt bm25.ckpt failed: "
                   << c.error().detail;

    auto text_res = (*c)->search_text("hello", 20);
    ASSERT_TRUE(text_res) << "search_text failed after fallback";
    EXPECT_GE(text_res->hits.size(), 1u)
        << "no text hits after fallback fold";

    const auto qvec = vector_for(0, kDim);
    auto vec_res = (*c)->search_vector(
        std::span<const float>(qvec.data(), qvec.size()), 5);
    ASSERT_TRUE(vec_res) << "search_vector failed after fallback";
    EXPECT_GE(vec_res->hits.size(), 1u)
        << "no vector hits after fallback fold";
    EXPECT_LE(vec_res->hits.size(), 5u);

    for (int i = 0; i < kN; ++i) {
      auto gr = (*c)->get_owned(sv_bytes(key_for(i)));
      ASSERT_TRUE(gr) << "key " << key_for(i) << " missing after fallback";
    }

    (*c)->close();
  }

  EXPECT_TRUE(fs::exists(bm25_ckpt))
      << "bm25.ckpt was not rewritten after recovery";
  EXPECT_GT(fs::file_size(bm25_ckpt), 0u);
}

// P14e: OKI manifest corruption must fall back to full fold of data files.
TEST_F(CheckpointRecoveryTest, CorruptKeydirCheckpointFallsBackToFullFold) {
  namespace fs = std::filesystem;
  constexpr int kN = 20;
  const auto keydir_ckpt = tmpdir_ / "kv.oki.manifest";

  {
    CaskOptions opts;
    opts.read_write = true;
    auto c = Cask::open(tmpdir_.string(), opts, &test_registry());
    ASSERT_TRUE(c);

    for (int i = 0; i < kN; ++i) {
      ASSERT_TRUE((*c)->put(bytes(key_for(i)), bytes(value_for(i)),
                            static_cast<std::uint32_t>(1000 + i)));
    }
    (*c)->close();
  }

  ASSERT_TRUE(fs::exists(keydir_ckpt)) << "kv.oki.manifest was not written";

  {
    const auto sz = fs::file_size(keydir_ckpt);
    ASSERT_GT(sz, 8u) << "kv.oki.manifest too small to corrupt";
    const std::vector<std::byte> garbage{
        std::byte{0xCA}, std::byte{0xFE}, std::byte{0xBA}, std::byte{0xBE},
        std::byte{0xDE}, std::byte{0xAD}, std::byte{0xBE}, std::byte{0xEF}};
    const std::size_t off = std::max<std::size_t>(4, sz / 2);
    corrupt_file_bytes(keydir_ckpt, off, garbage);
  }

  {
    CaskOptions opts;
    opts.read_write = true;
    auto c = Cask::open(tmpdir_.string(), opts, &test_registry());
    ASSERT_TRUE(c) << "reopen with corrupt kv.oki.manifest failed: "
                   << c.error().detail;

    for (int i = 0; i < kN; ++i) {
      auto gr = (*c)->get_owned(bytes(key_for(i)));
      ASSERT_TRUE(gr) << "key " << key_for(i) << " missing after fallback";
      EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(gr->value.data()),
                                 gr->value.size()),
                value_for(i));
    }

    (*c)->close();
  }
}

// P14e: missing OKI manifest must behave identically to a corrupt one.
TEST_F(CheckpointRecoveryTest, MissingCheckpointFallsBackToFullFold) {
  namespace fs = std::filesystem;
  constexpr int kN = 20;
  const auto keydir_ckpt = tmpdir_ / "kv.oki.manifest";

  {
    CaskOptions opts;
    opts.read_write = true;
    auto c = Cask::open(tmpdir_.string(), opts, &test_registry());
    ASSERT_TRUE(c);

    for (int i = 0; i < kN; ++i) {
      ASSERT_TRUE((*c)->put(bytes(key_for(i)), bytes(value_for(i)),
                            static_cast<std::uint32_t>(1000 + i)));
    }
    (*c)->close();
  }

  ASSERT_TRUE(fs::exists(keydir_ckpt)) << "kv.oki.manifest was not written";
  {
    std::error_code ec;
    ASSERT_TRUE(fs::remove(keydir_ckpt, ec));
  }

  {
    CaskOptions opts;
    opts.read_write = true;
    auto c = Cask::open(tmpdir_.string(), opts, &test_registry());
    ASSERT_TRUE(c) << "reopen with missing kv.oki.manifest failed: "
                   << c.error().detail;

    for (int i = 0; i < kN; ++i) {
      auto gr = (*c)->get_owned(bytes(key_for(i)));
      ASSERT_TRUE(gr) << "key " << key_for(i) << " missing after fallback";
      EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(gr->value.data()),
                                 gr->value.size()),
                value_for(i));
    }

    (*c)->close();
  }
}

// P14e: if search.ckpt.prev exists, corruption of the current search.ckpt may
// either load the previous generation or fall back to full fold. Either is
// acceptable; open must succeed and at least the older generation's docs must
// be searchable.
// S17-2:per-component split — corrupt the current bm25.ckpt; the .prev
// generation should still be readable, or fallback to full fold.
TEST_F(CheckpointRecoveryTest,
       CorruptSearchCheckpointPrevGenerationFallback) {
  namespace fs = std::filesystem;
  constexpr int kFirst = 5;
  constexpr int kSecond = 5;
  constexpr int kDim = 128;
  const auto bm25_ckpt = tmpdir_ / "bm25.ckpt";
  const auto bm25_prev = tmpdir_ / "bm25.ckpt.prev";
  const auto opts = make_search_options(kDim);

  {
    auto c = Cask::open(tmpdir_.string(), opts, &test_registry());
    ASSERT_TRUE(c);
    for (int i = 0; i < kFirst; ++i) {
      bitcask::DocInput doc;
      doc.text = sv_bytes("hello world foo bar");
      const auto v = vector_for(i, kDim);
      doc.vector = std::span<const float>(v);
      ASSERT_TRUE((*c)->put_doc(sv_bytes(key_for(i)), doc,
                                static_cast<std::uint32_t>(1000 + i)));
    }
    (*c)->flush_index();
    (*c)->close();
  }

  {
    auto c = Cask::open(tmpdir_.string(), opts, &test_registry());
    ASSERT_TRUE(c);
    for (int i = kFirst; i < kFirst + kSecond; ++i) {
      bitcask::DocInput doc;
      doc.text = sv_bytes("hello world foo bar");
      const auto v = vector_for(i, kDim);
      doc.vector = std::span<const float>(v);
      ASSERT_TRUE((*c)->put_doc(sv_bytes(key_for(i)), doc,
                                static_cast<std::uint32_t>(2000 + i)));
    }
    (*c)->flush_index();
    (*c)->close();
  }

  ASSERT_TRUE(fs::exists(bm25_ckpt));
  ASSERT_TRUE(fs::exists(bm25_prev))
      << "second close did not create bm25.ckpt.prev";

  {
    const auto sz = fs::file_size(bm25_ckpt);
    ASSERT_GT(sz, 8u);
    const std::vector<std::byte> garbage{
        std::byte{0xAA}, std::byte{0xBB}, std::byte{0xCC}, std::byte{0xDD},
        std::byte{0x11}, std::byte{0x22}, std::byte{0x33}, std::byte{0x44}};
    const std::size_t off = std::max<std::size_t>(4, sz / 2);
    corrupt_file_bytes(bm25_ckpt, off, garbage);
  }

  {
    auto c = Cask::open(tmpdir_.string(), opts, &test_registry());
    ASSERT_TRUE(c) << "reopen with corrupt current bm25.ckpt failed: "
                   << c.error().detail;

    auto text_res = (*c)->search_text("hello", 20);
    ASSERT_TRUE(text_res) << "search_text failed after prev/fold fallback";
    EXPECT_GE(text_res->hits.size(), 1u)
        << "no text hits after prev/fold fallback";

    for (int i = 0; i < kFirst; ++i) {
      auto gr = (*c)->get_owned(sv_bytes(key_for(i)));
      EXPECT_TRUE(gr) << "first-generation key " << key_for(i)
                      << " missing after prev/fold fallback";
    }

    (*c)->close();
  }
}

// S3: 批量并行恢复必须与逐条恢复结果一致。> 1024 文档（跨 batch 边界多次）
// + 删除（穿插墓碑，触发 tomb-flush 保序）。删 docmap.ckpt 强制全量 fold →
// 批量 recover_doc_batch。断言：fold 重建后的搜索结果集 == close 前（异步
// 索引）的结果集，且被删 key 不在其中。
TEST_F(CheckpointRecoveryTest, S3BatchedRecoveryMatchesSerial) {
  namespace fs = std::filesystem;
  constexpr int kN = 1500;            // > 1024 → 多个 batch
  constexpr int kDim = 64;
  const auto docmap_ckpt = tmpdir_ / "docmap.ckpt";
  const auto opts = make_search_options(kDim);

  auto query_keys = [](Cask& c) {
    std::set<std::string> keys;
    auto r = c.search_text("shared", kN * 2);
    EXPECT_TRUE(r) << "search_text failed";
    if (r) {
      for (const auto& h : r->hits) keys.insert(h.key);
    }
    return keys;
  };
  // i%10==0 的 key 删除后保持 dead；其余 live。
  auto is_deleted = [](int i) { return i % 10 == 0; };

  std::set<std::string> before;
  {
    auto c = Cask::open(tmpdir_.string(), opts, &test_registry());
    ASSERT_TRUE(c) << c.error().detail;
    for (int i = 0; i < kN; ++i) {
      bitcask::DocInput doc;
      doc.text = sv_bytes("shared document content");
      const auto v = vector_for(i, kDim);
      doc.vector = std::span<const float>(v);
      ASSERT_TRUE((*c)->put_doc(sv_bytes(key_for(i)), doc,
                                static_cast<std::uint32_t>(1000 + i)))
          << "put_doc " << i;
    }
    // 删除子集——墓碑写在 doc 之后；fold 时首个墓碑会先 flush 仍在 pending
    // batch 里的高位 key 文档（如 key1030），再 apply 墓碑（tomb-flush 保序）。
    for (int i = 0; i < kN; ++i) {
      if (is_deleted(i)) {
        ASSERT_TRUE((*c)->remove(sv_bytes(key_for(i)),
                                 static_cast<std::uint32_t>(5000 + i)));
      }
    }
    (*c)->flush_index();
    before = query_keys(**c);
    (*c)->close();
  }

  // 期望 live 集：i%10!=0 共 kN*9/10 个。
  std::set<std::string> expected_live;
  for (int i = 0; i < kN; ++i) {
    if (!is_deleted(i)) expected_live.insert(key_for(i));
  }
  ASSERT_EQ(before, expected_live)
      << "async-built index 的 live 集与预期不符（前置条件）";

  // 删 docmap.ckpt → 强制全量 fold → 批量 recover_doc_batch。
  ASSERT_TRUE(fs::exists(docmap_ckpt));
  fs::remove(docmap_ckpt);

  {
    auto c = Cask::open(tmpdir_.string(), opts, &test_registry());
    ASSERT_TRUE(c) << "reopen (batched fold recovery) failed: "
                   << c.error().detail;

    const auto after = query_keys(**c);
    EXPECT_EQ(after, before)
        << "批量 fold 恢复的搜索结果集与异步索引不一致";
    EXPECT_EQ(after.size(), expected_live.size());

    // 被删 key 必须不在搜索结果、且 get_owned 取不到。
    for (int i = 0; i < kN; ++i) {
      if (is_deleted(i)) {
        EXPECT_EQ(after.count(key_for(i)), 0u)
            << "已删 key 在 fold 恢复后仍可搜到：" << key_for(i);
        EXPECT_FALSE((*c)->get_owned(sv_bytes(key_for(i))))
            << "已删 key 在 fold 恢复后仍可 get：" << key_for(i);
      }
    }

    // 向量检索也应工作（on_vector 走批量串行插入）。
    const auto qv = vector_for(7, kDim);  // key0007 live
    auto vr = (*c)->search_vector(std::span<const float>(qv.data(), qv.size()), 5);
    ASSERT_TRUE(vr);
    EXPECT_GE(vr->hits.size(), 1u);

    (*c)->close();
  }
}

}

// S27-4 P2:builder 模式端到端——builder_threads=1 经 SearchLayerConfig 流入
// TextPlugin,put_doc 派发 builder 线程 apply;search_text(prepare_search 内
// drain 钩子)保 read-your-writes;删除/覆盖经 LSN 守卫;close 落 ckpt 后
// 分别以 B=0/B=1 重开验证(段格式与模式无关 + fold 续接)。
TEST_F(CheckpointRecoveryTest, BuilderModeEndToEndAndReopen) {
  constexpr int kN = 50;
  auto opts = make_search_options(8);
  opts.search_config->builder_threads = 1;

  {
    auto c = Cask::open(tmpdir_.string(), opts, &test_registry());
    ASSERT_TRUE(c) << "open failed: " << c.error().detail;
    for (int i = 0; i < kN; ++i) {
      bitcask::DocInput doc;
      const std::string text = "hello builder doc" + std::to_string(i);
      doc.text = sv_bytes(text);
      const auto v = vector_for(i, 8);
      doc.vector = std::span<const float>(v);
      ASSERT_TRUE((*c)->put_doc(sv_bytes(key_for(i)), doc,
                                static_cast<std::uint32_t>(1000 + i)));
    }
    // read-your-writes:不显式 flush_index——search_text 内 prepare_search
    // 必须先排干 reducer + builder。
    auto r = (*c)->search_text("hello", kN + 10);
    ASSERT_TRUE(r);
    EXPECT_EQ(r->hits.size(), static_cast<std::size_t>(kN));

    // 覆盖 + 删除(LSN 守卫路径)。
    {
      bitcask::DocInput doc;
      doc.text = sv_bytes("banana override");
      const auto v = vector_for(0, 8);
      doc.vector = std::span<const float>(v);
      ASSERT_TRUE((*c)->put_doc(sv_bytes(key_for(0)), doc, 2000));
    }
    ASSERT_TRUE((*c)->remove(sv_bytes(key_for(1)), 2001));
    auto r2 = (*c)->search_text("hello", kN + 10);
    ASSERT_TRUE(r2);
    EXPECT_EQ(r2->hits.size(), static_cast<std::size_t>(kN - 2));  // k0 改词,k1 删
    auto rb = (*c)->search_text("banana", 10);
    ASSERT_TRUE(rb);
    ASSERT_EQ(rb->hits.size(), 1u);
    EXPECT_EQ(rb->hits[0].key, key_for(0));
    (*c)->close();  // flush drains builders → ckpt 覆盖全部在途
  }

  // B=1 重开(ckpt 载入 + fold 续接)。
  {
    auto c = Cask::open(tmpdir_.string(), opts, &test_registry());
    ASSERT_TRUE(c) << "reopen(B=1) failed: " << c.error().detail;
    auto r = (*c)->search_text("hello", kN + 10);
    ASSERT_TRUE(r);
    EXPECT_EQ(r->hits.size(), static_cast<std::size_t>(kN - 2));
    (*c)->close();
  }

  // B=0 重开(跨模式:段文件与模式无关)。
  {
    auto opts0 = opts;
    opts0.search_config->builder_threads = 0;
    auto c = Cask::open(tmpdir_.string(), opts0, &test_registry());
    ASSERT_TRUE(c) << "reopen(B=0) failed: " << c.error().detail;
    auto rb = (*c)->search_text("banana", 10);
    ASSERT_TRUE(rb);
    EXPECT_EQ(rb->hits.size(), 1u);
    (*c)->close();
  }
}

// S30-P2:builder 模式(B=2)+ RAM 预算封口——builder 线程并发触发
// flush_building_slot(v2 落盘 + mmap 换入 + key 定位重指;并发 seg_id 分配
// 走锁下,防同名互覆),期间并发查询/覆盖/删除;ckpt 重开全量还原。
TEST_F(CheckpointRecoveryTest, S30BudgetSealBuilderConcurrent) {
  constexpr int kN = 300;
  auto opts = make_search_options(8);
  opts.search_config->builder_threads = 2;
  opts.search_config->seal_ram_budget_bytes = 4096;  // 极小预算:频繁封口

  {
    auto c = Cask::open(tmpdir_.string(), opts, &test_registry());
    ASSERT_TRUE(c) << "open failed: " << c.error().detail;
    std::atomic<bool> stop{false};
    std::atomic<bool> ok{true};
    // 并发读者:写入全程查询(封口换入 vs 查询收集器)。
    std::thread reader([&] {
      while (!stop.load(std::memory_order_relaxed)) {
        auto r = (*c)->search_text("hello", kN + 10);
        if (!r) {
          ok.store(false);
          return;
        }
      }
    });
    for (int i = 0; i < kN; ++i) {
      bitcask::DocInput doc;
      const std::string text =
          "hello budget builder payload filler doc" + std::to_string(i);
      doc.text = sv_bytes(text);
      const auto v = vector_for(i, 8);
      doc.vector = std::span<const float>(v);
      ASSERT_TRUE((*c)->put_doc(sv_bytes(key_for(i)), doc,
                                static_cast<std::uint32_t>(1000 + i)));
    }
    stop.store(true);
    reader.join();
    ASSERT_TRUE(ok.load());

    // 覆盖 + 删除(命中已被预算封口的 mmap 段——重指后 mark_dead 路由)。
    {
      bitcask::DocInput doc;
      doc.text = sv_bytes("banana override");
      const auto v = vector_for(0, 8);
      doc.vector = std::span<const float>(v);
      ASSERT_TRUE((*c)->put_doc(sv_bytes(key_for(0)), doc, 5000));
    }
    ASSERT_TRUE((*c)->remove(sv_bytes(key_for(1)), 5001));
    auto r = (*c)->search_text("hello", kN + 10);
    ASSERT_TRUE(r);
    EXPECT_EQ(r->hits.size(), static_cast<std::size_t>(kN - 2));
    (*c)->close();
  }
  // 重开:预算封的多段 + sidecar 死位全量还原。
  {
    auto c = Cask::open(tmpdir_.string(), opts, &test_registry());
    ASSERT_TRUE(c);
    auto r = (*c)->search_text("hello", kN + 10);
    ASSERT_TRUE(r);
    EXPECT_EQ(r->hits.size(), static_cast<std::size_t>(kN - 2));
    for (const auto& h : r->hits) {
      EXPECT_NE(h.key, key_for(0));
      EXPECT_NE(h.key, key_for(1));
    }
    (*c)->close();
  }
}

// S30-P4:RSS 探针(手动实验,CI 恒跳过)。协议:BITCASK_RSS_PROBE=v1|v2
// 各跑一次——两模式同预算封口节奏(段数一致),仅 seal_v2_segments 不同,
// VmHWM 差值即「封口段 mmap 出内存」的净收益。
// 用法:BITCASK_RSS_PROBE=v2 ./bitcask_checkpoint_recovery_test
//        --gtest_filter='*S30RssProbe*' --gtest_also_run_disabled_tests
namespace {
long read_status_kb(const char* key) {
    std::ifstream f("/proc/self/status");
    std::string line;
    while (std::getline(f, line)) {
        if (line.rfind(key, 0) == 0) {
            long v = 0;
            std::sscanf(line.c_str() + std::strlen(key), " %ld", &v);
            return v;
        }
    }
    return -1;
}
}  // namespace

TEST_F(CheckpointRecoveryTest, DISABLED_S30RssProbe) {
    const char* mode = std::getenv("BITCASK_RSS_PROBE");
    ASSERT_NE(mode, nullptr) << "设 BITCASK_RSS_PROBE=v1|v2";
    const bool v2 = std::string_view(mode) == "v2";

    auto opts = make_search_options(8);
    opts.search_config->seal_v2_segments = v2;
    opts.search_config->seal_ram_budget_bytes = 8u << 20;  // 两模式同节奏
    opts.search_config->merge_fan_in = 0;  // 关 merge:纯比常驻形态

    auto c = Cask::open(tmpdir_.string(), opts, &test_registry());
    ASSERT_TRUE(c);
    const int kN = std::getenv("BITCASK_RSS_DOCS")
                       ? std::atoi(std::getenv("BITCASK_RSS_DOCS"))
                       : 60000;
    std::string text;
    for (int i = 0; i < kN; ++i) {
        text.clear();
        for (int j = 0; j < 40; ++j) {
            text += "w" + std::to_string((i * 7 + j * 131) % 5000) + " ";
        }
        text += "common tail";
        bitcask::DocInput doc;
        doc.text = sv_bytes(text);
        ASSERT_TRUE((*c)->put_doc(sv_bytes(key_for(i)), doc,
                                  static_cast<std::uint32_t>(i)));
    }
    auto r = (*c)->search_text("common", 10);
    ASSERT_TRUE(r);
    const long hwm = read_status_kb("VmHWM:");
    const long rss = read_status_kb("VmRSS:");
    std::fprintf(stderr,
                 "[rss-probe] mode=%s docs=%d VmHWM=%ld MB VmRSS=%ld MB\n",
                 mode, kN, hwm / 1024, rss / 1024);
    (*c)->close();
}

// S40:开库常驻 key 材料探针(手动实验,CI 恒跳过)。两进程协议——先
// BITCASK_RSS_PHASE=build 建库(checkpoint 后关),再 BITCASK_RSS_PHASE=open
// 在新进程开库,报开库前后堆占用(mallinfo2 uordblks+hblkhd,精确到字节)与 VmRSS。
// 同一目录/同一参数下新旧二进制各跑一次 open,堆差值即 key 材料净变化。
// 参数:BITCASK_RSS_DIR(必填)、BITCASK_RSS_DOCS(缺省 200000)、
//       BITCASK_RSS_KEYLEN(缺省 20)。
TEST_F(CheckpointRecoveryTest, DISABLED_S40KeyRssProbe) {
    const char* phase = std::getenv("BITCASK_RSS_PHASE");
    const char* dir = std::getenv("BITCASK_RSS_DIR");
    ASSERT_NE(phase, nullptr) << "设 BITCASK_RSS_PHASE=build|open";
    ASSERT_NE(dir, nullptr) << "设 BITCASK_RSS_DIR";
    const int kN = std::getenv("BITCASK_RSS_DOCS")
                       ? std::atoi(std::getenv("BITCASK_RSS_DOCS"))
                       : 200000;
    const int kLen = std::getenv("BITCASK_RSS_KEYLEN")
                         ? std::atoi(std::getenv("BITCASK_RSS_KEYLEN"))
                         : 20;
    auto opts = make_search_options(8);
    if (std::string_view(phase) == "build") {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        auto c = Cask::open(dir, opts, &test_registry());
        ASSERT_TRUE(c);
        std::string text;
        char kb[64];
        for (int i = 0; i < kN; ++i) {
            std::snprintf(kb, sizeof(kb), "k%0*d", kLen - 1, i);
            text = "w" + std::to_string(i % 997) + " common tail";
            bitcask::DocInput doc;
            doc.text = sv_bytes(text);
            ASSERT_TRUE((*c)->put_doc(sv_bytes(std::string_view(kb, static_cast<std::size_t>(kLen))), doc,
                                      static_cast<std::uint32_t>(i)));
        }
        ASSERT_TRUE((*c)->checkpoint());
        (*c)->close();
        return;
    }
#if !defined(__GLIBC__)
    GTEST_SKIP() << "mallinfo2 / malloc_trim 仅 glibc 可用";
#else
    ::malloc_trim(0);
    const auto mi0 = ::mallinfo2();  // 大块(chunk 数组)走 mmap,计 hblkhd
    const auto heap0 = mi0.uordblks + mi0.hblkhd;
    const long rss0 = read_status_kb("VmRSS:");
    auto c = Cask::open(dir, opts, &test_registry());
    ASSERT_TRUE(c);
    auto r = (*c)->search_text("common", 10);
    ASSERT_TRUE(r);
    const auto mi1 = ::mallinfo2();
    const auto heap1 = mi1.uordblks + mi1.hblkhd;
    const long rss1 = read_status_kb("VmRSS:");
    // 有符号差值:开库后释放多于分配时不回绕。
    const double delta = static_cast<double>(heap1) - static_cast<double>(heap0);
    std::fprintf(stderr,
                 "[s40-probe] docs=%d keylen=%d heap_delta=%.2f MB "
                 "rss_delta=%ld MB (%.1f B/doc heap)\n",
                 kN, kLen, delta / 1048576.0, (rss1 - rss0) / 1024,
                 delta / kN);
    (*c)->close();
#endif
}

// ---- S92:building 段 RAM 预算缺省开、按插件合计(全部分片)--------------------------
// 反馈 2026-12-30-building-segment-unbounded-ram:预算缺省 0 时 building 段只按 64K 篇 /
// 自动 ckpt / close 封口,flush_index 不封口——句柄打开期间新写的每篇倒排一直在堆上;
// 预算按段计时分片越多常驻越大。判据:flush_index 之后、任何 checkpoint / close 之前,
// 「未封口篇数 = 写入篇数 − Σ 已封口段 doc_count」受预算约束。
namespace {

// 白空格分析下文档的 approx_ram_bytes 记账(segment.hpp SealedSegment::add):key + 行摊销
// + 每个词(词长 + posting 摊销 + 1 个位置 × 4)。kWords 个互不相同、等长的词。
constexpr int kS92Words = 40;
std::string s92_text(int i) {
    std::string t;
    char w[16];
    for (int j = 0; j < kS92Words; ++j) {
        std::snprintf(w, sizeof(w), "%c%c%06d ", 'a' + j % 26, 'a' + j / 26, i);
        t += w;
    }
    return t;
}
// 96 / 40 = SealedSegment::kApproxRowBytes / kApproxPostingBytes(私有常量,改了这里同改)。
constexpr std::size_t s92_doc_approx(std::size_t key_len) {
    return key_len + 96 + kS92Words * (8 + 40 + 4);
}

}  // namespace

class SealBudgetTest : public CheckpointRecoveryTest {
 protected:
  static CaskOptions whitespace_options() {
    CaskOptions opts;
    opts.read_write = true;
    opts.enable_search = true;
    SearchLayerConfig cfg;
    cfg.analyzer_config.type = AnalyzerType::Whitespace;
    opts.search_config = cfg;
    return opts;
  }

  // 写 n 篇、flush_index,返回未封口篇数(不 checkpoint、不 close)。
  static std::uint64_t write_and_count_unsealed(Cask& c, int n) {
    for (int i = 0; i < n; ++i) {
      const std::string text = s92_text(i);
      bitcask::DocInput doc;
      doc.text = sv_bytes(text);
      EXPECT_TRUE(c.put_doc(sv_bytes(key_for(i)), doc, static_cast<std::uint32_t>(i)));
    }
    c.flush_index();
    auto stats = c.segment_stats();
    EXPECT_TRUE(stats);
    std::uint64_t sealed = 0;
    for (const auto& s : *stats) sealed += s.doc_count;
    return static_cast<std::uint64_t>(n) - sealed;
  }
};

TEST_F(SealBudgetTest, S92DefaultBudgetIsOn) {
  EXPECT_EQ(SearchLayerConfig{}.seal_ram_budget_bytes,
            bitcask::text::TextPluginConfig::kDefaultSealRamBudget);
  EXPECT_GT(bitcask::text::TextPluginConfig::kDefaultSealRamBudget, 0u);
  EXPECT_EQ(SearchLayerConfig{}.text_config().seal_ram_budget_bytes,
            bitcask::text::TextPluginConfig::kDefaultSealRamBudget);
}

// 缺省配置下写满约 2.5 倍预算:没有 checkpoint 也必须已经封口,未封口部分 ≤ 预算(+ 每分片一篇)。
TEST_F(SealBudgetTest, S92DefaultBudgetSealsWithoutCheckpoint) {
  const auto opts = whitespace_options();
  const std::size_t budget = opts.search_config->seal_ram_budget_bytes;
  const std::size_t d = s92_doc_approx(key_for(0).size());
  const int n = static_cast<int>(budget * 5 / 2 / d);
  ASSERT_LT(n, 65536) << "要让判据只来自 RAM 预算,不来自 64K 篇阈值";
  auto c = Cask::open(tmpdir_.string(), opts, &test_registry());
  ASSERT_TRUE(c) << c.error().detail;
  const unsigned shards = test_registry().index_pool()->shard_count();
  const std::uint64_t unsealed = write_and_count_unsealed(**c, n);
  EXPECT_LE(unsealed * d, budget + shards * d)
      << "n=" << n << " unsealed=" << unsealed << " shards=" << shards;
  EXPECT_LT(unsealed, static_cast<std::uint64_t>(n));
  auto r = (*c)->search_text("aa000017", 10);  // 封口段照样可搜
  ASSERT_TRUE(r);
  EXPECT_EQ(r->hits.size(), 1u);
  (*c)->close();
}

// 预算是全部分片合计的:每段封口线 = 预算 / 分片数(此前按段计 ⇒ 常驻 ≈ 预算 × 分片数)。
TEST_F(SealBudgetTest, S92BudgetSpansAllShards) {
  auto opts = whitespace_options();
  constexpr std::size_t kBudget = 256u << 10;
  opts.search_config->seal_ram_budget_bytes = kBudget;
  const std::size_t d = s92_doc_approx(key_for(0).size());
  auto c = Cask::open(tmpdir_.string(), opts, &test_registry());
  ASSERT_TRUE(c) << c.error().detail;
  const unsigned shards = test_registry().index_pool()->shard_count();
  if (shards < 2) {
    std::fprintf(stderr, "[s92] 单分片环境:本条只验预算上界,不区分按段 / 按插件计\n");
  }
  const std::uint64_t unsealed = write_and_count_unsealed(**c, 4000);
  EXPECT_LE(unsealed * d, kBudget + shards * d)
      << "unsealed=" << unsealed << " shards=" << shards << " d=" << d;
  (*c)->close();
}

// 0 = 关:回到旧行为(64K 篇以内只有 checkpoint / close 才封口)。
TEST_F(SealBudgetTest, S92ZeroBudgetDisables) {
  auto opts = whitespace_options();
  opts.search_config->seal_ram_budget_bytes = 0;
  auto c = Cask::open(tmpdir_.string(), opts, &test_registry());
  ASSERT_TRUE(c) << c.error().detail;
  EXPECT_EQ(write_and_count_unsealed(**c, 3000), 3000u);
  ASSERT_TRUE((*c)->checkpoint());
  auto stats = (*c)->segment_stats();
  ASSERT_TRUE(stats);
  std::uint64_t sealed = 0;
  for (const auto& s : *stats) sealed += s.doc_count;
  EXPECT_EQ(sealed, 3000u) << "checkpoint 照旧全量封口";
  (*c)->close();
}

// ---- S93:写入期段数收敛(下游 Astrolabe CL-31)----------------------------------------------
// 15.4.3 起预算封口每 ~预算 / 分片数 就封一个小段,合并却只在 checkpoint 静止点、每次一组;
// 只 flush_index 不 checkpoint 的写入方(下游同步 5 万篇)段数线性涨:62 段、目录 83 → 108 MB。
// S93:封口后经独占维护闭包投递收敛(不等 checkpoint),层宽 = fan_in 倍,每层 < fan_in 段。
// 判据(任何 checkpoint / close 之前):段集收敛、盘上段文件数 = 段数(被合并掉、从未提交过的
// 段当场删)。合并在维护线程上异步做,flush_index 不等它 ⇒ 有界轮询。
namespace {

unsigned s93_tier(std::uint64_t docs, std::size_t fan_in) {
  unsigned t = 0;
  for (; docs >= fan_in; docs /= fan_in) ++t;
  return t;
}

// 每层段数 < fan_in 时返回空串,否则返回违例描述。
std::string s93_unconverged(const std::vector<bitcask::text::SegmentStat>& stats,
                            std::size_t fan_in) {
  std::map<unsigned, std::size_t> tiers;
  for (const auto& s : stats) {
    if (s.doc_count > 0) ++tiers[s93_tier(s.doc_count, fan_in)];
  }
  std::string bad;
  for (const auto& [t, n] : tiers) {
    if (n >= fan_in) bad += "tier " + std::to_string(t) + " has " + std::to_string(n) + "; ";
  }
  return bad;
}

std::size_t s93_seg_files(const std::filesystem::path& dir) {
  std::size_t n = 0;
  for (const auto& e : std::filesystem::directory_iterator(dir / "bm25_segments")) {
    const auto name = e.path().filename().string();
    if (name.starts_with("seg-") && name.ends_with(".seg")) ++n;
  }
  return n;
}

}  // namespace

class SegMergeTest : public SealBudgetTest {
 protected:
  static constexpr std::size_t kFanIn = 8;  // SearchLayerConfig 缺省

  static void write_docs(Cask& c, int from, int to) {
    for (int i = from; i < to; ++i) {
      const std::string text = s92_text(i);
      bitcask::DocInput doc;
      doc.text = sv_bytes(text);
      ASSERT_TRUE(c.put_doc(sv_bytes(key_for(i)), doc, static_cast<std::uint32_t>(i)));
    }
    c.flush_index();
  }

  // 有界轮询到段集收敛(维护线程异步合并),返回最后一次的段统计。
  static std::vector<bitcask::text::SegmentStat> wait_converged(Cask& c) {
    std::vector<bitcask::text::SegmentStat> stats;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    for (;;) {
      auto r = c.segment_stats();
      EXPECT_TRUE(r);
      if (!r) return stats;
      stats = *r;
      if (s93_unconverged(stats, kFanIn).empty() ||
          std::chrono::steady_clock::now() > deadline) {
        return stats;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
  }

  static std::uint64_t total_docs(const std::vector<bitcask::text::SegmentStat>& stats) {
    std::uint64_t n = 0;
    for (const auto& s : stats) n += s.doc_count;
    return n;
  }
};

// 不 checkpoint、只 flush_index:写入期就收敛,段数有上界,合并掉的段文件不留在盘上。
TEST_F(SegMergeTest, S93SegmentsConvergeWithoutCheckpoint) {
  auto opts = whitespace_options();
  opts.search_config->seal_ram_budget_bytes = 64u << 10;  // 每段几十篇:碎段制造机
  auto c = Cask::open(tmpdir_.string(), opts, &test_registry());
  ASSERT_TRUE(c) << c.error().detail;
  constexpr int kDocs = 6000;
  write_docs(**c, 0, kDocs);
  const auto stats = wait_converged(**c);
  EXPECT_EQ(s93_unconverged(stats, kFanIn), "") << "segments=" << stats.size();
  // 上界 (fan_in − 1) × 层数;6000 篇 ⇒ 层 0..4(8^4 = 4096)。旧实现这里约 150 段。
  EXPECT_LE(stats.size(), (kFanIn - 1) * 5);
  EXPECT_GT(total_docs(stats), 0u) << "预算应已封出段";
  EXPECT_EQ(s93_seg_files(tmpdir_), stats.size()) << "被合并掉的未提交段文件应当场删除";
  auto r = (*c)->search_text("aa000017", 10);  // 合并换入的段照样可搜
  ASSERT_TRUE(r);
  EXPECT_EQ(r->hits.size(), 1u);
  r = (*c)->search_text("aa005999", 10);
  ASSERT_TRUE(r);
  EXPECT_EQ(r->hits.size(), 1u);
  (*c)->close();

  // 重开:合并结果随 close 的 checkpoint 提交,文档一篇不少。
  auto c2 = Cask::open(tmpdir_.string(), opts, &test_registry());
  ASSERT_TRUE(c2) << c2.error().detail;
  const auto st2 = wait_converged(**c2);
  EXPECT_EQ(s93_unconverged(st2, kFanIn), "");
  EXPECT_EQ(total_docs(st2), static_cast<std::uint64_t>(kDocs));
  for (int i : {0, 1234, kDocs - 1}) {
    char w[16];
    std::snprintf(w, sizeof(w), "aa%06d", i);
    auto h = (*c2)->search_text(w, 10);
    ASSERT_TRUE(h);
    EXPECT_EQ(h->hits.size(), 1u) << w;
  }
  (*c2)->close();
}

// 15.4.3 留下的碎段库(这里用 merge_fan_in = 0 造):重开后不写入也自行收敛,close 提交。
TEST_F(SegMergeTest, S93OpenConvergesLegacyFragments) {
  auto opts = whitespace_options();
  opts.search_config->seal_ram_budget_bytes = 64u << 10;
  constexpr int kDocs = 3000;
  std::size_t fragments = 0;
  {
    auto legacy = opts;
    legacy.search_config->merge_fan_in = 0;
    auto c = Cask::open(tmpdir_.string(), legacy, &test_registry());
    ASSERT_TRUE(c) << c.error().detail;
    write_docs(**c, 0, kDocs);
    (*c)->close();
  }
  {
    auto legacy = opts;
    legacy.search_config->merge_fan_in = 0;
    auto c = Cask::open(tmpdir_.string(), legacy, &test_registry());
    ASSERT_TRUE(c) << c.error().detail;
    auto st = (*c)->segment_stats();
    ASSERT_TRUE(st);
    fragments = st->size();
    (*c)->close();
  }
  ASSERT_GE(fragments, 2 * kFanIn) << "要先有一个未收敛的碎段库";

  auto c = Cask::open(tmpdir_.string(), opts, &test_registry());
  ASSERT_TRUE(c) << c.error().detail;
  const auto stats = wait_converged(**c);
  EXPECT_EQ(s93_unconverged(stats, kFanIn), "") << "fragments=" << fragments;
  EXPECT_LT(stats.size(), fragments);
  EXPECT_EQ(total_docs(stats), static_cast<std::uint64_t>(kDocs));
  (*c)->close();

  auto c2 = Cask::open(tmpdir_.string(), opts, &test_registry());
  ASSERT_TRUE(c2) << c2.error().detail;
  auto st2 = (*c2)->segment_stats();
  ASSERT_TRUE(st2);
  EXPECT_EQ(st2->size(), stats.size()) << "收敛结果应随 close 提交";
  EXPECT_EQ(s93_seg_files(tmpdir_), st2->size()) << "被合并掉的已提交段文件应随提交删除";
  auto h = (*c2)->search_text("aa002999", 10);
  ASSERT_TRUE(h);
  EXPECT_EQ(h->hits.size(), 1u);
  (*c2)->close();
}
