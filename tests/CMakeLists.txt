# GoogleTest via submodule (third_party/googletest)
if(NOT EXISTS "${PROJECT_SOURCE_DIR}/third_party/googletest/CMakeLists.txt")
    message(FATAL_ERROR
        "third_party/googletest 未初始化。请运行:\n"
        "  git submodule update --init third_party/googletest")
endif()
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
add_subdirectory("${PROJECT_SOURCE_DIR}/third_party/googletest"
                 "${PROJECT_BINARY_DIR}/_deps/googletest-build" EXCLUDE_FROM_ALL)

# S37-2：测试公共 helper（support/test_paths.hpp、support/crash_child.hpp）
# 以 "support/..." 形式引用，把 tests/ 自身放进包含路径。目录级——所有测试
# 目标一致可见，免得每加一个用到 helper 的测试就补一次 include 目录。
include_directories("${CMAKE_CURRENT_SOURCE_DIR}")

# ---------------------------------------------------------------------------
# bitcask_test_crash_child — 崩溃注入测试的 exec-self 骨架 + main（S37-2）。
#
# 用它的测试目标链 GTest::gtest（**不是** gtest_main）——本库自带 main，
# 需在 InitGoogleTest 之前拦截 --bitcask-crash-child 分发。契约见
# support/crash_child.hpp。
# ---------------------------------------------------------------------------
add_library(bitcask_test_crash_child STATIC
    support/crash_child.cpp
    support/crash_main.cpp
)
target_include_directories(bitcask_test_crash_child PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(bitcask_test_crash_child
    PUBLIC  GTest::gtest
    PRIVATE bitcask_warnings bitcask_sanitizers
)

add_executable(bitcask_smoke_test smoke_test.cpp)
target_link_libraries(bitcask_smoke_test PRIVATE
    GTest::gtest_main
    bitcask_warnings
    bitcask_sanitizers
)

add_executable(bitcask_cpu_features_test cpu_features_test.cpp)
target_link_libraries(bitcask_cpu_features_test PRIVATE
    GTest::gtest_main
    bitcask_simd
    bitcask_warnings
    bitcask_sanitizers
)
# S89-3：每条 CRC32 硬件路径与 zlib 逐位对拍（x86 PCLMULQDQ / AArch64 CRC32 扩展）。
add_executable(bitcask_hw_crc32_test hw_crc32_test.cpp)
target_link_libraries(bitcask_hw_crc32_test PRIVATE
    GTest::gtest_main
    bitcask_simd
    bitcask_warnings
    bitcask_sanitizers
)
# S89：SIMD 内核（BM25 / HNSW 点积·L2 / 向量归一化）逐项对拍 scalar。内核声明在 src/ 下的
# 内部头里，所以本 target 单独带上 src/ include 路径。
add_executable(bitcask_simd_kernels_test simd_kernels_test.cpp)
target_include_directories(bitcask_simd_kernels_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(bitcask_simd_kernels_test PRIVATE
    GTest::gtest_main
    bitcask_vector
    bitcask_vector_plugin
    bitcask_bm25
    bitcask_simd
    bitcask_warnings
    bitcask_sanitizers
)
add_executable(bitcask_codec_test codec_test.cpp)
target_link_libraries(bitcask_codec_test PRIVATE
    GTest::gtest_main
    bitcask_format
    bitcask_warnings
    bitcask_sanitizers
)

add_executable(bitcask_posix_file_test posix_file_test.cpp)
target_link_libraries(bitcask_posix_file_test PRIVATE
    GTest::gtest_main
    bitcask_io
    bitcask_warnings
    bitcask_sanitizers
)

# P0：窄路径 = UTF-8 的库级约定。链 fileops 是为了用 scan_dir 覆盖
# 「directory_iterator 产出的真·宽路径转窄」这条形态（见文件头）。
add_executable(bitcask_path_utf8_test path_utf8_test.cpp)
target_link_libraries(bitcask_path_utf8_test PRIVATE
    GTest::gtest_main
    bitcask_fileops
    bitcask_warnings
    bitcask_sanitizers
)

add_executable(bitcask_file_lock_test file_lock_test.cpp)
target_link_libraries(bitcask_file_lock_test PRIVATE
    GTest::gtest_main
    bitcask_io
    bitcask_warnings
    bitcask_sanitizers
)

add_executable(bitcask_index_test index_test.cpp)
target_link_libraries(bitcask_index_test PRIVATE
    GTest::gtest_main
    bitcask_index
    bitcask_warnings
    bitcask_sanitizers
)

add_executable(bitcask_data_file_test data_file_test.cpp)
target_link_libraries(bitcask_data_file_test PRIVATE
    GTest::gtest_main
    bitcask_fileops
    bitcask_warnings
    bitcask_sanitizers
)

add_executable(bitcask_oki_run_v2_test oki_run_v2_test.cpp)
target_link_libraries(bitcask_oki_run_v2_test PRIVATE
    GTest::gtest_main
    bitcask_fileops
    bitcask_warnings
    bitcask_sanitizers
)

add_executable(bitcask_oki_run_test oki_run_test.cpp)
target_link_libraries(bitcask_oki_run_test PRIVATE
    GTest::gtest_main
    bitcask_fileops
    bitcask_warnings
    bitcask_sanitizers
)

add_executable(bitcask_scanner_test scanner_test.cpp)
target_link_libraries(bitcask_scanner_test PRIVATE
    GTest::gtest_main
    bitcask_fileops
    bitcask_warnings
    bitcask_sanitizers
)

# NOTE(V1): legacy 测试 keydir*/merge*/cask/NIF 已移除（见 cpp/CMakeLists.txt）。

add_executable(bitcask_analyzer_test analyzer_test.cpp)
target_link_libraries(bitcask_analyzer_test PRIVATE
    GTest::gtest_main
    bitcask_text
    bitcask_warnings
    bitcask_sanitizers
)
# analyzer_test.cpp 直接 include 了**生成的** detail/inert_table.hpp（
# NfkcInert.TableOracleExhaustive 拿它跟 ICU 对拍）。generate_inert_table 现在是
# add_custom_target(ALL)，不再是 add_custom_command(OUTPUT ...)——后者会让每个
# 消费该文件的目标经**文件**拿到隐式依赖，前者只剩 add_dependencies 这一条显式
# 边。链接 bitcask_text 不够：那只保证 bitcask_text 自己排在生成之后，管不到本
# 目标自己的 TU 何时编译。少了这条边，ninja 可以在同一次构建里先编完
# analyzer_test.cpp、最后才重新生成表 —— 于是本次构建产出的二进制是拿**旧表**
# 编的，要再构建一次才对。实测复现过：表从 0 条目恢复成 1219 条目那次构建，
# 表的重新生成排在 [4/4]，而测试早已编完，TableOracleExhaustive 于是红在
# cp=U+80。
add_dependencies(bitcask_analyzer_test generate_inert_table)

# S38：ICU 编码转换层（GB18030 等 → UTF-8）。
add_executable(bitcask_text_encoding_test text_encoding_test.cpp)
target_link_libraries(bitcask_text_encoding_test PRIVATE
    GTest::gtest_main
    bitcask_text
    bitcask_warnings
    bitcask_sanitizers
)

add_executable(bitcask_porter_stemmer_test porter_stemmer_test.cpp)
target_link_libraries(bitcask_porter_stemmer_test PRIVATE
    GTest::gtest_main
    bitcask_text
    bitcask_warnings
    bitcask_sanitizers
)

add_executable(bitcask_stemming_analyzer_test stemming_analyzer_test.cpp)
target_link_libraries(bitcask_stemming_analyzer_test PRIVATE
    GTest::gtest_main
    bitcask_text
    bitcask_warnings
    bitcask_sanitizers
)

add_executable(bitcask_segment_v2_test segment_v2_test.cpp)
target_link_libraries(bitcask_segment_v2_test PRIVATE
    GTest::gtest_main
    bitcask_bm25
    bitcask_warnings
    bitcask_sanitizers
)

add_executable(bitcask_inverted_test inverted_test.cpp)
target_link_libraries(bitcask_inverted_test PRIVATE
    GTest::gtest_main
    bitcask_bm25
    bitcask_text
    bitcask_warnings
    bitcask_sanitizers
)

add_executable(bitcask_jieba_analyzer_test jieba_analyzer_test.cpp)
target_link_libraries(bitcask_jieba_analyzer_test PRIVATE
    GTest::gtest_main
    bitcask_text
    bitcask_warnings
    bitcask_sanitizers
)
# 注入 cppjieba 词典目录的真实路径，替代源码里硬编码的 /tmp 旧构建路径。
target_compile_definitions(bitcask_jieba_analyzer_test PRIVATE
    BITCASK_JIEBA_DICT_DIR="${BITCASK_JIEBA_DICT_DIR}")

add_executable(bitcask_cask_docvalue_test cask_docvalue_test.cpp)
target_link_libraries(bitcask_cask_docvalue_test PRIVATE
    GTest::gtest_main
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)
target_compile_definitions(bitcask_cask_docvalue_test PRIVATE
    BITCASK_JIEBA_DICT_DIR="${BITCASK_JIEBA_DICT_DIR}")

# S52：旧段集打不开时从零重建（新段落在库目录，⛔ 进程当前目录）
add_executable(bitcask_search_segment_fallback_test search_segment_fallback_test.cpp)
target_link_libraries(bitcask_search_segment_fallback_test PRIVATE
    GTest::gtest_main
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)

# S55：分析器配置进 meta（C2）、按记录打开、ngram 高亮偏移、高亮器区间合并
add_executable(bitcask_analyzer_record_test analyzer_record_test.cpp)
target_link_libraries(bitcask_analyzer_record_test PRIVATE
    GTest::gtest_main
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)

# S62：meta 字符串数组（反馈 2026-11-13 #4）+ bitcask.meta v7 纪元门禁
add_executable(bitcask_s62_meta_multivalue_test s62_meta_multivalue_test.cpp)
target_link_libraries(bitcask_s62_meta_multivalue_test PRIVATE
    GTest::gtest_main
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)

# S60 / S61：逐字段片段 + 文档部分更新（反馈 2026-11-13 #1 后半 / #3）
add_executable(bitcask_s60_s61_doc_ops_test s60_s61_doc_ops_test.cpp)
target_link_libraries(bitcask_s60_s61_doc_ops_test PRIVATE
    GTest::gtest_main
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)

# S59：跨进程 merge_only 旁车合并后写者读被搬走的 key（受控重建自愈）
add_executable(bitcask_s59_cross_process_sidecar_test s59_cross_process_sidecar_test.cpp)
target_link_libraries(bitcask_s59_cross_process_sidecar_test PRIVATE
    GTest::gtest_main
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)

# 15.4.2：同进程多句柄检索（各句柄自载 + 写入送达全部句柄）
add_executable(bitcask_multi_handle_search_test multi_handle_search_test.cpp)
target_link_libraries(bitcask_multi_handle_search_test PRIVATE
    GTest::gtest_main
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)

# S58：检索库 merge_only 旁车合并不再挂死、不改写写者的 search.ckpt
add_executable(bitcask_s58_merge_only_search_test s58_merge_only_search_test.cpp)
target_link_libraries(bitcask_s58_merge_only_search_test PRIVATE
    GTest::gtest_main
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)

# S57：jieba 缺词典不 abort + needs_merge 用实时账本
add_executable(bitcask_s57_feedback_test s57_feedback_test.cpp)
target_link_libraries(bitcask_s57_feedback_test PRIVATE
    GTest::gtest_main
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)
target_compile_definitions(bitcask_s57_feedback_test PRIVATE
    BITCASK_JIEBA_DICT_DIR="${BITCASK_JIEBA_DICT_DIR}")

# S56：search_fields 打分口径（每字段跨段统计 + 字段自身 dl）
add_executable(bitcask_search_fields_scoring_test search_fields_scoring_test.cpp)
target_link_libraries(bitcask_search_fields_scoring_test PRIVATE
    GTest::gtest_main
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)

# S53：冷文档高亮（ColdText::kLoad 从存储读回正文补片段）
add_executable(bitcask_search_highlight_cold_test search_highlight_cold_test.cpp)
target_link_libraries(bitcask_search_highlight_cold_test PRIVATE
    GTest::gtest_main
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)

add_executable(bitcask_oki_range_test oki_range_test.cpp)
target_link_libraries(bitcask_oki_range_test PRIVATE
    GTest::gtest_main
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)

add_executable(bitcask_oki_recovery_test oki_recovery_test.cpp)
target_link_libraries(bitcask_oki_recovery_test PRIVATE
    GTest::gtest
    bitcask_test_crash_child
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)

add_executable(bitcask_oki_levelb_test oki_levelb_test.cpp)
target_link_libraries(bitcask_oki_levelb_test PRIVATE
    GTest::gtest
    bitcask_test_crash_child
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)

# S43-0：OKI-only 外部语义守门（lifecycle / Level B 冷视图 / atomic batch /
# data-only reopen）。完整并发与崩溃矩阵由 S43-10 收口。
# S44：OKI 归并选段策略（纯函数）与分级归并 / 读视图不可变发布的模型对拍、
# 并发守门（两道归并、取消、背压、跨进程 load）。
add_executable(bitcask_oki_compaction_policy_test oki_compaction_policy_test.cpp)
target_link_libraries(bitcask_oki_compaction_policy_test PRIVATE
    GTest::gtest_main
    bitcask_fileops
    bitcask_warnings
    bitcask_sanitizers
)
add_executable(bitcask_oki_compaction_model_test oki_compaction_model_test.cpp)
target_link_libraries(bitcask_oki_compaction_model_test PRIVATE
    GTest::gtest_main
    bitcask_fileops
    bitcask_warnings
    bitcask_sanitizers
)

# 一写多读基础件（SnapshotCell / SeqGate，header-only）。
add_executable(bitcask_sync_primitives_test sync_primitives_test.cpp)
target_link_libraries(bitcask_sync_primitives_test PRIVATE
    GTest::gtest_main
    bitcask_fileops
    bitcask_warnings
    bitcask_sanitizers
)

# OKI 审查修复回归：崩溃 tail 补回、归并保元数据、merge 墓碑/TTL 不复活、
# 等 ord 选 merge 副本、Level A 干净重开不重建。
add_executable(bitcask_oki_regression_test oki_regression_test.cpp)
target_link_libraries(bitcask_oki_regression_test PRIVATE
    GTest::gtest_main
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)

add_executable(bitcask_oki_only_contract_test oki_only_contract_test.cpp)
target_link_libraries(bitcask_oki_only_contract_test PRIVATE
    GTest::gtest_main
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)

# S43-10：发布前 rollout gate。集中固化随机 reference model 和 S43-0
# K1-K15 崩溃/提交点语义；细粒度 CRC、并发与 merge 竞态仍由专项测试守门。
add_executable(bitcask_s43_rollout_gate_test s43_rollout_gate_test.cpp)
target_link_libraries(bitcask_s43_rollout_gate_test PRIVATE
    GTest::gtest
    bitcask_test_crash_child
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)

add_executable(bitcask_atomic_batch_test atomic_batch_test.cpp)
target_link_libraries(bitcask_atomic_batch_test PRIVATE
    GTest::gtest_main
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)

# S63：原子批对并发读者的一次性可见性契约。
add_executable(bitcask_atomic_batch_visibility_test atomic_batch_visibility_test.cpp)
target_link_libraries(bitcask_atomic_batch_visibility_test PRIVATE
    GTest::gtest_main
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)

# S38：meta 里的 Unicode 数据版本记录与重开比对告警。
add_executable(bitcask_meta_unicode_version_test meta_unicode_version_test.cpp)
target_link_libraries(bitcask_meta_unicode_version_test PRIVATE
    GTest::gtest_main
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)

add_executable(bitcask_txn_test txn_test.cpp)
target_link_libraries(bitcask_txn_test PRIVATE
    GTest::gtest
    bitcask_test_crash_child
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)

# W1 cloexec + B3 两进程写锁争用（exec-self 骨架）。
if(NOT WIN32)
    add_executable(bitcask_process_isolation_test process_isolation_test.cpp)
    target_link_libraries(bitcask_process_isolation_test PRIVATE
        GTest::gtest
        bitcask_test_crash_child
        bitcask_cask
        bitcask_warnings
        bitcask_sanitizers
    )
endif()

add_executable(bitcask_crash_recovery_test crash_recovery_test.cpp)
target_link_libraries(bitcask_crash_recovery_test PRIVATE
    GTest::gtest
    bitcask_test_crash_child
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)

add_executable(bitcask_merge_concurrent_writer_test merge_concurrent_writer_test.cpp)
target_link_libraries(bitcask_merge_concurrent_writer_test PRIVATE
    GTest::gtest_main
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)

add_executable(bitcask_checkpoint_recovery_test checkpoint_recovery_test.cpp)
target_link_libraries(bitcask_checkpoint_recovery_test PRIVATE
    GTest::gtest_main
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)


# S19-3：SearchLayer shim 测试夹具（原产品 bitcask_search 目标降级至此）。
# 聚合 docmap+TextPlugin+VectorPlugin+HybridSearcher 的兼容门面 + legacy
# 统一 search.ckpt 读写端——save 半边专供迁移测试生成 pre-S17 格式文件。
add_library(bitcask_search_shim STATIC support/search_layer.cpp)
target_include_directories(bitcask_search_shim PUBLIC support)
target_link_libraries(bitcask_search_shim
    PUBLIC  bitcask_hybrid
    PRIVATE bitcask_warnings bitcask_sanitizers
)

add_executable(bitcask_search_layer_test search_layer_test.cpp)
target_link_libraries(bitcask_search_layer_test PRIVATE
    GTest::gtest_main
    bitcask_search_shim
    bitcask_warnings
    bitcask_sanitizers
)

add_executable(bitcask_highlighter_test highlighter_test.cpp)
target_link_libraries(bitcask_highlighter_test PRIVATE
    GTest::gtest_main
    bitcask_text_plugin   # S24-B4：TextPlugin 直连（docmap 经 PUBLIC 传递）
    bitcask_warnings
    bitcask_sanitizers
)

add_executable(bitcask_wildcard_test wildcard_test.cpp)
target_link_libraries(bitcask_wildcard_test PRIVATE
    GTest::gtest_main
    bitcask_bm25
    bitcask_text_plugin   # S24-B4：TextPlugin 直连（docmap 经 PUBLIC 传递）
    bitcask_text
    bitcask_warnings
    bitcask_sanitizers
)

add_executable(bitcask_synonym_test synonym_test.cpp)
target_link_libraries(bitcask_synonym_test PRIVATE
    GTest::gtest_main
    bitcask_text_plugin   # S24-B4：TextPlugin 直连（docmap 经 PUBLIC 传递）
    bitcask_text
    bitcask_warnings
    bitcask_sanitizers
)

add_executable(bitcask_fuzzy_test fuzzy_test.cpp)
target_link_libraries(bitcask_fuzzy_test PRIVATE
    GTest::gtest_main
    bitcask_bm25
    bitcask_text_plugin   # S24-B4：TextPlugin 直连（docmap 经 PUBLIC 传递）
    bitcask_text
    bitcask_warnings
    bitcask_sanitizers
)

add_executable(bitcask_hnsw_test hnsw_test.cpp)
target_link_libraries(bitcask_hnsw_test PRIVATE
    GTest::gtest_main
    bitcask_vector
    bitcask_warnings
    bitcask_sanitizers
)

add_executable(bitcask_diskann_test diskann_test.cpp)
target_link_libraries(bitcask_diskann_test PRIVATE
    GTest::gtest_main
    bitcask_vector
    bitcask_warnings
    bitcask_sanitizers
)

add_executable(bitcask_ivf_rq_test ivf_rq_test.cpp)
target_link_libraries(bitcask_ivf_rq_test PRIVATE
    GTest::gtest_main
    bitcask_vector
    bitcask_warnings
    bitcask_sanitizers
)

add_executable(bitcask_diskann_plugin_test diskann_plugin_test.cpp)
target_link_libraries(bitcask_diskann_plugin_test PRIVATE
    GTest::gtest_main
    bitcask_vector_plugin
    bitcask_warnings
    bitcask_sanitizers
)

add_executable(bitcask_ivf_plugin_test ivf_plugin_test.cpp)
target_link_libraries(bitcask_ivf_plugin_test PRIVATE
    GTest::gtest_main
    bitcask_vector_plugin
    bitcask_warnings
    bitcask_sanitizers
)

include(GoogleTest)

# C1:TSan 下给所有测试注入 suppression 文件(见 cmake/tsan.supp 头注释:
# TBB 的 fence 同步对 TSan 不可见,插桩自编 oneTBB 后仍有残余假阳性)。
# 动态 libtsan 不回调二进制内的 __tsan_default_suppressions,env 是
# 唯一可靠通道。
# detect_deadlocks=1 固化(屏障 v2 验收门禁):索引屏障曾因同时持
# 大量锁撞 TSan 死锁检测器 64 持锁硬上限崩溃,该开关保证回归可见。
set(_bitcask_test_props "")
if(BITCASK_SANITIZE MATCHES "thread")
    set(_bitcask_test_props PROPERTIES ENVIRONMENT
        "TSAN_OPTIONS=suppressions=${PROJECT_SOURCE_DIR}/cmake/tsan.supp:detect_deadlocks=1")
endif()
# gtest 发现阶段（构建期跑一遍测试程序列用例）缺省上限 5 秒，不够：macOS 上新链出来的可执行文件 / dylib 首次
# 装载要过系统安全扫描，实测能超过它（之后再跑只要 0.01 秒）；Windows CI 满载时也撞过。超时会让**构建**失败
# （"Process terminated due to timeout"）。只是上限，放宽不拖慢正常构建，故不分平台。
# Windows 补充（2026-12-29 本机实测）：MSVC + ninja -j16 与 MSBuild 编 ICU 并行时，新 exe 首启被 Defender
# 扫描 + 高负载拖过 5 s（lsn_tracker 等测试在构建期发现阶段超时），同样由这个 60 s 上限兜住。
list(PREPEND _bitcask_test_props DISCOVERY_TIMEOUT 60)
gtest_discover_tests(bitcask_smoke_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_cpu_features_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_hw_crc32_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_simd_kernels_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_codec_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_posix_file_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_path_utf8_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_file_lock_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_index_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_search_segment_fallback_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_search_highlight_cold_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_search_fields_scoring_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_s57_feedback_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_multi_handle_search_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_s58_merge_only_search_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_s59_cross_process_sidecar_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_s60_s61_doc_ops_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_s62_meta_multivalue_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_analyzer_record_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_data_file_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_oki_run_v2_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_oki_run_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_oki_recovery_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_oki_only_contract_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_oki_regression_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_sync_primitives_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_oki_compaction_policy_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_oki_compaction_model_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_s43_rollout_gate_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_oki_levelb_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_oki_range_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_scanner_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_analyzer_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_text_encoding_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_meta_unicode_version_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_porter_stemmer_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_stemming_analyzer_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_inverted_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_segment_v2_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_jieba_analyzer_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_cask_docvalue_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_atomic_batch_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_atomic_batch_visibility_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_txn_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_crash_recovery_test ${_bitcask_test_props})
if(NOT WIN32)
    gtest_discover_tests(bitcask_process_isolation_test ${_bitcask_test_props})
endif()
gtest_discover_tests(bitcask_merge_concurrent_writer_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_checkpoint_recovery_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_search_layer_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_highlighter_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_wildcard_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_synonym_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_fuzzy_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_hnsw_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_diskann_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_ivf_rq_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_diskann_plugin_test ${_bitcask_test_props})
gtest_discover_tests(bitcask_ivf_plugin_test ${_bitcask_test_props})

# S15-1：plugin_api 头自包含测试——只链 bitcask_plugin_api（+gtest），
# 编译通过即证明接口层对 search/bm25/vector 零依赖。
add_executable(bitcask_plugin_api_test plugin_api_test.cpp)
target_link_libraries(bitcask_plugin_api_test PRIVATE
    GTest::gtest_main
    bitcask_plugin_api
    bitcask_warnings
    bitcask_sanitizers
)
gtest_discover_tests(bitcask_plugin_api_test ${_bitcask_test_props})

# S15-4：插件契约 Mock 测试——不链 search（thread_pool.hpp 已去搜索化），
# 守护 IndexPool 分发通路对 CaskPlugin 的契约。S16-2 增链 bitcask_index
# （docmap 宿主服务）以验证「宿主先 apply DocMap、再广播插件」顺序不变量。
# S19-1：Searcher 门面等价测试。
add_executable(bitcask_searcher_test searcher_test.cpp)
target_link_libraries(bitcask_searcher_test PRIVATE
    GTest::gtest_main
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)
gtest_discover_tests(bitcask_searcher_test ${_bitcask_test_props})

# 下游反馈 2026-10-06：meta filter 补取 / 迭代器 want_meta + filter。
add_executable(bitcask_meta_filter_query_test meta_filter_query_test.cpp)
target_link_libraries(bitcask_meta_filter_query_test PRIVATE
    GTest::gtest_main
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)
gtest_discover_tests(bitcask_meta_filter_query_test ${_bitcask_test_props})

# 下游反馈 2026-11-16：迭代器用过之后再写，flush_index 不得卡死（ord 空洞）。
add_executable(bitcask_flush_after_iter_test flush_after_iter_test.cpp)
target_link_libraries(bitcask_flush_after_iter_test PRIVATE
    GTest::gtest_main
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)
gtest_discover_tests(bitcask_flush_after_iter_test ${_bitcask_test_props})

# S75：CaskIter::next_batch_view（免分配批视图）
add_executable(bitcask_iter_batch_view_test iter_batch_view_test.cpp)
target_link_libraries(bitcask_iter_batch_view_test PRIVATE
    GTest::gtest_main
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)
gtest_discover_tests(bitcask_iter_batch_view_test ${_bitcask_test_props})

# S75-3：range 半边的免分配批视图（CaskRangeIter::next_batch_view）。
add_executable(bitcask_range_batch_view_test range_batch_view_test.cpp)
target_link_libraries(bitcask_range_batch_view_test PRIVATE
    GTest::gtest_main
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)
gtest_discover_tests(bitcask_range_batch_view_test ${_bitcask_test_props})

# 下游反馈 2026-10-06：原子批 / TxnCask 收结构化文档（kPutDoc）。
add_executable(bitcask_atomic_batch_doc_test atomic_batch_doc_test.cpp)
target_link_libraries(bitcask_atomic_batch_doc_test PRIVATE
    GTest::gtest_main
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)
gtest_discover_tests(bitcask_atomic_batch_doc_test ${_bitcask_test_props})

# S46（下游反馈 2026-11-17）：原子批前置条件（按 LSN 的乐观并发）。
add_executable(bitcask_conditional_batch_test conditional_batch_test.cpp)
target_link_libraries(bitcask_conditional_batch_test PRIVATE
    GTest::gtest_main
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)
gtest_discover_tests(bitcask_conditional_batch_test ${_bitcask_test_props})

# S18-11：插件级测试（flush/open 自治、replay 路由、归一化契约）。
add_executable(bitcask_text_plugin_test text_plugin_test.cpp)
target_link_libraries(bitcask_text_plugin_test PRIVATE
    GTest::gtest_main
    bitcask_text_plugin
    bitcask_docmap
    bitcask_warnings
    bitcask_sanitizers
)
gtest_discover_tests(bitcask_text_plugin_test ${_bitcask_test_props})

add_executable(bitcask_vector_plugin_test vector_plugin_test.cpp)
target_link_libraries(bitcask_vector_plugin_test PRIVATE
    GTest::gtest_main
    bitcask_vector_plugin
    bitcask_bm25   # DocTable/meta_filter 头 + MetaFilter 求值符号
    bitcask_warnings
    bitcask_sanitizers
)
gtest_discover_tests(bitcask_vector_plugin_test ${_bitcask_test_props})

add_executable(bitcask_plugin_contract_test plugin_contract_test.cpp)
target_link_libraries(bitcask_plugin_contract_test PRIVATE
    GTest::gtest_main
    bitcask_plugin_api
    bitcask_index
    bitcask_merge     # S18-11：merge 广播契约（run_merge 直调 + mock 插件）
    bitcask_index_authority
    bitcask_fileops
    bitcask_warnings
    bitcask_sanitizers
    TBB::tbb
)
gtest_discover_tests(bitcask_plugin_contract_test ${_bitcask_test_props})

# S45-0：索引管线活性（池层乱序死锁 + 对照组、大 put_batch × 并发 put、
# close 有界等待）。designs/index-pipeline-unordered-design-zh.md。
add_executable(bitcask_index_pool_liveness_test index_pool_liveness_test.cpp)
target_link_libraries(bitcask_index_pool_liveness_test PRIVATE
    GTest::gtest_main
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)
gtest_discover_tests(bitcask_index_pool_liveness_test ${_bitcask_test_props})

# S45-2：乱序应用下 key+LSN 裁决与幂等的模型对拍（含对照组）。
add_executable(bitcask_index_unordered_apply_test index_unordered_apply_test.cpp)
target_link_libraries(bitcask_index_unordered_apply_test PRIVATE
    GTest::gtest_main
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)
gtest_discover_tests(bitcask_index_unordered_apply_test ${_bitcask_test_props})

# S45-A：向量 key+LSN 定位表持久化（不依赖 docmap 重建）。
add_executable(bitcask_vector_key_persist_test vector_key_persist_test.cpp)
target_link_libraries(bitcask_vector_key_persist_test PRIVATE
    GTest::gtest_main
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)
gtest_discover_tests(bitcask_vector_key_persist_test ${_bitcask_test_props})

# S45-7：checkpoint / close 时分片 building 小段先合并再落盘。
add_executable(bitcask_shard_segment_merge_test shard_segment_merge_test.cpp)
target_link_libraries(bitcask_shard_segment_merge_test PRIVATE
    GTest::gtest_main
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)
gtest_discover_tests(bitcask_shard_segment_merge_test ${_bitcask_test_props})

# S45-3：LSN 完成跟踪器。
add_executable(bitcask_lsn_tracker_test lsn_tracker_test.cpp)
target_link_libraries(bitcask_lsn_tracker_test PRIVATE
    GTest::gtest_main
    bitcask_warnings
    bitcask_sanitizers
)
target_include_directories(bitcask_lsn_tracker_test PRIVATE
    "${PROJECT_SOURCE_DIR}/include")
gtest_discover_tests(bitcask_lsn_tracker_test ${_bitcask_test_props})

# S45-5：分片执行器下的崩溃恢复（并发写中崩溃 → 重开索引与 KV 一致）。
add_executable(bitcask_index_crash_recovery_test index_crash_recovery_test.cpp)
target_link_libraries(bitcask_index_crash_recovery_test PRIVATE
    GTest::gtest
    bitcask_test_crash_child
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)
gtest_discover_tests(bitcask_index_crash_recovery_test ${_bitcask_test_props})

add_executable(bitcask_thread_pool_test thread_pool_test.cpp)
target_link_libraries(bitcask_thread_pool_test PRIVATE
    GTest::gtest_main
    bitcask_hybrid
    bitcask_warnings
    bitcask_sanitizers
    TBB::tbb
)
gtest_discover_tests(bitcask_thread_pool_test ${_bitcask_test_props})

# 6.6.0：进程级线程数上限。冻结状态进程级不可逆 → 独占可执行文件。
add_executable(bitcask_thread_limits_test thread_limits_test.cpp)
target_link_libraries(bitcask_thread_limits_test PRIVATE
    GTest::gtest_main
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)
gtest_discover_tests(bitcask_thread_limits_test ${_bitcask_test_props})

# 6.7.0：bitcask_shutdown。tbb::finalize 是进程级状态变化 → 独占可执行文件。
# 只走 C API（链 bitcask_shared）；TBB::tbb 仅供用例自己进一次并行段，模拟
# 宿主线程池里持 TBB 线程局部状态的常驻线程。
add_executable(bitcask_c_api_shutdown_test c_api_shutdown_test.cpp)
target_link_libraries(bitcask_c_api_shutdown_test PRIVATE
    GTest::gtest_main
    bitcask_shared
    TBB::tbb
    bitcask_warnings
    bitcask_sanitizers
)
gtest_discover_tests(bitcask_c_api_shutdown_test ${_bitcask_test_props})

# S90：TBB 所有权约定（LIBRARY / HOST）+ bitcask_runtime_info + bitcask_shutdown_ex。
# 所有权 / 冻结 / finalize 是进程级状态 ⇒ 靠 gtest_discover_tests 一个用例一个进程。
# 只走 C API；TBB::tbb 让测试程序扮演「宿主也在用 TBB」（bundled 下是它自己的一份）。
add_executable(bitcask_tbb_runtime_test tbb_runtime_test.cpp)
target_link_libraries(bitcask_tbb_runtime_test PRIVATE
    GTest::gtest_main
    bitcask_shared
    TBB::tbb
    bitcask_warnings
    bitcask_sanitizers
)
gtest_discover_tests(bitcask_tbb_runtime_test ${_bitcask_test_props})

# S90-3 / S90-5：查询内并行不排到被占满的 Search 池后面；TBB 运行时版本比较。
# C++ 内部接口（search_arena / thread_limits）⇒ 链 bitcask_cask。
add_executable(bitcask_tbb_isolation_test tbb_isolation_test.cpp)
target_link_libraries(bitcask_tbb_isolation_test PRIVATE
    GTest::gtest_main
    bitcask_cask
    TBB::tbb
    bitcask_warnings
    bitcask_sanitizers
)
gtest_discover_tests(bitcask_tbb_isolation_test ${_bitcask_test_props})

# S90：TBB_VERSION=1 数进程里初始化了几份 oneTBB——共享 TBB 恰好 1 份，私有静态 TBB 恰好 2 份
# （测试程序一份 + libbitcask.so 藏起来的一份）。
add_executable(bitcask_tbb_single_instance_probe tbb_single_instance_probe.cpp)
target_link_libraries(bitcask_tbb_single_instance_probe PRIVATE
    bitcask_shared
    TBB::tbb
    bitcask_warnings
    bitcask_sanitizers
)
if(BITCASK_TBB_PRIVATE)
    set(_bitcask_tbb_copies 2)
else()
    set(_bitcask_tbb_copies 1)
endif()
add_test(NAME TbbProvider.SingleInstance
    COMMAND ${CMAKE_COMMAND} -DEXE=$<TARGET_FILE:bitcask_tbb_single_instance_probe>
            -DEXPECT=${_bitcask_tbb_copies}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/check_tbb_single_instance.cmake)

# S90-7：私有静态 TBB 时 libbitcask.so / .dylib 只导出 bitcask_*（Windows 本就只导出
# __declspec(dllexport)，不在此查）。
if(BITCASK_TBB_PRIVATE AND UNIX AND CMAKE_NM)
    add_test(NAME TbbProvider.NoTbbExports
        COMMAND ${CMAKE_COMMAND} -DNM=${CMAKE_NM} -DMACHO=$<BOOL:${APPLE}> -DLIB=$<TARGET_FILE:bitcask_shared>
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/check_no_tbb_exports.cmake)
endif()

# S90-6：prefix / parent（共享 TBB）时 libbitcask.so 只带 $ORIGIN，NEEDED 里有 libtbb。
if(BITCASK_TBB_PROVIDER_EFFECTIVE MATCHES "^(prefix|parent)$" AND NOT BITCASK_TBB_PRIVATE
   AND UNIX AND NOT APPLE AND CMAKE_READELF)
    add_test(NAME TbbProvider.RunpathOrigin
        COMMAND ${CMAKE_COMMAND} -DREADELF=${CMAKE_READELF} -DLIB=$<TARGET_FILE:bitcask_shared>
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/check_runpath.cmake)
endif()
# 同一件事的 Mach-O 版：LC_RPATH 只许 @loader_path，依赖里有 libtbb 且不是绝对路径。
if(BITCASK_TBB_PROVIDER_EFFECTIVE MATCHES "^(prefix|parent)$" AND NOT BITCASK_TBB_PRIVATE AND APPLE)
    find_program(BITCASK_OTOOL otool REQUIRED)
    add_test(NAME TbbProvider.RunpathOrigin
        COMMAND ${CMAKE_COMMAND} -DOTOOL=${BITCASK_OTOOL} -DLIB=$<TARGET_FILE:bitcask_shared>
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/check_rpath_macho.cmake)
endif()

# S80：bitcask_analyze / bitcask_term_stats。只走 C API（链 bitcask_shared）；
# bitcask_io 只为 support/test_paths.hpp 的 scratch_dir()（.so 不导出 io 符号）。
add_executable(bitcask_s80_analyze_term_stats_test s80_analyze_term_stats_test.cpp)
target_link_libraries(bitcask_s80_analyze_term_stats_test PRIVATE
    GTest::gtest_main
    bitcask_shared
    bitcask_io
    bitcask_warnings
    bitcask_sanitizers
)
target_compile_definitions(bitcask_s80_analyze_term_stats_test PRIVATE
    BITCASK_JIEBA_DICT_DIR="${BITCASK_JIEBA_DICT_DIR}")
gtest_discover_tests(bitcask_s80_analyze_term_stats_test ${_bitcask_test_props})

# S81：统计重定基准（封口 / 段合并 / 段全死）时查询缓存整体失效。只走 C API；bitcask_io 同 S80（scratch_dir）。
add_executable(bitcask_s81_cache_rebase_test s81_cache_rebase_test.cpp)
target_link_libraries(bitcask_s81_cache_rebase_test PRIVATE
    GTest::gtest_main
    bitcask_shared
    bitcask_io
    bitcask_warnings
    bitcask_sanitizers
)
gtest_discover_tests(bitcask_s81_cache_rebase_test ${_bitcask_test_props})

# S82：逐段检索（布尔 / 短语 / 近邻 / 模糊 / 通配）用全局统计打分（封口前各分片 building 段分数可比）。只走 C API。
add_executable(bitcask_s82_segment_global_stats_test s82_segment_global_stats_test.cpp)
target_link_libraries(bitcask_s82_segment_global_stats_test PRIVATE
    GTest::gtest_main
    bitcask_shared
    bitcask_io
    bitcask_warnings
    bitcask_sanitizers
)
gtest_discover_tests(bitcask_s82_segment_global_stats_test ${_bitcask_test_props})

# S83：BM25F 多字段检索（bitcask_search_fields_bm25f）：手算、单字段 = search_text、封口前后同分、top-k 前缀、参数校验。只走 C API。
add_executable(bitcask_s83_search_fields_bm25f_test s83_search_fields_bm25f_test.cpp)
target_link_libraries(bitcask_s83_search_fields_bm25f_test PRIVATE
    GTest::gtest_main
    bitcask_shared
    bitcask_io
    bitcask_warnings
    bitcask_sanitizers
)
gtest_discover_tests(bitcask_s83_search_fields_bm25f_test ${_bitcask_test_props})

# S85：写锁 / merge 锁并发打开恰好一个持有者（锁文件一出现就带 pid）；陈旧锁 / 过了宽限的空锁照旧接管。
add_executable(bitcask_s85_writer_lock_race_test s85_writer_lock_race_test.cpp)
target_link_libraries(bitcask_s85_writer_lock_race_test PRIVATE
    GTest::gtest_main
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)
gtest_discover_tests(bitcask_s85_writer_lock_race_test ${_bitcask_test_props})

# S86：检索入口在边界 k 下的统一口径——k = 0 ⇒ 每个入口回空、不报错（15.1.0 无过滤的 fields / 短语 / 布尔 / 近邻 /
# 模糊 / 通配段错误，带过滤的反而回全部命中）；k 极大与「足够大」同结果（分页 k + offset 饱和、向量 k / ef 夹到索引规模）。
add_executable(bitcask_s86_search_k_bounds_test s86_search_k_bounds_test.cpp)
target_link_libraries(bitcask_s86_search_k_bounds_test PRIVATE
    GTest::gtest_main
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)
gtest_discover_tests(bitcask_s86_search_k_bounds_test ${_bitcask_test_props})

# S88：一次调用的压缩 Cask::compact——纯 KV 覆盖写回到接近活数据、退休文件当场删；检索库死文档段在不写的情况下
# 回收、检索结果不变；段回收阈值可配；段统计；merge_only 旁车；与并发写者 / 查询同时跑（TSan）。
add_executable(bitcask_s88_compact_test s88_compact_test.cpp)
target_link_libraries(bitcask_s88_compact_test PRIVATE
    GTest::gtest_main
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)
gtest_discover_tests(bitcask_s88_compact_test ${_bitcask_test_props})

# S88：compact 的向量回收——KV 策略选不中文件时按死节点占比重建向量索引（HNSW / IVF / DiskANN），盘上向量文件
# 缩小、top-k 不变、重开一致；阈值 / 跳过位；merge 已重建不重复；向量统计；与并发写者 / 向量查询同时跑（TSan）。
add_executable(bitcask_s88_vector_reclaim_test s88_vector_reclaim_test.cpp)
target_link_libraries(bitcask_s88_vector_reclaim_test PRIVATE
    GTest::gtest_main
    bitcask_cask
    bitcask_warnings
    bitcask_sanitizers
)
gtest_discover_tests(bitcask_s88_vector_reclaim_test ${_bitcask_test_props})

# S17-1：index.manifest 格式测试——header-only（只需 gtest + zlib via codec）。
add_executable(bitcask_index_manifest_test index_manifest_test.cpp)
target_link_libraries(bitcask_index_manifest_test PRIVATE
    GTest::gtest_main
    bitcask_format
    bitcask_warnings
    bitcask_sanitizers
)
gtest_discover_tests(bitcask_index_manifest_test ${_bitcask_test_props})

# ---------------------------------------------------------------------------
# C API smoke test — 纯 C, 链接 libbitcask.so (bitcask_shared)
# ---------------------------------------------------------------------------
enable_language(C)
add_executable(bitcask_c_api_test c_api_test.c)
# bitcask_sanitizers（INTERFACE）：与所有 C++ 测试目标一致，让 C 测试也被 sanitizer
# 插桩。否则 sanitize 构建下，未插桩的 C 主程序链接已插桩的 .so，一旦 .so 内部起线程
# （如 search 模式的 IndexPool worker）就会因运行时缺失而 SEGV（S12-5 修）。
target_link_libraries(bitcask_c_api_test PRIVATE bitcask_shared bitcask_sanitizers)
# S24 补：强制 CXX 链接器——clang 下 C 驱动器只链 UBSan 的 C runtime，
# 缺 .so 内 vptr 检查引用的 C++ 符号（__ubsan_vptr_type_cache 等）致链接
# 失败；clang++ 驱动链 ubsan_standalone_cxx 补齐。对 gcc/非 sanitizer
# 构建无影响（C 程序用 C++ 链接器无害）。
set_target_properties(bitcask_c_api_test PROPERTIES LINKER_LANGUAGE CXX)
# S37-4：c_api_test.c 用 <stdatomic.h>，要求 C11。GCC 默认 gnu17 故一直没事；
# MSVC 的 .c 默认走 C89/C90，其 <stdatomic.h> 首行就 #error「C atomics require
# C11 or later」。只钉这一个目标，不动全局 CMAKE_C_STANDARD——那会连带改掉
# zlib 的 C 方言档位（GCC 侧从 gnu17 降到 gnu11），属无谓的波及。
set_target_properties(bitcask_c_api_test PROPERTIES
    C_STANDARD 11 C_STANDARD_REQUIRED ON)
if(MSVC)
    # 光有 /std:c11 还不够：MSVC 的 C11 atomics 至今在开关后面，不给此项
    # <stdatomic.h> 第 12 行就 #error「C atomic support is not enabled」。
    # 不改测试去用 Interlocked* —— 那会把一个平台无关的并发断言拆成两份实现；
    # 这些 atomic 是 parallel_scan 多工作线程回调的计数/校验和，属实质用途。
    target_compile_options(bitcask_c_api_test PRIVATE /experimental:c11atomics)
endif()
add_test(NAME CApi.SmokeTest COMMAND bitcask_c_api_test)

# ---------------------------------------------------------------------------
# bitcask_torture — 压力 + 强杀测试（手工运行，不进 ctest）。只走 C API；
# 三个平台同一份源码，用法见文件头。
# ---------------------------------------------------------------------------
add_executable(bitcask_torture stress/bitcask_torture.cpp)
target_include_directories(bitcask_torture PRIVATE "${PROJECT_SOURCE_DIR}/tools")
target_link_libraries(bitcask_torture PRIVATE
    bitcask_shared
    bitcask_warnings
    bitcask_sanitizers
)
