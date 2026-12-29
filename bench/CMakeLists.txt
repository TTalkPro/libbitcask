# Google Benchmark via submodule (third_party/benchmark)
if(NOT EXISTS "${PROJECT_SOURCE_DIR}/third_party/benchmark/CMakeLists.txt")
    message(FATAL_ERROR
        "third_party/benchmark 未初始化。请运行:\n"
        "  git submodule update --init third_party/benchmark")
endif()

# Google Benchmark v1.9.x ships its own gtest dep; suppress that since we
# already pull googletest in tests/.
set(BENCHMARK_ENABLE_TESTING       OFF CACHE BOOL "" FORCE)
set(BENCHMARK_ENABLE_GTEST_TESTS   OFF CACHE BOOL "" FORCE)
set(BENCHMARK_USE_BUNDLED_GTEST    OFF CACHE BOOL "" FORCE)
set(BENCHMARK_DOWNLOAD_DEPENDENCIES OFF CACHE BOOL "" FORCE)

add_subdirectory("${PROJECT_SOURCE_DIR}/third_party/benchmark"
                 "${PROJECT_BINARY_DIR}/_deps/benchmark-build" EXCLUDE_FROM_ALL)

# Bench binary: authority + cask micro-benchmarks.
# Sanitizers are deliberately NOT linked here — perf numbers under sanitizers
# are misleading and have nothing to do with steady-state throughput.
add_executable(bitcask_bench
    cask_bench.cpp
    inverted_bench.cpp
    segment_v2_bench.cpp
    intersect_u64_proto_bench.cpp
    analyzer_bench.cpp
    hnsw_bench.cpp
    crc32_bench.cpp
    gate_bench.cpp
    merge_bench.cpp          # B1
    index_pool_bench.cpp     # B2
    range_bench.cpp          # S33-1：prefix 扫描基线 + keydir 内存探针
    bench_main.cpp
)
# AVX-512 启用验证（scalar vs SIMD 对拍）：直接调 x86 内核与 __builtin_cpu_supports，只在 x86-64 上编。
if(BITCASK_TARGET_X86_64)
    target_sources(bitcask_bench PRIVATE avx512_verify_bench.cpp)
endif()
target_include_directories(bitcask_bench PRIVATE "${PROJECT_SOURCE_DIR}/src/vector")
target_link_libraries(bitcask_bench
    PRIVATE
        benchmark::benchmark
        bitcask_index_authority
        bitcask_cask
        bitcask_bm25
        bitcask_index
        bitcask_text
        bitcask_vector
        bitcask_format
        bitcask_warnings
        TBB::tbb
)

# S44：OKI 归并写放大 / 读放大基准（OkiState 直驱，独立 main）。
add_executable(bitcask_oki_compaction_bench oki_compaction_bench.cpp)
target_link_libraries(bitcask_oki_compaction_bench
    PRIVATE
        bitcask_fileops
        bitcask_warnings
)
