// S85：写锁 / merge 锁在「锁文件刚出现、pid 还没写进去」时被并发打开的另一方当成陈旧锁删掉 ⇒ 两方都拿到锁。
// 反馈：feedbacks/2026-12-03-writer-lock-empty-file-taken-as-stale-double-acquire.md（锦书经 Keelson）。
//
// 并发用例：两个线程用同一道栅栏同时 Cask::open 同一目录，必须恰好一个成功、另一个 kWriteLocked。
// 修复前（15.0.0）新目录上会出现「一方 kIo write meta failed」，已有目录上两方都成功。
// 回收用例：崩溃留下的陈旧锁（pid 不存在 / 空锁过了宽限）照旧能被接管；空锁在宽限内不接管。

#include <gtest/gtest.h>

#include <bitcask/cask.hpp>
#include <bitcask/file_lock.hpp>
#include <bitcask/index_registry.hpp>

#include "support/stale_writer_lock.hpp"
#include "support/test_paths.hpp"

#include <array>
#include <barrier>
#include <chrono>
#include <expected>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <thread>

namespace {

namespace fs = std::filesystem;
using bitcask::Cask;
using bitcask::CaskError;
using bitcask::CaskFault;
using bitcask::CaskOptions;

bitcask::oki::IndexRegistry& test_registry() {
    static bitcask::oki::IndexRegistry reg;
    return reg;
}

std::span<const std::byte> as_bytes(std::string_view s) {
    return {reinterpret_cast<const std::byte*>(s.data()), s.size()};
}

constexpr int kRounds = 200;

using OpenResult = std::expected<std::unique_ptr<Cask>, CaskFault>;

// 两个线程同时打开 dir，返回两边的结果。
std::array<OpenResult, 2> race_open(const fs::path& dir, const CaskOptions& opts) {
    std::barrier sync(2);
    std::array<OpenResult, 2> r{std::unexpected(CaskFault{CaskError::kIo, 0, "unset"}),
                                std::unexpected(CaskFault{CaskError::kIo, 0, "unset"})};
    auto go = [&](std::size_t i) {
        sync.arrive_and_wait();
        r[i] = Cask::open(dir.string(), opts, &test_registry());
    };
    std::thread a(go, 0);
    std::thread b(go, 1);
    a.join();
    b.join();
    return r;
}

// 恰好一个成功、另一个 kWriteLocked；成功的那个关掉。
void expect_single_holder(std::array<OpenResult, 2>& r, int round) {
    const int ok = int{r[0].has_value()} + int{r[1].has_value()};
    ASSERT_EQ(ok, 1) << "round " << round << "：两个都"
                     << (ok == 2 ? "拿到了锁（双写者）" : "失败：")
                     << (ok == 0 ? r[0].error().detail + " / " + r[1].error().detail : "");
    auto& bad = r[0] ? r[1] : r[0];
    ASSERT_EQ(bad.error().kind, CaskError::kWriteLocked)
        << "round " << round << "：失败的一方应是 kWriteLocked，实际：" << bad.error().detail;
    auto& good = r[0] ? r[0] : r[1];
    (*good)->close();
}

class S85WriterLockRace : public ::testing::Test {
protected:
    void SetUp() override {
        root_ = bitcask::test::unique_tmpdir("bitcask_s85") /
                ::testing::UnitTest::GetInstance()->current_test_info()->name();
        std::error_code ec;
        fs::remove_all(root_, ec);
        fs::create_directories(root_);
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(root_.parent_path(), ec);
    }

    // 建一个有数据、已正常关闭的库。
    fs::path make_library(const std::string& name) {
        const auto dir = root_ / name;
        CaskOptions opts;
        opts.read_write = true;
        auto c = Cask::open(dir.string(), opts, &test_registry());
        EXPECT_TRUE(c) << c.error().detail;
        if (c) {
            EXPECT_TRUE((*c)->put(as_bytes("k"), as_bytes("v"), 1u));
            (*c)->close();
        }
        return dir;
    }

    // 目录里除了数据 / meta 之外不该留下锁的临时文件或墓碑。
    static void expect_no_lock_leftovers(const fs::path& dir) {
        for (const auto& e : fs::directory_iterator(dir)) {
            const auto name = e.path().filename().string();
            EXPECT_EQ(name.find(".lock."), std::string::npos) << "残留：" << name;
        }
    }

    fs::path root_;
};

TEST_F(S85WriterLockRace, ConcurrentOpenOfFreshDirIsSingleWriter) {
    CaskOptions opts;
    opts.read_write = true;
    for (int round = 0; round < kRounds; ++round) {
        const auto dir = root_ / ("fresh" + std::to_string(round));
        fs::create_directories(dir);
        auto r = race_open(dir, opts);
        expect_single_holder(r, round);
        if (HasFatalFailure()) return;
        EXPECT_FALSE(fs::exists(dir / "bitcask.write.lock")) << "round " << round;
        expect_no_lock_leftovers(dir);
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
}

TEST_F(S85WriterLockRace, ConcurrentOpenOfExistingDirIsSingleWriter) {
    const auto dir = make_library("existing");
    CaskOptions opts;
    opts.read_write = true;
    for (int round = 0; round < kRounds; ++round) {
        auto r = race_open(dir, opts);
        expect_single_holder(r, round);
        if (HasFatalFailure()) return;
    }
    expect_no_lock_leftovers(dir);
}

TEST_F(S85WriterLockRace, ConcurrentMergeOnlyOpenIsSingleMerger) {
    const auto dir = make_library("merge");
    CaskOptions mo;
    mo.merge_only = true;
    for (int round = 0; round < kRounds; ++round) {
        auto r = race_open(dir, mo);
        expect_single_holder(r, round);
        if (HasFatalFailure()) return;
        EXPECT_FALSE(fs::exists(dir / "bitcask.merge.lock")) << "round " << round;
    }
    expect_no_lock_leftovers(dir);
}

// 两方同时撞上同一把崩溃留下的陈旧锁：只能有一方接管（防「A 回收后放上新锁，B 再把 A 的新锁当陈旧锁删掉」）。
TEST_F(S85WriterLockRace, ConcurrentReclaimOfStaleLockIsSingleWriter) {
    const auto dir = make_library("reclaim");
    CaskOptions opts;
    opts.read_write = true;
    for (int round = 0; round < kRounds; ++round) {
        bitcask::test::plant_stale_writer_lock(dir, dir / "1.bitcask.data");
        auto r = race_open(dir, opts);
        expect_single_holder(r, round);
        if (HasFatalFailure()) return;
    }
    expect_no_lock_leftovers(dir);
}

// 崩溃留下的陈旧锁（pid 不存在）照旧接管：写锁与 merge 锁。
TEST_F(S85WriterLockRace, StaleLockOfDeadPidIsTakenOver) {
    const auto dir = make_library("dead");
    bitcask::test::plant_stale_writer_lock(dir, dir / "1.bitcask.data");
    CaskOptions opts;
    opts.read_write = true;
    {
        auto c = Cask::open(dir.string(), opts, &test_registry());
        ASSERT_TRUE(c) << c.error().detail;
        auto v = (*c)->get(as_bytes("k"));
        ASSERT_TRUE(v.has_value());
        (*c)->close();
    }
    {
        std::ofstream(dir / "bitcask.merge.lock", std::ios::binary | std::ios::trunc) << "999999999\n0\n";
        CaskOptions mo;
        mo.merge_only = true;
        auto c = Cask::open(dir.string(), mo, &test_registry());
        ASSERT_TRUE(c) << c.error().detail;
        (*c)->close();
    }
    expect_no_lock_leftovers(dir);
}

// 空锁 = 「正在建」（旧版本写端在建文件与写 pid 之间）或崩在这两步之间。宽限内不接管，过了宽限接管。
TEST_F(S85WriterLockRace, EmptyLockIsHeldWithinGraceAndTakenOverAfter) {
    const auto dir = make_library("empty");
    CaskOptions opts;
    opts.read_write = true;
    const auto lock = dir / "bitcask.write.lock";
    { std::ofstream(lock, std::ios::binary | std::ios::trunc); }
    {
        auto c = Cask::open(dir.string(), opts, &test_registry());
        ASSERT_FALSE(c) << "刚建的空锁不能当陈旧锁删";
        EXPECT_EQ(c.error().kind, CaskError::kWriteLocked) << c.error().detail;
        EXPECT_TRUE(fs::exists(lock));
    }
    fs::last_write_time(lock, fs::file_time_type::clock::now() - std::chrono::minutes(5));
    {
        auto c = Cask::open(dir.string(), opts, &test_registry());
        ASSERT_TRUE(c) << "过了宽限的空锁应接管：" << c.error().detail;
        (*c)->close();
    }
    // merge 锁同理。
    const auto mlock = dir / "bitcask.merge.lock";
    { std::ofstream(mlock, std::ios::binary | std::ios::trunc); }
    CaskOptions mo;
    mo.merge_only = true;
    {
        auto c = Cask::open(dir.string(), mo, &test_registry());
        ASSERT_FALSE(c);
        EXPECT_EQ(c.error().kind, CaskError::kWriteLocked) << c.error().detail;
    }
    fs::last_write_time(mlock, fs::file_time_type::clock::now() - std::chrono::minutes(5));
    {
        auto c = Cask::open(dir.string(), mo, &test_registry());
        ASSERT_TRUE(c) << c.error().detail;
        (*c)->close();
    }
    expect_no_lock_leftovers(dir);
}

// 拿到的写锁一出现就带着 pid 行（不经过空文件），关库后锁与临时文件都不留。
TEST_F(S85WriterLockRace, HeldLockAlwaysCarriesPid) {
    const auto dir = make_library("pid");
    CaskOptions opts;
    opts.read_write = true;
    auto c = Cask::open(dir.string(), opts, &test_registry());
    ASSERT_TRUE(c) << c.error().detail;
    std::ifstream in(dir / "bitcask.write.lock", std::ios::binary);
    std::string first;
    std::getline(in, first);
    EXPECT_EQ(first.substr(0, first.find(' ')), std::to_string(bitcask::test::test_pid()));
    in.close();
    // 写一条 ⇒ 活跃文件建好、锁内容改写成「pid 路径」；改写后仍以 pid 开头。
    ASSERT_TRUE((*c)->put(as_bytes("k2"), as_bytes("v2"), 2u));
    std::ifstream in2(dir / "bitcask.write.lock", std::ios::binary);
    std::getline(in2, first);
    EXPECT_EQ(first.substr(0, first.find(' ')), std::to_string(bitcask::test::test_pid()));
    in2.close();
    (*c)->close();
    EXPECT_FALSE(fs::exists(dir / "bitcask.write.lock"));
    expect_no_lock_leftovers(dir);
}

}  // namespace
