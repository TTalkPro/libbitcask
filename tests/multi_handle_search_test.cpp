// 15.4.2：同一进程对带检索的目录开多个句柄（一个写者 + 任意只读句柄）。
// 此前检索侧只在第一个句柄打开时装载：后开的句柄检索缺结果；别的句柄写入的 LSN 到不了本句柄的
// 索引车道，读屏障永远等不到，检索挂死。现每个句柄各自装载，写者的每次写入送达全部句柄。
#include <gtest/gtest.h>

#include <bitcask/cask.hpp>
#include <bitcask/index_registry.hpp>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;
using bitcask::Cask;
using bitcask::CaskError;
using bitcask::CaskOptions;
using bitcask::DocInput;
using bitcask::oki::IndexRegistry;

std::span<const std::byte> bytes(std::string_view s) {
    return std::as_bytes(std::span<const char>(s.data(), s.size()));
}

enum class Mode { kRead, kWrite, kMergeOnly };

CaskOptions options(Mode m) {
    CaskOptions o;
    o.read_write = m == Mode::kWrite;
    o.merge_only = m == Mode::kMergeOnly;
    o.enable_search = true;
    o.vector_dim = 4;
    o.max_file_size = 64 * 1024;  // 多文件：合并有料，扫描途中会遇到文件被删
    bitcask::search::SearchLayerConfig cfg;
    cfg.analyzer_config.type = bitcask::text::AnalyzerType::Whitespace;
    cfg.seal_ram_budget_bytes = 32 * 1024;  // 在建段很快封口：只读句柄写盘的缺陷会现形
    o.search_config = cfg;
    return o;
}

// 有界执行：挂住即判失败并退出（挂住的线程收不回来）。
template <class F>
auto bounded(F&& f, const char* what) {
    auto fut = std::async(std::launch::async, std::forward<F>(f));
    if (fut.wait_for(std::chrono::seconds(60)) != std::future_status::ready) {
        std::fprintf(stderr, "%s: 60 s 未返回（挂住）\n", what);
        std::fflush(nullptr);
        std::_Exit(1);
    }
    return fut.get();
}

std::string key(int i) { return "k" + std::to_string(i); }

std::set<std::string> text_keys(Cask& c, std::string_view q) {
    auto r = bounded([&] { return c.search_text(q, 100000); }, "search_text");
    EXPECT_TRUE(r);
    std::set<std::string> out;
    if (r) {
        for (const auto& h : r->hits) EXPECT_TRUE(out.insert(h.key).second) << "重复命中 " << h.key;
    }
    return out;
}
std::string top_vector(Cask& c, std::vector<float> q) {
    auto r = bounded([&] { return c.search_vector(q, 1); }, "search_vector");
    EXPECT_TRUE(r);
    return r && !r->hits.empty() ? r->hits[0].key : "";
}
std::set<std::string> field_keys(Cask& c, std::string_view q) {
    auto r = bounded([&] { return c.search_fields(q, 1000); }, "search_fields");
    EXPECT_TRUE(r);
    std::set<std::string> out;
    if (r) for (const auto& h : r->hits) out.insert(h.key);
    return out;
}

std::map<std::string, std::string> dir_files(const fs::path& d) {
    std::map<std::string, std::string> out;
    for (const auto& e : fs::recursive_directory_iterator(d)) {
        if (!e.is_regular_file()) continue;
        std::ifstream f(e.path(), std::ios::binary);
        out[fs::relative(e.path(), d).string()] = {std::istreambuf_iterator<char>(f),
                                                   std::istreambuf_iterator<char>()};
    }
    return out;
}

class MultiHandleSearchTest : public ::testing::Test {
protected:
    void SetUp() override {
        const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        dir_ = fs::temp_directory_path() / (std::string("bitcask_mh_") + info->name() + "_" +
                                             std::to_string(std::random_device{}()));
        std::error_code ec;
        fs::remove_all(dir_, ec);
        fs::create_directories(dir_, ec);
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }
    std::unique_ptr<Cask> open(Mode m, IndexRegistry& reg) {
        auto c = bounded([&] { return Cask::open(dir_.string(), options(m), &reg); }, "open");
        EXPECT_TRUE(c) << (c ? "" : c.error().detail);
        return c ? std::move(*c) : nullptr;
    }
    std::unique_ptr<Cask> open(Mode m) { return open(m, reg_); }

    static void put(Cask& c, int i, std::string_view word, std::string_view field = "",
                    bool vec = true) {
        const std::string text = std::string(word) + " common n" + std::to_string(i);
        // i = 0 → 正对第 2 轴；其余散开（几乎同向的向量会让 HNSW 退化、拖慢测试）。
        const float v[4] = {i == 0 ? 0.0F : static_cast<float>(i % 97 + 1), i == 0 ? 1.0F : static_cast<float>(i % 7),
                            static_cast<float>(i % 89), static_cast<float>(i % 83)};
        DocInput d;
        d.text = bytes(text);
        if (vec) d.vector = v;
        if (!field.empty()) d.fields.emplace_back(std::string(field), bytes("inside"));
        ASSERT_TRUE(c.put_doc(bytes(key(i)), d));
    }
    void build(int n) {
        IndexRegistry reg;
        auto c = open(Mode::kWrite, reg);
        ASSERT_TRUE(c);
        for (int i = 0; i < n; ++i) put(*c, i, "old");
        c->close();
    }
    // 全新注册表 = 另一次进程启动。
    std::set<std::string> reopened(std::string_view q) {
        IndexRegistry reg;
        auto c = open(Mode::kWrite, reg);
        if (!c) return {};
        auto r = text_keys(*c, q);
        c->close();
        return r;
    }
    IndexRegistry reg_;
    fs::path dir_;
};

TEST_F(MultiHandleSearchTest, ReaderFirstThenWriter) {
    build(200);
    auto r = open(Mode::kRead);
    auto w = open(Mode::kWrite);
    ASSERT_TRUE(r && w);
    EXPECT_EQ(text_keys(*w, "common").size(), 200U);
    EXPECT_EQ(text_keys(*r, "common").size(), 200U);

    for (int i = 200; i < 250; ++i) put(*w, i, "new");
    put(*w, 0, "changed");
    ASSERT_TRUE(w->remove(bytes(key(1))));
    for (Cask* c : {w.get(), r.get()}) {
        EXPECT_EQ(text_keys(*c, "common").size(), 249U);
        EXPECT_EQ(text_keys(*c, "new").size(), 50U);
        EXPECT_EQ(text_keys(*c, "changed"), std::set<std::string>{key(0)});
        EXPECT_FALSE(text_keys(*c, "old").contains(key(0)));
        EXPECT_TRUE(text_keys(*c, "n1").empty());
        EXPECT_EQ(top_vector(*c, {0.0F, 1.0F, 0.0F, 0.0F}), key(0));
    }
    // 只读句柄先关：写者照常写、照常能搜。
    r->close();
    put(*w, 300, "later");
    EXPECT_EQ(text_keys(*w, "common").size(), 250U);
    w->close();
    EXPECT_EQ(reopened("common").size(), 250U);
}

TEST_F(MultiHandleSearchTest, WriterFirstThenReader) {
    auto w = open(Mode::kWrite);
    ASSERT_TRUE(w);
    for (int i = 0; i < 100; ++i) put(*w, i, "live", "title");
    auto r = open(Mode::kRead);  // 尚无检索 checkpoint：全部来自 data 与实时送达
    ASSERT_TRUE(r);
    EXPECT_EQ(text_keys(*r, "common").size(), 100U);
    EXPECT_EQ(field_keys(*r, "title:inside").size(), 100U);
    // 只读句柄打开之后才出现的字段名：检索与带字段的读取都要认得。
    put(*w, 100, "live", "subtitle");
    EXPECT_EQ(field_keys(*r, "subtitle:inside"), std::set<std::string>{key(100)});
    auto r2 = open(Mode::kRead);
    ASSERT_TRUE(r2);
    EXPECT_EQ(field_keys(*r2, "subtitle:inside"), std::set<std::string>{key(100)});
    // 写者先关：只读句柄仍可搜，不等永远不来的写入。
    w->close();
    EXPECT_EQ(text_keys(*r, "common").size(), 101U);
    // 同一进程里写者再开：只读句柄继续跟上。
    w = open(Mode::kWrite);
    ASSERT_TRUE(w);
    put(*w, 101, "live");
    EXPECT_EQ(text_keys(*w, "common").size(), 102U);
    EXPECT_EQ(text_keys(*r, "common").size(), 102U);
    EXPECT_EQ(text_keys(*r2, "common").size(), 102U);
}

// 写者先存检查点 / 合并 / 关库，盘上的索引都必须是完整的。
TEST_F(MultiHandleSearchTest, SecondWriterPersistsCompleteIndex) {
    build(3000);
    {
        auto r = open(Mode::kRead);
        auto w = open(Mode::kWrite);
        ASSERT_TRUE(r && w);
        for (int i = 0; i < 1000; ++i) put(*w, i, "new");
        ASSERT_TRUE(bounded([&] { return w->checkpoint(); }, "checkpoint"));
        ASSERT_TRUE(w->close_write_file());
        ASSERT_TRUE(bounded([&] { return w->compact(); }, "compact"));
        EXPECT_EQ(text_keys(*r, "common").size(), 3000U);
        EXPECT_EQ(text_keys(*r, "new").size(), 1000U);
        w->close();
    }
    EXPECT_EQ(reopened("common").size(), 3000U);
    EXPECT_EQ(reopened("new").size(), 1000U);
    EXPECT_EQ(reopened("old").size(), 2000U);
}

TEST_F(MultiHandleSearchTest, ReaderNeverTouchesDirectory) {
    build(500);
    {
        IndexRegistry reg;
        auto w = open(Mode::kWrite, reg);
        ASSERT_TRUE(w);
        w->close();
    }
    // 去掉检索 checkpoint：只读句柄必须全量重放，会越过封段阈值。
    fs::remove(dir_ / "index.manifest");
    const auto before = dir_files(dir_);
    auto r = open(Mode::kRead);
    auto r2 = open(Mode::kRead);
    ASSERT_TRUE(r && r2);
    EXPECT_EQ(text_keys(*r, "common").size(), 500U);
    EXPECT_EQ(text_keys(*r2, "common").size(), 500U);
    auto m = r->merge();
    ASSERT_FALSE(m);
    EXPECT_EQ(m.error().kind, CaskError::kReadOnly);
    r->close();
    r2->close();
    EXPECT_TRUE(dir_files(dir_) == before);
}

TEST_F(MultiHandleSearchTest, SidecarFirstThenWriterAndReader) {
    build(300);
    auto mo = open(Mode::kMergeOnly);
    auto w = open(Mode::kWrite);
    auto r = open(Mode::kRead);
    ASSERT_TRUE(mo && w && r);
    for (int i = 0; i < 100; ++i) put(*w, i, "new");
    ASSERT_TRUE(bounded([&] { return mo->merge(); }, "sidecar merge"));
    for (Cask* c : {w.get(), r.get()}) {
        EXPECT_EQ(text_keys(*c, "common").size(), 300U);
        EXPECT_EQ(text_keys(*c, "new").size(), 100U);
    }
    mo->close();
    w->close();
    r->close();
    EXPECT_EQ(reopened("common").size(), 300U);
}

// 写者不停地写 / 覆盖 / 删除 / 合并，同时反复开关只读句柄。
TEST_F(MultiHandleSearchTest, ReadersOpenWhileWriterIsBusy) {
    build(400);
    auto w = open(Mode::kWrite);
    ASSERT_TRUE(w);
    std::atomic<bool> stop{false};
    std::vector<std::thread> writers;
    constexpr int kSpan = 400;
    for (int t = 0; t < 3; ++t) {
        writers.emplace_back([&, t] {
            // 各线程写互不相交的键；每个线程先跑完一轮再看 stop。
            for (int n = 0; n < kSpan || !stop.load(); ++n) {
                const int i = 3 * (n % kSpan) + t;
                if (n % 7 == 3) {
                    auto rm = w->remove(bytes(key(i)));
                    (void)rm;  // 不存在也可以
                } else {
                    // 向量插入是单线程的：带多了会把它的队列压满，测的就只剩排队
                    //（sanitizer 下要跑几分钟）。下面的限速同理。
                    put(*w, i, "w" + std::to_string(n % 5), "", /*vec=*/n % 32 == 0);
                }
                std::this_thread::sleep_for(std::chrono::microseconds(300));
            }
        });
    }
    std::thread maint([&] {
        while (!stop.load()) {
            ASSERT_TRUE(w->merge());
            ASSERT_TRUE(w->checkpoint());
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    });
    auto keeper = open(Mode::kRead);
    for (int round = 0; round < 8; ++round) {
        auto r = open(Mode::kRead);
        if (!r) break;
        (void)text_keys(*r, "common");
        r->close();
    }
    auto last = open(Mode::kRead);
    stop.store(true);
    for (auto& t : writers) t.join();
    maint.join();
    ASSERT_TRUE(keeper && last);

    std::set<std::string> want;
    for (int i = 0; i < 3 * kSpan; ++i) {
        if (w->get(bytes(key(i)))) want.insert(key(i));
    }
    for (Cask* c : {w.get(), keeper.get(), last.get()}) {
        EXPECT_EQ(text_keys(*c, "common"), want);
        for (int v = 0; v < 5; ++v) {
            const std::string q = "w" + std::to_string(v);
            EXPECT_EQ(text_keys(*c, q), text_keys(*w, q)) << q;
        }
    }
    keeper->close();
    last->close();
    w->close();
    EXPECT_EQ(reopened("common"), want);
}

// 另一进程（= 另一注册表）的写者合并删掉旧文件，只读句柄 get 触发重建后，检索不得挂住。
TEST_F(MultiHandleSearchTest, ReaderHealedAfterForeignMergeStillSearches) {
    build(600);
    auto r = open(Mode::kRead);
    ASSERT_TRUE(r);
    {
        IndexRegistry other;
        auto w = open(Mode::kWrite, other);
        ASSERT_TRUE(w);
        for (int i = 0; i < 300; ++i) put(*w, i, "new");
        ASSERT_TRUE(w->close_write_file());
        bitcask::CompactOptions all;
        all.files = bitcask::CompactOptions::FileSelection::kAll;
        ASSERT_TRUE(bounded([&] { return w->compact(all); }, "compact"));
        w->close();
    }
    for (int i = 0; i < 600; ++i) (void)r->get(bytes(key(i)));
    // 检索视图停在打开时刻是既有约定，这里只要求返回。
    (void)text_keys(*r, "common");
}

}  // namespace
