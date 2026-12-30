#include "bitcask_c.h"
#include <assert.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

/* S37-5：原先用固定 "/tmp/..." 路径 + system("rm -rf ...") 清理，两者在
 * Windows 上都不成立（无 /tmp，也没有 rm 命令——实测报「'rm' 不是内部或
 * 外部命令」，随后陈旧目录污染 reopen，用例断在一个与真因无关的地方）。
 *
 * 本文件是 C，用不了 <filesystem>：改成平台条件的目录前缀 + rmrf() 外壳调用。
 * Windows 侧用相对当前工作目录的名字——ctest 给每个测试设了工作目录，
 * 天然隔离，不必去解析 %TEMP%。 */
#if defined(_WIN32)
#  define BITCASK_TEST_DIR_PREFIX "bitcask_c_test_"
#else
#  define BITCASK_TEST_DIR_PREFIX "/tmp/bitcask_c_test_"
#endif
#define TDIR(name) (BITCASK_TEST_DIR_PREFIX name)

static void rmrf(const char* dir) {
    char cmd[512];
#if defined(_WIN32)
    snprintf(cmd, sizeof(cmd), "rd /s /q \"%s\" >nul 2>&1", dir);
#else
    snprintf(cmd, sizeof(cmd), "rm -rf \"%s\" >/dev/null 2>&1", dir);
#endif
    /* C 下 `(void)` 压不住 warn_unused_result（与 C++ 的 [[nodiscard]] 不同），
       须真的接住返回值。清理是尽力而为，失败不影响用例。 */
    const int rc = system(cmd);
    (void)rc;
}

/* 运行前统一清空：跨运行/跨二进制版本累积的 checkpoint 残留会污染 reopen
 * （尤以向量批量用例敏感，陈旧 vec.ckpt → 搜索命中 0）。
 * 通配符交给 shell 在 POSIX 上可行，Windows 的 rd 不认通配符，故逐个列举。 */
static const char* const kAllTestDirs[] = {
    TDIR("batch"),
    TDIR("filter"),
    TDIR("hlcold"),
    TDIR("hlctx"),
    TDIR("metaread"),
    TDIR("fields"),
    TDIR("flush_after_iter"),
    TDIR("paging"),
    TDIR("iter"),
    TDIR("iterview"),
    TDIR("rangeview"),
    TDIR("kv"),
    TDIR("levelb"),
    TDIR("metaq"),
    TDIR("mergepol"),
    TDIR("pscan"),
    TDIR("putbatch"),
    TDIR("range"),
    TDIR("status"),
    TDIR("statusex"),
    TDIR("tuning"),
    TDIR("seal_old"),
    TDIR("seal_small"),
    TDIR("seal_off"),
    TDIR("txn"),
    TDIR("condbatch"),
    TDIR("veng"),
    TDIR("s80"),
    TDIR("vhbatch"),
    TDIR("kbounds"),
    TDIR("compactkv"),
    TDIR("compactidx"),
    TDIR("compactvec"),
};

static void cleanup_all_test_dirs(void) {
    for (size_t i = 0; i < sizeof(kAllTestDirs) / sizeof(kAllTestDirs[0]); ++i) {
        rmrf(kAllTestDirs[i]);
    }
}

static int test_kv_basic(void) {
    bitcask_options_t opts;
    bitcask_options_init(&opts);
    opts.read_write = 1;

    bitcask_t* cask = NULL;
    bitcask_fault_t fault;
    bitcask_error_t err = bitcask_open(TDIR("kv"), &opts, &cask, &fault);
    if (err != BITCASK_OK) {
        fprintf(stderr, "FAIL test_kv_basic: open failed: %s\n", fault.detail);
        return 1;
    }

    bitcask_slice_t key = {"hello", 5};
    bitcask_slice_t val = {"world", 5};
    err = bitcask_put(cask, key, val, 0, &fault);
    if (err != BITCASK_OK) {
        fprintf(stderr, "FAIL test_kv_basic: put failed\n");
        bitcask_close(cask);
        return 1;
    }

    bitcask_get_result_t* result = NULL;
    err = bitcask_get(cask, key, &result, &fault);
    if (err != BITCASK_OK) {
        fprintf(stderr, "FAIL test_kv_basic: get failed\n");
        bitcask_close(cask);
        return 1;
    }
    assert(result->value.size == 5);
    assert(memcmp(result->value.data, "world", 5) == 0);
    bitcask_get_result_free(result);

    bitcask_slice_t missing_key = {"nokey", 5};
    err = bitcask_get(cask, missing_key, &result, &fault);
    assert(err == BITCASK_ERR_NOT_FOUND);
    assert(result == NULL);

    err = bitcask_delete(cask, key, 0, &fault);
    assert(err == BITCASK_OK);
    err = bitcask_get(cask, key, &result, &fault);
    assert(err == BITCASK_ERR_NOT_FOUND);

    bitcask_close(cask);
    printf("PASS test_kv_basic\n");
    return 0;
}

static int test_status_and_merge(void) {
    bitcask_options_t opts;
    bitcask_options_init(&opts);
    opts.read_write = 1;

    bitcask_t* cask = NULL;
    bitcask_fault_t fault;
    bitcask_error_t err = bitcask_open(TDIR("status"), &opts, &cask, &fault);
    assert(err == BITCASK_OK);

    for (int i = 0; i < 100; i++) {
        char kbuf[32], vbuf[64];
        int klen = snprintf(kbuf, sizeof(kbuf), "key_%d", i);
        int vlen = snprintf(vbuf, sizeof(vbuf), "value_%d", i);
        bitcask_slice_t k = {kbuf, (size_t)klen};
        bitcask_slice_t v = {vbuf, (size_t)vlen};
        err = bitcask_put(cask, k, v, 0, &fault);
        assert(err == BITCASK_OK);
    }

    bitcask_status_t st;
    err = bitcask_status(cask, &st, &fault);
    assert(err == BITCASK_OK);
    assert(st.key_count == 100);
    assert(st.key_bytes > 0);
    printf("  status: %llu keys, %llu bytes\n",
           (unsigned long long)st.key_count,
           (unsigned long long)st.key_bytes);

    bitcask_needs_merge_t nm;
    err = bitcask_needs_merge(cask, &nm, &fault);
    assert(err == BITCASK_OK);
    bitcask_needs_merge_free(&nm);

    assert(bitcask_is_empty(cask) == 0);

    bitcask_close(cask);
    printf("PASS test_status_and_merge\n");
    return 0;
}

static int test_iteration(void) {
    bitcask_options_t opts;
    bitcask_options_init(&opts);
    opts.read_write = 1;

    bitcask_t* cask = NULL;
    bitcask_fault_t fault;
    bitcask_error_t err = bitcask_open(TDIR("iter"), &opts, &cask, &fault);
    assert(err == BITCASK_OK);

    for (int i = 0; i < 10; i++) {
        char kbuf[16], vbuf[32];
        int klen = snprintf(kbuf, sizeof(kbuf), "k%d", i);
        int vlen = snprintf(vbuf, sizeof(vbuf), "val%d", i);
        bitcask_slice_t k = {kbuf, (size_t)klen};
        bitcask_slice_t v = {vbuf, (size_t)vlen};
        bitcask_put(cask, k, v, 0, &fault);
    }

    bitcask_iter_t* iter = NULL;
    err = bitcask_iter_start(cask, -1, -1, 0, &iter, &fault);
    if (err != BITCASK_OK) {
        fprintf(stderr, "FAIL test_iteration: iter_start failed: %d\n", err);
        bitcask_close(cask);
        return 1;
    }

    int count = 0;
    bitcask_iter_entry_t entry;
    while (bitcask_iter_next(iter, &entry, &fault) == 1) {
        count++;
        bitcask_iter_entry_free(&entry);
    }
    assert(count == 10);

    bitcask_iter_release(iter);
    bitcask_close(cask);
    printf("PASS test_iteration\n");
    return 0;
}

/* S33-6：有序 range 迭代（OKI）+ 前缀迭代/前缀并行扫描的 C 侧覆盖。
 * 数据形态 "gNNN:kMMM" —— 前缀组即天然的 range 窗口。 */
static int test_range_iter(void) {
    bitcask_options_t opts;
    bitcask_options_init(&opts);
    opts.read_write = 1;

    bitcask_t* cask = NULL;
    bitcask_fault_t fault;
    bitcask_error_t err =
        bitcask_open(TDIR("range"), &opts, &cask, &fault);
    if (err != BITCASK_OK) {
        fprintf(stderr, "FAIL test_range_iter: open: %s\n", fault.detail);
        return 1;
    }

    for (int g = 0; g < 4; g++) {
        for (int i = 0; i < 25; i++) {
            char kbuf[24], vbuf[32];
            int klen = snprintf(kbuf, sizeof(kbuf), "g%03d:k%03d", g, i);
            int vlen = snprintf(vbuf, sizeof(vbuf), "v%d-%d", g, i);
            bitcask_slice_t k = {kbuf, (size_t)klen};
            bitcask_slice_t v = {vbuf, (size_t)vlen};
            assert(bitcask_put(cask, k, v, 0, &fault) == BITCASK_OK);
        }
    }
    /* 删两条：range 只产出活 key。 */
    bitcask_slice_t dead1 = {"g001:k000", 9};
    bitcask_slice_t dead2 = {"g001:k024", 9};
    assert(bitcask_delete(cask, dead1, 0, &fault) == BITCASK_OK);
    assert(bitcask_delete(cask, dead2, 0, &fault) == BITCASK_OK);

    /* 窗口 [g001:, g002:) —— 组 1 剩 23 条，升序。 */
    bitcask_range_options_t ro;
    bitcask_range_options_init(&ro);
    ro.lo.data = "g001:";
    ro.lo.size = 5;
    ro.hi.data = "g002:";
    ro.hi.size = 5;

    bitcask_range_iter_t* rit = NULL;
    err = bitcask_range_iter_start(cask, &ro, &rit, &fault);
    if (err != BITCASK_OK) {
        fprintf(stderr, "FAIL test_range_iter: range_iter_start: %s\n",
                fault.detail);
        bitcask_close(cask);
        return 1;
    }
    int count = 0;
    char prev[32];
    size_t prev_len = 0;
    bitcask_range_entry_t rentry;
    while (bitcask_range_iter_next(rit, &rentry, &fault) == 1) {
        assert(rentry.key.size == 9);
        assert(memcmp(rentry.key.data, "g001:", 5) == 0);
        if (prev_len > 0) {  /* 严格升序 */
            assert(memcmp(prev, rentry.key.data, 9) < 0);
        }
        memcpy(prev, rentry.key.data, rentry.key.size);
        prev_len = rentry.key.size;
        assert(rentry.value.size > 0);
        count++;
        bitcask_range_entry_free(&rentry);
    }
    bitcask_range_iter_release(rit);
    assert(count == 23);

    /* 同窗口 + 值预取：条数必须一致（预取只改取值时机）。 */
    ro.prefetch = 8;
    ro.prefetch_threads = 3;
    rit = NULL;
    assert(bitcask_range_iter_start(cask, &ro, &rit, &fault) == BITCASK_OK);
    int pcount = 0;
    while (bitcask_range_iter_next(rit, &rentry, &fault) == 1) {
        pcount++;
        bitcask_range_entry_free(&rentry);
    }
    bitcask_range_iter_release(rit);
    assert(pcount == count);

    /* 批量取：一次要 100 条，先得 23 条再得 0（EOI）。 */
    bitcask_range_entry_t batch[100];
    rit = NULL;
    assert(bitcask_range_iter_start(cask, &ro, &rit, &fault) == BITCASK_OK);
    int n = bitcask_range_iter_next_batch(rit, batch, 100, &fault);
    assert(n == 23);
    for (int i = 0; i < n; i++) bitcask_range_entry_free(&batch[i]);
    assert(bitcask_range_iter_next_batch(rit, batch, 100, &fault) == 0);
    bitcask_range_iter_release(rit);

    /* opts == NULL → 全域（100 - 2 删除 = 98）。 */
    rit = NULL;
    assert(bitcask_range_iter_start(cask, NULL, &rit, &fault) == BITCASK_OK);
    int total = 0;
    while (bitcask_range_iter_next(rit, &rentry, &fault) == 1) {
        total++;
        bitcask_range_entry_free(&rentry);
    }
    bitcask_range_iter_release(rit);
    assert(total == 98);

    /* 参数校验：NULL 句柄/out。 */
    assert(bitcask_range_iter_start(NULL, &ro, &rit, &fault) ==
           BITCASK_ERR_INVALID_OPTION);
    assert(bitcask_range_iter_start(cask, &ro, NULL, &fault) ==
           BITCASK_ERR_INVALID_OPTION);
    assert(bitcask_range_iter_next(NULL, &rentry, &fault) == -1);
    bitcask_range_iter_release(NULL);  /* no-op */
    bitcask_range_entry_free(NULL);    /* no-op */

    /* S33-6：前缀迭代（O(全表) 过滤，语义对照 range）。 */
    bitcask_slice_t prefix = {"g001:", 5};
    bitcask_iter_t* it = NULL;
    assert(bitcask_iter_start_prefix(cask, -1, -1, 0, prefix, &it, &fault) ==
           BITCASK_OK);
    int pref_count = 0;
    bitcask_iter_entry_t entry;
    while (bitcask_iter_next(it, &entry, &fault) == 1) {
        assert(entry.key.size == 9);
        assert(memcmp(entry.key.data, "g001:", 5) == 0);
        pref_count++;
        bitcask_iter_entry_free(&entry);
    }
    bitcask_iter_release(it);
    assert(pref_count == 23);

    /* 空前缀 = 全表（等价 bitcask_iter_start）。 */
    bitcask_slice_t empty_prefix = {NULL, 0};
    it = NULL;
    assert(bitcask_iter_start_prefix(cask, -1, -1, 0, empty_prefix, &it,
                                     &fault) == BITCASK_OK);
    int all_count = 0;
    while (bitcask_iter_next(it, &entry, &fault) == 1) {
        all_count++;
        bitcask_iter_entry_free(&entry);
    }
    bitcask_iter_release(it);
    assert(all_count == 98);

    bitcask_close(cask);
    printf("PASS test_range_iter\n");
    return 0;
}

static int test_version(void) {
    assert(bitcask_version_major() > 0);
    assert(bitcask_version_string() != NULL);
    printf("  version: %s\n", bitcask_version_string());
    printf("PASS test_version\n");
    return 0;
}

/* 下游反馈 2026-11-16（feedbacks/2026-11-16-flush-index-hangs-after-iter.md）：
 * 迭代器用过之后再写一次，bitcask_flush_index 永不返回（6.9.0 ～ 7.0.0，开
 * 迭代器凭空跳掉一个 ord，索引通道等空号）。三个迭代入口各走一轮
 * 「迭代 → 释放 → 写 → flush_index」。回归时 flush 不返回：POSIX 下用 alarm
 * 把挂死变成立刻红；其它平台交给 ctest 超时。 */
#if !defined(_WIN32)
#  include <unistd.h>
#endif

/* Release 构建带 -DNDEBUG，assert 连同其中的调用一起消失——本用例的每一步
 * 都必须真的执行，故自带一个不受 NDEBUG 影响的检查。 */
#define FAI_REQUIRE(cond)                                                    \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "FAIL test_flush_after_iter:%d: %s\n", __LINE__, \
                    #cond);                                                  \
            exit(1);                                                         \
        }                                                                    \
    } while (0)

static int test_flush_after_iter(void) {
    bitcask_options_t opts;
    bitcask_options_init(&opts);
    opts.read_write = 1;
    opts.enable_search = 1;
    opts.analyzer_type = BITCASK_ANALYZER_WHITESPACE;

    bitcask_t* cask = NULL;
    bitcask_fault_t fault;
    bitcask_error_t err =
        bitcask_open(TDIR("flush_after_iter"), &opts, &cask, &fault);
    if (err != BITCASK_OK) {
        fprintf(stderr, "FAIL test_flush_after_iter: open failed: %s\n",
                fault.detail);
        return 1;
    }

    const char* keys[3] = {"a", "b", "c"};
    for (int i = 0; i < 3; i++) {
        bitcask_doc_input_t doc;
        memset(&doc, 0, sizeof(doc));
        doc.text.data = "apple pie";
        doc.text.size = strlen("apple pie");
        bitcask_slice_t key = {keys[i], strlen(keys[i])};
        FAI_REQUIRE(bitcask_put_doc(cask, key, &doc, 0, &fault) == BITCASK_OK);
    }
    bitcask_flush_index(cask);

#if !defined(_WIN32)
    alarm(60);
#endif
    const bitcask_slice_t empty = {NULL, 0};
    for (int entry_point = 0; entry_point < 3; entry_point++) {
        int n = 0;
        if (entry_point == 0) {          /* bitcask_iter_start */
            bitcask_iter_t* it = NULL;
            FAI_REQUIRE(bitcask_iter_start(cask, -1, -1, 0, &it, &fault) == BITCASK_OK);
            bitcask_iter_entry_t e;
            while (bitcask_iter_next(it, &e, &fault) == 1) {
                n++;
                bitcask_iter_entry_free(&e);
            }
            bitcask_iter_release(it);
        } else if (entry_point == 1) {   /* bitcask_iter_start_ex */
            bitcask_iter_t* it = NULL;
            FAI_REQUIRE(bitcask_iter_start_ex(cask, -1, -1, 0, empty, 0, NULL, &it,
                                         &fault) == BITCASK_OK);
            bitcask_iter_entry_ex_t e;
            memset(&e, 0, sizeof(e));
            while (bitcask_iter_next_ex(it, &e, &fault) == 1) {
                n++;
                bitcask_iter_entry_ex_free(&e);
            }
            bitcask_iter_release(it);
        } else {                         /* bitcask_range_iter_start_ex */
            bitcask_range_iter_t* it = NULL;
            FAI_REQUIRE(bitcask_range_iter_start_ex(cask, NULL, 0, NULL, &it,
                                               &fault) == BITCASK_OK);
            bitcask_range_entry_ex_t e;
            memset(&e, 0, sizeof(e));
            while (bitcask_range_iter_next_ex(it, &e, &fault) == 1) {
                n++;
                bitcask_range_entry_ex_free(&e);
            }
            bitcask_range_iter_release(it);
        }
        FAI_REQUIRE(n == 3);

        /* 删一篇再原样写回：每轮一次 delete + 一次 put_doc。 */
        bitcask_slice_t key = {keys[entry_point], strlen(keys[entry_point])};
        FAI_REQUIRE(bitcask_delete(cask, key, 0, &fault) == BITCASK_OK);
        bitcask_doc_input_t doc;
        memset(&doc, 0, sizeof(doc));
        doc.text.data = "apple pie";
        doc.text.size = strlen("apple pie");
        FAI_REQUIRE(bitcask_put_doc(cask, key, &doc, 0, &fault) == BITCASK_OK);

        bitcask_flush_index(cask);   /* 6.9.0 ～ 7.0.0：这里不返回 */
    }
#if !defined(_WIN32)
    alarm(0);
#endif

    bitcask_search_result_t* res = NULL;
    FAI_REQUIRE(bitcask_search_text(cask, "apple", 10, &res, &fault) == BITCASK_OK);
    FAI_REQUIRE(res != NULL && res->count == 3);
    bitcask_search_result_free(res);

    bitcask_close(cask);
    printf("PASS test_flush_after_iter\n");
    return 0;
}

static int test_search_text_batch(void) {
    bitcask_options_t opts;
    bitcask_options_init(&opts);
    opts.read_write = 1;
    opts.enable_search = 1;
    opts.analyzer_type = BITCASK_ANALYZER_WHITESPACE;

    bitcask_t* cask = NULL;
    bitcask_fault_t fault;
    bitcask_error_t err = bitcask_open(TDIR("batch"), &opts, &cask, &fault);
    if (err != BITCASK_OK) {
        fprintf(stderr, "FAIL test_search_text_batch: open failed: %s\n", fault.detail);
        return 1;
    }

    const char* docs[3] = {"hello world", "hello there", "foo bar"};
    const char* keys[3] = {"d0", "d1", "d2"};
    for (int i = 0; i < 3; i++) {
        bitcask_doc_input_t doc;
        memset(&doc, 0, sizeof(doc));
        doc.text.data = docs[i];
        doc.text.size = strlen(docs[i]);
        bitcask_slice_t key = {keys[i], strlen(keys[i])};
        err = bitcask_put_doc(cask, key, &doc, 0, &fault);
        assert(err == BITCASK_OK);
    }
    bitcask_flush_index(cask);  // 等异步索引管线消费完，再搜索

    // 批量：hello→{d0,d1}、foo→{d2}、zzz→{}（无命中：非 NULL 结果、count==0）。
    const char* queries[3] = {"hello", "foo", "zzz"};
    bitcask_search_result_t** results = NULL;
    err = bitcask_search_text_batch(cask, queries, 3, 10, &results, &fault);
    assert(err == BITCASK_OK);
    assert(results != NULL);
    assert(results[0] != NULL && results[0]->count == 2);
    assert(results[1] != NULL && results[1]->count == 1);
    assert(results[2] != NULL && results[2]->count == 0);
    bitcask_search_result_batch_free(results, 3);

    // n==0 边界：*out_results 置 NULL、返回 OK。
    results = NULL;
    err = bitcask_search_text_batch(cask, queries, 0, 10, &results, &fault);
    assert(err == BITCASK_OK);
    assert(results == NULL);

    // 参数校验：out_results 为空 → INVALID_OPTION。
    err = bitcask_search_text_batch(cask, queries, 3, 10, NULL, &fault);
    assert(err == BITCASK_ERR_INVALID_OPTION);

    bitcask_close(cask);
    printf("PASS test_search_text_batch\n");
    return 0;
}

/* S32：C API 向量引擎选择——IVFRQ 建库/写查/重开一致性/引擎不符拒开。 */
static int test_vector_engine_ivfrq(void) {
    const char* dir = TDIR("veng");
    rmrf(dir);

    bitcask_options_t opts;
    bitcask_options_init(&opts);
    opts.read_write = 1;
    opts.enable_search = 1;
    opts.analyzer_type = BITCASK_ANALYZER_WHITESPACE;
    opts.vector_dim = 4;
    opts.vector_metric = BITCASK_VECTOR_METRIC_COSINE;
    opts.vector_engine = BITCASK_VECTOR_ENGINE_IVFRQ;  /* S32 */

    bitcask_t* cask = NULL;
    bitcask_fault_t fault;
    bitcask_error_t err = bitcask_open(dir, &opts, &cask, &fault);
    if (err != BITCASK_OK) {
        fprintf(stderr, "FAIL test_vector_engine_ivfrq: open: %s\n",
                fault.detail);
        return 1;
    }
    float vecs[3][4] = {{1, 0.1f, 0, 0}, {0, 1, 0.1f, 0}, {0, 0.1f, 1, 0}};
    const char* keys[3] = {"e0", "e1", "e2"};
    const char* texts[3] = {"one", "two", "three"};
    for (int i = 0; i < 3; i++) {
        bitcask_doc_input_t doc;
        memset(&doc, 0, sizeof(doc));
        doc.text.data = texts[i];
        doc.text.size = strlen(texts[i]);
        doc.vector = vecs[i];
        doc.vector_len = 4;
        bitcask_slice_t key = {keys[i], strlen(keys[i])};
        err = bitcask_put_doc(cask, key, &doc, 0, &fault);
        assert(err == BITCASK_OK);
    }
    bitcask_flush_index(cask);
    {
        bitcask_search_result_t* res = NULL;
        err = bitcask_search_vector(cask, vecs[1], 4, 1, 0, &res, &fault);
        assert(err == BITCASK_OK && res && res->count >= 1);
        assert(strcmp(res->hits[0].key, "e1") == 0);
        bitcask_search_result_free(res);
    }
    /* S67：候选集内的精确向量排序（与引擎无关；不存在的 key 跳过）。 */
    {
        const void* cand[3] = {"e0", "nope", "e2"};
        const size_t cand_len[3] = {2, 4, 2};
        bitcask_search_result_t* res = NULL;
        err = bitcask_vector_rank(cask, vecs[2], 4, cand, cand_len, 3, 5, &res, &fault);
        assert(err == BITCASK_OK && res && res->count == 2);
        assert(strcmp(res->hits[0].key, "e2") == 0);
        assert(strcmp(res->hits[1].key, "e0") == 0);
        assert(res->hits[0].score > res->hits[1].score);
        bitcask_search_result_free(res);
        res = NULL;
        err = bitcask_vector_rank(cask, vecs[2], 3, cand, cand_len, 3, 5, &res, &fault);
        assert(err == BITCASK_ERR_INVALID_OPTION && res == NULL);
    }
    bitcask_close(cask);

    /* 引擎不符（默认 HNSW）重开 → MODE_MISMATCH（meta 持久化生效）。 */
    {
        bitcask_options_t bad = opts;
        bad.vector_engine = BITCASK_VECTOR_ENGINE_HNSW;
        bitcask_t* c2 = NULL;
        err = bitcask_open(dir, &bad, &c2, &fault);
        if (err != BITCASK_ERR_MODE_MISMATCH) {
            fprintf(stderr,
                    "FAIL test_vector_engine_ivfrq: mismatch err=%d\n", err);
            if (c2) bitcask_close(c2);
            return 1;
        }
    }
    /* 一致引擎重开 → 组件恢复 + 检索可用。 */
    {
        bitcask_t* c2 = NULL;
        err = bitcask_open(dir, &opts, &c2, &fault);
        assert(err == BITCASK_OK);
        bitcask_search_result_t* res = NULL;
        err = bitcask_search_vector(c2, vecs[2], 4, 1, 0, &res, &fault);
        assert(err == BITCASK_OK && res && res->count >= 1);
        assert(strcmp(res->hits[0].key, "e2") == 0);
        bitcask_search_result_free(res);
        bitcask_close(c2);
    }
    printf("PASS test_vector_engine_ivfrq\n");
    return 0;
}

static int test_search_vector_hybrid_batch(void) {
    bitcask_options_t opts;
    bitcask_options_init(&opts);
    opts.read_write = 1;
    opts.enable_search = 1;
    opts.analyzer_type = BITCASK_ANALYZER_WHITESPACE;
    opts.vector_dim = 4;
    opts.vector_metric = BITCASK_VECTOR_METRIC_L2;  // L2 无需归一化

    bitcask_t* cask = NULL;
    bitcask_fault_t fault;
    bitcask_error_t err = bitcask_open(TDIR("vhbatch"), &opts, &cask, &fault);
    if (err != BITCASK_OK) {
        fprintf(stderr, "FAIL test_search_vector_hybrid_batch: open: %s\n", fault.detail);
        return 1;
    }

    float vecs[3][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}};
    const char* texts[3] = {"alpha", "beta", "gamma"};
    const char* keys[3] = {"v0", "v1", "v2"};
    for (int i = 0; i < 3; i++) {
        bitcask_doc_input_t doc;
        memset(&doc, 0, sizeof(doc));
        doc.text.data = texts[i];
        doc.text.size = strlen(texts[i]);
        doc.vector = vecs[i];
        doc.vector_len = 4;
        bitcask_slice_t key = {keys[i], strlen(keys[i])};
        err = bitcask_put_doc(cask, key, &doc, 0, &fault);
        assert(err == BITCASK_OK);
    }
    bitcask_flush_index(cask);

    // 向量批量：query 精确等于 v0 / v2 → L2 距离 0 → top-1 确定。
    const float q0[4] = {1, 0, 0, 0};
    const float q2[4] = {0, 0, 1, 0};
    const float* vqueries[2] = {q0, q2};
    bitcask_search_result_t** vres = NULL;
    err = bitcask_search_vector_batch(cask, vqueries, 2, 4, 3, 0, &vres, &fault);
    assert(err == BITCASK_OK && vres != NULL);
    assert(vres[0] != NULL && vres[0]->count >= 1);
    assert(strcmp(vres[0]->hits[0].key, "v0") == 0);
    assert(vres[1] != NULL && vres[1]->count >= 1);
    assert(strcmp(vres[1]->hits[0].key, "v2") == 0);
    bitcask_search_result_batch_free(vres, 2);

    // 混合批量：(text "alpha" + vec q0) / (text "gamma" + vec q2)——两路都指向同一文档。
    bitcask_hybrid_query_t hq[2];
    memset(hq, 0, sizeof(hq));
    hq[0].text = "alpha"; hq[0].vector = q0; hq[0].vector_len = 4;
    hq[1].text = "gamma"; hq[1].vector = q2; hq[1].vector_len = 4;
    bitcask_search_result_t** hres = NULL;
    err = bitcask_search_hybrid_batch(cask, hq, 2, 5, &hres, &fault);
    assert(err == BITCASK_OK && hres != NULL);
    assert(hres[0] != NULL && hres[0]->count >= 1);
    assert(hres[1] != NULL && hres[1]->count >= 1);
    bitcask_search_result_batch_free(hres, 2);

    // n==0 边界。
    vres = NULL;
    err = bitcask_search_vector_batch(cask, vqueries, 0, 4, 3, 0, &vres, &fault);
    assert(err == BITCASK_OK && vres == NULL);

    bitcask_close(cask);
    printf("PASS test_search_vector_hybrid_batch\n");
    return 0;
}

typedef struct {
    atomic_int      count;
    atomic_uint     checksum;  // 所有 value 字节和（校验每 value 恰读一次、内容正确）
} scan_ctx_t;

// parallel_scan 回调：多工作线程并发调用 → 用 atomic 累加。
static void scan_cb(void* ctx, bitcask_slice_t key, bitcask_slice_t value) {
    scan_ctx_t* c = (scan_ctx_t*)ctx;
    atomic_fetch_add(&c->count, 1);
    unsigned sum = 0;
    const unsigned char* p = (const unsigned char*)value.data;
    for (size_t i = 0; i < value.size; i++) sum += p[i];
    atomic_fetch_add(&c->checksum, sum);
    (void)key;
}

static int test_parallel_scan(void) {
    bitcask_options_t opts;
    bitcask_options_init(&opts);
    opts.read_write = 1;

    bitcask_t* cask = NULL;
    bitcask_fault_t fault;
    bitcask_error_t err = bitcask_open(TDIR("pscan"), &opts, &cask, &fault);
    if (err != BITCASK_OK) {
        fprintf(stderr, "FAIL test_parallel_scan: open: %s\n", fault.detail);
        return 1;
    }

    const int N = 500;
    unsigned expected_checksum = 0;
    for (int i = 0; i < N; i++) {
        char kbuf[16], vbuf[32];
        int klen = snprintf(kbuf, sizeof(kbuf), "pk_%d", i);
        int vlen = snprintf(vbuf, sizeof(vbuf), "pv_%d", i);
        bitcask_slice_t k = {kbuf, (size_t)klen};
        bitcask_slice_t v = {vbuf, (size_t)vlen};
        err = bitcask_put(cask, k, v, 0, &fault);
        assert(err == BITCASK_OK);
        for (int j = 0; j < vlen; j++) expected_checksum += (unsigned char)vbuf[j];
    }

    scan_ctx_t sc;
    atomic_init(&sc.count, 0);
    atomic_init(&sc.checksum, 0u);
    size_t visited = 0;
    err = bitcask_parallel_scan(cask, 4, scan_cb, &sc, &visited, &fault);
    assert(err == BITCASK_OK);
    assert(visited == (size_t)N);
    assert(atomic_load(&sc.count) == N);                 // 每 key 恰访问一次
    assert(atomic_load(&sc.checksum) == expected_checksum);  // value 内容正确

    // n_threads==0 → hardware_concurrency，仍遍历全部。
    atomic_init(&sc.count, 0);
    visited = 0;
    err = bitcask_parallel_scan(cask, 0, scan_cb, &sc, &visited, &fault);
    assert(err == BITCASK_OK && visited == (size_t)N && atomic_load(&sc.count) == N);

    // 参数校验：fn 为 NULL → INVALID_OPTION。
    err = bitcask_parallel_scan(cask, 4, NULL, &sc, &visited, &fault);
    assert(err == BITCASK_ERR_INVALID_OPTION);

    // S33-6：前缀版——"pk_1" 前缀命中 pk_1 / pk_1x / pk_1xx
    // （1, 10-19, 100-199 = 111 条）。
    bitcask_slice_t prefix = {"pk_1", 4};
    atomic_init(&sc.count, 0);
    visited = 0;
    err = bitcask_parallel_scan_prefix(cask, 4, prefix, scan_cb, &sc, &visited,
                                       &fault);
    assert(err == BITCASK_OK);
    assert(visited == 111 && atomic_load(&sc.count) == 111);

    // 空前缀 = 全表（等价 bitcask_parallel_scan）。
    bitcask_slice_t empty_prefix = {NULL, 0};
    atomic_init(&sc.count, 0);
    visited = 0;
    err = bitcask_parallel_scan_prefix(cask, 4, empty_prefix, scan_cb, &sc,
                                       &visited, &fault);
    assert(err == BITCASK_OK && visited == (size_t)N &&
           atomic_load(&sc.count) == N);

    bitcask_close(cask);
    printf("PASS test_parallel_scan\n");
    return 0;
}

// S13-D1：批量写。基础语义 + n==0 边界 + 参数校验。
static int test_put_batch(void) {
    bitcask_options_t opts;
    bitcask_options_init(&opts);
    opts.read_write = 1;

    bitcask_t* cask = NULL;
    bitcask_fault_t fault;
    bitcask_error_t err =
        bitcask_open(TDIR("putbatch"), &opts, &cask, &fault);
    if (err != BITCASK_OK) {
        fprintf(stderr, "FAIL test_put_batch: open failed: %s\n", fault.detail);
        return 1;
    }

    bitcask_kv_pair_t items[3] = {
        {{"bk0", 3}, {"v0", 2}},
        {{"bk1", 3}, {"v1", 2}},
        {{"bk2", 3}, {"v2", 2}},
    };
    err = bitcask_put_batch(cask, items, 3, 0, &fault);
    assert(err == BITCASK_OK);

    for (int i = 0; i < 3; i++) {
        bitcask_get_result_t* r = NULL;
        err = bitcask_get(cask, items[i].key, &r, &fault);
        assert(err == BITCASK_OK);
        assert(r->value.size == 2);
        assert(memcmp(r->value.data, items[i].value.data, 2) == 0);
        bitcask_get_result_free(r);
    }

    // n==0 → OK；items NULL + n>0 → INVALID_OPTION。
    assert(bitcask_put_batch(cask, NULL, 0, 0, &fault) == BITCASK_OK);
    assert(bitcask_put_batch(cask, NULL, 2, 0, &fault) ==
           BITCASK_ERR_INVALID_OPTION);

    bitcask_close(cask);
    printf("PASS test_put_batch\n");
    return 0;
}

// S34：多键事务。提交语义 + 校验拒绝 + recover/pending 冒烟。
static int test_txn(void) {
    bitcask_options_t opts;
    bitcask_options_init(&opts);
    opts.read_write = 1;

    bitcask_t* cask = NULL;
    bitcask_fault_t fault;
    bitcask_error_t err =
        bitcask_open(TDIR("txn"), &opts, &cask, &fault);
    if (err != BITCASK_OK) {
        fprintf(stderr, "FAIL test_txn: open failed: %s\n", fault.detail);
        return 1;
    }

    // 启动恢复：干净目录 0 条。
    size_t replayed = 99;
    assert(bitcask_txn_recover(cask, &replayed, &fault) == BITCASK_OK);
    assert(replayed == 0);

    // 预置一个 key 供事务内 remove。
    bitcask_slice_t vk = {"txn_victim", 10};
    assert(bitcask_put(cask, vk, (bitcask_slice_t){"old", 3}, 0, &fault) ==
           BITCASK_OK);

    bitcask_txn_op_t ops[3] = {
        {0, {"txn_a", 5}, {"va", 2}},
        {0, {"txn_b", 5}, {"vb", 2}},
        {1, {"txn_victim", 10}, {NULL, 0}},
    };
    assert(bitcask_txn_commit(cask, ops, 3, /*sync_on_commit=*/1, &fault) ==
           BITCASK_OK);

    bitcask_get_result_t* r = NULL;
    assert(bitcask_get(cask, ops[0].key, &r, &fault) == BITCASK_OK);
    assert(r->value.size == 2 && memcmp(r->value.data, "va", 2) == 0);
    bitcask_get_result_free(r);
    r = NULL;
    assert(bitcask_get(cask, vk, &r, &fault) == BITCASK_ERR_NOT_FOUND);

    // 提交完成 → 无 pending。
    size_t n_pending = 99;
    assert(bitcask_txn_pending_count(cask, &n_pending, &fault) == BITCASK_OK);
    assert(n_pending == 0);

    // 校验拒绝：空批 / 重复 key / "_txn:" 前缀。
    assert(bitcask_txn_commit(cask, NULL, 0, 1, &fault) ==
           BITCASK_ERR_INVALID_OPTION);
    bitcask_txn_op_t dup[2] = {
        {0, {"same", 4}, {"1", 1}},
        {1, {"same", 4}, {NULL, 0}},
    };
    assert(bitcask_txn_commit(cask, dup, 2, 1, &fault) ==
           BITCASK_ERR_INVALID_OPTION);
    bitcask_txn_op_t reserved[1] = {{0, {"_txn:x", 6}, {"v", 1}}};
    assert(bitcask_txn_commit(cask, reserved, 1, 1, &fault) ==
           BITCASK_ERR_INVALID_OPTION);

    // S35：引擎原子批直通（同 key 批内 LWW 合法）。
    bitcask_txn_op_t raw[2] = {
        {0, {"raw", 3}, {"first", 5}},
        {0, {"raw", 3}, {"second", 6}},
    };
    assert(bitcask_put_batch_atomic(cask, raw, 2, &fault) == BITCASK_OK);
    r = NULL;
    assert(bitcask_get(cask, raw[0].key, &r, &fault) == BITCASK_OK);
    assert(r->value.size == 6 && memcmp(r->value.data, "second", 6) == 0);
    bitcask_get_result_free(r);
    assert(bitcask_put_batch_atomic(cask, NULL, 0, &fault) == BITCASK_OK);

    // 下游反馈 2026-10-06：带文档的原子批 / 事务（op = 2 → put_doc）。
    bitcask_doc_input_ex_t d = {0};
    d.text = (bitcask_slice_t){"apple", 5};
    d.meta = (bitcask_slice_t){"M-blue", 6};
    bitcask_txn_op_ex_t ex[3] = {
        {2, {"pk", 2}, {NULL, 0}, &d},
        {0, {"ix/blue/pk", 10}, {"", 0}, NULL},
        {1, {"ix/red/pk", 9}, {NULL, 0}, NULL},
    };
    assert(bitcask_put(cask, ex[2].key, (bitcask_slice_t){"", 0}, 0, &fault) ==
           BITCASK_OK);
    assert(bitcask_put_batch_atomic_ex(cask, ex, 3, &fault) == BITCASK_OK);
    r = NULL;
    assert(bitcask_get(cask, ex[0].key, &r, &fault) == BITCASK_OK);
    assert(r->value.size == 5 && memcmp(r->value.data, "apple", 5) == 0);
    assert(r->meta.size == 6 && memcmp(r->meta.data, "M-blue", 6) == 0);
    bitcask_get_result_free(r);
    r = NULL;
    assert(bitcask_get(cask, ex[1].key, &r, &fault) == BITCASK_OK);
    bitcask_get_result_free(r);
    r = NULL;
    assert(bitcask_get(cask, ex[2].key, &r, &fault) == BITCASK_ERR_NOT_FOUND);

    d.meta = (bitcask_slice_t){"M-red", 5};
    bitcask_txn_op_ex_t ex2[1] = {{2, {"pk2", 3}, {NULL, 0}, &d}};
    assert(bitcask_txn_commit_ex(cask, ex2, 1, 1, &fault) == BITCASK_OK);
    r = NULL;
    assert(bitcask_get(cask, ex2[0].key, &r, &fault) == BITCASK_OK);
    assert(r->meta.size == 5 && memcmp(r->meta.data, "M-red", 5) == 0);
    bitcask_get_result_free(r);

    // 校验拒绝：op = 2 缺 doc / 未知 op / 事务级重复 key。
    bitcask_txn_op_ex_t no_doc[1] = {{2, {"z", 1}, {NULL, 0}, NULL}};
    assert(bitcask_put_batch_atomic_ex(cask, no_doc, 1, &fault) ==
           BITCASK_ERR_INVALID_OPTION);
    assert(bitcask_txn_commit_ex(cask, no_doc, 1, 1, &fault) ==
           BITCASK_ERR_INVALID_OPTION);
    bitcask_txn_op_ex_t bad_op[1] = {{3, {"z", 1}, {"v", 1}, NULL}};
    assert(bitcask_put_batch_atomic_ex(cask, bad_op, 1, &fault) ==
           BITCASK_ERR_INVALID_OPTION);
    bitcask_txn_op_ex_t dup_ex[2] = {
        {2, {"z", 1}, {NULL, 0}, &d},
        {0, {"z", 1}, {"v", 1}, NULL},
    };
    assert(bitcask_txn_commit_ex(cask, dup_ex, 2, 1, &fault) ==
           BITCASK_ERR_INVALID_OPTION);
    r = NULL;
    assert(bitcask_get(cask, (bitcask_slice_t){"z", 1}, &r, &fault) ==
           BITCASK_ERR_NOT_FOUND);

    bitcask_close(cask);
    printf("PASS test_txn\n");
    return 0;
}

// S13-D7/D8/D11：options 新字段默认值 + status_ex + log 回调冒烟。
static void test_log_cb(int level, const char* msg, void* ctx) {
    (void)level; (void)msg;
    atomic_fetch_add((atomic_int*)ctx, 1);
}
static int test_status_ex_and_log(void) {
    bitcask_options_t opts;
    bitcask_options_init(&opts);
    assert(opts.log_fn == NULL && opts.log_ctx == NULL);
    assert(opts.hnsw_m == 0 && opts.hnsw_ef_construction == 0);

    static atomic_int log_calls;
    atomic_store(&log_calls, 0);
    opts.read_write = 1;
    opts.log_fn = test_log_cb;   // 冒烟：挂上回调不影响正常路径
    opts.log_ctx = &log_calls;

    bitcask_t* cask = NULL;
    bitcask_fault_t fault;
    bitcask_error_t err =
        bitcask_open(TDIR("statusex"), &opts, &cask, &fault);
    assert(err == BITCASK_OK);
    bitcask_slice_t k = {"sk", 2}, v = {"sv", 2};
    assert(bitcask_put(cask, k, v, 0, &fault) == BITCASK_OK);

    bitcask_status_ex_t st;
    err = bitcask_status_ex(cask, &st, &fault);
    assert(err == BITCASK_OK);
    assert(st.key_count == 1);
    assert(st.hnsw_nodes == 0);           // 无向量索引
    assert(st.search_cache_entries == 0); // 无搜索
    assert(bitcask_status_ex(cask, NULL, &fault) == BITCASK_ERR_INVALID_OPTION);

    bitcask_close(cask);
    printf("PASS test_status_ex_and_log\n");
    return 0;
}

// S13-D2：meta 过滤检索变体。文档不带 meta（C 侧暂无 meta 编码 API），
// 引擎语义：**filter 非空时无 meta 的文档一律不通过**（materialize_hits 的
// 「空 blob 不通过」约定）——故任何 filter 下命中皆 0；NULL filter 退化为
// 无过滤；非法 filter（NULL key）→ INVALID_OPTION；嵌套子树正常转换。
static int test_search_filtered(void) {
    bitcask_options_t opts;
    bitcask_options_init(&opts);
    opts.read_write = 1;
    opts.enable_search = 1;
    opts.analyzer_type = BITCASK_ANALYZER_WHITESPACE;

    bitcask_t* cask = NULL;
    bitcask_fault_t fault;
    bitcask_error_t err =
        bitcask_open(TDIR("filter"), &opts, &cask, &fault);
    if (err != BITCASK_OK) {
        fprintf(stderr, "FAIL test_search_filtered: open failed: %s\n", fault.detail);
        return 1;
    }

    const char* docs[3] = {"hello world", "hello there", "foo bar"};
    const char* keys[3] = {"f0", "f1", "f2"};
    for (int i = 0; i < 3; i++) {
        bitcask_doc_input_t doc;
        memset(&doc, 0, sizeof(doc));
        doc.text.data = docs[i];
        doc.text.size = strlen(docs[i]);
        bitcask_slice_t key = {keys[i], strlen(keys[i])};
        err = bitcask_put_doc(cask, key, &doc, 0, &fault);
        assert(err == BITCASK_OK);
    }
    bitcask_flush_index(cask);

    // Exists("tag")：无 doc 带 meta → 0 命中。
    bitcask_meta_condition_t cond_exists;
    memset(&cond_exists, 0, sizeof(cond_exists));
    cond_exists.key = "tag";
    cond_exists.op = BITCASK_META_OP_EXISTS;
    bitcask_meta_filter_t filter;
    memset(&filter, 0, sizeof(filter));
    filter.conditions = &cond_exists;
    filter.conditions_count = 1;

    bitcask_search_result_t* r = NULL;
    err = bitcask_search_text_filtered(cask, "hello", 10, &filter, &r, &fault);
    assert(err == BITCASK_OK);
    assert(r != NULL && r->count == 0);
    bitcask_search_result_free(r);

    // Neq("tag", int64 1)：无 meta 文档同样被「空 blob 不通过」滤掉 → 0。
    bitcask_meta_condition_t cond_neq;
    memset(&cond_neq, 0, sizeof(cond_neq));
    cond_neq.key = "tag";
    cond_neq.op = BITCASK_META_OP_NEQ;
    cond_neq.value.type = BITCASK_META_VALUE_INT64;
    cond_neq.value.i64 = 1;
    filter.conditions = &cond_neq;

    r = NULL;
    err = bitcask_search_text_filtered(cask, "hello", 10, &filter, &r, &fault);
    assert(err == BITCASK_OK);
    assert(r != NULL && r->count == 0);
    bitcask_search_result_free(r);

    // 嵌套：root{AND, children=[ OR{ Exists(tag), Neq(tag,1) } ]} → 转换正常，
    // 无 meta 文档仍 0 命中。
    bitcask_meta_condition_t or_conds[2];
    memset(or_conds, 0, sizeof(or_conds));
    or_conds[0] = cond_exists;
    or_conds[1] = cond_neq;
    bitcask_meta_filter_t child;
    memset(&child, 0, sizeof(child));
    child.logic_or = 1;
    child.conditions = or_conds;
    child.conditions_count = 2;
    bitcask_meta_filter_t root;
    memset(&root, 0, sizeof(root));
    root.children = &child;
    root.children_count = 1;

    r = NULL;
    err = bitcask_search_text_filtered(cask, "hello", 10, &root, &r, &fault);
    assert(err == BITCASK_OK);
    assert(r != NULL && r->count == 0);
    bitcask_search_result_free(r);

    // NULL filter 退化为无过滤。
    r = NULL;
    err = bitcask_search_text_filtered(cask, "hello", 10, NULL, &r, &fault);
    assert(err == BITCASK_OK);
    assert(r != NULL && r->count == 2);
    bitcask_search_result_free(r);

    // 非法：condition.key == NULL → INVALID_OPTION。
    bitcask_meta_condition_t bad;
    memset(&bad, 0, sizeof(bad));
    bad.op = BITCASK_META_OP_EQ;
    bitcask_meta_filter_t bad_filter;
    memset(&bad_filter, 0, sizeof(bad_filter));
    bad_filter.conditions = &bad;
    bad_filter.conditions_count = 1;
    r = NULL;
    err = bitcask_search_text_filtered(cask, "hello", 10, &bad_filter, &r, &fault);
    assert(err == BITCASK_ERR_INVALID_OPTION);
    assert(r == NULL);

    bitcask_close(cask);
    printf("PASS test_search_filtered\n");
    return 0;
}

/* S39：C 侧多字段写入 + meta 编解码。
 *
 * 本用例同时是 test_search_filtered 的补课——那个用例的每条断言都是
 * count==0，因为 C 侧此前造不出 meta blob，过滤树从来没在「真有 meta」的
 * 文档上跑过。这里先 bitcask_meta_encode 出真 blob，再验过滤真的命中。 */
static int test_doc_fields_and_meta(void) {
    const char* dir = TDIR("fields");
    rmrf(dir);

    bitcask_options_t opts;
    bitcask_options_init(&opts);
    opts.read_write = 1;
    opts.enable_search = 1;
    opts.analyzer_type = BITCASK_ANALYZER_WHITESPACE;

    bitcask_t* cask = NULL;
    bitcask_fault_t fault;
    bitcask_error_t err = bitcask_open(dir, &opts, &cask, &fault);
    if (err != BITCASK_OK) {
        fprintf(stderr, "FAIL test_doc_fields_and_meta: open: %s\n", fault.detail);
        return 1;
    }

    /* ---- meta 编码：**故意乱序**传入，验证内部自己排 ---- */
    bitcask_meta_entry_t entries[3];
    memset(entries, 0, sizeof(entries));
    entries[0].key = "price";
    entries[0].value.type = BITCASK_META_VALUE_INT64;
    entries[0].value.i64 = 42;
    entries[1].key = "author";
    entries[1].value.type = BITCASK_META_VALUE_STRING;
    entries[1].value.str = "david";
    entries[2].key = "draft";
    entries[2].value.type = BITCASK_META_VALUE_BOOL;
    entries[2].value.i64 = 0;

    bitcask_slice_t meta_blob;
    memset(&meta_blob, 0, sizeof(meta_blob));
    err = bitcask_meta_encode(entries, 3, &meta_blob, &fault);
    assert(err == BITCASK_OK);
    assert(meta_blob.data != NULL && meta_blob.size > 0);

    /* ---- 写：d0 带 text + 两个命名字段 + meta；d1 只有命名字段 ---- */
    bitcask_doc_field_t f0[2];
    memset(f0, 0, sizeof(f0));
    f0[0].name.data = "title";  f0[0].name.size = 5;
    f0[0].value.data = "alpha";  f0[0].value.size = 5;
    f0[1].name.data = "body";   f0[1].name.size = 4;
    f0[1].value.data = "gamma"; f0[1].value.size = 5;

    bitcask_doc_input_ex_t d0;
    memset(&d0, 0, sizeof(d0));
    d0.text.data = "hello world";  d0.text.size = 11;
    d0.meta = meta_blob;
    d0.fields = f0;
    d0.fields_count = 2;
    bitcask_slice_t k0 = {"d0", 2};
    err = bitcask_put_doc_ex(cask, k0, &d0, 0, &fault);
    if (err != BITCASK_OK) {
        fprintf(stderr, "FAIL test_doc_fields_and_meta: put_doc_ex: %s\n", fault.detail);
        bitcask_close(cask);
        return 1;
    }

    bitcask_doc_field_t f1[1];
    memset(f1, 0, sizeof(f1));
    f1[0].name.data = "title"; f1[0].name.size = 5;
    f1[0].value.data = "beta"; f1[0].value.size = 4;

    bitcask_doc_input_ex_t d1;
    memset(&d1, 0, sizeof(d1));  /* text 留空 */
    d1.fields = f1;
    d1.fields_count = 1;
    bitcask_slice_t k1 = {"d1", 2};
    err = bitcask_put_doc_ex(cask, k1, &d1, 0, &fault);
    assert(err == BITCASK_OK);

    bitcask_flush_index(cask);

    /* ---- S41：get_doc 读回命名字段；field id 已翻译为原名 ---- */
    {
        bitcask_get_doc_result_t* doc = NULL;
        err = bitcask_get_doc(cask, k0, &doc, &fault);
        assert(err == BITCASK_OK && doc != NULL);
        assert(doc->value.size == 11);
        assert(memcmp(doc->value.data, "hello world", 11) == 0);
        assert(doc->meta.size == meta_blob.size);
        assert(memcmp(doc->meta.data, meta_blob.data, meta_blob.size) == 0);
        assert(doc->fields_count == 2);
        assert(strcmp(doc->fields[0].name, "title") == 0);
        assert(doc->fields[0].value.size == 5);
        assert(memcmp(doc->fields[0].value.data, "alpha", 5) == 0);
        assert(strcmp(doc->fields[1].name, "body") == 0);
        assert(doc->fields[1].value.size == 5);
        assert(memcmp(doc->fields[1].value.data, "gamma", 5) == 0);
        bitcask_get_doc_result_free(doc);

        doc = NULL;
        err = bitcask_get_doc(cask, k1, &doc, &fault);
        assert(err == BITCASK_OK && doc != NULL);
        assert(doc->value.size == 0);
        assert(doc->fields_count == 1);
        assert(strcmp(doc->fields[0].name, "title") == 0);
        assert(doc->fields[0].value.size == 4);
        assert(memcmp(doc->fields[0].value.data, "beta", 4) == 0);
        bitcask_get_doc_result_free(doc);
    }

    /* ---- 命名字段可检索（这条在 S39 之前的纯 C 库上恒为 0 命中）---- */
    {
        bitcask_search_result_t* r = NULL;
        err = bitcask_search_fields(cask, "title:alpha", 10, &r, &fault);
        assert(err == BITCASK_OK && r != NULL);
        if (r->count != 1 || strcmp(r->hits[0].key, "d0") != 0) {
            fprintf(stderr, "FAIL: title:alpha count=%zu\n", r->count);
            bitcask_search_result_free(r);
            bitcask_close(cask);
            return 1;
        }
        bitcask_search_result_free(r);

        r = NULL;
        err = bitcask_search_fields(cask, "title:beta", 10, &r, &fault);
        assert(err == BITCASK_OK && r != NULL && r->count == 1);
        assert(strcmp(r->hits[0].key, "d1") == 0);
        bitcask_search_result_free(r);

        /* body 字段独立于 title：title:gamma 不命中 */
        r = NULL;
        err = bitcask_search_fields(cask, "title:gamma", 10, &r, &fault);
        assert(err == BITCASK_OK && r != NULL && r->count == 0);
        bitcask_search_result_free(r);
    }

    /* ---- text 走默认字段，fields 不进默认字段 ---- */
    {
        bitcask_search_result_t* r = NULL;
        err = bitcask_search_text(cask, "hello", 10, &r, &fault);
        assert(err == BITCASK_OK && r != NULL && r->count == 1);
        assert(strcmp(r->hits[0].key, "d0") == 0);
        bitcask_search_result_free(r);

        /* "beta" 只存在于 d1 的 title 字段，d1 连 text 都没有——但 catch-all
           （index_catch_all 默认 true）把命名字段词项并进了默认字段，所以词袋
           搜索照样命中。这条钉住该语义：fields 不是「只能靠 search_fields 找
           到」，两条路都通；search_fields 的 field: 限定才是「只查该字段」。 */
        r = NULL;
        err = bitcask_search_text(cask, "beta", 10, &r, &fault);
        assert(err == BITCASK_OK && r != NULL && r->count == 1);
        assert(strcmp(r->hits[0].key, "d1") == 0);
        bitcask_search_result_free(r);
    }

    /* ---- meta 过滤：现在有真 blob 了，能验命中而不只是 0 ---- */
    {
        bitcask_meta_condition_t cond;
        memset(&cond, 0, sizeof(cond));
        cond.key = "author";
        cond.op = BITCASK_META_OP_EQ;
        cond.value.type = BITCASK_META_VALUE_STRING;
        cond.value.str = "david";
        bitcask_meta_filter_t filter;
        memset(&filter, 0, sizeof(filter));
        filter.conditions = &cond;
        filter.conditions_count = 1;

        bitcask_search_result_t* r = NULL;
        err = bitcask_search_text_filtered(cask, "hello", 10, &filter, &r, &fault);
        assert(err == BITCASK_OK && r != NULL);
        if (r->count != 1) {
            fprintf(stderr, "FAIL: meta filter Eq(author,david) count=%zu\n", r->count);
            bitcask_search_result_free(r);
            bitcask_close(cask);
            return 1;
        }
        bitcask_search_result_free(r);

        /* Gt(price, 100) → 不通过 */
        cond.key = "price";
        cond.op = BITCASK_META_OP_GT;
        cond.value.type = BITCASK_META_VALUE_INT64;
        cond.value.i64 = 100;
        cond.value.str = NULL;
        r = NULL;
        err = bitcask_search_text_filtered(cask, "hello", 10, &filter, &r, &fault);
        assert(err == BITCASK_OK && r != NULL && r->count == 0);
        bitcask_search_result_free(r);
    }

    /* ---- 读回：get 的 meta 段能被 lookup / 遍历 ---- */
    {
        bitcask_get_result_t* g = NULL;
        err = bitcask_get(cask, k0, &g, &fault);
        assert(err == BITCASK_OK && g != NULL);
        assert(g->meta.size == meta_blob.size);
        assert(memcmp(g->meta.data, meta_blob.data, meta_blob.size) == 0);

        bitcask_meta_value_view_t v;
        assert(bitcask_meta_lookup(g->meta, "price", &v) == 1);
        assert(v.type == BITCASK_META_VALUE_INT64 && v.i64 == 42);

        assert(bitcask_meta_lookup(g->meta, "author", &v) == 1);
        assert(v.type == BITCASK_META_VALUE_STRING);
        assert(v.str.size == 5 && memcmp(v.str.data, "david", 5) == 0);

        assert(bitcask_meta_lookup(g->meta, "draft", &v) == 1);
        assert(v.type == BITCASK_META_VALUE_BOOL && v.i64 == 0);

        /* 未命中 / NULL key / 空 blob 一律 0，且 out 置 NULL 类型 */
        assert(bitcask_meta_lookup(g->meta, "nope", &v) == 0);
        assert(v.type == BITCASK_META_VALUE_NULL);
        assert(bitcask_meta_lookup(g->meta, NULL, &v) == 0);
        {
            bitcask_slice_t empty = {NULL, 0};
            assert(bitcask_meta_lookup(empty, "price", &v) == 0);
        }

        /* 遍历：3 条，key 升序（author < draft < price） */
        bitcask_meta_iter_t it;
        assert(bitcask_meta_iter_begin(g->meta, &it) == 1);
        const char* expect[3] = {"author", "draft", "price"};
        int n = 0;
        bitcask_slice_t key;
        while (bitcask_meta_iter_next(g->meta, &it, &key, &v)) {
            assert(n < 3);
            assert(key.size == strlen(expect[n]));
            assert(memcmp(key.data, expect[n], key.size) == 0);
            n++;
        }
        assert(n == 3);

        /* out 参数可为 NULL（只数条数） */
        assert(bitcask_meta_iter_begin(g->meta, &it) == 1);
        n = 0;
        while (bitcask_meta_iter_next(g->meta, &it, NULL, NULL)) n++;
        assert(n == 3);

        bitcask_get_result_free(g);
    }

    /* ---- 编码器的错误面 ---- */
    {
        bitcask_slice_t blob;
        memset(&blob, 0, sizeof(blob));

        /* 重复 key → INVALID_OPTION（release 下 C++ assert 不设防，故必须由 C 层拦） */
        bitcask_meta_entry_t dup[2];
        memset(dup, 0, sizeof(dup));
        dup[0].key = "k";
        dup[0].value.type = BITCASK_META_VALUE_INT64;
        dup[0].value.i64 = 1;
        dup[1].key = "k";
        dup[1].value.type = BITCASK_META_VALUE_INT64;
        dup[1].value.i64 = 2;
        err = bitcask_meta_encode(dup, 2, &blob, &fault);
        assert(err == BITCASK_ERR_INVALID_OPTION);
        assert(blob.data == NULL && blob.size == 0);

        /* key == NULL → INVALID_OPTION */
        bitcask_meta_entry_t bad;
        memset(&bad, 0, sizeof(bad));
        bad.value.type = BITCASK_META_VALUE_INT64;
        err = bitcask_meta_encode(&bad, 1, &blob, &fault);
        assert(err == BITCASK_ERR_INVALID_OPTION);

        /* STRING 缺 str → INVALID_OPTION */
        memset(&bad, 0, sizeof(bad));
        bad.key = "s";
        bad.value.type = BITCASK_META_VALUE_STRING;
        bad.value.str = NULL;
        err = bitcask_meta_encode(&bad, 1, &blob, &fault);
        assert(err == BITCASK_ERR_INVALID_OPTION);

        /* n==0 → OK + 空 blob（等价「不带 meta」，无需 free） */
        err = bitcask_meta_encode(NULL, 0, &blob, &fault);
        assert(err == BITCASK_OK && blob.data == NULL && blob.size == 0);

        /* out_blob == NULL → INVALID_OPTION */
        err = bitcask_meta_encode(entries, 3, NULL, &fault);
        assert(err == BITCASK_ERR_INVALID_OPTION);
    }

    /* ---- put_doc_ex 的参数面 ---- */
    {
        bitcask_doc_input_ex_t bad;
        memset(&bad, 0, sizeof(bad));
        bad.text.data = "x"; bad.text.size = 1;
        bad.fields_count = 1;  /* fields==NULL 但 count>0 */
        err = bitcask_put_doc_ex(cask, k0, &bad, 0, &fault);
        assert(err == BITCASK_ERR_INVALID_OPTION);

        err = bitcask_put_doc_ex(cask, k0, NULL, 0, &fault);
        assert(err == BITCASK_ERR_INVALID_OPTION);

        /* fields_count==0 时与 bitcask_put_doc 同义 */
        bitcask_doc_input_ex_t plain;
        memset(&plain, 0, sizeof(plain));
        plain.text.data = "plain text"; plain.text.size = 10;
        bitcask_slice_t k2 = {"d2", 2};
        err = bitcask_put_doc_ex(cask, k2, &plain, 0, &fault);
        assert(err == BITCASK_OK);
    }

    /* blob_free 幂等 */
    bitcask_meta_blob_free(&meta_blob);
    assert(meta_blob.data == NULL && meta_blob.size == 0);
    bitcask_meta_blob_free(&meta_blob);
    bitcask_meta_blob_free(NULL);

    bitcask_close(cask);

    /* ---- 重开：字段名经 field.schema 还原，命名字段仍可检索 ---- */
    {
        bitcask_t* c2 = NULL;
        err = bitcask_open(dir, &opts, &c2, &fault);
        assert(err == BITCASK_OK);
        bitcask_search_result_t* r = NULL;
        err = bitcask_search_fields(c2, "title:alpha", 10, &r, &fault);
        assert(err == BITCASK_OK && r != NULL);
        if (r->count != 1) {
            fprintf(stderr, "FAIL: reopen title:alpha count=%zu\n", r->count);
            bitcask_search_result_free(r);
            bitcask_close(c2);
            return 1;
        }
        bitcask_search_result_free(r);
        bitcask_close(c2);
    }

    printf("PASS test_doc_fields_and_meta\n");
    return 0;
}

/* S39：分页（offset）与高亮检索。两者在 C 侧此前都无从表达——
   offset 是 C++ search_text/search_phrase/bool_search 一直有、C 侧三个函数
   全无的参数；search_text_highlight 则是 C 侧完全缺失的符号。 */
static int test_paging_and_highlight(void) {
    const char* dir = TDIR("paging");
    rmrf(dir);

    bitcask_options_t opts;
    bitcask_options_init(&opts);
    opts.read_write = 1;
    opts.enable_search = 1;
    opts.analyzer_type = BITCASK_ANALYZER_WHITESPACE;

    bitcask_t* cask = NULL;
    bitcask_fault_t fault;
    bitcask_error_t err = bitcask_open(dir, &opts, &cask, &fault);
    if (err != BITCASK_OK) {
        fprintf(stderr, "FAIL test_paging_and_highlight: open: %s\n", fault.detail);
        return 1;
    }

    /* 5 篇都含 "alpha"，词频递减 → BM25 排名可预期地不同。 */
    const char* texts[5] = {
        "alpha alpha alpha alpha beta",
        "alpha alpha alpha beta",
        "alpha alpha beta",
        "alpha beta gamma",
        "alpha beta gamma delta epsilon"
    };
    const char* keys[5] = {"p0", "p1", "p2", "p3", "p4"};
    for (int i = 0; i < 5; i++) {
        bitcask_doc_input_t doc;
        memset(&doc, 0, sizeof(doc));
        doc.text.data = texts[i];
        doc.text.size = strlen(texts[i]);
        bitcask_slice_t key = {keys[i], strlen(keys[i])};
        err = bitcask_put_doc(cask, key, &doc, 0, &fault);
        assert(err == BITCASK_OK);
    }
    bitcask_flush_index(cask);

    /* ---- 分页：整页 vs 逐页，同一排名序 ---- */
    char page_all[5][32];
    size_t total = 0;
    {
        bitcask_search_result_t* r = NULL;
        err = bitcask_search_text_ex(cask, "alpha", 10, NULL, 0, &r, &fault);
        assert(err == BITCASK_OK && r != NULL);
        if (r->count != 5) {
            fprintf(stderr, "FAIL: baseline count=%zu\n", r->count);
            bitcask_search_result_free(r);
            bitcask_close(cask);
            return 1;
        }
        total = r->count;
        for (size_t i = 0; i < total; i++) {
            snprintf(page_all[i], sizeof(page_all[i]), "%s", r->hits[i].key);
        }
        bitcask_search_result_free(r);
    }

    /* k=2 逐页取，拼起来必须与整页前 4 条逐条相等 */
    for (size_t off = 0; off + 2 <= 4; off += 2) {
        bitcask_search_result_t* r = NULL;
        err = bitcask_search_text_ex(cask, "alpha", 2, NULL, off, &r, &fault);
        assert(err == BITCASK_OK && r != NULL);
        if (r->count != 2) {
            fprintf(stderr, "FAIL: page off=%zu count=%zu\n", off, r->count);
            bitcask_search_result_free(r);
            bitcask_close(cask);
            return 1;
        }
        for (size_t i = 0; i < 2; i++) {
            if (strcmp(r->hits[i].key, page_all[off + i]) != 0) {
                fprintf(stderr, "FAIL: page off=%zu i=%zu got %s want %s\n",
                        off, i, r->hits[i].key, page_all[off + i]);
                bitcask_search_result_free(r);
                bitcask_close(cask);
                return 1;
            }
        }
        bitcask_search_result_free(r);
    }

    /* offset 越过总数 → 空结果而非错误 */
    {
        bitcask_search_result_t* r = NULL;
        err = bitcask_search_text_ex(cask, "alpha", 10, NULL, 99, &r, &fault);
        assert(err == BITCASK_OK && r != NULL && r->count == 0);
        bitcask_search_result_free(r);
    }

    /* filter 非空——哪怕是空树——时，没有 meta 段的文档一律不通过（引擎
       「空 blob 不通过」约定）。上面 5 篇都没带 meta，故这里恒 0；这不是
       offset 的锅，是过滤语义。 */
    {
        bitcask_meta_filter_t empty;
        memset(&empty, 0, sizeof(empty));
        bitcask_search_result_t* r = NULL;
        err = bitcask_search_text_ex(cask, "alpha", 10, &empty, 1, &r, &fault);
        assert(err == BITCASK_OK && r != NULL && r->count == 0);
        bitcask_search_result_free(r);
    }

    /* filter + offset 真正一起生效：另写 3 篇带 meta 的文档（词 "omega"，与
       上面的 alpha 排名互不干扰），grp=1 的两篇里跳过第一篇。 */
    {
        const char* qtexts[3] = {"omega omega omega", "omega omega", "omega"};
        const char* qkeys[3] = {"q0", "q1", "q2"};
        const int64_t grps[3] = {1, 1, 2};
        for (int i = 0; i < 3; i++) {
            bitcask_meta_entry_t e;
            memset(&e, 0, sizeof(e));
            e.key = "grp";
            e.value.type = BITCASK_META_VALUE_INT64;
            e.value.i64 = grps[i];
            bitcask_slice_t blob;
            memset(&blob, 0, sizeof(blob));
            err = bitcask_meta_encode(&e, 1, &blob, &fault);
            assert(err == BITCASK_OK);

            bitcask_doc_input_t doc;
            memset(&doc, 0, sizeof(doc));
            doc.text.data = qtexts[i];
            doc.text.size = strlen(qtexts[i]);
            doc.meta = blob;
            bitcask_slice_t key = {qkeys[i], strlen(qkeys[i])};
            err = bitcask_put_doc(cask, key, &doc, 0, &fault);
            assert(err == BITCASK_OK);
            bitcask_meta_blob_free(&blob);
        }
        bitcask_flush_index(cask);

        bitcask_meta_condition_t cond;
        memset(&cond, 0, sizeof(cond));
        cond.key = "grp";
        cond.op = BITCASK_META_OP_EQ;
        cond.value.type = BITCASK_META_VALUE_INT64;
        cond.value.i64 = 1;
        bitcask_meta_filter_t f;
        memset(&f, 0, sizeof(f));
        f.conditions = &cond;
        f.conditions_count = 1;

        bitcask_search_result_t* r = NULL;
        err = bitcask_search_text_ex(cask, "omega", 10, &f, 0, &r, &fault);
        assert(err == BITCASK_OK && r != NULL);
        if (r->count != 2) {
            fprintf(stderr, "FAIL: filter grp=1 count=%zu\n", r->count);
            bitcask_search_result_free(r);
            bitcask_close(cask);
            return 1;
        }
        char first[32];
        snprintf(first, sizeof(first), "%s", r->hits[0].key);
        char second[32];
        snprintf(second, sizeof(second), "%s", r->hits[1].key);
        bitcask_search_result_free(r);

        r = NULL;
        err = bitcask_search_text_ex(cask, "omega", 10, &f, 1, &r, &fault);
        assert(err == BITCASK_OK && r != NULL);
        if (r->count != 1 || strcmp(r->hits[0].key, second) != 0) {
            fprintf(stderr, "FAIL: filter+offset got count=%zu key=%s want %s\n",
                    r->count, r->count ? r->hits[0].key : "(none)", second);
            bitcask_search_result_free(r);
            bitcask_close(cask);
            return 1;
        }
        (void)first;
        bitcask_search_result_free(r);
    }

    /* 非法 filter 仍走 INVALID_OPTION（与 *_filtered 一致） */
    {
        bitcask_meta_condition_t bad;
        memset(&bad, 0, sizeof(bad));  /* key == NULL */
        bitcask_meta_filter_t bf;
        memset(&bf, 0, sizeof(bf));
        bf.conditions = &bad;
        bf.conditions_count = 1;
        bitcask_search_result_t* r = NULL;
        err = bitcask_search_text_ex(cask, "alpha", 10, &bf, 0, &r, &fault);
        assert(err == BITCASK_ERR_INVALID_OPTION && r == NULL);
    }

    /* phrase / bool 的分页版：offset=0 与既有无 offset 版同结果 */
    {
        bitcask_search_result_t* a = NULL;
        bitcask_search_result_t* b = NULL;
        err = bitcask_search_phrase(cask, "alpha beta", 10, &a, &fault);
        assert(err == BITCASK_OK && a != NULL);
        err = bitcask_search_phrase_ex(cask, "alpha beta", 10, 0, &b, &fault);
        assert(err == BITCASK_OK && b != NULL && b->count == a->count);
        if (a->count > 1) {
            bitcask_search_result_t* c = NULL;
            err = bitcask_search_phrase_ex(cask, "alpha beta", 10, 1, &c, &fault);
            assert(err == BITCASK_OK && c != NULL && c->count == a->count - 1);
            assert(strcmp(c->hits[0].key, a->hits[1].key) == 0);
            bitcask_search_result_free(c);
        }
        bitcask_search_result_free(a);
        bitcask_search_result_free(b);

        a = NULL; b = NULL;
        err = bitcask_bool_search(cask, "alpha AND beta", 10, &a, &fault);
        assert(err == BITCASK_OK && a != NULL);
        err = bitcask_bool_search_ex(cask, "alpha AND beta", 10, 0, &b, &fault);
        assert(err == BITCASK_OK && b != NULL && b->count == a->count);
        bitcask_search_result_free(a);
        bitcask_search_result_free(b);
    }

    /* 参数面 */
    {
        bitcask_search_result_t* r = NULL;
        assert(bitcask_search_text_ex(NULL, "alpha", 10, NULL, 0, &r, &fault)
               == BITCASK_ERR_INVALID_OPTION);
        assert(bitcask_search_text_ex(cask, NULL, 10, NULL, 0, &r, &fault)
               == BITCASK_ERR_INVALID_OPTION);
        assert(bitcask_search_text_ex(cask, "alpha", 10, NULL, 0, NULL, &fault)
               == BITCASK_ERR_INVALID_OPTION);
        assert(bitcask_search_phrase_ex(cask, NULL, 10, 0, &r, &fault)
               == BITCASK_ERR_INVALID_OPTION);
        assert(bitcask_bool_search_ex(cask, NULL, 10, 0, &r, &fault)
               == BITCASK_ERR_INVALID_OPTION);
    }

    /* ---- 高亮 ---- */
    {
        /* 默认配置：<em>alpha</em> */
        bitcask_search_result_ex_t* r = NULL;
        err = bitcask_search_text_highlight(cask, "alpha", 3, NULL, &r, &fault);
        if (err != BITCASK_OK || r == NULL) {
            fprintf(stderr, "FAIL: highlight err=%d\n", err);
            bitcask_close(cask);
            return 1;
        }
        if (r->count != 3) {
            fprintf(stderr, "FAIL: highlight count=%zu\n", r->count);
            bitcask_search_result_ex_free(r);
            bitcask_close(cask);
            return 1;
        }
        /* 排名与普通 search_text 一致 */
        assert(strcmp(r->hits[0].key, page_all[0]) == 0);

        int saw_tag = 0;
        for (size_t i = 0; i < r->count; i++) {
            assert(r->hits[i].key != NULL);
            /* 片段可能为空（原文 LRU 未命中时降级），但不该是野指针 */
            if (r->hits[i].highlights_count == 0) {
                assert(r->hits[i].highlights == NULL);
                continue;
            }
            for (size_t j = 0; j < r->hits[i].highlights_count; j++) {
                assert(r->hits[i].highlights[j].text != NULL);
                if (strstr(r->hits[i].highlights[j].text, "<em>alpha</em>")) {
                    saw_tag = 1;
                }
            }
        }
        if (!saw_tag) {
            fprintf(stderr, "FAIL: highlight produced no <em> fragment\n");
            bitcask_search_result_ex_free(r);
            bitcask_close(cask);
            return 1;
        }
        bitcask_search_result_ex_free(r);
    }
    {
        /* 自定义标签；只填想改的字段，其余保持 C++ 默认 */
        bitcask_highlight_options_t hopts;
        memset(&hopts, 0, sizeof(hopts));
        hopts.pre_tag = "[[";
        hopts.post_tag = "]]";
        hopts.max_fragments = 1;

        bitcask_search_result_ex_t* r = NULL;
        err = bitcask_search_text_highlight(cask, "alpha", 2, &hopts, &r, &fault);
        assert(err == BITCASK_OK && r != NULL && r->count == 2);
        int saw = 0;
        for (size_t i = 0; i < r->count; i++) {
            assert(r->hits[i].highlights_count <= 1);  /* max_fragments 生效 */
            for (size_t j = 0; j < r->hits[i].highlights_count; j++) {
                if (strstr(r->hits[i].highlights[j].text, "[[alpha]]")) saw = 1;
            }
        }
        assert(saw);
        bitcask_search_result_ex_free(r);
    }
    {
        /* 零命中 → 非 NULL 结果、count==0；free 与 NULL free 均安全 */
        bitcask_search_result_ex_t* r = NULL;
        err = bitcask_search_text_highlight(cask, "zzz", 10, NULL, &r, &fault);
        assert(err == BITCASK_OK && r != NULL && r->count == 0);
        bitcask_search_result_ex_free(r);
        bitcask_search_result_ex_free(NULL);

        assert(bitcask_search_text_highlight(NULL, "alpha", 10, NULL, &r, &fault)
               == BITCASK_ERR_INVALID_OPTION);
        assert(bitcask_search_text_highlight(cask, NULL, 10, NULL, &r, &fault)
               == BITCASK_ERR_INVALID_OPTION);
        assert(bitcask_search_text_highlight(cask, "alpha", 10, NULL, NULL, &fault)
               == BITCASK_ERR_INVALID_OPTION);
    }

    bitcask_close(cask);
    printf("PASS test_paging_and_highlight\n");
    return 0;
}

// 注：C API 的 bitcask_close **销毁句柄**（adopt+delete），故纯 C 无「已关闭但存活」
// 状态——close 后再用是 use-after-free（caller bug），非 BITCASK_ERR_CLOSED 场景。
// kClosed 的实际受益方是 C++ 消费方（Cask::close 保留对象 + fail-fast），其覆盖见
// C++ 测试 CrashRecoveryTest.OperationsAfterCloseReturnErrorNotUb。


/* S36：Level B（keydir 磁盘驻留）冒烟——预算开启下写入远超预算、全部可
   读（冷路径）、重开（v4 子集快照 + BCOM v3 戳）数据无损。 */
static int test_levelb(void) {
    bitcask_options_t opts;
    bitcask_options_init(&opts);
    opts.read_write = 1;
    opts.keydir_cache_entries = 512; /* 2000 键 ≫ 512 预算 → 深度逐出 */

    bitcask_t* cask = NULL;
    bitcask_fault_t fault;
    if (bitcask_open(TDIR("levelb"), &opts, &cask, &fault) !=
        BITCASK_OK) {
        fprintf(stderr, "FAIL test_levelb: open failed: %s\n", fault.detail);
        return 1;
    }
    char kb[32], vb[32];
    for (int i = 0; i < 2000; i++) {
        int kl = snprintf(kb, sizeof kb, "lb%d", i);
        int vl = snprintf(vb, sizeof vb, "val-%d", i);
        bitcask_slice_t k = {kb, (size_t)kl}, v = {vb, (size_t)vl};
        assert(bitcask_put(cask, k, v, 0, &fault) == BITCASK_OK);
    }
    for (int i = 0; i < 2000; i += 111) { /* 抽查（多数走冷路径） */
        int kl = snprintf(kb, sizeof kb, "lb%d", i);
        int vl = snprintf(vb, sizeof vb, "val-%d", i);
        bitcask_slice_t k = {kb, (size_t)kl};
        bitcask_get_result_t* res = NULL;
        assert(bitcask_get(cask, k, &res, &fault) == BITCASK_OK);
        assert(res->value.size == (size_t)vl &&
               memcmp(res->value.data, vb, (size_t)vl) == 0);
        bitcask_get_result_free(res);
    }
    bitcask_close(cask);

    /* 重开：子集快照 + 模式戳快路径；数据无损。 */
    if (bitcask_open(TDIR("levelb"), &opts, &cask, &fault) !=
        BITCASK_OK) {
        fprintf(stderr, "FAIL test_levelb: reopen failed: %s\n", fault.detail);
        return 1;
    }
    for (int i = 1; i < 2000; i += 97) {
        int kl = snprintf(kb, sizeof kb, "lb%d", i);
        int vl = snprintf(vb, sizeof vb, "val-%d", i);
        bitcask_slice_t k = {kb, (size_t)kl};
        bitcask_get_result_t* res = NULL;
        assert(bitcask_get(cask, k, &res, &fault) == BITCASK_OK);
        assert(res->value.size == (size_t)vl &&
               memcmp(res->value.data, vb, (size_t)vl) == 0);
        bitcask_get_result_free(res);
    }
    bitcask_close(cask);
    printf("PASS test_levelb\n");
    return 0;
}


/* ⚠️ Release 构建下 NDEBUG 把 assert 整个抹掉（本文件其它用例在 Release 上
 * 其实什么都没判）。这一节用自己的宏：判失败就报行号、返回 1，与构建类型无关。 */
#define MP_CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "FAIL test_merge_policy_files_checkpoint: line %d: %s\n", __LINE__, #cond); \
    return 1; } } while (0)

/* 6.4.0：merge 策略 / 显式文件表 / 手动 checkpoint（keel 2026-09-13 锦书那条账）。
 * 路线：max_file_size 压到 8 KiB 逼出多个 sealed 文件，写两轮同键（第一轮全死）
 * ⇒ 老文件碎片率 100%；策略缺省（60%）与收紧（frag_merge_trigger=0）都该报
 * needs=1，这里用**逐字节等价**（policy=NULL vs 缺省结构体）与**闸**（越界拒绝、
 * 名字不对拒绝、active 文件拒绝）两类判据钉住新面，而不是钉具体阈值的数学。 */
static int test_merge_policy_files_checkpoint(void) {
    bitcask_fault_t fault;
    bitcask_t* cask = NULL;

    /* ① 缺省结构体与 C++ 缺省逐字相同（数字抄自 include/bitcask/merge_policy.hpp）。 */
    bitcask_merge_policy_t pol;
    bitcask_merge_policy_init(&pol);
    MP_CHECK(pol.frag_merge_trigger == 60);
    MP_CHECK(pol.dead_bytes_merge_trigger == 512ULL * 1024ULL * 1024ULL);
    MP_CHECK(pol.deletion_rate_trigger == 0);
    MP_CHECK(pol.frag_threshold == 40);
    MP_CHECK(pol.dead_bytes_threshold == 128ULL * 1024ULL * 1024ULL);
    MP_CHECK(pol.small_file_threshold == 10ULL * 1024ULL * 1024ULL);
    MP_CHECK(pol.expiry_secs == 0 && pol.expiry_grace_time == 0 && pol.max_merge_size == 0);

    bitcask_options_t opts;
    bitcask_options_init(&opts);
    opts.read_write = 1;
    opts.max_file_size = 8 * 1024;  /* 逼文件滚动 */

    /* ② 百分比越界：三格各拒一次，不碰盘（目录此刻还不存在，之后也不该存在）。 */
    {
        int bad[3][2] = {{0, 101}, {1, -1}, {2, 101}};
        for (int i = 0; i < 3; ++i) {
            bitcask_merge_policy_t p2 = pol;
            if (bad[i][0] == 0) p2.frag_merge_trigger = bad[i][1];
            if (bad[i][0] == 1) p2.frag_threshold = bad[i][1];
            if (bad[i][0] == 2) p2.deletion_rate_trigger = bad[i][1];
            cask = (bitcask_t*)0x1;
            bitcask_error_t e = bitcask_open_ex(TDIR("mergepol"), &opts, &p2, &cask, &fault);
            MP_CHECK(e == BITCASK_ERR_INVALID_OPTION);
            MP_CHECK(cask == NULL);
            MP_CHECK(strstr(fault.detail, "out of [0, 100]") != NULL);
        }
    }

    /* ③ 收紧的策略开库、写两轮同键。 */
    pol.frag_merge_trigger = 30;
    pol.frag_threshold = 20;
    bitcask_error_t err = bitcask_open_ex(TDIR("mergepol"), &opts, &pol, &cask, &fault);
    if (err != BITCASK_OK) {
        fprintf(stderr, "FAIL test_merge_policy: open_ex: %s\n", fault.detail);
        return 1;
    }
    char kbuf[32], vbuf[256];
    memset(vbuf, 'x', sizeof vbuf);
    for (int round = 0; round < 2; ++round) {
        for (int i = 0; i < 200; i++) {
            int klen = snprintf(kbuf, sizeof(kbuf), "mp_%d", i);
            bitcask_slice_t k = {kbuf, (size_t)klen};
            bitcask_slice_t v = {vbuf, sizeof vbuf};
            MP_CHECK(bitcask_put(cask, k, v, 0, &fault) == BITCASK_OK);
        }
    }

    /* ④ 显式表的闸：名字不对 / active 文件，都是 INVALID_OPTION、不碰盘。 */
    {
        char bogus_path[512];
        snprintf(bogus_path, sizeof bogus_path, "%s/not-a-data-file.txt", TDIR("mergepol"));
        const char* bogus[1] = {bogus_path};
        err = bitcask_merge_files(cask, bogus, 1, &fault);
        MP_CHECK(err == BITCASK_ERR_INVALID_OPTION);
        MP_CHECK(strstr(fault.detail, "not a data file") != NULL);

        const char* nul[1] = {NULL};
        err = bitcask_merge_files(cask, nul, 1, &fault);
        MP_CHECK(err == BITCASK_ERR_INVALID_OPTION);
    }

    /* ⑤ needs_merge：老文件已 100% 死 ⇒ needs=1 且有候选（active 文件被排除）。 */
    bitcask_needs_merge_t nm;
    err = bitcask_needs_merge(cask, &nm, &fault);
    if (err != BITCASK_OK) {
        fprintf(stderr, "FAIL test_merge_policy: needs_merge: %s\n", fault.detail);
        bitcask_close(cask);
        return 1;
    }
    MP_CHECK(nm.needs == 1);
    MP_CHECK(nm.files_count >= 1);
    printf("  needs_merge: %zu candidate file(s)\n", nm.files_count);

    /* ⑥ 显式表并**第一个**候选 —— 与 needs_merge 的候选是同一种路径形状。 */
    {
        const char* one[1] = {nm.files[0]};
        err = bitcask_merge_files(cask, one, 1, &fault);
        if (err != BITCASK_OK) {
            fprintf(stderr, "FAIL test_merge_policy: merge_files: %s\n", fault.detail);
            bitcask_needs_merge_free(&nm);
            bitcask_close(cask);
            return 1;
        }
    }
    bitcask_needs_merge_free(&nm);

    /* ⑦ 键都还在（并掉的是死记录）。 */
    for (int i = 0; i < 200; i += 37) {
        int klen = snprintf(kbuf, sizeof(kbuf), "mp_%d", i);
        bitcask_slice_t k = {kbuf, (size_t)klen};
        bitcask_get_result_t* res = NULL;
        MP_CHECK(bitcask_get(cask, k, &res, &fault) == BITCASK_OK);
        MP_CHECK(res->value.size == sizeof vbuf);
        bitcask_get_result_free(res);
    }

    /* ⑧ 手动 checkpoint：读写句柄 OK（顺带排掉退休文件）。 */
    err = bitcask_checkpoint(cask, &fault);
    if (err != BITCASK_OK) {
        fprintf(stderr, "FAIL test_merge_policy: checkpoint: %s\n", fault.detail);
        bitcask_close(cask);
        return 1;
    }

    /* ⑨ 空表 = 自动（与 bitcask_merge 等价），不是「并零个」：调得通。 */
    MP_CHECK(bitcask_merge_files(cask, NULL, 0, &fault) == BITCASK_OK);
    bitcask_close(cask);

    /* ⑩ 只读句柄：checkpoint → READ_ONLY；policy=NULL 的 open_ex 与 open 同路。 */
    opts.read_write = 0;
    MP_CHECK(bitcask_open_ex(TDIR("mergepol"), &opts, NULL, &cask, &fault) == BITCASK_OK);
    MP_CHECK(bitcask_checkpoint(cask, &fault) == BITCASK_ERR_READ_ONLY);
    bitcask_close(cask);

    printf("PASS test_merge_policy_files_checkpoint\n");
    return 0;
}

#define TL_CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "FAIL test_thread_limits_and_tuning: line %d: %s\n", __LINE__, #cond); \
    return 1; } } while (0)

/* 6.6.0：进程级线程上限 + 开库调优（keel 转 coxswain 2026-09-22 两条账）。
 * 注意：必须是 main 里**第一个**开 search 库的用例：线程上限在首个 search 库
 * 建池时冻结，之后的用例全在 (2, 2) 的小池下跑——顺带验证功能不受上限影响。 */
static int test_thread_limits_and_tuning(void) {
    bitcask_fault_t fault;
    bitcask_t* cask = NULL;

    /* ① 冻结前可反复设置。 */
    TL_CHECK(bitcask_set_thread_limits(3, 3, &fault) == BITCASK_OK);
    TL_CHECK(bitcask_set_thread_limits(2, 2, &fault) == BITCASK_OK);

    /* ② tuning 缺省与 C++ 缺省一致；未经 init（struct_size 太小）→ 拒绝、不碰盘。 */
    bitcask_open_tuning_t tuning;
    bitcask_open_tuning_init(&tuning);
    TL_CHECK(tuning.struct_size == sizeof(bitcask_open_tuning_t));
    TL_CHECK(tuning.segment_verify_crc == 1);

    bitcask_options_t opts;
    bitcask_options_init(&opts);
    opts.read_write = 1;
    opts.enable_search = 1;
    opts.analyzer_type = BITCASK_ANALYZER_WHITESPACE;
    {
        bitcask_open_tuning_t bad = tuning;
        bad.struct_size = 0;
        cask = (bitcask_t*)0x1;
        TL_CHECK(bitcask_open_ex2(TDIR("tuning"), &opts, NULL, &bad, &cask, &fault) ==
                 BITCASK_ERR_INVALID_OPTION);
        TL_CHECK(cask == NULL);
        TL_CHECK(strstr(fault.detail, "bitcask_open_tuning_init") != NULL);
    }

    /* ③ 建库（首个 search 库 ⇒ 冻结 (2, 2)），写 + close 封口出 BM25 段。 */
    TL_CHECK(bitcask_open_ex2(TDIR("tuning"), &opts, NULL, &tuning, &cask, &fault) == BITCASK_OK);
    char kbuf[32];
    for (int i = 0; i < 100; i++) {
        int klen = snprintf(kbuf, sizeof(kbuf), "t_%d", i);
        const char* text = (i % 2) ? "alpha beta" : "alpha gamma";
        bitcask_doc_input_t doc;
        memset(&doc, 0, sizeof(doc));
        doc.text.data = text;
        doc.text.size = strlen(text);
        bitcask_slice_t key = {kbuf, (size_t)klen};
        TL_CHECK(bitcask_put_doc(cask, key, &doc, 0, &fault) == BITCASK_OK);
    }
    bitcask_flush_index(cask);
    bitcask_close(cask);

    /* ④ 已冻结：同值幂等 OK；异值拒绝，fault 点名生效值。 */
    TL_CHECK(bitcask_set_thread_limits(2, 2, &fault) == BITCASK_OK);
    TL_CHECK(bitcask_set_thread_limits(4, 2, &fault) == BITCASK_ERR_INVALID_OPTION);
    TL_CHECK(strstr(fault.detail, "already in effect") != NULL);
    TL_CHECK(strstr(fault.detail, "index_workers=2") != NULL);

    /* ⑤ 重开：校验开 / 关两种都能开、查得对（段走 mmap，校验走定位读）。 */
    for (int verify = 1; verify >= 0; --verify) {
        tuning.segment_verify_crc = verify;
        TL_CHECK(bitcask_open_ex2(TDIR("tuning"), &opts, NULL, &tuning, &cask, &fault) ==
                 BITCASK_OK);
        bitcask_search_result_t* r = NULL;
        TL_CHECK(bitcask_search_text(cask, "gamma", 1000, &r, &fault) == BITCASK_OK);
        TL_CHECK(r != NULL && r->count == 50);
        bitcask_search_result_free(r);
        bitcask_close(cask);
    }

    /* ⑥ tuning = NULL 的 open_ex2 与 open_ex 同路。 */
    TL_CHECK(bitcask_open_ex2(TDIR("tuning"), &opts, NULL, NULL, &cask, &fault) == BITCASK_OK);
    bitcask_close(cask);

    printf("PASS test_thread_limits_and_tuning\n");
    return 0;
}

/* S92（反馈 2026-12-30-building-segment-unbounded-ram）：tuning 尾部追加的
 * seal_ram_budget_bytes。在建 BM25 段超预算就地封口成 seg-N.seg，不等 checkpoint /
 * close；0 = 关（旧行为）。判据：flush_index 之后、close 之前 bm25_segments/ 下有没有
 * .seg 文件（只在 POSIX 上数目录；Windows 只验缺省值与旧 struct_size）。 */
#if !defined(_WIN32)
#  include <dirent.h>
static int sb_count_segments(const char* dir) {
    char path[512];
    snprintf(path, sizeof(path), "%s/bm25_segments", dir);
    DIR* d = opendir(path);
    if (d == NULL) return 0;
    int n = 0;
    struct dirent* e;
    while ((e = readdir(d)) != NULL) {
        const size_t len = strlen(e->d_name);
        if (len > 4 && strcmp(e->d_name + len - 4, ".seg") == 0) ++n;
    }
    closedir(d);
    return n;
}
#endif

static int sb_write_docs(bitcask_t* cask, int n) {
    bitcask_fault_t fault;
    char kbuf[32];
    char tbuf[96];
    for (int i = 0; i < n; i++) {
        const int klen = snprintf(kbuf, sizeof(kbuf), "sb_%05d", i);
        snprintf(tbuf, sizeof(tbuf), "budget seal w%05d x%05d y%05d z%05d", i, i, i, i);
        bitcask_doc_input_t doc;
        memset(&doc, 0, sizeof(doc));
        doc.text.data = tbuf;
        doc.text.size = strlen(tbuf);
        bitcask_slice_t key = {kbuf, (size_t)klen};
        if (bitcask_put_doc(cask, key, &doc, 0, &fault) != BITCASK_OK) return 1;
    }
    bitcask_flush_index(cask);
    return 0;
}

#define SB_CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "FAIL test_open_tuning_seal_budget: line %d: %s\n", __LINE__, #cond); \
    return 1; } } while (0)

static int test_open_tuning_seal_budget(void) {
    bitcask_fault_t fault;
    bitcask_t* cask = NULL;
    bitcask_open_tuning_t tuning;
    bitcask_open_tuning_init(&tuning);
    SB_CHECK(tuning.seal_ram_budget_bytes == ((size_t)16 << 20));

    bitcask_options_t opts;
    bitcask_options_init(&opts);
    opts.read_write = 1;
    opts.enable_search = 1;
    opts.analyzer_type = BITCASK_ANALYZER_WHITESPACE;

    /* ① 旧调用方：struct_size 只覆盖到 segment_verify_crc ⇒ 照开、取缺省。 */
    rmrf(TDIR("seal_old"));
    {
        bitcask_open_tuning_t old = tuning;
        old.struct_size = offsetof(bitcask_open_tuning_t, segment_verify_crc) +
                          sizeof(old.segment_verify_crc);
        old.seal_ram_budget_bytes = 1;  /* 不在前缀里：必须被忽略 */
        SB_CHECK(bitcask_open_ex2(TDIR("seal_old"), &opts, NULL, &old, &cask, &fault) ==
                 BITCASK_OK);
        SB_CHECK(sb_write_docs(cask, 200) == 0);
#if !defined(_WIN32)
        SB_CHECK(sb_count_segments(TDIR("seal_old")) == 0);  /* 缺省 16 MiB 远没到 */
#endif
        bitcask_close(cask);
    }
    rmrf(TDIR("seal_old"));

    /* ② 小预算：没 checkpoint、没 close 就已封口；数据照样可搜。 */
    rmrf(TDIR("seal_small"));
    tuning.seal_ram_budget_bytes = 8 << 10;
    SB_CHECK(bitcask_open_ex2(TDIR("seal_small"), &opts, NULL, &tuning, &cask, &fault) ==
             BITCASK_OK);
    SB_CHECK(sb_write_docs(cask, 400) == 0);
#if !defined(_WIN32)
    SB_CHECK(sb_count_segments(TDIR("seal_small")) > 0);
#endif
    {
        bitcask_search_result_t* r = NULL;
        SB_CHECK(bitcask_search_text(cask, "budget", 1000, &r, &fault) == BITCASK_OK);
        SB_CHECK(r != NULL && r->count == 400);
        bitcask_search_result_free(r);
    }
    bitcask_close(cask);
    rmrf(TDIR("seal_small"));

    /* ③ 0 = 关：close 之前没有段文件（旧行为）。 */
    rmrf(TDIR("seal_off"));
    tuning.seal_ram_budget_bytes = 0;
    SB_CHECK(bitcask_open_ex2(TDIR("seal_off"), &opts, NULL, &tuning, &cask, &fault) ==
             BITCASK_OK);
    SB_CHECK(sb_write_docs(cask, 400) == 0);
#if !defined(_WIN32)
    SB_CHECK(sb_count_segments(TDIR("seal_off")) == 0);
#endif
    bitcask_close(cask);
    rmrf(TDIR("seal_off"));

    printf("PASS test_open_tuning_seal_budget\n");
    return 0;
}

/* 下游反馈 2026-10-06：其余文本检索的 *_filtered（补取到 k）+ 迭代器
 * *_start_ex / *_next_ex（want_meta + filter）。200 篇全含 "apple pie"，
 * key 末位为 '0' 的 20 篇 tag=keep。改前严 filter 只多取 64 个候选，K=10
 * 只回约 6 条。 */
#define MQ_DOCS 200
static int mq_is_keep(const char* key, size_t len) {
    return len > 0 && key[len - 1] == '0';
}

static int mq_check_result(const char* what, bitcask_error_t err,
                           bitcask_search_result_t* r, size_t want) {
    if (err != BITCASK_OK || r == NULL || r->count != want) {
        fprintf(stderr, "FAIL test_meta_filter_query %s: err=%d count=%zu want=%zu\n",
                what, (int)err, r ? r->count : 0, want);
        bitcask_search_result_free(r);
        return 1;
    }
    for (size_t i = 0; i < r->count; ++i) {
        if (!mq_is_keep(r->hits[i].key, strlen(r->hits[i].key))) {
            fprintf(stderr, "FAIL test_meta_filter_query %s: non-keep hit %s\n",
                    what, r->hits[i].key);
            bitcask_search_result_free(r);
            return 1;
        }
    }
    bitcask_search_result_free(r);
    return 0;
}

static int test_meta_filter_query(void) {
    bitcask_options_t opts;
    bitcask_options_init(&opts);
    opts.read_write = 1;
    opts.enable_search = 1;
    opts.analyzer_type = BITCASK_ANALYZER_WHITESPACE;

    bitcask_t* cask = NULL;
    bitcask_fault_t fault;
    bitcask_error_t err = bitcask_open(TDIR("metaq"), &opts, &cask, &fault);
    if (err != BITCASK_OK) {
        fprintf(stderr, "FAIL test_meta_filter_query: open failed: %s\n", fault.detail);
        return 1;
    }

    bitcask_slice_t keep_blob, drop_blob;
    memset(&keep_blob, 0, sizeof(keep_blob));
    memset(&drop_blob, 0, sizeof(drop_blob));
    {
        bitcask_meta_entry_t e;
        memset(&e, 0, sizeof(e));
        e.key = "tag";
        e.value.type = BITCASK_META_VALUE_STRING;
        e.value.str = "keep";
        err = bitcask_meta_encode(&e, 1, &keep_blob, &fault);
        assert(err == BITCASK_OK);
        e.value.str = "drop";
        err = bitcask_meta_encode(&e, 1, &drop_blob, &fault);
        assert(err == BITCASK_OK);
    }
    for (int i = 0; i < MQ_DOCS; ++i) {
        char key[16];
        snprintf(key, sizeof(key), "d%03d", i);
        const char* text = "apple pie";
        bitcask_doc_input_t doc;
        memset(&doc, 0, sizeof(doc));
        doc.text.data = text;
        doc.text.size = strlen(text);
        doc.meta = (i % 10 == 0) ? keep_blob : drop_blob;
        bitcask_slice_t k = {key, strlen(key)};
        err = bitcask_put_doc(cask, k, &doc, 0, &fault);
        assert(err == BITCASK_OK);
    }
    bitcask_flush_index(cask);

    bitcask_meta_condition_t cond;
    memset(&cond, 0, sizeof(cond));
    cond.key = "tag";
    cond.op = BITCASK_META_OP_EQ;
    cond.value.type = BITCASK_META_VALUE_STRING;
    cond.value.str = "keep";
    bitcask_meta_filter_t f;
    memset(&f, 0, sizeof(f));
    f.conditions = &cond;
    f.conditions_count = 1;

    int fails = 0;
    bitcask_search_result_t* r = NULL;

    /* 检索：K=10 取满（keep 共 20 篇）；K=50 回全部 20。 */
    r = NULL; err = bitcask_search_text_filtered(cask, "apple", 10, &f, &r, &fault);
    fails += mq_check_result("text k=10", err, r, 10);
    r = NULL; err = bitcask_search_text_filtered(cask, "apple", 50, &f, &r, &fault);
    fails += mq_check_result("text k=50", err, r, 20);
    r = NULL; err = bitcask_search_phrase_filtered(cask, "apple pie", 10, &f, 0, &r, &fault);
    fails += mq_check_result("phrase", err, r, 10);
    r = NULL; err = bitcask_search_phrase_filtered(cask, "apple pie", 10, &f, 15, &r, &fault);
    fails += mq_check_result("phrase offset=15", err, r, 5);
    r = NULL; err = bitcask_bool_search_filtered(cask, "apple AND pie", 10, &f, 10, &r, &fault);
    fails += mq_check_result("bool offset=10", err, r, 10);
    r = NULL; err = bitcask_search_fields_filtered(cask, "apple", 10, &f, &r, &fault);
    fails += mq_check_result("fields", err, r, 10);
    r = NULL; err = bitcask_search_near_filtered(cask, "apple pie", 0, 10, &f, &r, &fault);
    fails += mq_check_result("near", err, r, 10);
    r = NULL; err = bitcask_search_fuzzy_filtered(cask, "aple", 10, 1, &f, &r, &fault);
    fails += mq_check_result("fuzzy", err, r, 10);
    r = NULL; err = bitcask_search_wildcard_filtered(cask, "app*", 10, &f, &r, &fault);
    fails += mq_check_result("wildcard", err, r, 10);
    /* filter == NULL 等价无过滤 */
    r = NULL; err = bitcask_search_wildcard_filtered(cask, "app*", 10, NULL, &r, &fault);
    if (err != BITCASK_OK || r == NULL || r->count != 10) {
        fprintf(stderr, "FAIL test_meta_filter_query: wildcard NULL filter\n");
        ++fails;
    }
    bitcask_search_result_free(r);
    /* 非法 filter → INVALID_OPTION */
    {
        bitcask_meta_condition_t bad;
        memset(&bad, 0, sizeof(bad));  /* key == NULL */
        bitcask_meta_filter_t bf;
        memset(&bf, 0, sizeof(bf));
        bf.conditions = &bad;
        bf.conditions_count = 1;
        r = NULL;
        err = bitcask_search_near_filtered(cask, "apple pie", 0, 10, &bf, &r, &fault);
        if (err != BITCASK_ERR_INVALID_OPTION || r != NULL) {
            fprintf(stderr, "FAIL test_meta_filter_query: bad filter err=%d\n", (int)err);
            ++fails;
        }
        bitcask_iter_t* bit = NULL;
        bitcask_slice_t none = {NULL, 0};
        err = bitcask_iter_start_ex(cask, -1, -1, 0, none, 1, &bf, &bit, &fault);
        if (err != BITCASK_ERR_INVALID_OPTION || bit != NULL) {
            fprintf(stderr, "FAIL test_meta_filter_query: iter bad filter err=%d\n", (int)err);
            ++fails;
        }
    }

    /* fold 迭代器：want_meta + filter → 只交 20 篇 keep，meta == keep blob。
       单条 + 批量混用。 */
    {
        bitcask_iter_t* it = NULL;
        bitcask_slice_t none = {NULL, 0};
        err = bitcask_iter_start_ex(cask, -1, -1, 0, none, 1, &f, &it, &fault);
        assert(err == BITCASK_OK && it != NULL);
        int n = 0;
        bitcask_iter_entry_ex_t e;
        memset(&e, 0, sizeof(e));
        if (bitcask_iter_next_ex(it, &e, &fault) == 1) {
            ++n;
            if (!mq_is_keep((const char*)e.base.key.data, e.base.key.size) ||
                e.meta.size != keep_blob.size ||
                memcmp(e.meta.data, keep_blob.data, keep_blob.size) != 0) {
                fprintf(stderr, "FAIL test_meta_filter_query: iter_next_ex entry\n");
                ++fails;
            }
            bitcask_iter_entry_ex_free(&e);
        }
        bitcask_iter_entry_ex_t batch[8];
        int got;
        while ((got = bitcask_iter_next_batch_ex(it, batch, 8, &fault)) > 0) {
            for (int i = 0; i < got; ++i) {
                ++n;
                if (!mq_is_keep((const char*)batch[i].base.key.data,
                                batch[i].base.key.size) ||
                    batch[i].meta.size != keep_blob.size ||
                    batch[i].base.value.size != strlen("apple pie")) {
                    fprintf(stderr, "FAIL test_meta_filter_query: iter batch entry\n");
                    ++fails;
                }
                bitcask_iter_entry_ex_free(&batch[i]);
            }
        }
        if (got < 0 || n != MQ_DOCS / 10) {
            fprintf(stderr, "FAIL test_meta_filter_query: iter got=%d n=%d\n", got, n);
            ++fails;
        }
        bitcask_iter_release(it);
    }
    /* 无 want_meta / filter 的 ex 迭代：全量、meta 恒空；旧 next 可混用。 */
    {
        bitcask_iter_t* it = NULL;
        bitcask_slice_t none = {NULL, 0};
        err = bitcask_iter_start_ex(cask, -1, -1, 0, none, 0, NULL, &it, &fault);
        assert(err == BITCASK_OK);
        int n = 0;
        bitcask_iter_entry_t old;
        if (bitcask_iter_next(it, &old, &fault) == 1) {
            ++n;
            bitcask_iter_entry_free(&old);
        }
        bitcask_iter_entry_ex_t e;
        while (bitcask_iter_next_ex(it, &e, &fault) == 1) {
            ++n;
            if (e.meta.data != NULL || e.meta.size != 0) {
                fprintf(stderr, "FAIL test_meta_filter_query: unexpected meta\n");
                ++fails;
            }
            bitcask_iter_entry_ex_free(&e);
        }
        if (n != MQ_DOCS) {
            fprintf(stderr, "FAIL test_meta_filter_query: plain ex iter n=%d\n", n);
            ++fails;
        }
        bitcask_iter_release(it);
    }

    /* 有序 range：[d050, d150) 里 keep 共 10 篇，按 key 升序（含预取路径）。 */
    for (int pass = 0; pass < 2; ++pass) {
        bitcask_range_options_t ro;
        bitcask_range_options_init(&ro);
        ro.lo.data = "d050"; ro.lo.size = 4;
        ro.hi.data = "d150"; ro.hi.size = 4;
        ro.prefetch = pass ? 64 : 0;
        bitcask_range_iter_t* rit = NULL;
        err = bitcask_range_iter_start_ex(cask, &ro, 1, &f, &rit, &fault);
        if (err != BITCASK_OK) {
            fprintf(stderr, "FAIL test_meta_filter_query: range start err=%d\n", (int)err);
            ++fails;
            continue;
        }
        int n = 0;
        int next_i = 50;
        bitcask_range_entry_ex_t batch[4];
        int got;
        while ((got = bitcask_range_iter_next_batch_ex(rit, batch, 4, &fault)) > 0) {
            for (int i = 0; i < got; ++i) {
                char want[16];
                snprintf(want, sizeof(want), "d%03d", next_i);
                if (batch[i].base.key.size != 4 ||
                    memcmp(batch[i].base.key.data, want, 4) != 0 ||
                    batch[i].meta.size != keep_blob.size ||
                    memcmp(batch[i].meta.data, keep_blob.data, keep_blob.size) != 0) {
                    fprintf(stderr, "FAIL test_meta_filter_query: range entry %d\n", n);
                    ++fails;
                }
                next_i += 10;
                ++n;
                bitcask_range_entry_ex_free(&batch[i]);
            }
        }
        bitcask_range_entry_ex_t one;
        if (got < 0 || n != 10 || bitcask_range_iter_next_ex(rit, &one, &fault) != 0) {
            fprintf(stderr, "FAIL test_meta_filter_query: range got=%d n=%d\n", got, n);
            ++fails;
        }
        bitcask_range_iter_release(rit);
    }

    bitcask_meta_blob_free(&keep_blob);
    bitcask_meta_blob_free(&drop_blob);
    bitcask_close(cask);
    if (fails == 0) printf("PASS test_meta_filter_query\n");
    return fails ? 1 : 0;
}

/* S46（下游反馈 2026-11-17）：带前置条件的原子批 / 事务。不受 NDEBUG 影响。 */
#define CB_CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "FAIL test_conditional_batch: line %d: %s\n", __LINE__, #cond); \
    bitcask_close(cask); return 1; } } while (0)

static int test_conditional_batch(void) {
    bitcask_options_t opts;
    bitcask_options_init(&opts);
    opts.read_write = 1;
    bitcask_t* cask = NULL;
    bitcask_fault_t fault;
    if (bitcask_open(TDIR("condbatch"), &opts, &cask, &fault) != BITCASK_OK) {
        fprintf(stderr, "FAIL test_conditional_batch: open: %s\n", fault.detail);
        return 1;
    }
    CB_CHECK(bitcask_put(cask, (bitcask_slice_t){"warm", 4},
                         (bitcask_slice_t){"w", 1}, 0, &fault) == BITCASK_OK);

    /* expect = 1（不存在才建）：成功并回填 ord，与 bitcask_get 的 ord 一致。 */
    uint64_t ords[3] = {0, 0, 0};
    size_t failed = 0;
    bitcask_cond_op_t c1[1] = {{0, 1, 0, {"k", 1}, {"v1", 2}, NULL}};
    CB_CHECK(bitcask_put_batch_atomic_cond(cask, c1, 1, ords, &failed, &fault) == BITCASK_OK);
    CB_CHECK(failed == SIZE_MAX);
    bitcask_get_result_t* r = NULL;
    CB_CHECK(bitcask_get(cask, (bitcask_slice_t){"k", 1}, &r, &fault) == BITCASK_OK);
    const uint64_t ok_ord = r->ord;
    bitcask_get_result_free(r);
    CB_CHECK(ords[0] == ok_ord);

    /* 再建一次：CONDITION_FAILED，failed 指向第 2 个 op，同批的 put 不落。 */
    bitcask_cond_op_t c2[2] = {
        {0, 0, 0, {"side", 4}, {"x", 1}, NULL},
        {0, 1, 0, {"k", 1}, {"v2", 2}, NULL},
    };
    ords[0] = ords[1] = 99;
    CB_CHECK(bitcask_put_batch_atomic_cond(cask, c2, 2, ords, &failed, &fault) ==
             BITCASK_ERR_CONDITION_FAILED);
    CB_CHECK(failed == 1);
    CB_CHECK(ords[0] == 0 && ords[1] == 0);
    r = NULL;
    CB_CHECK(bitcask_get(cask, (bitcask_slice_t){"side", 4}, &r, &fault) ==
             BITCASK_ERR_NOT_FOUND);

    /* expect = 2：用 get 的 ord 改写；旧 ord 被拒。check（op = 3）只校验不写。 */
    bitcask_cond_op_t c3[2] = {
        {3, 2, ok_ord, {"k", 1}, {NULL, 0}, NULL},
        {0, 0, 0, {"side", 4}, {"y", 1}, NULL},
    };
    CB_CHECK(bitcask_put_batch_atomic_cond(cask, c3, 2, ords, &failed, &fault) == BITCASK_OK);
    CB_CHECK(ords[0] == 0 && ords[1] != 0);
    bitcask_cond_op_t c4[1] = {{0, 2, ok_ord, {"k", 1}, {"v3", 2}, NULL}};
    CB_CHECK(bitcask_txn_commit_cond(cask, c4, 1, 0, ords, &failed, &fault) == BITCASK_OK);
    const uint64_t new_ord = ords[0];
    CB_CHECK(new_ord > ok_ord);
    CB_CHECK(bitcask_txn_commit_cond(cask, c4, 1, 0, ords, &failed, &fault) ==
             BITCASK_ERR_CONDITION_FAILED);
    CB_CHECK(failed == 0);
    r = NULL;
    CB_CHECK(bitcask_get(cask, (bitcask_slice_t){"k", 1}, &r, &fault) == BITCASK_OK);
    CB_CHECK(r->ord == new_ord && r->value.size == 2 &&
             memcmp(r->value.data, "v3", 2) == 0);
    bitcask_get_result_free(r);

    /* 形态校验：check 不带条件 / 未知 op / 未知 expect → INVALID_OPTION；
     * 既有 _ex 接口仍不认 op = 3。 */
    bitcask_cond_op_t bad1[1] = {{3, 0, 0, {"k", 1}, {NULL, 0}, NULL}};
    CB_CHECK(bitcask_put_batch_atomic_cond(cask, bad1, 1, NULL, NULL, &fault) ==
             BITCASK_ERR_INVALID_OPTION);
    bitcask_cond_op_t bad2[1] = {{4, 0, 0, {"k", 1}, {"v", 1}, NULL}};
    CB_CHECK(bitcask_put_batch_atomic_cond(cask, bad2, 1, NULL, NULL, &fault) ==
             BITCASK_ERR_INVALID_OPTION);
    bitcask_cond_op_t bad3[1] = {{0, 3, 0, {"k", 1}, {"v", 1}, NULL}};
    CB_CHECK(bitcask_put_batch_atomic_cond(cask, bad3, 1, NULL, NULL, &fault) ==
             BITCASK_ERR_INVALID_OPTION);
    bitcask_txn_op_ex_t old_api[1] = {{3, {"k", 1}, {"v", 1}, NULL}};
    CB_CHECK(bitcask_put_batch_atomic_ex(cask, old_api, 1, &fault) ==
             BITCASK_ERR_INVALID_OPTION);

    bitcask_close(cask);
    printf("PASS test_conditional_batch\n");
    return 0;
}
#undef CB_CHECK

#define HC_CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "FAIL test_highlight_load_cold: line %d: %s\n", __LINE__, #cond); \
    if (cask) bitcask_close(cask); return 1; } } while (0)

/* S53：冷文档高亮（feedbacks/2026-11-19-highlight-cold-docs-never-get-snippets.md）。
 * 写入后关库再开 ⇒ 原文 LRU 为空、每条命中都冷：旧入口 / flags = 0 片段为空；
 * BITCASK_HIGHLIGHT_LOAD_COLD 读回正文补片段；保留位 ⇒ INVALID_OPTION。
 * ⚠ 调用 ⛔ 写进 assert（Release 带 NDEBUG 会整个编掉），全走 HC_CHECK。 */
static int test_highlight_load_cold(void) {
    const char* dir = TDIR("hlcold");
    rmrf(dir);
    bitcask_options_t opts;
    bitcask_options_init(&opts);
    opts.read_write = 1;
    opts.enable_search = 1;
    opts.analyzer_type = BITCASK_ANALYZER_WHITESPACE;
    bitcask_t* cask = NULL;
    bitcask_fault_t fault;
    HC_CHECK(bitcask_open(dir, &opts, &cask, &fault) == BITCASK_OK);
    HC_CHECK(bitcask_put(cask, (bitcask_slice_t){"c1", 2},
                         (bitcask_slice_t){"cold fox text", 13}, 0, &fault) == BITCASK_OK);
    /* 小库重开会从数据重放（重放填原文 LRU ⇒ 热）；写够一批让 c1 落进封好的段 ⇒ 重开即冷。 */
    for (int i = 0; i < 1500; i++) {
        char k[32];
        char v[48];
        int kl = snprintf(k, sizeof(k), "zz%d", i);
        int vl = snprintf(v, sizeof(v), "filler text number %d", i);
        HC_CHECK(bitcask_put(cask, (bitcask_slice_t){k, (size_t)kl},
                             (bitcask_slice_t){v, (size_t)vl}, 0, &fault) == BITCASK_OK);
    }
    bitcask_close(cask);
    cask = NULL;
    HC_CHECK(bitcask_open(dir, &opts, &cask, &fault) == BITCASK_OK);

    bitcask_search_result_ex_t* r = NULL;
    HC_CHECK(bitcask_search_text_highlight(cask, "fox", 10, NULL, &r, &fault) == BITCASK_OK);
    HC_CHECK(r != NULL && r->count == 1 && r->hits[0].highlights_count == 0);
    bitcask_search_result_ex_free(r);
    r = NULL;

    HC_CHECK(bitcask_search_text_highlight_ex(cask, "fox", 10, NULL, 0u, &r, &fault) == BITCASK_OK);
    HC_CHECK(r != NULL && r->count == 1 && r->hits[0].highlights_count == 0);
    bitcask_search_result_ex_free(r);
    r = NULL;

    HC_CHECK(bitcask_search_text_highlight_ex(cask, "fox", 10, NULL, BITCASK_HIGHLIGHT_LOAD_COLD,
                                              &r, &fault) == BITCASK_OK);
    HC_CHECK(r != NULL && r->count == 1 && r->hits[0].highlights_count >= 1);
    HC_CHECK(strstr(r->hits[0].highlights[0].text, "<em>fox</em>") != NULL);
    bitcask_search_result_ex_free(r);
    r = NULL;

    HC_CHECK(bitcask_search_text_highlight_ex(cask, "fox", 10, NULL, 0x80u, &r, &fault) ==
             BITCASK_ERR_INVALID_OPTION);
    HC_CHECK(r == NULL);
    bitcask_close(cask);
    rmrf(dir);
    printf("PASS test_highlight_load_cold\n");
    return 0;
}

#define HX_CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "FAIL test_highlight_fragment_context: line %d: %s\n", __LINE__, #cond); \
    if (r) bitcask_search_result_ex_free(r); if (cask) bitcask_close(cask); return 1; } } while (0)

/* S84：片段以命中为中心、前后带正文（keelson feedbacks/2026-12-14-highlight-fragment-no-context.md）。
 * 修复前单命中的片段就是 "<em>fox</em>"，fragment_size 不起作用。
 * ⚠ 调用 ⛔ 写进 assert（Release 带 NDEBUG 会整个编掉），全走 HX_CHECK。 */
static int test_highlight_fragment_context(void) {
    const char* dir = TDIR("hlctx");
    rmrf(dir);
    bitcask_options_t opts;
    bitcask_options_init(&opts);
    opts.read_write = 1;
    opts.enable_search = 1;
    opts.analyzer_type = BITCASK_ANALYZER_WHITESPACE;
    bitcask_t* cask = NULL;
    bitcask_search_result_ex_t* r = NULL;
    bitcask_fault_t fault;
    HX_CHECK(bitcask_open(dir, &opts, &cask, &fault) == BITCASK_OK);
    static const char kText[] = "alpha beta gamma delta fox epsilon zeta eta";
    HX_CHECK(bitcask_put(cask, (bitcask_slice_t){"x1", 2},
                         (bitcask_slice_t){kText, sizeof(kText) - 1}, 0, &fault) == BITCASK_OK);

    /* 缺省 120 字节 > 正文 ⇒ 整段正文。 */
    HX_CHECK(bitcask_search_text_highlight(cask, "fox", 10, NULL, &r, &fault) == BITCASK_OK);
    HX_CHECK(r != NULL && r->count == 1 && r->hits[0].highlights_count == 1);
    HX_CHECK(strcmp(r->hits[0].highlights[0].text,
                    "alpha beta gamma delta <em>fox</em> epsilon zeta eta") == 0);
    bitcask_search_result_ex_free(r);
    r = NULL;

    /* 24 字节：余量 21，前约 1/3、后其余，两端收到空格处。 */
    bitcask_highlight_options_t ho;
    memset(&ho, 0, sizeof(ho));
    ho.fragment_size = 24;
    HX_CHECK(bitcask_search_text_highlight(cask, "fox", 10, &ho, &r, &fault) == BITCASK_OK);
    HX_CHECK(r != NULL && r->count == 1 && r->hits[0].highlights_count == 1);
    HX_CHECK(strcmp(r->hits[0].highlights[0].text, "delta <em>fox</em> epsilon zeta") == 0);
    bitcask_search_result_ex_free(r);
    r = NULL;

    /* 1 字节：装不下上下文 ⇒ 只有命中本身。 */
    ho.fragment_size = 1;
    HX_CHECK(bitcask_search_text_highlight(cask, "fox", 10, &ho, &r, &fault) == BITCASK_OK);
    HX_CHECK(r != NULL && r->count == 1 && r->hits[0].highlights_count == 1);
    HX_CHECK(strcmp(r->hits[0].highlights[0].text, "<em>fox</em>") == 0);
    bitcask_search_result_ex_free(r);
    r = NULL;

    bitcask_close(cask);
    cask = NULL;
    rmrf(dir);
    printf("PASS test_highlight_fragment_context\n");
    return 0;
}
#undef HX_CHECK

#define MR_CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "FAIL test_meta_read_and_stored_analyzer: line %d: %s\n", __LINE__, #cond); \
    if (cask) bitcask_close(cask); if (info) bitcask_meta_info_free(info); return 1; } } while (0)

/* S55：不开库读 meta（含分析器配置）+ BITCASK_ANALYZER_STORED 按记录打开 + ngram 冷读高亮
 * （feedbacks/2026-11-19-analyzer-not-recorded-ngram-no-highlight.md）。 */
static int test_meta_read_and_stored_analyzer(void) {
    const char* dir = TDIR("metaread");
    rmrf(dir);
    bitcask_t* cask = NULL;
    bitcask_meta_info_t* info = NULL;
    bitcask_fault_t fault;

    /* 错误分类：不存在 ⇒ NOT_FOUND；NULL ⇒ INVALID_OPTION。 */
    MR_CHECK(bitcask_meta_read(dir, &info, &fault) == BITCASK_ERR_NOT_FOUND && info == NULL);
    MR_CHECK(bitcask_meta_read(NULL, &info, &fault) == BITCASK_ERR_INVALID_OPTION);

    /* whitespace + 自定义停用词建库。 */
    static const char* const stops[] = {"the", "a", NULL};
    bitcask_options_t opts;
    bitcask_options_init(&opts);
    opts.read_write = 1;
    opts.enable_search = 1;
    opts.analyzer_type = BITCASK_ANALYZER_WHITESPACE;
    opts.enable_stop_words = 1;
    opts.stop_words = stops;
    MR_CHECK(bitcask_open(dir, &opts, &cask, &fault) == BITCASK_OK);
    MR_CHECK(bitcask_put(cask, (bitcask_slice_t){"c1", 2},
                         (bitcask_slice_t){"the cold fox text", 17}, 0, &fault) == BITCASK_OK);
    for (int i = 0; i < 1500; i++) {
        char k[32];
        char v[48];
        int kl = snprintf(k, sizeof(k), "zz%d", i);
        int vl = snprintf(v, sizeof(v), "filler text number %d", i);
        MR_CHECK(bitcask_put(cask, (bitcask_slice_t){k, (size_t)kl},
                             (bitcask_slice_t){v, (size_t)vl}, 0, &fault) == BITCASK_OK);
    }
    bitcask_close(cask);
    cask = NULL;

    MR_CHECK(bitcask_meta_read(dir, &info, &fault) == BITCASK_OK && info != NULL);
    MR_CHECK(info->index_mode == 1 && info->vector_dim == 0);
    MR_CHECK(info->analyzer_fingerprint != 0 && info->analyzer_recorded == 1);
    MR_CHECK(info->analyzer_type == BITCASK_ANALYZER_WHITESPACE);
    MR_CHECK(info->enable_stop_words == 1 && info->stop_words != NULL);
    MR_CHECK(strcmp(info->stop_words[0], "the") == 0 && strcmp(info->stop_words[1], "a") == 0 &&
             info->stop_words[2] == NULL);
    bitcask_meta_info_free(info);
    info = NULL;

    /* 只读、按记录打开：冷读高亮按 whitespace 切 ⇒ 有片段。 */
    bitcask_options_t ro;
    bitcask_options_init(&ro);
    ro.enable_search = 1;
    ro.analyzer_type = BITCASK_ANALYZER_STORED;
    MR_CHECK(bitcask_open(dir, &ro, &cask, &fault) == BITCASK_OK);
    bitcask_search_result_ex_t* r = NULL;
    MR_CHECK(bitcask_search_text_highlight_ex(cask, "fox", 10, NULL, BITCASK_HIGHLIGHT_LOAD_COLD,
                                              &r, &fault) == BITCASK_OK);
    MR_CHECK(r != NULL && r->count == 1 && r->hits[0].highlights_count >= 1);
    MR_CHECK(strstr(r->hits[0].highlights[0].text, "<em>fox</em>") != NULL);
    bitcask_search_result_ex_free(r);
    bitcask_close(cask);
    cask = NULL;

    /* meta 损坏 ⇒ BAD_CRC。 */
    {
        char path[512];
        snprintf(path, sizeof(path), "%s/bitcask.meta", dir);
        FILE* f = fopen(path, "r+b");
        MR_CHECK(f != NULL);
        fseek(f, 5, SEEK_SET);
        fputc(7, f);  /* 模式字节改成非法值，头 CRC 随之不符 */
        fclose(f);
        MR_CHECK(bitcask_meta_read(dir, &info, &fault) == BITCASK_ERR_BAD_CRC && info == NULL);
    }
    bitcask_meta_info_free(NULL);  /* NULL 安全 */
    rmrf(dir);
    printf("PASS test_meta_read_and_stored_analyzer\n");
    return 0;
}
#undef MR_CHECK

#define DO_CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "FAIL test_field_snippets_and_update_doc: line %d: %s\n", __LINE__, #cond); \
    if (cask) bitcask_close(cask); return 1; } } while (0)

/* S60 / S61（反馈 2026-11-13 #1 后半 / #3）：bitcask_search_fields_highlight 逐字段片段 +
 * bitcask_update_doc 部分更新。⚠ 调用 ⛔ 写进 assert（Release 带 NDEBUG 会整个编掉）。 */
static int test_field_snippets_and_update_doc(void) {
    const char* dir = TDIR("docops");
    rmrf(dir);
    bitcask_options_t opts;
    bitcask_options_init(&opts);
    opts.read_write = 1;
    opts.enable_search = 1;
    opts.analyzer_type = BITCASK_ANALYZER_WHITESPACE;
    bitcask_t* cask = NULL;
    bitcask_fault_t fault;
    DO_CHECK(bitcask_open(dir, &opts, &cask, &fault) == BITCASK_OK);

    bitcask_meta_entry_t me[2];
    memset(me, 0, sizeof(me));
    me[0].key = "x";  me[0].value.type = BITCASK_META_VALUE_INT64; me[0].value.i64 = 1;
    me[1].key = "z";  me[1].value.type = BITCASK_META_VALUE_BOOL;  me[1].value.i64 = 1;
    bitcask_slice_t blob = {NULL, 0};
    DO_CHECK(bitcask_meta_encode(me, 2, &blob, &fault) == BITCASK_OK);
    bitcask_doc_field_t fields[2] = {
        {{"title", 5}, {"rust ownership", 14}},
        {{"alias", 5}, {"crab", 4}},
    };
    bitcask_doc_input_ex_t doc;
    memset(&doc, 0, sizeof(doc));
    doc.text = (bitcask_slice_t){"memory without collector", 24};
    doc.meta = blob;
    doc.fields = fields;
    doc.fields_count = 2;
    DO_CHECK(bitcask_put_doc_ex(cask, (bitcask_slice_t){"c1", 2}, &doc, 0, &fault) == BITCASK_OK);
    bitcask_meta_blob_free(&blob);

    /* S60：title 片段只标 title 的词，默认字段片段标无限定词。 */
    bitcask_search_fields_hl_result_t* r = NULL;
    DO_CHECK(bitcask_search_fields_highlight(cask, "title:rust memory", 10, NULL, NULL, &r,
                                             &fault) == BITCASK_OK);
    DO_CHECK(r != NULL && r->count == 1 && r->hits[0].field_snippets_count == 2);
    int saw_title = 0, saw_default = 0;
    for (size_t i = 0; i < r->hits[0].field_snippets_count; i++) {
        const bitcask_field_snippets_t* fs = &r->hits[0].field_snippets[i];
        DO_CHECK(fs->snippets_count >= 1);
        if (strcmp(fs->field, "title") == 0) {
            saw_title = 1;
            DO_CHECK(strstr(fs->snippets[0].text, "<em>rust</em>") != NULL);
        } else if (fs->field[0] == '\0') {
            saw_default = 1;
            DO_CHECK(strstr(fs->snippets[0].text, "<em>memory</em>") != NULL);
        }
    }
    DO_CHECK(saw_title && saw_default);
    bitcask_search_fields_hl_result_free(r);
    r = NULL;
    bitcask_search_fields_hl_result_free(NULL);  /* NULL 安全 */

    /* S61：改 title、删 alias、加 tags；meta 改 x、删 z、加 w。 */
    bitcask_doc_field_t setf[2] = {
        {{"title", 5}, {"new title", 9}},
        {{"tags", 4}, {"fresh", 5}},
    };
    bitcask_slice_t rmf[1] = {{"alias", 5}};
    bitcask_meta_entry_t setm[2];
    memset(setm, 0, sizeof(setm));
    setm[0].key = "x"; setm[0].value.type = BITCASK_META_VALUE_INT64; setm[0].value.i64 = 42;
    setm[1].key = "w"; setm[1].value.type = BITCASK_META_VALUE_STRING; setm[1].value.str = "hi";
    const char* rmm[1] = {"z"};
    bitcask_doc_patch_t patch;
    memset(&patch, 0, sizeof(patch));
    patch.set_fields = setf;   patch.set_fields_count = 2;
    patch.remove_fields = rmf; patch.remove_fields_count = 1;
    patch.set_meta = setm;     patch.set_meta_count = 2;
    patch.remove_meta = rmm;   patch.remove_meta_count = 1;
    uint64_t ord = 0;
    DO_CHECK(bitcask_update_doc(cask, (bitcask_slice_t){"c1", 2}, &patch, 0, &ord, &fault) ==
             BITCASK_OK);

    bitcask_get_doc_result_t* g = NULL;
    DO_CHECK(bitcask_get_doc(cask, (bitcask_slice_t){"c1", 2}, &g, &fault) == BITCASK_OK);
    DO_CHECK(g != NULL && g->ord == ord);
    DO_CHECK(g->value.size == 24 && memcmp(g->value.data, "memory without collector", 24) == 0);
    DO_CHECK(g->fields_count == 2);
    DO_CHECK(strcmp(g->fields[0].name, "title") == 0 && g->fields[0].value.size == 9);
    DO_CHECK(strcmp(g->fields[1].name, "tags") == 0);
    bitcask_meta_value_view_t mv;
    DO_CHECK(bitcask_meta_lookup(g->meta, "x", &mv) == 1 && mv.i64 == 42);
    DO_CHECK(bitcask_meta_lookup(g->meta, "w", &mv) == 1 && mv.str.size == 2);
    DO_CHECK(bitcask_meta_lookup(g->meta, "z", &mv) == 0);
    bitcask_get_doc_result_free(g);

    /* 不存在 ⇒ NOT_FOUND；set 与 remove 相交 ⇒ INVALID_OPTION；count>0 但数组 NULL ⇒ INVALID_OPTION。 */
    DO_CHECK(bitcask_update_doc(cask, (bitcask_slice_t){"nope", 4}, &patch, 0, NULL, &fault) ==
             BITCASK_ERR_NOT_FOUND);
    bitcask_slice_t rm_title[1] = {{"title", 5}};
    bitcask_doc_patch_t bad;
    memset(&bad, 0, sizeof(bad));
    bad.set_fields = setf;        bad.set_fields_count = 1;
    bad.remove_fields = rm_title; bad.remove_fields_count = 1;
    DO_CHECK(bitcask_update_doc(cask, (bitcask_slice_t){"c1", 2}, &bad, 0, NULL, &fault) ==
             BITCASK_ERR_INVALID_OPTION);
    memset(&bad, 0, sizeof(bad));
    bad.set_meta_count = 1;
    DO_CHECK(bitcask_update_doc(cask, (bitcask_slice_t){"c1", 2}, &bad, 0, NULL, &fault) ==
             BITCASK_ERR_INVALID_OPTION);

    bitcask_close(cask);
    rmrf(dir);
    printf("PASS test_field_snippets_and_update_doc\n");
    return 0;
}
#undef DO_CHECK

#define MA_CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "FAIL test_meta_string_array: line %d: %s\n", __LINE__, #cond); \
    if (cask) bitcask_close(cask); if (info) bitcask_meta_info_free(info); return 1; } } while (0)

/* S62：meta 字符串数组（feedbacks/2026-11-13-doc-capability-gaps.md #4）——
 * encode_ex / 读视图 + array_next / CONTAINS 过滤 / update_doc_ex / 旧入口拒数组 / v7 纪元。 */
static int test_meta_string_array(void) {
    const char* dir = TDIR("metaarr");
    rmrf(dir);
    bitcask_t* cask = NULL;
    bitcask_meta_info_t* info = NULL;
    bitcask_fault_t fault;
    bitcask_options_t opts;
    bitcask_options_init(&opts);
    opts.read_write = 1;
    opts.enable_search = 1;
    opts.analyzer_type = BITCASK_ANALYZER_WHITESPACE;
    MA_CHECK(bitcask_open(dir, &opts, &cask, &fault) == BITCASK_OK);

    /* 旧编码入口给 STRING_ARRAY ⇒ INVALID_OPTION（表达不了数组）。 */
    bitcask_meta_entry_t old_e;
    memset(&old_e, 0, sizeof(old_e));
    old_e.key = "alias";
    old_e.value.type = BITCASK_META_VALUE_STRING_ARRAY;
    bitcask_slice_t blob = {NULL, 0};
    MA_CHECK(bitcask_meta_encode(&old_e, 1, &blob, &fault) == BITCASK_ERR_INVALID_OPTION);

    bitcask_slice_t items[2] = {{"\xE9\x9D\x92\xE9\xBE\x99", 6}, {"mz", 2}};  /* 青龙, mz */
    bitcask_meta_entry_ex_t es[2];
    memset(es, 0, sizeof(es));
    es[0].key = "alias";
    es[0].value.type = BITCASK_META_VALUE_STRING_ARRAY;
    es[0].items = items;
    es[0].items_count = 2;
    es[1].key = "kind";
    es[1].value.type = BITCASK_META_VALUE_STRING;
    es[1].value.str = "beast";
    MA_CHECK(bitcask_meta_encode_ex(es, 2, &blob, &fault) == BITCASK_OK && blob.size > 0);

    /* 读视图：type / 个数 / 逐个元素；数组之后的 key 照常查到。 */
    bitcask_meta_value_view_t v;
    MA_CHECK(bitcask_meta_lookup(blob, "alias", &v) == 1);
    MA_CHECK(v.type == BITCASK_META_VALUE_STRING_ARRAY && v.i64 == 2);
    size_t cur = 0;
    bitcask_slice_t it;
    MA_CHECK(bitcask_meta_array_next(v.str, &cur, &it) == 1 && it.size == 6);
    MA_CHECK(bitcask_meta_array_next(v.str, &cur, &it) == 1 && it.size == 2 &&
             memcmp(it.data, "mz", 2) == 0);
    MA_CHECK(bitcask_meta_array_next(v.str, &cur, &it) == 0);
    MA_CHECK(bitcask_meta_lookup(blob, "kind", &v) == 1 && v.type == BITCASK_META_VALUE_STRING);

    /* 写入前 v5，写入含数组的文档后 v7。 */
    MA_CHECK(bitcask_meta_read(dir, &info, &fault) == BITCASK_OK && info->meta_version == 5);
    bitcask_meta_info_free(info);
    info = NULL;
    bitcask_doc_input_ex_t doc;
    memset(&doc, 0, sizeof(doc));
    doc.text = (bitcask_slice_t){"east dragon", 11};
    doc.meta = blob;
    MA_CHECK(bitcask_put_doc_ex(cask, (bitcask_slice_t){"d1", 2}, &doc, 0, &fault) == BITCASK_OK);
    bitcask_meta_blob_free(&blob);
    doc.text = (bitcask_slice_t){"east wind", 9};
    doc.meta = (bitcask_slice_t){NULL, 0};
    MA_CHECK(bitcask_put_doc_ex(cask, (bitcask_slice_t){"d2", 2}, &doc, 0, &fault) == BITCASK_OK);
    MA_CHECK(bitcask_meta_read(dir, &info, &fault) == BITCASK_OK && info->meta_version == 7);
    bitcask_meta_info_free(info);
    info = NULL;

    /* CONTAINS 过滤。 */
    bitcask_meta_condition_t c;
    memset(&c, 0, sizeof(c));
    c.key = "alias";
    c.op = BITCASK_META_OP_CONTAINS;
    c.value.type = BITCASK_META_VALUE_STRING;
    c.value.str = "mz";
    bitcask_meta_filter_t f;
    memset(&f, 0, sizeof(f));
    f.conditions = &c;
    f.conditions_count = 1;
    bitcask_search_result_t* sr = NULL;
    MA_CHECK(bitcask_search_text_filtered(cask, "east", 10, &f, &sr, &fault) == BITCASK_OK);
    MA_CHECK(sr != NULL && sr->count == 1 && strcmp(sr->hits[0].key, "d1") == 0);
    bitcask_search_result_free(sr);
    sr = NULL;
    /* CONTAINS_ANY 用 values。 */
    bitcask_meta_value_t cands[2];
    memset(cands, 0, sizeof(cands));
    cands[0].type = BITCASK_META_VALUE_STRING; cands[0].str = "zz";
    cands[1].type = BITCASK_META_VALUE_STRING; cands[1].str = "mz";
    c.op = BITCASK_META_OP_CONTAINS_ANY;
    c.values = cands;
    c.values_count = 2;
    MA_CHECK(bitcask_search_text_filtered(cask, "east", 10, &f, &sr, &fault) == BITCASK_OK);
    MA_CHECK(sr != NULL && sr->count == 1);
    bitcask_search_result_free(sr);
    sr = NULL;
    /* 越界操作符 ⇒ INVALID_OPTION。 */
    c.op = (bitcask_meta_op_t)10;
    MA_CHECK(bitcask_search_text_filtered(cask, "east", 10, &f, &sr, &fault) ==
             BITCASK_ERR_INVALID_OPTION);

    /* update_doc_ex 给 d2 写数组；update_doc 写数组 ⇒ INVALID_OPTION（指向 _ex）。 */
    bitcask_slice_t items2[1] = {{"mz", 2}};
    bitcask_meta_entry_ex_t setm;
    memset(&setm, 0, sizeof(setm));
    setm.key = "alias";
    setm.value.type = BITCASK_META_VALUE_STRING_ARRAY;
    setm.items = items2;
    setm.items_count = 1;
    bitcask_doc_patch_ex_t patch;
    memset(&patch, 0, sizeof(patch));
    patch.set_meta = &setm;
    patch.set_meta_count = 1;
    MA_CHECK(bitcask_update_doc_ex(cask, (bitcask_slice_t){"d2", 2}, &patch, 0, NULL, &fault) ==
             BITCASK_OK);
    bitcask_meta_entry_t old_set;
    memset(&old_set, 0, sizeof(old_set));
    old_set.key = "alias";
    old_set.value.type = BITCASK_META_VALUE_STRING_ARRAY;
    bitcask_doc_patch_t old_patch;
    memset(&old_patch, 0, sizeof(old_patch));
    old_patch.set_meta = &old_set;
    old_patch.set_meta_count = 1;
    MA_CHECK(bitcask_update_doc(cask, (bitcask_slice_t){"d2", 2}, &old_patch, 0, NULL, &fault) ==
             BITCASK_ERR_INVALID_OPTION);
    c.op = BITCASK_META_OP_CONTAINS;
    MA_CHECK(bitcask_search_text_filtered(cask, "east", 10, &f, &sr, &fault) == BITCASK_OK);
    MA_CHECK(sr != NULL && sr->count == 2);
    bitcask_search_result_free(sr);

    bitcask_close(cask);
    cask = NULL;
    rmrf(dir);
    printf("PASS test_meta_string_array\n");
    return 0;
}
#undef MA_CHECK

/* S75（反馈 2026-11-23-keydir-scan 第 3 条）：免分配批视图 bitcask_iter_next_batch_view。
 * 与 bitcask_iter_next_batch_ex 同一快照逐条对拍；整批不 free 任何东西；
 * 取到的一批在 bitcask_close 之后仍可读。 */
static int test_iter_batch_view(void) {
    bitcask_options_t opts;
    bitcask_options_init(&opts);
    opts.read_write = 1;

    bitcask_t* cask = NULL;
    bitcask_fault_t fault;
    bitcask_error_t err = bitcask_open(TDIR("iterview"), &opts, &cask, &fault);
    if (err != BITCASK_OK) {
        fprintf(stderr, "FAIL test_iter_batch_view: open: %s\n", fault.detail);
        return 1;
    }
    int fails = 0;

    /* 50 个 key，每 5 个删 1 个 → 10 条墓碑 + 40 条活。值长短参差。 */
    for (int i = 0; i < 50; i++) {
        char kbuf[16];
        char vbuf[120];
        int klen = snprintf(kbuf, sizeof(kbuf), "v%03d", i);
        int vlen = snprintf(vbuf, sizeof(vbuf), "value-%03d-%s", i,
                            (i % 2) ? "long-tail-padding-padding-padding" : "s");
        bitcask_slice_t k = {kbuf, (size_t)klen};
        bitcask_slice_t v = {vbuf, (size_t)vlen};
        bitcask_put(cask, k, v, 0, &fault);
        if (i % 5 == 0) bitcask_delete(cask, k, 0, &fault);
    }

    /* 对拍：_ex（每条 malloc + free）vs _view（零分配、不 free）。 */
    {
        bitcask_iter_t* ex_it = NULL;
        bitcask_iter_t* vw_it = NULL;
        err = bitcask_iter_start(cask, -1, -1, 1, &ex_it, &fault);
        if (err == BITCASK_OK) err = bitcask_iter_start(cask, -1, -1, 1, &vw_it, &fault);
        if (err != BITCASK_OK) {
            fprintf(stderr, "FAIL test_iter_batch_view: iter_start: %d (%s)\n", err,
                    fault.detail);
            ++fails;
        }
        int n = 0, tombs = 0;
        for (;;) {
            if (!ex_it || !vw_it) break;
            bitcask_iter_entry_ex_t exb[7];
            bitcask_iter_entry_view_t vwb[7];
            memset(exb, 0, sizeof(exb));
            memset(vwb, 0, sizeof(vwb));
            bitcask_fault_t ex_fault, vw_fault;
            memset(&ex_fault, 0, sizeof(ex_fault));
            memset(&vw_fault, 0, sizeof(vw_fault));
            int ex_got = bitcask_iter_next_batch_ex(ex_it, exb, 7, &ex_fault);
            int vw_got = bitcask_iter_next_batch_view(vw_it, vwb, 7, &vw_fault);
            if (ex_got < 0 || vw_got < 0 || ex_got != vw_got) {
                fprintf(stderr,
                        "FAIL test_iter_batch_view: next ex=%d vw=%d (ex: %s | vw: %s)\n",
                        ex_got, vw_got, ex_fault.detail, vw_fault.detail);
                ++fails;
                break;
            }
            if (ex_got == 0) break;
            for (int i = 0; i < ex_got; i++) {
                const bitcask_iter_entry_t* a = &exb[i].base;
                const bitcask_iter_entry_view_t* b = &vwb[i];
                ++n;
                if (a->key.size != b->key.size ||
                    memcmp(a->key.data, b->key.data, a->key.size) != 0 ||
                    a->value.size != b->value.size ||
                    (a->value.size &&
                     memcmp(a->value.data, b->value.data, a->value.size) != 0) ||
                    a->tstamp != b->tstamp || a->ord != b->ord ||
                    a->file_id != b->file_id || a->offset != b->offset ||
                    a->total_sz != b->total_sz ||
                    a->is_tombstone != b->is_tombstone ||
                    b->meta.data != NULL || b->meta.size != 0) {
                    fprintf(stderr, "FAIL test_iter_batch_view: entry %d differs\n", n);
                    ++fails;
                }
                if (b->is_tombstone) {
                    ++tombs;
                    if (b->value.size != 0) {
                        fprintf(stderr, "FAIL test_iter_batch_view: tombstone has value\n");
                        ++fails;
                    }
                }
                bitcask_iter_entry_ex_free(&exb[i]);  /* view 那边没有东西要 free */
            }
        }
        if (n != 50 || tombs != 10) {
            fprintf(stderr, "FAIL test_iter_batch_view: n=%d tombs=%d\n", n, tombs);
            ++fails;
        }
        bitcask_iter_release(ex_it);
        bitcask_iter_release(vw_it);
    }

    /* 非法参数：NULL 迭代器 / NULL 数组 / max_n == 0 → -1。 */
    {
        bitcask_iter_t* it = NULL;
        bitcask_iter_entry_view_t e;
        err = bitcask_iter_start(cask, -1, -1, 0, &it, &fault);
        if (err != BITCASK_OK) {
            fprintf(stderr, "FAIL test_iter_batch_view: iter_start(0): %d (%s)\n", err,
                    fault.detail);
            ++fails;
        } else if (bitcask_iter_next_batch_view(NULL, &e, 1, &fault) != -1 ||
                   bitcask_iter_next_batch_view(it, NULL, 1, &fault) != -1 ||
                   bitcask_iter_next_batch_view(it, &e, 0, &fault) != -1) {
            fprintf(stderr, "FAIL test_iter_batch_view: bad args not rejected\n");
            ++fails;
        }
        bitcask_iter_release(it);
    }

    /* 取到一批后 close：切片仍可读（映射被钉住 / 记录留在迭代器里）。
        第一条是墓碑 v000，其后 v001..v003 是活 key。 */
    {
        bitcask_iter_t* it = NULL;
        bitcask_iter_entry_view_t b[4];
        memset(b, 0, sizeof(b));
        err = bitcask_iter_start(cask, -1, -1, 1, &it, &fault);
        memset(&fault, 0, sizeof(fault));
        int got = (err == BITCASK_OK) ? bitcask_iter_next_batch_view(it, b, 4, &fault) : -2;
        bitcask_close(cask);
        if (got != 4) {
            fprintf(stderr, "FAIL test_iter_batch_view: preclose got=%d (%s)\n", got,
                    err == BITCASK_OK ? fault.detail : "iter_start failed");
            ++fails;
        } else if (b[0].key.size != 4 || memcmp(b[0].key.data, "v000", 4) != 0 ||
                   !b[0].is_tombstone || b[0].value.size != 0) {
            fprintf(stderr, "FAIL test_iter_batch_view: tombstone after close\n");
            ++fails;
        } else {
            for (int i = 1; i < got; i++) {
                char want[24];
                snprintf(want, sizeof(want), "v%03d", i);
                if (b[i].is_tombstone || b[i].key.size != 4 ||
                    memcmp(b[i].key.data, want, 4) != 0 ||
                    b[i].value.size == 0 ||
                    memcmp(b[i].value.data, "value-", 6) != 0) {
                    fprintf(stderr, "FAIL test_iter_batch_view: entry %d lost after close\n", i);
                    ++fails;
                }
            }
        }
        bitcask_iter_release(it);
    }

    if (fails == 0) printf("PASS test_iter_batch_view\n");
    return fails;
}

/* S80：分词与词统计（纯 C 侧冒烟；七点细测在 s80_analyze_term_stats_test.cpp）。
 * ⚠ 调用 ⛔ 写进 assert（Release 带 NDEBUG 会整个编掉），全走 S80_CHECK。 */
#define S80_CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "FAIL test_analyze_term_stats: line %d: %s\n", __LINE__, #cond); \
    if (cask) bitcask_close(cask); return 1; } } while (0)

static int test_analyze_term_stats(void) {
    const char* dir = TDIR("s80");
    rmrf(dir);
    bitcask_options_t opts;
    bitcask_options_init(&opts);
    opts.read_write = 1;
    opts.enable_search = 1;
    opts.analyzer_type = BITCASK_ANALYZER_WHITESPACE;
    bitcask_t* cask = NULL;
    bitcask_fault_t fault;
    S80_CHECK(bitcask_open(dir, &opts, &cask, &fault) == BITCASK_OK);
    S80_CHECK(bitcask_put(cask, (bitcask_slice_t){"k1", 2},
                          (bitcask_slice_t){"red fox red", 11}, 0, &fault) == BITCASK_OK);
    S80_CHECK(bitcask_put(cask, (bitcask_slice_t){"k2", 2},
                          (bitcask_slice_t){"blue fox", 8}, 0, &fault) == BITCASK_OK);

    bitcask_analyze_result_t* ar = NULL;
    S80_CHECK(bitcask_analyze(cask, "Red FOX red", 0, &ar, &fault) == BITCASK_OK);
    S80_CHECK(ar != NULL && ar->struct_size == sizeof(bitcask_analyze_result_t));
    S80_CHECK(ar->count == 3 && strcmp(ar->normalized, "red fox red") == 0);
    S80_CHECK(strcmp(ar->tokens[0].term, "red") == 0 && ar->tokens[0].position == 0);
    S80_CHECK(strcmp(ar->tokens[1].term, "fox") == 0 && ar->tokens[1].position == 1);
    S80_CHECK(ar->tokens[1].start_byte == 4 && ar->tokens[1].end_byte == 7);
    S80_CHECK(ar->tokens[2].position == 2 && ar->tokens[2].flags == 0);
    bitcask_analyze_result_free(ar);
    ar = NULL;
    S80_CHECK(bitcask_analyze(cask, "x", 0x80u, &ar, &fault) == BITCASK_ERR_INVALID_OPTION);
    S80_CHECK(ar == NULL);

    const char* terms[3] = {"red", "fox", "nope"};
    bitcask_term_stats_t* ts = NULL;
    S80_CHECK(bitcask_term_stats(cask, NULL, terms, 3, &ts, &fault) == BITCASK_OK);
    S80_CHECK(ts != NULL && ts->struct_size == sizeof(bitcask_term_stats_t));
    S80_CHECK(ts->doc_count == 2 && ts->sum_doc_len == 5 && ts->n_terms == 3);
    S80_CHECK(ts->df[0] == 1 && ts->df[1] == 2 && ts->df[2] == 0);
    bitcask_term_stats_free(ts);
    bitcask_close(cask);
    cask = NULL;

    /* 非检索库 ⇒ NO_INDEX */
    bitcask_options_init(&opts);
    opts.read_write = 1;
    rmrf(dir);
    S80_CHECK(bitcask_open(dir, &opts, &cask, &fault) == BITCASK_OK);
    S80_CHECK(bitcask_analyze(cask, "x", 0, &ar, &fault) == BITCASK_ERR_NO_INDEX);
    S80_CHECK(bitcask_term_stats(cask, NULL, terms, 1, &ts, &fault) == BITCASK_ERR_NO_INDEX);
    bitcask_close(cask);
    printf("PASS test_analyze_term_stats\n");
    return 0;
}

/* S75-3：range 的免分配批视图 bitcask_range_iter_next_batch_view。
 * 与 bitcask_range_iter_next_batch_ex 同一快照逐条对拍（惰性 / 预取各一遍）；
 * 整批不 free 任何东西；取到的一批在 bitcask_close 之后仍可读（之后只 release，
 * 不再推进：bitcask_close 释放了库对象）。 */
static int test_range_batch_view(void) {
    bitcask_options_t opts;
    bitcask_options_init(&opts);
    opts.read_write = 1;

    bitcask_t* cask = NULL;
    bitcask_fault_t fault;
    bitcask_error_t err = bitcask_open(TDIR("rangeview"), &opts, &cask, &fault);
    if (err != BITCASK_OK) {
        fprintf(stderr, "FAIL test_range_batch_view: open: %s\n", fault.detail);
        return 1;
    }
    int fails = 0;

    /* 50 个 key，每 5 个删 1 个 → range 只产出 40 条活 key。值长短参差。 */
    for (int i = 0; i < 50; i++) {
        char kbuf[16];
        char vbuf[120];
        int klen = snprintf(kbuf, sizeof(kbuf), "r%03d", i);
        int vlen = snprintf(vbuf, sizeof(vbuf), "value-%03d-%s", i,
                            (i % 2) ? "long-tail-padding-padding-padding" : "s");
        bitcask_slice_t k = {kbuf, (size_t)klen};
        bitcask_slice_t v = {vbuf, (size_t)vlen};
        bitcask_put(cask, k, v, 0, &fault);
        if (i % 5 == 0) bitcask_delete(cask, k, 0, &fault);
    }

    /* 对拍：_ex（每条 malloc + free）vs _view（零分配、不 free），惰性与预取。 */
    for (int pass = 0; pass < 2; pass++) {
        bitcask_range_options_t ro;
        bitcask_range_options_init(&ro);
        ro.prefetch = pass ? 16 : 0;
        bitcask_range_iter_t* ex_it = NULL;
        bitcask_range_iter_t* vw_it = NULL;
        err = bitcask_range_iter_start_ex(cask, &ro, 0, NULL, &ex_it, &fault);
        if (err == BITCASK_OK) err = bitcask_range_iter_start_ex(cask, &ro, 0, NULL, &vw_it, &fault);
        if (err != BITCASK_OK) {
            fprintf(stderr, "FAIL test_range_batch_view: start: %d (%s)\n", err, fault.detail);
            ++fails;
        }
        int n = 0;
        for (;;) {
            if (!ex_it || !vw_it) break;
            bitcask_range_entry_ex_t exb[7];
            bitcask_range_entry_view_t vwb[7];
            memset(exb, 0, sizeof(exb));
            memset(vwb, 0, sizeof(vwb));
            bitcask_fault_t ex_fault, vw_fault;
            memset(&ex_fault, 0, sizeof(ex_fault));
            memset(&vw_fault, 0, sizeof(vw_fault));
            int ex_got = bitcask_range_iter_next_batch_ex(ex_it, exb, 7, &ex_fault);
            int vw_got = bitcask_range_iter_next_batch_view(vw_it, vwb, 7, &vw_fault);
            if (ex_got < 0 || vw_got < 0 || ex_got != vw_got) {
                fprintf(stderr,
                        "FAIL test_range_batch_view: next ex=%d vw=%d (ex: %s | vw: %s)\n",
                        ex_got, vw_got, ex_fault.detail, vw_fault.detail);
                ++fails;
                break;
            }
            if (ex_got == 0) break;
            for (int i = 0; i < ex_got; i++) {
                const bitcask_range_entry_t* a = &exb[i].base;
                const bitcask_range_entry_view_t* b = &vwb[i];
                ++n;
                if (a->key.size != b->key.size ||
                    memcmp(a->key.data, b->key.data, a->key.size) != 0 ||
                    a->value.size != b->value.size ||
                    (a->value.size &&
                     memcmp(a->value.data, b->value.data, a->value.size) != 0) ||
                    a->tstamp != b->tstamp || a->ord != b->ord ||
                    b->meta.data != NULL || b->meta.size != 0) {
                    fprintf(stderr, "FAIL test_range_batch_view: pass %d entry %d differs\n",
                            pass, n);
                    ++fails;
                }
                bitcask_range_entry_ex_free(&exb[i]);  /* view 那边没有东西要 free */
            }
        }
        if (n != 40) {
            fprintf(stderr, "FAIL test_range_batch_view: pass %d n=%d\n", pass, n);
            ++fails;
        }
        bitcask_range_iter_release(ex_it);
        bitcask_range_iter_release(vw_it);
    }

    /* 非法参数：NULL 迭代器 / NULL 数组 / max_n == 0 → -1。 */
    {
        bitcask_range_iter_t* it = NULL;
        bitcask_range_entry_view_t e;
        err = bitcask_range_iter_start_ex(cask, NULL, 0, NULL, &it, &fault);
        if (err != BITCASK_OK) {
            fprintf(stderr, "FAIL test_range_batch_view: start(NULL opts): %d (%s)\n", err,
                    fault.detail);
            ++fails;
        } else if (bitcask_range_iter_next_batch_view(NULL, &e, 1, &fault) != -1 ||
                   bitcask_range_iter_next_batch_view(it, NULL, 1, &fault) != -1 ||
                   bitcask_range_iter_next_batch_view(it, &e, 0, &fault) != -1) {
            fprintf(stderr, "FAIL test_range_batch_view: bad args not rejected\n");
            ++fails;
        }
        bitcask_range_iter_release(it);
    }

    /* 取到一批后 close：切片仍可读（映射被钉住 / 记录留在迭代器里）。r000 已删，首条是 r001。 */
    {
        bitcask_range_iter_t* it = NULL;
        bitcask_range_entry_view_t b[4];
        memset(b, 0, sizeof(b));
        err = bitcask_range_iter_start_ex(cask, NULL, 0, NULL, &it, &fault);
        memset(&fault, 0, sizeof(fault));
        int got = (err == BITCASK_OK) ? bitcask_range_iter_next_batch_view(it, b, 4, &fault) : -2;
        bitcask_close(cask);
        if (got != 4) {
            fprintf(stderr, "FAIL test_range_batch_view: preclose got=%d (%s)\n", got,
                    err == BITCASK_OK ? fault.detail : "start failed");
            ++fails;
        } else {
            static const char* const want[4] = {"r001", "r002", "r003", "r004"};
            for (int i = 0; i < got; i++) {
                if (b[i].key.size != 4 || memcmp(b[i].key.data, want[i], 4) != 0 ||
                    b[i].value.size == 0 || memcmp(b[i].value.data, "value-", 6) != 0) {
                    fprintf(stderr, "FAIL test_range_batch_view: entry %d lost after close\n", i);
                    ++fails;
                }
            }
        }
        bitcask_range_iter_release(it);
    }

    if (fails == 0) printf("PASS test_range_batch_view\n");
    return fails;
}

#define KB_CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "FAIL test_search_k_bounds: line %d: %s\n", __LINE__, #cond); \
    if (cask) bitcask_close(cask); return 1; } } while (0)

/* S86（feedbacks/2026-12-16-search-fields-k0-segv.md）：k = 0 ⇒ 每个检索入口都回空结果、BITCASK_OK
 * （15.1.0：无过滤的 search_fields / _ex / _highlight、phrase / bool / near / fuzzy / wildcard 段错误；
 * 带过滤的 text / phrase / bool / near / fuzzy / wildcard 反而回全部命中）；k = SIZE_MAX 与分页
 * offset 相加不回绕、向量 k / ef 极大不报错。⚠ 调用 ⛔ 写进 assert（Release 带 NDEBUG 会整个编掉）。 */
static size_t kb_count(bitcask_search_result_t* r) {
    size_t n = r ? r->count : (size_t)-1;
    bitcask_search_result_free(r);
    return n;
}

static int test_search_k_bounds(void) {
    const char* dir = TDIR("kbounds");
    rmrf(dir);
    bitcask_options_t opts;
    bitcask_options_init(&opts);
    opts.read_write = 1;
    opts.enable_search = 1;
    opts.analyzer_type = BITCASK_ANALYZER_WHITESPACE;
    opts.vector_dim = 4;
    opts.vector_metric = BITCASK_VECTOR_METRIC_COSINE;
    bitcask_t* cask = NULL;
    bitcask_fault_t fault;
    KB_CHECK(bitcask_open(dir, &opts, &cask, &fault) == BITCASK_OK);

    static const char* const texts[3] = {"alpha beta gamma", "alpha delta", "beta alpha gamma alpha"};
    static const char* const titles[3] = {"alpha", "beta alpha", "alpha beta"};
    for (int i = 0; i < 3; i++) {
        char key[8];
        snprintf(key, sizeof(key), "d%d", i);
        bitcask_meta_entry_t me;
        memset(&me, 0, sizeof(me));
        me.key = "x";
        me.value.type = BITCASK_META_VALUE_INT64;
        me.value.i64 = i;
        bitcask_slice_t blob = {NULL, 0};
        KB_CHECK(bitcask_meta_encode(&me, 1, &blob, &fault) == BITCASK_OK);
        const float v[4] = {1.0f, (float)i, 0.5f, 0.0f};
        bitcask_doc_field_t fld = {{"title", 5}, {titles[i], strlen(titles[i])}};
        bitcask_doc_input_ex_t doc;
        memset(&doc, 0, sizeof(doc));
        doc.text = (bitcask_slice_t){texts[i], strlen(texts[i])};
        doc.meta = blob;
        doc.vector = v;
        doc.vector_len = 4;
        doc.fields = &fld;
        doc.fields_count = 1;
        const bitcask_error_t pe =
            bitcask_put_doc_ex(cask, (bitcask_slice_t){key, strlen(key)}, &doc, 0, &fault);
        bitcask_meta_blob_free(&blob);
        KB_CHECK(pe == BITCASK_OK);
    }
    bitcask_meta_condition_t cond;
    memset(&cond, 0, sizeof(cond));
    cond.key = "x";
    cond.op = BITCASK_META_OP_EXISTS;
    bitcask_meta_filter_t filt;
    memset(&filt, 0, sizeof(filt));
    filt.conditions = &cond;
    filt.conditions_count = 1;
    const float q[4] = {1.0f, 0.0f, 0.0f, 0.0f};
    const bitcask_field_weight_t fw[2] = {{"title", 2.0, -1.0}, {"", 1.0, -1.0}};

    for (int pass = 0; pass < 2; pass++) {  /* 0 = building 段；1 = checkpoint 之后的封口段 */
        if (pass == 1) KB_CHECK(bitcask_checkpoint(cask, &fault) == BITCASK_OK);
        for (int fi = 0; fi < 2; fi++) {
            const bitcask_meta_filter_t* f = fi ? &filt : NULL;
            bitcask_search_result_t* r = NULL;
            r = NULL; KB_CHECK(bitcask_search_text_ex(cask, "alpha", 0, f, 0, &r, &fault) == BITCASK_OK);
            KB_CHECK(kb_count(r) == 0);
            r = NULL; KB_CHECK(bitcask_search_phrase_filtered(cask, "alpha beta", 0, f, 0, &r, &fault) == BITCASK_OK);
            KB_CHECK(kb_count(r) == 0);
            r = NULL; KB_CHECK(bitcask_bool_search_filtered(cask, "+alpha beta", 0, f, 0, &r, &fault) == BITCASK_OK);
            KB_CHECK(kb_count(r) == 0);
            r = NULL; KB_CHECK(bitcask_bool_search_filtered(cask, "+alpha (beta gamma)", 0, f, 0, &r, &fault) == BITCASK_OK);
            KB_CHECK(kb_count(r) == 0);
            r = NULL; KB_CHECK(bitcask_search_fields_filtered(cask, "title:alpha beta", 0, f, &r, &fault) == BITCASK_OK);
            KB_CHECK(kb_count(r) == 0);
            r = NULL; KB_CHECK(bitcask_search_fields_bm25f(cask, "alpha beta", fw, 2, 0, f, &r, &fault) == BITCASK_OK);
            KB_CHECK(kb_count(r) == 0);
            r = NULL; KB_CHECK(bitcask_search_near_filtered(cask, "alpha gamma", 3, 0, f, &r, &fault) == BITCASK_OK);
            KB_CHECK(kb_count(r) == 0);
            r = NULL; KB_CHECK(bitcask_search_fuzzy_filtered(cask, "alphx", 0, 1, f, &r, &fault) == BITCASK_OK);
            KB_CHECK(kb_count(r) == 0);
            r = NULL; KB_CHECK(bitcask_search_wildcard_filtered(cask, "alp*", 0, f, &r, &fault) == BITCASK_OK);
            KB_CHECK(kb_count(r) == 0);
            r = NULL; KB_CHECK(bitcask_search_vector_filtered(cask, q, 4, 0, 0, f, &r, &fault) == BITCASK_OK);
            KB_CHECK(kb_count(r) == 0);
            r = NULL; KB_CHECK(bitcask_search_hybrid_filtered(cask, "alpha", q, 4, 0, f, &r, &fault) == BITCASK_OK);
            KB_CHECK(kb_count(r) == 0);

            bitcask_search_fields_result_t* fr = NULL;
            if (f) KB_CHECK(bitcask_search_fields_ex_filtered(cask, "title:alpha beta", 0, f, &fr, &fault) == BITCASK_OK);
            else   KB_CHECK(bitcask_search_fields_ex(cask, "title:alpha beta", 0, &fr, &fault) == BITCASK_OK);
            KB_CHECK(fr != NULL && fr->count == 0);
            bitcask_search_fields_result_free(fr);

            bitcask_search_fields_hl_result_t* hr = NULL;
            KB_CHECK(bitcask_search_fields_highlight(cask, "title:alpha beta", 0, NULL, f, &hr, &fault) == BITCASK_OK);
            KB_CHECK(hr != NULL && hr->count == 0);
            bitcask_search_fields_hl_result_free(hr);
        }
        /* 无过滤的老入口（不带 _filtered / _ex 的那批）。 */
        bitcask_search_result_t* r = NULL;
        r = NULL; KB_CHECK(bitcask_search_text(cask, "alpha", 0, &r, &fault) == BITCASK_OK);
        KB_CHECK(kb_count(r) == 0);
        r = NULL; KB_CHECK(bitcask_search_text_filtered(cask, "alpha", 0, &filt, &r, &fault) == BITCASK_OK);
        KB_CHECK(kb_count(r) == 0);
        r = NULL; KB_CHECK(bitcask_search_phrase(cask, "alpha beta", 0, &r, &fault) == BITCASK_OK);
        KB_CHECK(kb_count(r) == 0);
        r = NULL; KB_CHECK(bitcask_search_phrase_ex(cask, "alpha beta", 0, 1, &r, &fault) == BITCASK_OK);
        KB_CHECK(kb_count(r) == 0);
        r = NULL; KB_CHECK(bitcask_bool_search(cask, "+alpha beta", 0, &r, &fault) == BITCASK_OK);
        KB_CHECK(kb_count(r) == 0);
        r = NULL; KB_CHECK(bitcask_bool_search_ex(cask, "+alpha beta", 0, 1, &r, &fault) == BITCASK_OK);
        KB_CHECK(kb_count(r) == 0);
        r = NULL; KB_CHECK(bitcask_search_fields(cask, "title:alpha beta", 0, &r, &fault) == BITCASK_OK);
        KB_CHECK(kb_count(r) == 0);
        r = NULL; KB_CHECK(bitcask_search_near(cask, "alpha gamma", 3, 0, &r, &fault) == BITCASK_OK);
        KB_CHECK(kb_count(r) == 0);
        r = NULL; KB_CHECK(bitcask_search_fuzzy(cask, "alphx", 0, 1, &r, &fault) == BITCASK_OK);
        KB_CHECK(kb_count(r) == 0);
        r = NULL; KB_CHECK(bitcask_search_wildcard(cask, "alp*", 0, &r, &fault) == BITCASK_OK);
        KB_CHECK(kb_count(r) == 0);
        r = NULL; KB_CHECK(bitcask_search_vector(cask, q, 4, 0, 0, &r, &fault) == BITCASK_OK);
        KB_CHECK(kb_count(r) == 0);
        r = NULL; KB_CHECK(bitcask_search_hybrid(cask, "alpha", q, 4, 0, &r, &fault) == BITCASK_OK);
        KB_CHECK(kb_count(r) == 0);
        {
            const void* const rk[2] = {"d0", "d1"};
            const size_t rl[2] = {2, 2};
            r = NULL; KB_CHECK(bitcask_vector_rank(cask, q, 4, rk, rl, 2, 0, &r, &fault) == BITCASK_OK);
            KB_CHECK(kb_count(r) == 0);
        }
        bitcask_search_result_ex_t* xr = NULL;
        KB_CHECK(bitcask_search_text_highlight(cask, "alpha", 0, NULL, &xr, &fault) == BITCASK_OK);
        KB_CHECK(xr != NULL && xr->count == 0);
        bitcask_search_result_ex_free(xr);
        xr = NULL;
        KB_CHECK(bitcask_search_text_highlight_ex(cask, "alpha", 0, NULL, BITCASK_HIGHLIGHT_LOAD_COLD, &xr,
                                                  &fault) == BITCASK_OK);
        KB_CHECK(xr != NULL && xr->count == 0);
        bitcask_search_result_ex_free(xr);
        {
            const char* qs[2] = {"alpha", "beta"};
            bitcask_search_result_t** rs = NULL;
            KB_CHECK(bitcask_search_text_batch(cask, qs, 2, 0, &rs, &fault) == BITCASK_OK);
            KB_CHECK(rs != NULL && rs[0] != NULL && rs[0]->count == 0 && rs[1] != NULL && rs[1]->count == 0);
            bitcask_search_result_batch_free(rs, 2);
            const float* vqs[1] = {q};
            rs = NULL;
            KB_CHECK(bitcask_search_vector_batch(cask, vqs, 1, 4, 0, 0, &rs, &fault) == BITCASK_OK);
            KB_CHECK(rs != NULL && rs[0] != NULL && rs[0]->count == 0);
            bitcask_search_result_batch_free(rs, 1);
            bitcask_hybrid_query_t hq[1] = {{"alpha", q, 4}};
            rs = NULL;
            KB_CHECK(bitcask_search_hybrid_batch(cask, hq, 1, 0, &rs, &fault) == BITCASK_OK);
            KB_CHECK(rs != NULL && rs[0] != NULL && rs[0]->count == 0);
            bitcask_search_result_batch_free(rs, 1);
        }

        /* k = SIZE_MAX：分页不回绕（k + offset 饱和），向量 k / ef 极大不报错。 */
        size_t full = 0;
        r = NULL; KB_CHECK(bitcask_search_text_ex(cask, "alpha", 1000, NULL, 0, &r, &fault) == BITCASK_OK);
        full = kb_count(r);
        KB_CHECK(full == 3);
        r = NULL; KB_CHECK(bitcask_search_text_ex(cask, "alpha", SIZE_MAX, NULL, 1, &r, &fault) == BITCASK_OK);
        KB_CHECK(kb_count(r) == full - 1);
        r = NULL; KB_CHECK(bitcask_search_phrase_ex(cask, "alpha beta", 1000, 0, &r, &fault) == BITCASK_OK);
        full = kb_count(r);
        KB_CHECK(full >= 1);
        r = NULL; KB_CHECK(bitcask_search_phrase_ex(cask, "alpha beta", SIZE_MAX, 1, &r, &fault) == BITCASK_OK);
        KB_CHECK(kb_count(r) == full - 1);
        r = NULL; KB_CHECK(bitcask_bool_search_ex(cask, "+alpha beta", 1000, 0, &r, &fault) == BITCASK_OK);
        full = kb_count(r);
        KB_CHECK(full >= 1);
        r = NULL; KB_CHECK(bitcask_bool_search_ex(cask, "+alpha beta", SIZE_MAX, 1, &r, &fault) == BITCASK_OK);
        KB_CHECK(kb_count(r) == full - 1);
        r = NULL; KB_CHECK(bitcask_search_vector(cask, q, 4, SIZE_MAX, 0, &r, &fault) == BITCASK_OK);
        KB_CHECK(kb_count(r) == 3);
        r = NULL; KB_CHECK(bitcask_search_vector(cask, q, 4, 2, SIZE_MAX, &r, &fault) == BITCASK_OK);
        KB_CHECK(kb_count(r) == 2);
        r = NULL; KB_CHECK(bitcask_search_hybrid(cask, "alpha", q, 4, SIZE_MAX, &r, &fault) == BITCASK_OK);
        KB_CHECK(kb_count(r) == 3);
    }

    bitcask_close(cask);
    rmrf(dir);
    printf("PASS test_search_k_bounds\n");
    return 0;
}
#undef KB_CHECK

#define CP_CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "FAIL test_compact: line %d: %s\n", __LINE__, #cond); \
    if (cask) bitcask_close(cask); return 1; } } while (0)

/* S88（feedbacks/2026-12-28-no-auto-compaction-truth-store-grows-segments-reclaim-gated.md）：
 * bitcask_compact 一次调用回收——纯 KV 覆盖写后回到接近活数据大小、退休文件当场删；检索库
 * 死文档段在无后续写入时被回收、检索结果不变；阈值可配；段统计；选项 / 回报的 struct_size 纪律。
 * ⚠ 调用 ⛔ 写进 assert（Release 带 NDEBUG 会整个编掉）。 */
static size_t cp_hits(bitcask_t* cask, const char* q, const char* want_key) {
    bitcask_search_result_t* r = NULL;
    bitcask_fault_t f;
    if (bitcask_search_text(cask, q, 1000, &r, &f) != BITCASK_OK || !r) return (size_t)-1;
    size_t n = r->count;
    if (want_key) {
        int found = 0;
        for (size_t i = 0; i < r->count; i++) {
            if (strcmp(r->hits[i].key, want_key) == 0) found = 1;
        }
        if (!found) n = (size_t)-2;
    }
    bitcask_search_result_free(r);
    return n;
}

static int test_compact(void) {
    bitcask_t* cask = NULL;
    bitcask_fault_t fault;
    bitcask_options_t opts;

    /* 选项 / 回报 init */
    bitcask_compact_options_t co;
    bitcask_compact_options_init(&co);
    CP_CHECK(co.struct_size == sizeof(bitcask_compact_options_t));
    CP_CHECK(co.flags == 0);
    CP_CHECK(co.segment_dead_ratio > 0.19 && co.segment_dead_ratio < 0.21);
    bitcask_compact_report_t rep;
    bitcask_compact_report_init(&rep);
    CP_CHECK(rep.struct_size == sizeof(bitcask_compact_report_t));

    /* ---- 纯 KV：同一批 key 覆盖写 10 轮 ---- */
    const char* kvdir = TDIR("compactkv");
    rmrf(kvdir);
    bitcask_options_init(&opts);
    opts.read_write = 1;
    opts.max_file_size = 64 * 1024;
    CP_CHECK(bitcask_open(kvdir, &opts, &cask, &fault) == BITCASK_OK);
    char val[400];
    for (int rev = 0; rev < 10; rev++) {
        memset(val, 'a' + rev, sizeof val);
        for (int i = 0; i < 200; i++) {
            char key[16];
            snprintf(key, sizeof key, "k%03d", i);
            CP_CHECK(bitcask_put(cask, (bitcask_slice_t){key, strlen(key)},
                                 (bitcask_slice_t){val, sizeof val}, 0, &fault) == BITCASK_OK);
        }
    }
    /* 未经 init 的选项 / 未知位 / 越界阈值 ⇒ INVALID_OPTION，不碰盘 */
    bitcask_compact_options_t bad = co;
    bad.struct_size = 0;
    CP_CHECK(bitcask_compact(cask, &bad, NULL, &fault) == BITCASK_ERR_INVALID_OPTION);
    bad = co;
    bad.flags = 0x80u;
    CP_CHECK(bitcask_compact(cask, &bad, NULL, &fault) == BITCASK_ERR_INVALID_OPTION);
    bad = co;
    bad.segment_dead_ratio = 1.5;
    CP_CHECK(bitcask_compact(cask, &bad, NULL, &fault) == BITCASK_ERR_INVALID_OPTION);
    bitcask_compact_report_t badrep;
    memset(&badrep, 0, sizeof badrep);
    CP_CHECK(bitcask_compact(cask, NULL, &badrep, &fault) == BITCASK_ERR_INVALID_OPTION);

    bitcask_compact_report_init(&rep);
    CP_CHECK(bitcask_compact(cask, NULL, &rep, &fault) == BITCASK_OK);
    CP_CHECK(rep.active_sealed == 1);
    CP_CHECK(rep.files_merged >= 2);
    CP_CHECK(rep.files_removed == rep.files_merged);
    CP_CHECK(rep.data_bytes_before > 600000);            /* ≈ 200 × 400 × 10 */
    CP_CHECK(rep.data_bytes_after < 200 * 400 * 2);        /* 回到接近活数据（≈ 80 KB 加记录头） */
    CP_CHECK(rep.data_files_after < rep.data_files_before);
    CP_CHECK(rep.merge_records_kept == 200);
    CP_CHECK(rep.segments_before == 0 && rep.segments_after == 0);
    for (int i = 0; i < 200; i += 37) {
        char key[16];
        snprintf(key, sizeof key, "k%03d", i);
        bitcask_get_result_t* g = NULL;
        CP_CHECK(bitcask_get(cask, (bitcask_slice_t){key, strlen(key)}, &g, &fault) == BITCASK_OK);
        const int ok = g->value.size == sizeof val && ((const char*)g->value.data)[0] == 'a' + 9;
        bitcask_get_result_free(g);
        CP_CHECK(ok);
    }
    /* 段统计：纯 KV ⇒ NO_INDEX */
    bitcask_segment_stats_t* ss = NULL;
    CP_CHECK(bitcask_segment_stats(cask, &ss, &fault) == BITCASK_ERR_NO_INDEX);
    CP_CHECK(ss == NULL);
    /* 前缀回报：只认得到 data_files_before 的旧调用方 ⇒ 之后的字段不被写 */
    {
        bitcask_compact_report_t small;
        memset(&small, 0xAB, sizeof small);
        small.struct_size = offsetof(bitcask_compact_report_t, data_files_before) + sizeof(uint64_t);
        CP_CHECK(bitcask_compact(cask, NULL, &small, &fault) == BITCASK_OK);
        CP_CHECK(small.data_files_after == 0xABABABABABABABABULL);
    }
    bitcask_close(cask);
    cask = NULL;

    /* ---- 检索库：死 45% 的段，checkpoint 不回收；compact 在不写的情况下回收 ---- */
    const char* idxdir = TDIR("compactidx");
    rmrf(idxdir);
    bitcask_options_init(&opts);
    opts.read_write = 1;
    opts.enable_search = 1;
    opts.analyzer_type = BITCASK_ANALYZER_WHITESPACE;
    CP_CHECK(bitcask_open(idxdir, &opts, &cask, &fault) == BITCASK_OK);
    for (int i = 0; i < 100; i++) {
        char key[16], text[64];
        snprintf(key, sizeof key, "d%03d", i);
        snprintf(text, sizeof text, "alpha common t%03d", i);
        bitcask_doc_input_t doc;
        memset(&doc, 0, sizeof doc);
        doc.text = (bitcask_slice_t){text, strlen(text)};
        CP_CHECK(bitcask_put_doc(cask, (bitcask_slice_t){key, strlen(key)}, &doc, 0, &fault) == BITCASK_OK);
    }
    CP_CHECK(bitcask_checkpoint(cask, &fault) == BITCASK_OK);
    for (int i = 0; i < 40; i++) {   /* 覆盖写 40 篇 */
        char key[16], text[64];
        snprintf(key, sizeof key, "d%03d", i);
        snprintf(text, sizeof text, "beta common t%03d", i);
        bitcask_doc_input_t doc;
        memset(&doc, 0, sizeof doc);
        doc.text = (bitcask_slice_t){text, strlen(text)};
        CP_CHECK(bitcask_put_doc(cask, (bitcask_slice_t){key, strlen(key)}, &doc, 0, &fault) == BITCASK_OK);
    }
    for (int i = 40; i < 45; i++) {  /* 删 5 篇 */
        char key[16];
        snprintf(key, sizeof key, "d%03d", i);
        CP_CHECK(bitcask_delete(cask, (bitcask_slice_t){key, strlen(key)}, 0, &fault) == BITCASK_OK);
    }
    CP_CHECK(bitcask_checkpoint(cask, &fault) == BITCASK_OK);
    bitcask_close(cask);
    cask = NULL;
    CP_CHECK(bitcask_open(idxdir, &opts, &cask, &fault) == BITCASK_OK);  /* 之后不再写 */

    CP_CHECK(bitcask_segment_stats(cask, &ss, &fault) == BITCASK_OK);
    CP_CHECK(ss->struct_size == sizeof(bitcask_segment_stats_t));
    CP_CHECK(ss->count >= 2);
    CP_CHECK(ss->total_docs == 140 && ss->live_docs == 95);
    {
        uint64_t sum_bytes = 0;
        int has_45 = 0;
        for (size_t i = 0; i < ss->count; i++) {
            sum_bytes += ss->segments[i].bytes;
            CP_CHECK(ss->segments[i].bytes > 0);
            if (ss->segments[i].doc_count == 100 && ss->segments[i].live_docs == 55) has_45 = 1;
        }
        CP_CHECK(sum_bytes == ss->bytes);
        CP_CHECK(has_45);
    }
    bitcask_segment_stats_free(ss);
    ss = NULL;

    CP_CHECK(cp_hits(cask, "alpha", "d050") == 55);
    CP_CHECK(cp_hits(cask, "beta", "d010") == 40);
    CP_CHECK(cp_hits(cask, "common", NULL) == 95);
    CP_CHECK(cp_hits(cask, "t042", NULL) == 0);

    /* 阈值 0.5：死 45% 的段不够格 */
    bitcask_compact_options_init(&co);
    co.segment_dead_ratio = 0.5;
    bitcask_compact_report_init(&rep);
    CP_CHECK(bitcask_compact(cask, &co, &rep, &fault) == BITCASK_OK);
    CP_CHECK(rep.segments_reclaimed == 0);
    CP_CHECK(rep.segment_docs_dropped == 0);
    /* 缺省 0.2：回收 */
    bitcask_compact_report_init(&rep);
    CP_CHECK(bitcask_compact(cask, NULL, &rep, &fault) == BITCASK_OK);
    CP_CHECK(rep.segments_reclaimed >= 1);
    CP_CHECK(rep.segments_written >= 1);
    CP_CHECK(rep.segment_docs_dropped == 45);
    CP_CHECK(rep.segment_bytes_after < rep.segment_bytes_before);
    CP_CHECK(bitcask_segment_stats(cask, &ss, &fault) == BITCASK_OK);
    CP_CHECK(ss->total_docs == 95 && ss->live_docs == 95);
    CP_CHECK(ss->count == rep.segments_after);
    bitcask_segment_stats_free(ss);
    ss = NULL;
    CP_CHECK(cp_hits(cask, "alpha", "d050") == 55);
    CP_CHECK(cp_hits(cask, "beta", "d010") == 40);
    CP_CHECK(cp_hits(cask, "common", NULL) == 95);
    CP_CHECK(cp_hits(cask, "t042", NULL) == 0);
    /* 回收后覆盖写 / 删除仍定位到新段 */
    {
        const char* text = "gamma common t050";
        bitcask_doc_input_t doc;
        memset(&doc, 0, sizeof doc);
        doc.text = (bitcask_slice_t){text, strlen(text)};
        CP_CHECK(bitcask_put_doc(cask, (bitcask_slice_t){"d050", 4}, &doc, 0, &fault) == BITCASK_OK);
        CP_CHECK(bitcask_delete(cask, (bitcask_slice_t){"d051", 4}, 0, &fault) == BITCASK_OK);
    }
    CP_CHECK(cp_hits(cask, "alpha", NULL) == 53);
    CP_CHECK(cp_hits(cask, "gamma", "d050") == 1);
    CP_CHECK(cp_hits(cask, "t051", NULL) == 0);
    bitcask_close(cask);
    cask = NULL;
    CP_CHECK(bitcask_open(idxdir, &opts, &cask, &fault) == BITCASK_OK);
    CP_CHECK(cp_hits(cask, "alpha", NULL) == 53);
    CP_CHECK(cp_hits(cask, "gamma", "d050") == 1);
    CP_CHECK(cp_hits(cask, "common", NULL) == 94);
    bitcask_close(cask);
    cask = NULL;

    printf("PASS test_compact\n");
    return 0;
}

#define CV_CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "FAIL test_compact_vectors: line %d: %s\n", __LINE__, #cond); \
    if (cask) bitcask_close(cask); return 1; } } while (0)

/* S88 向量回收：KV 侧没有可并的文件（全部写在 active 里、KEEP_ACTIVE 不封口）时，死节点 ≈ 44% 的
 * HNSW 库 bitcask_compact 仍重建向量索引；阈值 / 跳过位；bitcask_vector_stats；回报前缀纪律。 */
static void cv_vec(int i, int rev, float* out) {
    uint32_t s = 2654435761u * (uint32_t)(i + 1) + 40503u * (uint32_t)(rev + 7);
    for (int j = 0; j < 8; j++) {
        s = s * 1664525u + 1013904223u;
        out[j] = (float)((s >> 8) & 0xFFFF) / 65535.0f - 0.5f;
    }
}

static int cv_put(bitcask_t* cask, int i, int rev) {
    char key[16];
    float v[8];
    snprintf(key, sizeof key, "v%03d", i);
    cv_vec(i, rev, v);
    bitcask_doc_input_t doc;
    memset(&doc, 0, sizeof doc);
    doc.text = (bitcask_slice_t){"common", 6};
    doc.vector = v;
    doc.vector_len = 8;
    bitcask_fault_t f;
    return bitcask_put_doc(cask, (bitcask_slice_t){key, strlen(key)}, &doc, 0, &f) == BITCASK_OK;
}

/* 自检索 top-1 的 key 是否为 want（want == NULL：只要求不是 not_key）。 */
static int cv_top1(bitcask_t* cask, int i, int rev, const char* want, const char* not_key) {
    float v[8];
    cv_vec(i, rev, v);
    bitcask_search_result_t* r = NULL;
    bitcask_fault_t f;
    if (bitcask_search_vector(cask, v, 8, 1, 1000, &r, &f) != BITCASK_OK || !r) return 0;
    int ok = r->count == 1;
    if (ok && want) ok = strcmp(r->hits[0].key, want) == 0;
    if (ok && not_key) ok = strcmp(r->hits[0].key, not_key) != 0;
    bitcask_search_result_free(r);
    return ok;
}

static int test_compact_vectors(void) {
    bitcask_t* cask = NULL;
    bitcask_fault_t fault;
    bitcask_options_t opts;

    bitcask_compact_options_t co;
    bitcask_compact_options_init(&co);
    CV_CHECK(co.vector_dead_ratio > 0.19 && co.vector_dead_ratio < 0.21);
    bitcask_vector_stats_t vs;
    bitcask_vector_stats_init(&vs);
    CV_CHECK(vs.struct_size == sizeof(bitcask_vector_stats_t));

    const char* dir = TDIR("compactvec");
    rmrf(dir);
    bitcask_options_init(&opts);
    opts.read_write = 1;
    opts.enable_search = 1;
    opts.analyzer_type = BITCASK_ANALYZER_WHITESPACE;
    opts.vector_dim = 8;
    opts.vector_metric = BITCASK_VECTOR_METRIC_L2;
    CV_CHECK(bitcask_open(dir, &opts, &cask, &fault) == BITCASK_OK);
    for (int i = 0; i < 200; i++) CV_CHECK(cv_put(cask, i, 0));
    CV_CHECK(bitcask_checkpoint(cask, &fault) == BITCASK_OK);
    for (int i = 0; i < 120; i++) CV_CHECK(cv_put(cask, i, 1));   /* 覆盖写 120 */
    for (int i = 120; i < 140; i++) {                              /* 删 20 */
        char key[16];
        snprintf(key, sizeof key, "v%03d", i);
        CV_CHECK(bitcask_delete(cask, (bitcask_slice_t){key, strlen(key)}, 0, &fault) == BITCASK_OK);
    }
    CV_CHECK(bitcask_checkpoint(cask, &fault) == BITCASK_OK);

    bitcask_vector_stats_init(&vs);
    CV_CHECK(bitcask_vector_stats(cask, &vs, &fault) == BITCASK_OK);
    CV_CHECK(vs.engine == BITCASK_VECTOR_ENGINE_HNSW && vs.dim == 8);
    CV_CHECK(vs.total_nodes == 320 && vs.live_nodes == 180);
    CV_CHECK(vs.bytes > 0);
    /* 未经 init ⇒ INVALID_OPTION */
    {
        bitcask_vector_stats_t raw;
        memset(&raw, 0, sizeof raw);
        CV_CHECK(bitcask_vector_stats(cask, &raw, &fault) == BITCASK_ERR_INVALID_OPTION);
    }

    /* 越界阈值 / 阈值 0.5 / 跳过位：都不动 */
    bitcask_compact_options_t bad = co;
    bad.vector_dead_ratio = -1.0;
    CV_CHECK(bitcask_compact(cask, &bad, NULL, &fault) == BITCASK_ERR_INVALID_OPTION);
    bitcask_compact_report_t rep;
    bitcask_compact_options_init(&co);
    co.flags = BITCASK_COMPACT_KEEP_ACTIVE;
    co.vector_dead_ratio = 0.5;
    bitcask_compact_report_init(&rep);
    CV_CHECK(bitcask_compact(cask, &co, &rep, &fault) == BITCASK_OK);
    CV_CHECK(rep.files_merged == 0);
    CV_CHECK(rep.vector_rebuild == BITCASK_COMPACT_VECTOR_REBUILD_NONE);
    CV_CHECK(rep.vector_nodes_after == 320);
    co.flags = BITCASK_COMPACT_KEEP_ACTIVE | BITCASK_COMPACT_SKIP_VECTORS;
    co.vector_dead_ratio = 0.0;
    bitcask_compact_report_init(&rep);
    CV_CHECK(bitcask_compact(cask, &co, &rep, &fault) == BITCASK_OK);
    CV_CHECK(rep.vector_rebuild == BITCASK_COMPACT_VECTOR_REBUILD_NONE);
    CV_CHECK(rep.vector_nodes_dropped == 0);
    /* 只认得到 total_bytes_after 的旧调用方：向量字段不被写 */
    {
        bitcask_compact_report_t small;
        memset(&small, 0xAB, sizeof small);
        small.struct_size = offsetof(bitcask_compact_report_t, total_bytes_after) + sizeof(uint64_t);
        co.flags = BITCASK_COMPACT_KEEP_ACTIVE | BITCASK_COMPACT_SKIP_VECTORS;
        CV_CHECK(bitcask_compact(cask, &co, &small, &fault) == BITCASK_OK);
        CV_CHECK(small.vector_nodes_before == 0xABABABABABABABABULL);
    }
    /* 前面几次 compact 都落了 checkpoint（.prev 轮转），盘上字节以此刻为准 */
    bitcask_vector_stats_init(&vs);
    CV_CHECK(bitcask_vector_stats(cask, &vs, &fault) == BITCASK_OK);
    CV_CHECK(vs.total_nodes == 320);
    const uint64_t bytes0 = vs.bytes;
    /* 只认得到 segment_dead_ratio 的旧调用方：vector_dead_ratio 取缺省 0.2 ⇒ 死 44% 重建 */
    bitcask_compact_options_init(&co);
    co.flags = BITCASK_COMPACT_KEEP_ACTIVE;
    co.vector_dead_ratio = 0.99;  /* 不在前缀里，应被忽略 */
    co.struct_size = offsetof(bitcask_compact_options_t, segment_dead_ratio) + sizeof(double);
    bitcask_compact_report_init(&rep);
    CV_CHECK(bitcask_compact(cask, &co, &rep, &fault) == BITCASK_OK);
    CV_CHECK(rep.files_merged == 0);
    CV_CHECK(rep.vector_rebuild == BITCASK_COMPACT_VECTOR_REBUILD_RATIO);
    CV_CHECK(rep.vector_nodes_before == 320 && rep.vector_live_before == 180);
    CV_CHECK(rep.vector_nodes_dropped == 140);
    CV_CHECK(rep.vector_nodes_after == 180 && rep.vector_live_after == 180);
    CV_CHECK(rep.vector_bytes_before == bytes0);
    CV_CHECK(rep.vector_bytes_after < rep.vector_bytes_before);
    bitcask_vector_stats_init(&vs);
    CV_CHECK(bitcask_vector_stats(cask, &vs, &fault) == BITCASK_OK);
    CV_CHECK(vs.total_nodes == 180 && vs.live_nodes == 180);
    CV_CHECK(vs.bytes == rep.vector_bytes_after);
    CV_CHECK(cv_top1(cask, 7, 1, "v007", NULL));
    CV_CHECK(cv_top1(cask, 150, 0, "v150", NULL));
    CV_CHECK(cv_top1(cask, 130, 0, NULL, "v130"));
    bitcask_close(cask);
    cask = NULL;

    CV_CHECK(bitcask_open(dir, &opts, &cask, &fault) == BITCASK_OK);
    bitcask_vector_stats_init(&vs);
    CV_CHECK(bitcask_vector_stats(cask, &vs, &fault) == BITCASK_OK);
    CV_CHECK(vs.total_nodes == 180 && vs.live_nodes == 180);
    CV_CHECK(cv_top1(cask, 7, 1, "v007", NULL));
    CV_CHECK(cv_top1(cask, 199, 0, "v199", NULL));
    CV_CHECK(cv_top1(cask, 130, 0, NULL, "v130"));
    bitcask_close(cask);
    cask = NULL;

    /* 纯 KV ⇒ NO_INDEX */
    bitcask_options_init(&opts);
    opts.read_write = 1;
    CV_CHECK(bitcask_open(TDIR("compactkv"), &opts, &cask, &fault) == BITCASK_OK);
    bitcask_vector_stats_init(&vs);
    CV_CHECK(bitcask_vector_stats(cask, &vs, &fault) == BITCASK_ERR_NO_INDEX);
    bitcask_close(cask);
    cask = NULL;

    printf("PASS test_compact_vectors\n");
    return 0;
}

int main(void) {
    // 各用例使用固定 /tmp 路径且原先不清理——跨运行/跨二进制版本累积的
    // checkpoint 残留会污染 reopen（尤以向量批量用例敏感，陈旧 vec.ckpt →
    // 搜索命中 0）。运行前统一清空，保证 hermetic。
    cleanup_all_test_dirs();

    int failures = 0;
    failures += test_version();
    failures += test_thread_limits_and_tuning();  /* 须先于其它 search 用例（见用例注释） */
    failures += test_open_tuning_seal_budget();
    failures += test_kv_basic();
    failures += test_status_and_merge();
    failures += test_iteration();
    failures += test_iter_batch_view();
    failures += test_range_batch_view();
    failures += test_range_iter();
    failures += test_flush_after_iter();
    failures += test_search_text_batch();
    failures += test_search_vector_hybrid_batch();
    failures += test_vector_engine_ivfrq();
    failures += test_parallel_scan();
    failures += test_put_batch();
    failures += test_txn();
    failures += test_conditional_batch();
    failures += test_levelb();
    failures += test_status_ex_and_log();
    failures += test_search_filtered();
    failures += test_doc_fields_and_meta();
    failures += test_paging_and_highlight();
    failures += test_highlight_load_cold();
    failures += test_highlight_fragment_context();
    failures += test_meta_read_and_stored_analyzer();
    failures += test_field_snippets_and_update_doc();
    failures += test_meta_string_array();
    failures += test_meta_filter_query();
    failures += test_merge_policy_files_checkpoint();
    failures += test_analyze_term_stats();
    failures += test_search_k_bounds();
    failures += test_compact();
    failures += test_compact_vectors();

    if (failures == 0) {
        printf("\n=== All C API tests passed ===\n");
        /* 全过才清：失败时留着现场方便排查（下次运行开头照样会清）。 */
        cleanup_all_test_dirs();
    } else {
        printf("\n=== %d test(s) FAILED ===\n", failures);
    }
    return failures;
}
