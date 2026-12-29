// S90：TBB 所有权约定 + 运行时信息（C API，链 bitcask_shared）。
// 设计：designs/tbb-provider-design-zh.md §4.1。
//
// 所有权 / 冻结 / finalize 都是进程级状态 ⇒ 每个 TEST 依赖 gtest_discover_tests 的
// 「一个用例一个进程」，用例之间互不影响。
//
// 本测试程序自己也链 TBB::tbb，扮演「宿主也在用 TBB」：
//   - 共享 TBB（system / prefix / parent）：与 libbitcask.so 是同一份；
//   - 私有静态 TBB（bundled）：测试程序与 libbitcask.so 各有一份（藏符号后互不可见），
//     宿主侧的断言（global_control / finalize）对 libbitcask 那份无意义 ⇒ 跳过。

#include <gtest/gtest.h>

#include "bitcask_c.h"

#include <oneapi/tbb/global_control.h>
#include <oneapi/tbb/parallel_for.h>
#include <oneapi/tbb/version.h>

#include <cstring>
#include <filesystem>
#include <random>
#include <string>

namespace {

namespace fs = std::filesystem;

bitcask_runtime_info_t info() {
    bitcask_runtime_info_t ri;
    bitcask_runtime_info_init(&ri);
    EXPECT_EQ(bitcask_runtime_info(&ri), BITCASK_OK);
    return ri;
}

fs::path fresh_dir(const char* tag) {
    std::random_device rd;
    auto p = fs::temp_directory_path() /
             (std::string("bitcask_tbb_runtime_") + tag + "_" + std::to_string(rd()) +
              std::to_string(rd()));
    std::error_code ec;
    fs::remove_all(p, ec);
    return p;
}

// 开带 search 的库、写几条、跑一次批量查询（建索引池与 Search 池，进 TBB 并行段）后关库。
void exercise_search(const fs::path& dir) {
    bitcask_options_t opts;
    bitcask_options_init(&opts);
    opts.read_write = 1;
    opts.enable_search = 1;
    opts.analyzer_type = BITCASK_ANALYZER_WHITESPACE;
    bitcask_t* cask = nullptr;
    bitcask_fault_t fault{};
    const std::string d = dir.string();
    ASSERT_EQ(bitcask_open(d.c_str(), &opts, &cask, &fault), BITCASK_OK) << fault.detail;
    const char* docs[3] = {"hello world", "hello there", "foo bar"};
    const char* keys[3] = {"d0", "d1", "d2"};
    for (int i = 0; i < 3; ++i) {
        bitcask_doc_input_t doc;
        std::memset(&doc, 0, sizeof(doc));
        doc.text.data = docs[i];
        doc.text.size = std::strlen(docs[i]);
        bitcask_slice_t key = {keys[i], std::strlen(keys[i])};
        ASSERT_EQ(bitcask_put_doc(cask, key, &doc, 0, &fault), BITCASK_OK) << fault.detail;
    }
    bitcask_flush_index(cask);
    const char* queries[2] = {"hello", "foo"};
    bitcask_search_result_t** results = nullptr;
    ASSERT_EQ(bitcask_search_text_batch(cask, queries, 2, 10, &results, &fault), BITCASK_OK)
        << fault.detail;
    EXPECT_EQ(results[0]->count, 2u);
    EXPECT_EQ(results[1]->count, 1u);
    bitcask_search_result_batch_free(results, 2);
    bitcask_close(cask);
}

std::size_t active_parallelism() {
    return tbb::global_control::active_value(tbb::global_control::max_allowed_parallelism);
}

}  // namespace

TEST(TbbRuntime, DefaultsToLibraryAndReportsProvider) {
    const auto ri = info();
    ASSERT_NE(ri.tbb_provider, nullptr);
    const std::string provider = ri.tbb_provider;
    EXPECT_TRUE(provider == "bundled" || provider == "system" || provider == "prefix" ||
                provider == "parent")
        << provider;
    if (provider == "bundled") {
        EXPECT_EQ(ri.tbb_private, 1);
    }
    EXPECT_EQ(ri.tbb_owner, BITCASK_TBB_OWNER_LIBRARY);
    EXPECT_EQ(ri.frozen, 0);
    EXPECT_EQ(ri.index_workers, 0u);
    EXPECT_EQ(ri.search_slots, 0u);
    EXPECT_GT(ri.tbb_interface_compiled, 0);
    EXPECT_GE(ri.tbb_interface_runtime, ri.tbb_interface_compiled);
    ASSERT_NE(ri.tbb_runtime_version, nullptr);
    EXPECT_GT(std::strlen(ri.tbb_runtime_version), 0u);
    if (!ri.tbb_private) {
        // 共享 TBB：与本测试程序装上的是同一份。
        EXPECT_EQ(ri.tbb_interface_runtime, TBB_runtime_interface_version());
    }
}

TEST(TbbRuntime, RejectsUninitializedStructs) {
    bitcask_fault_t fault{};
    bitcask_runtime_options_t opts;
    std::memset(&opts, 0, sizeof(opts));  // 没经 init：struct_size = 0
    EXPECT_EQ(bitcask_runtime_configure(&opts, &fault), BITCASK_ERR_INVALID_OPTION);
    EXPECT_NE(std::strstr(fault.detail, "init"), nullptr) << fault.detail;
    EXPECT_EQ(bitcask_runtime_configure(nullptr, &fault), BITCASK_ERR_INVALID_OPTION);

    bitcask_runtime_options_init(&opts);
    // 越界的所有权值（来自 C 调用方的任意 int）：按位写入，绕开 C++ 枚举转换的未定义值。
    static_assert(sizeof(opts.tbb_owner) == sizeof(int));
    const int bogus_owner = 7;
    std::memcpy(&opts.tbb_owner, &bogus_owner, sizeof(int));
    EXPECT_EQ(bitcask_runtime_configure(&opts, &fault), BITCASK_ERR_INVALID_OPTION);

    bitcask_runtime_info_t ri;
    std::memset(&ri, 0, sizeof(ri));
    EXPECT_EQ(bitcask_runtime_info(&ri), BITCASK_ERR_INVALID_OPTION);
    EXPECT_EQ(bitcask_runtime_info(nullptr), BITCASK_ERR_INVALID_OPTION);

    bitcask_shutdown_report_t rep;
    std::memset(&rep, 0, sizeof(rep));
    fault = {};
    EXPECT_EQ(bitcask_shutdown_ex(&rep, &fault), BITCASK_ERR_INVALID_OPTION);
    EXPECT_NE(std::strstr(fault.detail, "init"), nullptr) << fault.detail;

    // 前缀读：只认得到 tbb_provider 的旧调用方，库不写越界。
    struct {
        size_t      struct_size;
        const char* tbb_provider;
        char        canary[8];
    } head{};
    head.struct_size = offsetof(bitcask_runtime_info_t, tbb_provider) + sizeof(const char*);
    std::memset(head.canary, 0x5A, sizeof(head.canary));
    ASSERT_EQ(bitcask_runtime_info(reinterpret_cast<bitcask_runtime_info_t*>(&head)), BITCASK_OK);
    EXPECT_NE(head.tbb_provider, nullptr);
    for (char c : head.canary) EXPECT_EQ(c, 0x5A);
}

TEST(TbbRuntime, HostOnPrivateTbbIsRejected) {
    if (!info().tbb_private) GTEST_SKIP() << "共享 TBB 构建：HOST 合法（见 HostOwner* 用例）";
    bitcask_fault_t fault{};
    bitcask_runtime_options_t opts;
    bitcask_runtime_options_init(&opts);
    opts.tbb_owner = BITCASK_TBB_OWNER_HOST;
    opts.search_slots = 2;
    EXPECT_EQ(bitcask_runtime_configure(&opts, &fault), BITCASK_ERR_INVALID_OPTION);
    EXPECT_NE(std::strstr(fault.detail, "private"), nullptr) << fault.detail;
    // 什么都没改。
    auto ri = info();
    EXPECT_EQ(ri.tbb_owner, BITCASK_TBB_OWNER_LIBRARY);
    EXPECT_EQ(ri.search_slots, 0u);
    // LIBRARY 照常接受，线程数照常生效（configure 不是空函数）。
    opts.tbb_owner = BITCASK_TBB_OWNER_LIBRARY;
    EXPECT_EQ(bitcask_runtime_configure(&opts, &fault), BITCASK_OK) << fault.detail;
    ri = info();
    EXPECT_EQ(ri.tbb_owner, BITCASK_TBB_OWNER_LIBRARY);
    EXPECT_EQ(ri.search_slots, 2u);
}

TEST(TbbRuntime, LibraryOwnerCapsSharedTbbWithSearchSlots) {
    if (info().tbb_private) GTEST_SKIP() << "私有静态 TBB：global_control 落在 libbitcask 自己那份，宿主看不到";
    const std::size_t before = active_parallelism();
    bitcask_fault_t fault{};
    ASSERT_EQ(bitcask_set_thread_limits(0, 2, &fault), BITCASK_OK) << fault.detail;
    EXPECT_EQ(active_parallelism(), 2u) << "LIBRARY：search_slots 经 global_control 约束整份 TBB（S90 之前的行为）";
    ASSERT_EQ(bitcask_set_thread_limits(0, 0, &fault), BITCASK_OK) << fault.detail;
    EXPECT_EQ(active_parallelism(), before);
}

TEST(TbbRuntime, HostOwnerLeavesGlobalControlAndFinalizeToHost) {
    if (info().tbb_private) GTEST_SKIP() << "私有静态 TBB：只认 LIBRARY";
    // 宿主从头到尾持一个 handle，最后由它阻塞 finalize（设计稿 §3.1 / §5 的约定）。
    tbb::task_scheduler_handle host_handle{tbb::attach{}};
    tbb::parallel_for(0, 64, [](int) {});  // 宿主自己也在用 TBB
    const std::size_t before = active_parallelism();

    bitcask_fault_t fault{};
    bitcask_runtime_options_t opts;
    bitcask_runtime_options_init(&opts);
    opts.tbb_owner = BITCASK_TBB_OWNER_HOST;
    opts.search_slots = 2;
    ASSERT_EQ(bitcask_runtime_configure(&opts, &fault), BITCASK_OK) << fault.detail;
    EXPECT_EQ(active_parallelism(), before) << "HOST：本库不建 global_control";
    // 冻结前可改；set_thread_limits 保持所有权不变。
    ASSERT_EQ(bitcask_set_thread_limits(0, 3, &fault), BITCASK_OK) << fault.detail;
    EXPECT_EQ(active_parallelism(), before);
    auto ri = info();
    EXPECT_EQ(ri.tbb_owner, BITCASK_TBB_OWNER_HOST);
    EXPECT_EQ(ri.search_slots, 3u);

    const auto dir = fresh_dir("host");
    exercise_search(dir);
    ri = info();
    EXPECT_EQ(ri.frozen, 1);
    EXPECT_EQ(active_parallelism(), before);

    // 冻结后：同值幂等，换所有权 / 换值都拒。
    opts.search_slots = 3;
    EXPECT_EQ(bitcask_runtime_configure(&opts, &fault), BITCASK_OK) << fault.detail;
    opts.tbb_owner = BITCASK_TBB_OWNER_LIBRARY;
    fault = {};
    EXPECT_EQ(bitcask_runtime_configure(&opts, &fault), BITCASK_ERR_INVALID_OPTION);
    EXPECT_NE(std::strstr(fault.detail, "already in effect"), nullptr) << fault.detail;
    EXPECT_NE(std::strstr(fault.detail, "HOST"), nullptr) << fault.detail;

    // shutdown：只停本库的线程 / arena，不 finalize ⇒ 即便宿主还持着 TBB 也返回 OK。
    bitcask_shutdown_report_t rep;
    bitcask_shutdown_report_init(&rep);
    fault = {};
    ASSERT_EQ(bitcask_shutdown_ex(&rep, &fault), BITCASK_OK) << fault.detail;
    EXPECT_EQ(rep.open_databases, 0u);
    EXPECT_EQ(rep.index_pool_joined, 1);
    EXPECT_EQ(rep.arenas_released, 1);
    EXPECT_EQ(rep.tbb_state, BITCASK_TBB_HOST_OWNED);

    // 宿主最后拆：本库已不持任何 TBB 引用（arena 已 terminate、索引池线程已 join），
    // 调用线程自己的线程局部状态由 finalize 顺手清掉 ⇒ 成功。
    EXPECT_TRUE(tbb::finalize(host_handle, std::nothrow))
        << "本库在 HOST 下 shutdown 后不应再挡住宿主的 finalize";

    std::error_code ec;
    fs::remove_all(dir, ec);
}

TEST(TbbRuntime, LibraryOwnerShutdownReportsFinalize) {
    const auto dir = fresh_dir("lib");
    exercise_search(dir);
    bitcask_shutdown_report_t rep;
    bitcask_shutdown_report_init(&rep);
    bitcask_fault_t fault{};
    ASSERT_EQ(bitcask_shutdown_ex(&rep, &fault), BITCASK_OK) << fault.detail;
    EXPECT_EQ(rep.index_pool_joined, 1);
    EXPECT_EQ(rep.arenas_released, 1);
    EXPECT_EQ(rep.tbb_state, BITCASK_TBB_FINALIZED);

    // 有库打开 ⇒ BUSY，什么都没动。
    bitcask_options_t opts;
    bitcask_options_init(&opts);
    opts.read_write = 1;
    opts.enable_search = 1;
    opts.analyzer_type = BITCASK_ANALYZER_WHITESPACE;
    bitcask_t* cask = nullptr;
    const std::string d = dir.string();
    ASSERT_EQ(bitcask_open(d.c_str(), &opts, &cask, &fault), BITCASK_OK) << fault.detail;
    bitcask_shutdown_report_init(&rep);
    EXPECT_EQ(bitcask_shutdown_ex(&rep, &fault), BITCASK_ERR_BUSY);
    EXPECT_EQ(rep.open_databases, 1u);
    EXPECT_EQ(rep.index_pool_joined, 0);
    EXPECT_EQ(rep.tbb_state, BITCASK_TBB_NOT_ATTEMPTED);
    bitcask_close(cask);

    std::error_code ec;
    fs::remove_all(dir, ec);
}
