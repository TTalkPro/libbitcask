// S90：单实例探针。宿主自己用一次 TBB，再经 C API 开带 search 的库跑一次批量查询。
// 由 tests/cmake/check_tbb_single_instance.cmake 以 TBB_VERSION=1 运行并数版本块。
#include "bitcask_c.h"

#include <oneapi/tbb/parallel_for.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <random>
#include <string>

int main() {
    tbb::parallel_for(0, 64, [](int) {});  // 宿主的 TBB 先初始化
    namespace fs = std::filesystem;
    std::random_device rd;
    const auto dir = fs::temp_directory_path() /
                     ("bitcask_tbb_probe_" + std::to_string(rd()) + std::to_string(rd()));
    bitcask_options_t opts;
    bitcask_options_init(&opts);
    opts.read_write = 1;
    opts.enable_search = 1;
    opts.analyzer_type = BITCASK_ANALYZER_WHITESPACE;
    bitcask_t* cask = nullptr;
    bitcask_fault_t fault{};
    const std::string d = dir.string();
    if (bitcask_open(d.c_str(), &opts, &cask, &fault) != BITCASK_OK) {
        std::fprintf(stderr, "open: %s\n", fault.detail);
        return 1;
    }
    const char* texts[2] = {"hello world", "foo bar"};
    const char* keys[2] = {"a", "b"};
    for (int i = 0; i < 2; ++i) {
        bitcask_doc_input_t doc;
        std::memset(&doc, 0, sizeof(doc));
        doc.text.data = texts[i];
        doc.text.size = std::strlen(texts[i]);
        bitcask_slice_t key = {keys[i], std::strlen(keys[i])};
        if (bitcask_put_doc(cask, key, &doc, 0, &fault) != BITCASK_OK) return 1;
    }
    bitcask_flush_index(cask);
    const char* queries[2] = {"hello", "foo"};
    bitcask_search_result_t** results = nullptr;
    if (bitcask_search_text_batch(cask, queries, 2, 10, &results, &fault) != BITCASK_OK) return 1;
    bitcask_search_result_batch_free(results, 2);
    bitcask_close(cask);
    std::error_code ec;
    fs::remove_all(dir, ec);
    return 0;
}
