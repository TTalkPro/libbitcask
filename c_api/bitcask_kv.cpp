// C API — KV/生命周期/迭代/管理（S19-5 自 bitcask_c.cpp 拆分，符号与实现不变）。
#include "internal.h"

#include "bitcask/search_arena.hpp"   // 6.7.0：bitcask_shutdown
#include "bitcask/thread_limits.hpp"  // 6.6.0：bitcask_set_thread_limits
#include "bitcask/txn.hpp"  // S34：多键事务

#include <cstddef>  // offsetof
#include <cstdint>  // SIZE_MAX
#include <cstdlib>  // S55：malloc / free（bitcask_meta_info_t）
#include <cstring>
#include <filesystem>
#include <mutex>
#include <new>      // std::nothrow

#include "bitcask/detail/path_utf8.hpp"  // S55：bitcask_meta_read
#include "bitcask/meta_file.hpp"

#include <oneapi/tbb/global_control.h>  // 6.7.0：task_scheduler_handle / finalize

using namespace bitcask::capi;

namespace meta = bitcask::meta;
namespace search = bitcask::search;
namespace text = bitcask::text;

extern "C" {

BITCASK_API int bitcask_version_major(void) { return BITCASK_VERSION_MAJOR; }
BITCASK_API int bitcask_version_minor(void) { return BITCASK_VERSION_MINOR; }
BITCASK_API int bitcask_version_patch(void) { return BITCASK_VERSION_PATCH; }
BITCASK_API const char* bitcask_version_string(void) { return BITCASK_VERSION_STRING; }

BITCASK_API void bitcask_options_init(bitcask_options_t* opts) {
    if (!opts) return;
    opts->read_write = 0;
    opts->max_file_size = 2ULL * 1024ULL * 1024ULL * 1024ULL;
    opts->max_read_handles = 0;
    opts->o_sync = 0;
    opts->sync_every_n = 0;
    opts->expiry_secs = 0;
    opts->merge_only = 0;
    opts->tombstone_version = 0;
    opts->enable_search = 0;
    opts->analyzer_type = BITCASK_ANALYZER_NONE;
    opts->analyzer_min_n = 2;
    opts->analyzer_max_n = 3;
    opts->jieba_dict_path = nullptr;
    opts->enable_stop_words = 0;
    opts->stop_words = nullptr;
    opts->min_token_length = 1;
    opts->enable_stemming = 0;
    opts->synonym_file_path = nullptr;
    opts->vector_dim = 0;
    opts->vector_metric = BITCASK_VECTOR_METRIC_NONE;
    opts->vector_quantized = 0;
    opts->vector_inmem_int8 = 0;
    opts->vector_engine = BITCASK_VECTOR_ENGINE_HNSW;  // S32：默认 HNSW
    opts->hnsw_m = 0;                 // S13-D11：0 = HnswConfig 默认
    opts->hnsw_ef_construction = 0;
    opts->hnsw_build_nav_int8 = 1;    // S29-11-②：默认开
    opts->vector_rebase_min_docs = 262144;  // S32-M1：恢复窗口默认 256K
    opts->vector_ivf_nlist = 0;             // S32-M3：0 = 自动
    opts->vector_ivf_nprobe = 0;
    opts->vector_diskann_r = 0;             // S32-M5：0 = 自动
    opts->vector_diskann_l_build = 0;
    opts->log_fn = NULL;              // S13-D7：默认不上报
    opts->log_ctx = NULL;
    opts->keydir_cache_entries = 0;      // ABI 名保留；语义 = OKI Level B
}

// 6.4.0：缺省**从 C++ 结构体抄**，不手写数字——上游哪天改缺省这里自动跟。
BITCASK_API void bitcask_merge_policy_init(bitcask_merge_policy_t* policy) {
    if (!policy) return;
    const bitcask::merge::PolicyOptions d{};
    policy->frag_merge_trigger       = d.frag_merge_trigger;
    policy->dead_bytes_merge_trigger = d.dead_bytes_merge_trigger;
    policy->deletion_rate_trigger    = d.deletion_rate_trigger;
    policy->frag_threshold           = d.frag_threshold;
    policy->dead_bytes_threshold     = d.dead_bytes_threshold;
    policy->small_file_threshold     = d.small_file_threshold;
    policy->expiry_secs              = d.expiry_secs;
    policy->expiry_grace_time        = d.expiry_grace_time;
    policy->max_merge_size           = d.max_merge_size;
}

// 6.6.0：同上，缺省从 C++ 抄（SearchLayerConfig::mmap_verify_crc）。
BITCASK_API void bitcask_open_tuning_init(bitcask_open_tuning_t* tuning) {
    if (!tuning) return;
    const search::SearchLayerConfig d{};
    tuning->struct_size        = sizeof(bitcask_open_tuning_t);
    tuning->segment_verify_crc = d.mmap_verify_crc ? 1 : 0;
    tuning->seal_ram_budget_bytes = d.seal_ram_budget_bytes;  // S92
}

BITCASK_API bitcask_error_t bitcask_set_thread_limits(size_t index_workers,
                                                       size_t search_slots,
                                                       bitcask_fault_t* fault) {
    return guarded(fault, [&]() -> bitcask_error_t {
    if (bitcask::set_thread_limits({index_workers, search_slots})) {
        return BITCASK_OK;
    }
    // 已冻结且值不同：池已按生效值建好，改不动了——明说，不静默忽略。
    const auto cur = bitcask::thread_limits();
    if (fault) {
        fault->code = BITCASK_ERR_INVALID_OPTION;
        fault->errnum = 0;
        snprintf(fault->detail, BITCASK_DETAIL_MAX,
                 "thread limits already in effect (index_workers=%zu, "
                 "search_slots=%zu; 0 = hardware_concurrency): call "
                 "bitcask_set_thread_limits before the first search-enabled open",
                 cur.index_workers, cur.search_slots);
    }
    return BITCASK_ERR_INVALID_OPTION;
    });
}

// S90：TBB 所有权约定 + 运行时信息。
BITCASK_API void bitcask_runtime_options_init(bitcask_runtime_options_t* opts) {
    if (!opts) return;
    std::memset(opts, 0, sizeof(*opts));
    opts->struct_size = sizeof(bitcask_runtime_options_t);
    opts->tbb_owner = BITCASK_TBB_OWNER_LIBRARY;
}

BITCASK_API bitcask_error_t bitcask_runtime_configure(const bitcask_runtime_options_t* opts,
                                                      bitcask_fault_t* fault) {
    return guarded(fault, [&]() -> bitcask_error_t {
    const auto bad = [&](const char* msg) {
        if (fault) {
            fault->code = BITCASK_ERR_INVALID_OPTION;
            fault->errnum = 0;
            snprintf(fault->detail, BITCASK_DETAIL_MAX, "runtime configure: %s", msg);
        }
        return BITCASK_ERR_INVALID_OPTION;
    };
    if (!opts) return bad("opts is NULL");
    constexpr std::size_t kNeed = offsetof(bitcask_runtime_options_t, search_slots) +
                                  sizeof(opts->search_slots);
    if (opts->struct_size < kNeed) {
        return bad("struct_size too small (call bitcask_runtime_options_init first)");
    }
    // C 调用方可往枚举字段里放任意 int：按 int 原样读再比（C++ 里直接读越界枚举值是 UB，UBSan 会抓）。
    static_assert(sizeof(opts->tbb_owner) == sizeof(int));
    int owner_raw = 0;
    std::memcpy(&owner_raw, &opts->tbb_owner, sizeof(int));
    if (owner_raw != BITCASK_TBB_OWNER_LIBRARY && owner_raw != BITCASK_TBB_OWNER_HOST) {
        return bad("tbb_owner must be BITCASK_TBB_OWNER_LIBRARY or BITCASK_TBB_OWNER_HOST");
    }
    bitcask::RuntimeOptions ro;
    ro.tbb_owner = owner_raw == BITCASK_TBB_OWNER_HOST ? bitcask::TbbOwner::Host
                                                       : bitcask::TbbOwner::Library;
    ro.limits = {opts->index_workers, opts->search_slots};
    switch (bitcask::configure_runtime(ro)) {
    case bitcask::RuntimeConfigStatus::Ok:
        return BITCASK_OK;
    case bitcask::RuntimeConfigStatus::HostNeedsSharedTbb: {
        const auto info = bitcask::runtime_info();
        if (fault) {
            fault->code = BITCASK_ERR_INVALID_OPTION;
            fault->errnum = 0;
            snprintf(fault->detail, BITCASK_DETAIL_MAX,
                     "runtime configure: tbb_owner = HOST, but this libbitcask carries a "
                     "private static oneTBB (provider %s): the host's limits and finalize "
                     "cannot reach it; use BITCASK_TBB_OWNER_LIBRARY, or a libbitcask built "
                     "against a shared oneTBB (provider system / prefix)",
                     info.tbb_provider);
        }
        return BITCASK_ERR_INVALID_OPTION;
    }
    case bitcask::RuntimeConfigStatus::Frozen:
        break;
    }
    const auto info = bitcask::runtime_info();
    if (fault) {
        fault->code = BITCASK_ERR_INVALID_OPTION;
        fault->errnum = 0;
        snprintf(fault->detail, BITCASK_DETAIL_MAX,
                 "runtime configure: already in effect (tbb_owner=%s, index_workers=%zu, "
                 "search_slots=%zu; 0 = hardware_concurrency): call "
                 "bitcask_runtime_configure before the first search-enabled open",
                 info.tbb_owner == bitcask::TbbOwner::Host ? "HOST" : "LIBRARY",
                 info.limits.index_workers, info.limits.search_slots);
    }
    return BITCASK_ERR_INVALID_OPTION;
    });
}

BITCASK_API void bitcask_runtime_info_init(bitcask_runtime_info_t* info) {
    if (!info) return;
    std::memset(info, 0, sizeof(*info));
    info->struct_size = sizeof(bitcask_runtime_info_t);
}

BITCASK_API bitcask_error_t bitcask_runtime_info(bitcask_runtime_info_t* info) {
    try {
    if (!info) return BITCASK_ERR_INVALID_OPTION;
    constexpr std::size_t kNeed = offsetof(bitcask_runtime_info_t, tbb_provider) +
                                  sizeof(info->tbb_provider);
    if (info->struct_size < kNeed) return BITCASK_ERR_INVALID_OPTION;
    const auto ri = bitcask::runtime_info();
    bitcask_runtime_info_t r;
    std::memset(&r, 0, sizeof(r));
    r.tbb_provider = ri.tbb_provider;
    r.tbb_private = ri.tbb_private ? 1 : 0;
    r.tbb_interface_compiled = ri.tbb_interface_compiled;
    r.tbb_interface_runtime = ri.tbb_interface_runtime;
    r.tbb_runtime_version = ri.tbb_runtime_version;
    r.tbb_owner = ri.tbb_owner == bitcask::TbbOwner::Host ? BITCASK_TBB_OWNER_HOST
                                                          : BITCASK_TBB_OWNER_LIBRARY;
    r.frozen = ri.frozen ? 1 : 0;
    r.index_workers = ri.limits.index_workers;
    r.search_slots = ri.limits.search_slots;
    const std::size_t n = std::min(info->struct_size, sizeof(r));
    constexpr std::size_t kHead = sizeof(r.struct_size);
    if (n > kHead) {
        std::memcpy(reinterpret_cast<char*>(info) + kHead,
                    reinterpret_cast<const char*>(&r) + kHead, n - kHead);
    }
    return BITCASK_OK;
    } catch (...) {
        return BITCASK_ERR_IO;
    }
}

// S55：不开库读 meta。
BITCASK_API void bitcask_meta_info_free(bitcask_meta_info_t* info) {
    if (!info) return;
    if (info->stop_words) {
        for (const char* const* p = info->stop_words; *p; ++p) {
            std::free(const_cast<char*>(*p));
        }
        std::free(const_cast<const char**>(info->stop_words));
    }
    std::free(info);
}

BITCASK_API bitcask_error_t bitcask_meta_read(const char* dirname,
                                               bitcask_meta_info_t** out,
                                               bitcask_fault_t* fault) {
    if (out) *out = nullptr;
    return guarded(fault, [&]() -> bitcask_error_t {
        auto fail = [&](bitcask_error_t code, int errnum, const std::string& detail) {
            if (fault) {
                fault->code = code;
                fault->errnum = errnum;
                snprintf(fault->detail, BITCASK_DETAIL_MAX, "%s", detail.c_str());
            }
            return code;
        };
        if (!dirname || !out) {
            return fail(BITCASK_ERR_INVALID_OPTION, 0, "bitcask_meta_read: dirname / out is NULL");
        }
        std::error_code ec;
        // 变量名带 _path 后缀：scripts/check-path-encoding.sh 靠它认出「入参已是
        // fs::path」（2026-11-23 守门复核时这里被当作隐式窄串构造报了出来）。
        const auto dir_path = bitcask::detail::from_utf8(dirname);
        if (!std::filesystem::exists(dir_path, ec)) {
            return fail(BITCASK_ERR_NOT_FOUND, 0, std::string("directory does not exist: ") + dirname);
        }
        if (!std::filesystem::is_directory(dir_path, ec)) {
            return fail(BITCASK_ERR_NOT_FOUND, 0, std::string("not a directory: ") + dirname);
        }
        if (!meta::meta_exists(dirname)) {
            return fail(BITCASK_ERR_NOT_FOUND, 0,
                        std::string("not a bitcask directory (no bitcask.meta): ") + dirname);
        }
        auto mc = meta::read_meta(dirname);
        if (!mc) {
            const auto& e = mc.error();
            switch (e.kind) {
                case meta::MetaError::Kind::kCorrupt:
                    return fail(BITCASK_ERR_BAD_CRC, e.errnum, "bitcask.meta corrupt: " + e.message);
                case meta::MetaError::Kind::kUnsupported:
                    return fail(BITCASK_ERR_UNSUPPORTED_FORMAT, e.errnum, e.message);
                case meta::MetaError::Kind::kIo:
                    break;
            }
            return fail(BITCASK_ERR_IO, e.errnum, "read bitcask.meta: " + e.message);
        }
        auto* info = static_cast<bitcask_meta_info_t*>(std::calloc(1, sizeof(bitcask_meta_info_t)));
        if (!info) { set_oom_fault(fault); return BITCASK_ERR_IO; }
        info->meta_version = mc->version;
        info->index_mode = mc->mode == meta::Mode::kIndex ? 1 : 0;
        info->vector_metric = static_cast<bitcask_vector_metric_t>(mc->vector_metric);
        info->vector_dim = mc->vector_dim;
        info->vector_quantized = mc->vector_quantized ? 1 : 0;
        info->vector_inmem_int8 = mc->vector_inmem_int8 ? 1 : 0;
        info->vector_engine = static_cast<bitcask_vector_engine_t>(mc->vector_engine);
        info->icu_major = mc->icu_major;
        info->unicode_major = mc->unicode_major;
        info->analyzer_fingerprint = mc->analyzer_fp;
        if (mc->analyzer) {
            const auto& a = *mc->analyzer;
            info->analyzer_recorded = 1;
            switch (a.type) {
                case text::AnalyzerType::Ngram:      info->analyzer_type = BITCASK_ANALYZER_NGRAM; break;
                case text::AnalyzerType::Whitespace: info->analyzer_type = BITCASK_ANALYZER_WHITESPACE; break;
                case text::AnalyzerType::Jieba:      info->analyzer_type = BITCASK_ANALYZER_JIEBA; break;
            }
            info->analyzer_min_n = a.min_n;
            info->analyzer_max_n = a.max_n;
            info->enable_stop_words = a.enable_stop_words ? 1 : 0;
            info->min_token_length = a.min_token_length;
            info->max_token_bytes = a.max_token_bytes;
            info->enable_stemming = a.enable_stemming ? 1 : 0;
            if (!a.stop_words.empty()) {
                auto** words = static_cast<char**>(std::calloc(a.stop_words.size() + 1, sizeof(char*)));
                if (!words) { bitcask_meta_info_free(info); set_oom_fault(fault); return BITCASK_ERR_IO; }
                info->stop_words = words;   // 先挂上：中途失败由 free 统一回收（NULL 结尾）
                for (std::size_t i = 0; i < a.stop_words.size(); ++i) {
                    const auto& w = a.stop_words[i];
                    auto* c = static_cast<char*>(std::malloc(w.size() + 1));
                    if (!c) { bitcask_meta_info_free(info); set_oom_fault(fault); return BITCASK_ERR_IO; }
                    std::memcpy(c, w.data(), w.size());
                    c[w.size()] = '\0';
                    words[i] = c;
                }
            }
        }
        *out = info;
        return BITCASK_OK;
    });
}

BITCASK_API bitcask_error_t bitcask_open(const char* dirname,
                                          const bitcask_options_t* opts,
                                          bitcask_t** out,
                                          bitcask_fault_t* fault) {
    // 6.4.0：bitcask_open 只是 policy = NULL 的 bitcask_open_ex，行为逐字节不变。
    return bitcask_open_ex(dirname, opts, nullptr, out, fault);
}

BITCASK_API bitcask_error_t bitcask_open_ex(const char* dirname,
                                             const bitcask_options_t* opts,
                                             const bitcask_merge_policy_t* policy,
                                             bitcask_t** out,
                                             bitcask_fault_t* fault) {
    // 6.6.0：bitcask_open_ex 只是 tuning = NULL 的 bitcask_open_ex2。
    return bitcask_open_ex2(dirname, opts, policy, nullptr, out, fault);
}

BITCASK_API bitcask_error_t bitcask_open_ex2(const char* dirname,
                                              const bitcask_options_t* opts,
                                              const bitcask_merge_policy_t* policy,
                                              const bitcask_open_tuning_t* tuning,
                                              bitcask_t** out,
                                              bitcask_fault_t* fault) {
    // S13-M2：extern "C" 异常隔离
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!out) return BITCASK_ERR_INVALID_OPTION;
    *out = nullptr;

    // S90-5：进程里实际装上的 oneTBB 比编译时的头旧 ⇒ 开库前就拒，不运行到一半崩。
    if (!bitcask::tbb_runtime_ok()) {
        if (fault) {
            const auto info = bitcask::runtime_info();
            fault->code = BITCASK_ERR_TBB_TOO_OLD;
            fault->errnum = 0;
            snprintf(fault->detail, BITCASK_DETAIL_MAX,
                     "oneTBB in this process (%s, interface %d) is older than the one "
                     "libbitcask was built with (interface %d): another libtbb was "
                     "loaded first (preload failed / system copy / host's own)",
                     info.tbb_runtime_version, info.tbb_interface_runtime,
                     info.tbb_interface_compiled);
        }
        return BITCASK_ERR_TBB_TOO_OLD;
    }

    // 6.6.0：tuning 按 struct_size 读前缀（尾部追加字段不破 ABI）。连首个
    // 字段都没覆盖到 = 没经 init，拒绝而不是按缺省静默吞掉。
    bool segment_verify_crc = search::SearchLayerConfig{}.mmap_verify_crc;
    std::size_t seal_ram_budget = search::SearchLayerConfig{}.seal_ram_budget_bytes;  // S92
    if (tuning) {
        constexpr std::size_t kNeed =
            offsetof(bitcask_open_tuning_t, segment_verify_crc) +
            sizeof(tuning->segment_verify_crc);
        if (tuning->struct_size < kNeed) {
            if (fault) {
                fault->code = BITCASK_ERR_INVALID_OPTION;
                fault->errnum = 0;
                snprintf(fault->detail, BITCASK_DETAIL_MAX,
                         "open tuning: struct_size = %zu (call "
                         "bitcask_open_tuning_init first)",
                         tuning->struct_size);
            }
            return BITCASK_ERR_INVALID_OPTION;
        }
        segment_verify_crc = tuning->segment_verify_crc != 0;
        // S92：尾部追加的格——旧调用方的 struct_size 不覆盖它 ⇒ 保持缺省。
        if (tuning->struct_size >= offsetof(bitcask_open_tuning_t, seal_ram_budget_bytes) +
                                       sizeof(tuning->seal_ram_budget_bytes)) {
            seal_ram_budget = tuning->seal_ram_budget_bytes;
        }
    }

    bitcask::CaskOptions cpp_opts;
    // 6.4.0：merge 策略。百分比三格先验，越界不碰盘就拒绝（merge::decide 拿
    // 它们与 0..100 的碎片率比，101 = 永不触发、-1 = 恒触发，两种都是静默的）。
    if (policy) {
        const int pcts[3] = {policy->frag_merge_trigger, policy->frag_threshold,
                             policy->deletion_rate_trigger};
        const char* const names[3] = {"frag_merge_trigger", "frag_threshold",
                                      "deletion_rate_trigger"};
        for (int i = 0; i < 3; ++i) {
            if (pcts[i] < 0 || pcts[i] > 100) {
                if (fault) {
                    fault->code = BITCASK_ERR_INVALID_OPTION;
                    fault->errnum = 0;
                    snprintf(fault->detail, BITCASK_DETAIL_MAX,
                             "merge policy: %s = %d out of [0, 100]", names[i], pcts[i]);
                }
                return BITCASK_ERR_INVALID_OPTION;
            }
        }
        cpp_opts.policy.frag_merge_trigger       = policy->frag_merge_trigger;
        cpp_opts.policy.dead_bytes_merge_trigger = policy->dead_bytes_merge_trigger;
        cpp_opts.policy.deletion_rate_trigger    = policy->deletion_rate_trigger;
        cpp_opts.policy.frag_threshold           = policy->frag_threshold;
        cpp_opts.policy.dead_bytes_threshold     = policy->dead_bytes_threshold;
        cpp_opts.policy.small_file_threshold     = policy->small_file_threshold;
        cpp_opts.policy.expiry_secs              = policy->expiry_secs;
        cpp_opts.policy.expiry_grace_time        = policy->expiry_grace_time;
        cpp_opts.policy.max_merge_size           = policy->max_merge_size;
    }
    if (opts) {
        cpp_opts.read_write = opts->read_write != 0;
        cpp_opts.max_file_size = opts->max_file_size;
        cpp_opts.max_read_handles = opts->max_read_handles;
        cpp_opts.o_sync = opts->o_sync != 0;
        cpp_opts.sync_every_n = opts->sync_every_n;
        cpp_opts.expiry_secs = opts->expiry_secs;
        cpp_opts.merge_only = opts->merge_only != 0;
        cpp_opts.tombstone_version = opts->tombstone_version;
        cpp_opts.keydir_cache_entries = opts->keydir_cache_entries;  // S36
        cpp_opts.vector_dim = opts->vector_dim;
        cpp_opts.vector_metric = to_cpp_vector_metric(opts->vector_metric);
        cpp_opts.vector_quantized = opts->vector_quantized != 0;
        cpp_opts.vector_inmem_int8 = opts->vector_inmem_int8 != 0;
        cpp_opts.vector_engine = to_cpp_vector_engine(opts->vector_engine);
        // S13-D7：C 函数指针 + ctx 包成 std::function（open-time 不可变）。
        if (opts->log_fn) {
            cpp_opts.log_fn =
                [fn = opts->log_fn, ctx = opts->log_ctx](
                    bitcask::CaskOptions::LogLevel lvl, std::string_view msg) {
                    // C 侧要 NUL 结尾——msg 是引擎构造的临时串，拷一份。
                    const std::string owned(msg);
                    fn(static_cast<int>(lvl), owned.c_str(), ctx);
                };
        }

        if (opts->enable_search) {
            search::SearchLayerConfig search_cfg;
            search_cfg.analyzer_config.type = to_cpp_analyzer_type(opts->analyzer_type);
            search_cfg.analyzer_config.min_n = opts->analyzer_min_n;
            search_cfg.analyzer_config.max_n = opts->analyzer_max_n;
            search_cfg.analyzer_config.enable_stop_words = opts->enable_stop_words != 0;
            search_cfg.analyzer_config.min_token_length = opts->min_token_length;
            search_cfg.analyzer_config.enable_stemming = opts->enable_stemming != 0;
            // S55：按库里记的分析器开（上面几项由 Cask::open 用记录覆盖）。
            search_cfg.analyzer_from_meta = opts->analyzer_type == BITCASK_ANALYZER_STORED;
            search_cfg.hnsw_m = opts->hnsw_m;                              // S13-D11
            search_cfg.hnsw_ef_construction = opts->hnsw_ef_construction;  // S13-D11
            search_cfg.hnsw_build_nav_int8 = opts->hnsw_build_nav_int8 != 0;  // S29-11-②
            // S32：向量引擎调优透传（0 = 各自动默认）。
            search_cfg.vector_rebase_min_docs = opts->vector_rebase_min_docs;
            search_cfg.vector_ivf_nlist = opts->vector_ivf_nlist;
            search_cfg.vector_ivf_nprobe = opts->vector_ivf_nprobe;
            search_cfg.vector_diskann_r = opts->vector_diskann_r;
            search_cfg.vector_diskann_l_build = opts->vector_diskann_l_build;
            if (opts->jieba_dict_path) {
                search_cfg.analyzer_config.dict_path = opts->jieba_dict_path;
            }
            if (opts->stop_words) {
                for (const char* const* p = opts->stop_words; *p; ++p) {
                    search_cfg.analyzer_config.stop_words.emplace_back(*p);
                }
            }
            search_cfg.mmap_verify_crc = segment_verify_crc;  // 6.6.0
            search_cfg.seal_ram_budget_bytes = seal_ram_budget;  // S92
            cpp_opts.search_config = search_cfg;
            cpp_opts.enable_search = true;
            // 同义词词典：open 时一次性加载（不可变、并发安全）。文件无法打开 →
            // 干净拒绝（INVALID_OPTION），不静默忽略。
            if (opts->synonym_file_path) {
                auto sm = std::make_shared<text::SynonymMap>();
                if (!sm->load_from_file(opts->synonym_file_path)) {
                    if (fault) {
                        fault->code = BITCASK_ERR_INVALID_OPTION;
                        fault->errnum = 0;
                        snprintf(fault->detail, BITCASK_DETAIL_MAX,
                                 "synonym_file_path load failed: %s",
                                 opts->synonym_file_path);
                    }
                    return BITCASK_ERR_INVALID_OPTION;
                }
                cpp_opts.synonym_map = std::move(sm);
            }
        }
    }

    auto result = bitcask::Cask::open(dirname, cpp_opts, &c_api_registry());
    if (!result) {
        to_c_error(result.error(), fault);
        return to_c_error_kind(result.error().kind);
    }

    // S9-P1-a：构造期用 unique_ptr 持有（异常安全），跨 C 边界前 release 转交
    // 裸句柄所有权给调用方；bitcask_close 再 adopt 回 unique_ptr 自动析构。
    auto wrapper = std::make_unique<bitcask_impl_t>();
    wrapper->cask = std::move(*result);
    *out = reinterpret_cast<bitcask_t*>(wrapper.release());
    return BITCASK_OK;
    });
}

BITCASK_API void bitcask_shutdown_report_init(bitcask_shutdown_report_t* report) {
    if (!report) return;
    std::memset(report, 0, sizeof(*report));
    report->struct_size = sizeof(bitcask_shutdown_report_t);
}

BITCASK_API bitcask_error_t bitcask_shutdown(bitcask_fault_t* fault) {
    return bitcask_shutdown_ex(nullptr, fault);
}

BITCASK_API bitcask_error_t bitcask_shutdown_ex(bitcask_shutdown_report_t* report,
                                                bitcask_fault_t* fault) {
    return guarded(fault, [&]() -> bitcask_error_t {
    // S90：report 按 struct_size 只写调用方认得的前缀（同 compact report）。
    if (report) {
        constexpr std::size_t kNeed = offsetof(bitcask_shutdown_report_t, tbb_state) +
                                      sizeof(report->tbb_state);
        if (report->struct_size < kNeed) {
            if (fault) {
                fault->code = BITCASK_ERR_INVALID_OPTION;
                fault->errnum = 0;
                snprintf(fault->detail, BITCASK_DETAIL_MAX,
                         "shutdown report: struct_size = %zu (call "
                         "bitcask_shutdown_report_init first)", report->struct_size);
            }
            return BITCASK_ERR_INVALID_OPTION;
        }
    }
    bitcask_shutdown_report_t r;
    std::memset(&r, 0, sizeof(r));
    const auto emit = [&](bitcask_error_t rc) {
        if (report) {
            const std::size_t n = std::min(report->struct_size, sizeof(r));
            constexpr std::size_t kHead = sizeof(r.struct_size);
            if (n > kHead) {
                std::memcpy(reinterpret_cast<char*>(report) + kHead,
                            reinterpret_cast<const char*>(&r) + kHead, n - kHead);
            }
        }
        return rc;
    };

    // 串行化并发 shutdown。故意泄漏：卸载前的静态析构序与本函数无关。
    static std::mutex* mu = new std::mutex();
    std::lock_guard lk(*mu);

    const std::size_t open = c_api_registry().stop_index_pool_if_idle();
    if (open != 0) {
        r.open_databases = open;
        r.tbb_state = BITCASK_TBB_NOT_ATTEMPTED;
        if (fault) {
            fault->code = BITCASK_ERR_BUSY;
            fault->errnum = 0;
            snprintf(fault->detail, BITCASK_DETAIL_MAX,
                     "bitcask_shutdown: %zu database(s) still open; "
                     "bitcask_close every handle first", open);
        }
        return emit(BITCASK_ERR_BUSY);
    }
    r.index_pool_joined = 1;

    bitcask::search::release_search_arena();
    r.arenas_released = 1;

    // S90：所有权归宿主 ⇒ 不拿 handle、不 finalize。本库的线程已停、arena 已 terminate，
    // TBB worker 里不再有本库代码，可以卸载；TBB 的拆除由宿主负责。
    if (bitcask::tbb_owner() == bitcask::TbbOwner::Host) {
        r.tbb_state = BITCASK_TBB_HOST_OWNED;
        return emit(BITCASK_OK);
    }

    // attach：TBB 尚未初始化时不为此去建运行时（finalize 直接成功）。
    // nothrow 版：仍有其它 public 引用（别的线程的 TBB 线程局部状态 / 别的
    // task_arena / 宿主的 handle）时返回 false 而非抛 unsafe_wait。
    oneapi::tbb::task_scheduler_handle handle{oneapi::tbb::attach{}};
    if (!oneapi::tbb::finalize(handle, std::nothrow)) {
        r.tbb_state = BITCASK_TBB_STILL_REFERENCED;
        if (fault) {
            fault->code = BITCASK_ERR_BUSY;
            fault->errnum = 0;
            snprintf(fault->detail, BITCASK_DETAIL_MAX,
                     "bitcask_shutdown: TBB runtime still referenced (another "
                     "live thread entered a TBB parallel region, or the host "
                     "uses the same TBB); worker threads not joined, do not "
                     "unload the library (a host that owns TBB should declare "
                     "BITCASK_TBB_OWNER_HOST)");
        }
        return emit(BITCASK_ERR_BUSY);
    }
    r.tbb_state = BITCASK_TBB_FINALIZED;
    return emit(BITCASK_OK);
    });
}

BITCASK_API void bitcask_close(bitcask_t* cask) {
    // S13-M2：extern "C" 异常隔离（无可报告通道，吞掉）
    try {
    if (!cask) return;
    // adopt 回 unique_ptr：close() 后作用域结束自动 delete（与 open 的 release 对称）。
    std::unique_ptr<bitcask_impl_t> owned(reinterpret_cast<bitcask_impl_t*>(cask));
    owned->cask->close();
    } catch (...) {
    }
}

BITCASK_API bitcask_error_t bitcask_get(bitcask_t* cask,
                                           bitcask_slice_t key,
                                           bitcask_get_result_t** out,
                                           bitcask_fault_t* fault) {
    // S13-M2：extern "C" 异常隔离
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask || !out) return BITCASK_ERR_INVALID_OPTION;
    if (!slice_valid(key)) return BITCASK_ERR_INVALID_OPTION;  // S25-M2
    *out = nullptr;

    std::span<const std::byte> key_span{static_cast<const std::byte*>(key.data), key.size};
    // S13-P8.9：直接消费零拷贝 view（此前 get_owned 先 span→vector 拷一次、
    // fill_get_result 再 malloc+memcpy 一次——每次 C get 多付整份 value 拷贝）。
    auto view = as_cpp_cask(cask)->get(key_span);
    if (!view) {
        to_c_error(view.error(), fault);
        return to_c_error_kind(view.error().kind);
    }

    auto* r = static_cast<bitcask_get_result_t*>(std::malloc(sizeof(bitcask_get_result_t)));
    if (!r || !fill_get_result_view(*view, r)) {  // S13-M2：OOM 检查
        std::free(r);
        set_oom_fault(fault);
        return BITCASK_ERR_IO;
    }
    *out = r;
    return BITCASK_OK;
    });
}

BITCASK_API bitcask_error_t bitcask_put(bitcask_t* cask,
                                          bitcask_slice_t key,
                                          bitcask_slice_t value,
                                          uint64_t tstamp,
                                          bitcask_fault_t* fault) {
    // S13-M2：extern "C" 异常隔离
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask) return BITCASK_ERR_INVALID_OPTION;
    if (!slice_valid(key) || !slice_valid(value)) return BITCASK_ERR_INVALID_OPTION;  // S25-M2

    std::span<const std::byte> key_span{static_cast<const std::byte*>(key.data), key.size};
    std::span<const std::byte> value_span{static_cast<const std::byte*>(value.data), value.size};
    auto result = as_cpp_cask(cask)->put(key_span, value_span, tstamp);
    if (!result) {
        to_c_error(result.error(), fault);
        return to_c_error_kind(result.error().kind);
    }
    return BITCASK_OK;
    });
}

// S13-D5：带 per-key TTL 的写入。
BITCASK_API bitcask_error_t bitcask_put_ex(bitcask_t* cask,
                                           bitcask_slice_t key,
                                           bitcask_slice_t value,
                                           uint64_t tstamp,
                                           uint64_t expiry_at,
                                           bitcask_fault_t* fault) {
    // S13-M2：extern "C" 异常隔离
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask) return BITCASK_ERR_INVALID_OPTION;
    if (!slice_valid(key) || !slice_valid(value)) return BITCASK_ERR_INVALID_OPTION;  // S25-M2
    std::span<const std::byte> key_span{static_cast<const std::byte*>(key.data), key.size};
    std::span<const std::byte> value_span{static_cast<const std::byte*>(value.data), value.size};
    auto result = as_cpp_cask(cask)->put(key_span, value_span, tstamp, expiry_at);
    if (!result) {
        to_c_error(result.error(), fault);
        return to_c_error_kind(result.error().kind);
    }
    return BITCASK_OK;
    });
}

BITCASK_API bitcask_error_t bitcask_delete(bitcask_t* cask,
                                             bitcask_slice_t key,
                                             uint64_t tstamp,
                                             bitcask_fault_t* fault) {
    // S13-M2：extern "C" 异常隔离
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask) return BITCASK_ERR_INVALID_OPTION;
    if (!slice_valid(key)) return BITCASK_ERR_INVALID_OPTION;  // S25-M2

    std::span<const std::byte> key_span{static_cast<const std::byte*>(key.data), key.size};
    auto result = as_cpp_cask(cask)->remove(key_span, tstamp);
    if (!result) {
        to_c_error(result.error(), fault);
        return to_c_error_kind(result.error().kind);
    }
    return BITCASK_OK;
    });
}

BITCASK_API bitcask_error_t bitcask_sync(bitcask_t* cask,
                                           bitcask_fault_t* fault) {
    // S13-M2：extern "C" 异常隔离
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask) return BITCASK_ERR_INVALID_OPTION;
    auto result = as_cpp_cask(cask)->sync();
    if (!result) {
        to_c_error(result.error(), fault);
        return to_c_error_kind(result.error().kind);
    }
    return BITCASK_OK;
    });
}

BITCASK_API bitcask_error_t bitcask_close_write_file(bitcask_t* cask,
                                                        bitcask_fault_t* fault) {
    // S13-M2：extern "C" 异常隔离
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask) return BITCASK_ERR_INVALID_OPTION;
    auto result = as_cpp_cask(cask)->close_write_file();
    if (!result) {
        to_c_error(result.error(), fault);
        return to_c_error_kind(result.error().kind);
    }
    return BITCASK_OK;
    });
}

BITCASK_API void bitcask_get_result_free(bitcask_get_result_t* result) {
    if (!result) return;
    if (result->value.data) std::free(const_cast<void*>(result->value.data));
    if (result->meta.data) std::free(const_cast<void*>(result->meta.data));
    if (result->vector) std::free(const_cast<float*>(result->vector));
    std::free(result);
}

BITCASK_API bitcask_error_t bitcask_get_doc(bitcask_t* cask,
                                            bitcask_slice_t key,
                                            bitcask_get_doc_result_t** out,
                                            bitcask_fault_t* fault) {
    return guarded(fault, [&]() -> bitcask_error_t {
        if (!cask || !out) return BITCASK_ERR_INVALID_OPTION;
        if (!slice_valid(key)) return BITCASK_ERR_INVALID_OPTION;
        *out = nullptr;

        std::span<const std::byte> key_span{
            static_cast<const std::byte*>(key.data), key.size};
        auto src = as_cpp_cask(cask)->get_doc_owned(key_span);
        if (!src) {
            to_c_error(src.error(), fault);
            return to_c_error_kind(src.error().kind);
        }

        auto copy_slice = [](std::span<const std::byte> bytes,
                             bitcask_slice_t* dst) {
            if (bytes.empty()) return true;
            auto* p = std::malloc(bytes.size());
            if (!p) return false;
            std::memcpy(p, bytes.data(), bytes.size());
            dst->data = p;
            dst->size = bytes.size();
            return true;
        };

        auto* r = static_cast<bitcask_get_doc_result_t*>(
            std::malloc(sizeof(bitcask_get_doc_result_t)));
        if (!r) {
            set_oom_fault(fault);
            return BITCASK_ERR_IO;
        }
        std::memset(r, 0, sizeof(*r));
        if (!copy_slice(src->value, &r->value) ||
            !copy_slice(src->meta, &r->meta)) {
            bitcask_get_doc_result_free(r);
            set_oom_fault(fault);
            return BITCASK_ERR_IO;
        }
        if (!src->vector.empty()) {
            auto* p = std::malloc(sizeof(float) * src->vector.size());
            if (!p) {
                bitcask_get_doc_result_free(r);
                set_oom_fault(fault);
                return BITCASK_ERR_IO;
            }
            std::memcpy(p, src->vector.data(),
                        sizeof(float) * src->vector.size());
            r->vector = static_cast<const float*>(p);
            r->vector_len = src->vector.size();
        }
        if (!src->fields.empty()) {
            r->fields_count = src->fields.size();
            r->fields = static_cast<bitcask_doc_field_result_t*>(
                std::malloc(sizeof(*r->fields) * r->fields_count));
            if (!r->fields) {
                r->fields_count = 0;
                bitcask_get_doc_result_free(r);
                set_oom_fault(fault);
                return BITCASK_ERR_IO;
            }
            for (std::size_t i = 0; i < r->fields_count; ++i) {
                r->fields[i].name = nullptr;
                std::memset(&r->fields[i].value, 0,
                            sizeof(r->fields[i].value));
            }
            for (std::size_t i = 0; i < r->fields_count; ++i) {
                const auto& f = src->fields[i];
                r->fields[i].name = static_cast<char*>(
                    std::malloc(f.name.size() + 1));
                if (!r->fields[i].name) {
                    bitcask_get_doc_result_free(r);
                    set_oom_fault(fault);
                    return BITCASK_ERR_IO;
                }
                std::memcpy(r->fields[i].name, f.name.data(), f.name.size());
                r->fields[i].name[f.name.size()] = '\0';
                if (!copy_slice(f.value, &r->fields[i].value)) {
                    bitcask_get_doc_result_free(r);
                    set_oom_fault(fault);
                    return BITCASK_ERR_IO;
                }
            }
        }
        r->tstamp = src->tstamp;
        r->ord = src->ord;
        *out = r;
        return BITCASK_OK;
    });
}

BITCASK_API void bitcask_get_doc_result_free(bitcask_get_doc_result_t* result) {
    if (!result) return;
    if (result->value.data) std::free(const_cast<void*>(result->value.data));
    if (result->meta.data) std::free(const_cast<void*>(result->meta.data));
    if (result->vector) std::free(const_cast<float*>(result->vector));
    for (std::size_t i = 0; i < result->fields_count; ++i) {
        std::free(result->fields[i].name);
        if (result->fields[i].value.data) {
            std::free(const_cast<void*>(result->fields[i].value.data));
        }
    }
    std::free(result->fields);
    std::free(result);
    return;
}

// S39：put_doc / put_doc_ex 的公共实现——两个入口只在「有没有 fields」上
// 分叉，其余（校验、span 转换、错误映射）逐字相同，故收编成一份。
// 6.7.0：包一层 extern "C++"。本文件主体在 extern "C" 内，C 链接的函数即便
// 放进匿名 namespace，GCC 仍给外部链接——这几个助手曾以裸名泄进 .so 动态表。
extern "C++" {
namespace {

// put_doc_common 与原子批 put_doc op 共用：C 文档 → DocInput。校验失败返回
// false（调用方映射 BITCASK_ERR_INVALID_OPTION）。
bool to_cpp_doc(bitcask_slice_t text,
                bitcask_slice_t meta_slice,
                const float* vector,
                size_t vector_len,
                uint64_t expiry_at,
                const bitcask_doc_field_t* fields,
                size_t fields_count,
                bitcask::DocInput& doc_input) {
    if (!slice_valid(text) || !slice_valid(meta_slice)) return false;  // S25-M2
    if (fields_count > 0 && !fields) return false;

    doc_input.text = {static_cast<const std::byte*>(text.data), text.size};
    if (meta_slice.data && meta_slice.size > 0) {
        doc_input.meta = {static_cast<const std::byte*>(meta_slice.data), meta_slice.size};
    }
    if (vector && vector_len > 0) {
        doc_input.vector = {vector, vector_len};
    }
    doc_input.expiry_at = expiry_at;  // S13-D5

    // S39：字段名要按值拷进 DocInput（C++ 侧是 std::string，intern 时才用），
    // 字段值保持零拷贝 span——借调用方存储，put_doc 返回前用完。
    doc_input.fields.reserve(fields_count);
    for (size_t i = 0; i < fields_count; ++i) {
        const auto& f = fields[i];
        if (!slice_valid(f.name) || !slice_valid(f.value)) return false;
        doc_input.fields.emplace_back(
            std::string(static_cast<const char*>(f.name.data), f.name.size),
            std::span<const std::byte>{static_cast<const std::byte*>(f.value.data),
                                       f.value.size});
    }
    return true;
}

bitcask_error_t put_doc_common(bitcask_t* cask,
                               bitcask_slice_t key,
                               bitcask_slice_t text,
                               bitcask_slice_t meta_slice,
                               const float* vector,
                               size_t vector_len,
                               uint64_t expiry_at,
                               const bitcask_doc_field_t* fields,
                               size_t fields_count,
                               uint64_t tstamp,
                               bitcask_fault_t* fault) {
    if (!cask) return BITCASK_ERR_INVALID_OPTION;
    if (!slice_valid(key)) return BITCASK_ERR_INVALID_OPTION;  // S25-M2

    std::span<const std::byte> key_span{static_cast<const std::byte*>(key.data), key.size};
    bitcask::DocInput doc_input;
    if (!to_cpp_doc(text, meta_slice, vector, vector_len, expiry_at, fields,
                    fields_count, doc_input))
        return BITCASK_ERR_INVALID_OPTION;

    auto result = as_cpp_cask(cask)->put_doc(key_span, doc_input, tstamp);
    if (!result) {
        to_c_error(result.error(), fault);
        return to_c_error_kind(result.error().kind);
    }
    return BITCASK_OK;
}

// bitcask_txn_op_ex_t[] → BatchOp[]（docs 承载 put_doc op 的 DocInput，
// 须预留 n_ops 容量——BatchOp::doc 指向其元素，扩容会悬空）。
bool to_cpp_batch_ops(const bitcask_txn_op_ex_t* ops, size_t n_ops,
                      std::vector<bitcask::Cask::BatchOp>& out,
                      std::vector<bitcask::DocInput>& docs) {
    out.reserve(n_ops);
    docs.reserve(n_ops);
    for (size_t i = 0; i < n_ops; ++i) {
        if (ops[i].op > 2 || !slice_valid(ops[i].key)) return false;
        bitcask::Cask::BatchOp op;
        op.type = static_cast<bitcask::Cask::BatchOp::Type>(ops[i].op);
        op.key = {static_cast<const std::byte*>(ops[i].key.data),
                  ops[i].key.size};
        if (op.type == bitcask::Cask::BatchOp::Type::kPut) {
            if (!slice_valid(ops[i].value)) return false;
            op.value = {static_cast<const std::byte*>(ops[i].value.data),
                        ops[i].value.size};
        } else if (op.type == bitcask::Cask::BatchOp::Type::kPutDoc) {
            const bitcask_doc_input_ex_t* d = ops[i].doc;
            if (!d) return false;
            auto& doc = docs.emplace_back();
            if (!to_cpp_doc(d->text, d->meta, d->vector, d->vector_len,
                            d->expiry_at, d->fields, d->fields_count, doc))
                return false;
            op.doc = &doc;
        }
        out.push_back(op);
    }
    return true;
}

// S46：bitcask_cond_op_t[] → BatchOp[]。op / doc 部分复用 to_cpp_batch_ops
// 的口径（逐条转成 bitcask_txn_op_ex_t 再走它），只多 check 与条件两项。
bool to_cpp_cond_ops(const bitcask_cond_op_t* ops, size_t n_ops,
                     std::vector<bitcask::Cask::BatchOp>& out,
                     std::vector<bitcask::DocInput>& docs) {
    out.reserve(n_ops);
    docs.reserve(n_ops);
    for (size_t i = 0; i < n_ops; ++i) {
        if (ops[i].op > 3 || ops[i].expect > 2) return false;
        bitcask::Cask::BatchOp op;
        if (ops[i].op == 3) {
            if (!slice_valid(ops[i].key)) return false;
            op.type = bitcask::Cask::BatchOp::Type::kCheck;
            op.key = {static_cast<const std::byte*>(ops[i].key.data),
                      ops[i].key.size};
        } else {
            const bitcask_txn_op_ex_t ex{ops[i].op, ops[i].key, ops[i].value,
                                         ops[i].doc};
            std::vector<bitcask::Cask::BatchOp> one;
            // docs 已预留 n_ops 容量：emplace_back 不扩容，指针不悬空。
            if (!to_cpp_batch_ops(&ex, 1, one, docs)) return false;
            op = one.front();
        }
        op.expect = static_cast<bitcask::Cask::BatchOp::Expect>(ops[i].expect);
        op.expect_ord = ops[i].expect_ord;
        out.push_back(op);
    }
    return true;
}

// S46：outcome → C 出参。
void fill_cond_outputs(const bitcask::Cask::BatchOutcome& oc, size_t n_ops,
                       bool ok, uint64_t* out_ords, size_t* out_failed_op) {
    if (out_failed_op) {
        *out_failed_op = oc.failed_op == bitcask::Cask::BatchOutcome::kNoFailedOp
                             ? SIZE_MAX
                             : oc.failed_op;
    }
    if (out_ords) {
        for (size_t i = 0; i < n_ops; ++i) {
            out_ords[i] = ok && i < oc.ords.size() ? oc.ords[i] : 0;
        }
    }
}

}  // namespace
}  // extern "C++"

BITCASK_API bitcask_error_t bitcask_put_doc(bitcask_t* cask,
                                              bitcask_slice_t key,
                                              const bitcask_doc_input_t* doc,
                                              uint64_t tstamp,
                                              bitcask_fault_t* fault) {
    // S13-M2：extern "C" 异常隔离
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!doc) return BITCASK_ERR_INVALID_OPTION;
    return put_doc_common(cask, key, doc->text, doc->meta, doc->vector,
                          doc->vector_len, doc->expiry_at,
                          /*fields*/ nullptr, /*fields_count*/ 0, tstamp, fault);
    });
}

// S39：多字段写入。fields_count==0 时与 bitcask_put_doc 完全同义。
BITCASK_API bitcask_error_t bitcask_put_doc_ex(bitcask_t* cask,
                                              bitcask_slice_t key,
                                              const bitcask_doc_input_ex_t* doc,
                                              uint64_t tstamp,
                                              bitcask_fault_t* fault) {
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!doc) return BITCASK_ERR_INVALID_OPTION;
    return put_doc_common(cask, key, doc->text, doc->meta, doc->vector,
                          doc->vector_len, doc->expiry_at,
                          doc->fields, doc->fields_count, tstamp, fault);
    });
}

BITCASK_API void bitcask_search_result_batch_free(bitcask_search_result_t** results,
                                                  size_t n) {
    if (!results) return;
    for (size_t i = 0; i < n; ++i) bitcask_search_result_free(results[i]);
    std::free(results);
}

// S13-D1：批量写。
BITCASK_API bitcask_error_t bitcask_put_batch(bitcask_t* cask,
                                              const bitcask_kv_pair_t* items,
                                              size_t n,
                                              uint64_t tstamp,
                                              bitcask_fault_t* fault) {
    // S13-M2：extern "C" 异常隔离
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask) return BITCASK_ERR_INVALID_OPTION;
    if (n == 0) return BITCASK_OK;
    if (!items) return BITCASK_ERR_INVALID_OPTION;

    std::vector<bitcask::Cask::BatchItem> batch;
    batch.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        if (!slice_valid(items[i].key) || !slice_valid(items[i].value))  // S25-M2
            return BITCASK_ERR_INVALID_OPTION;
        batch.push_back(bitcask::Cask::BatchItem{
            {static_cast<const std::byte*>(items[i].key.data),
             items[i].key.size},
            {static_cast<const std::byte*>(items[i].value.data),
             items[i].value.size}});
    }
    auto result = as_cpp_cask(cask)->put_batch(batch, tstamp);
    if (!result) {
        to_c_error(result.error(), fault);
        return to_c_error_kind(result.error().kind);
    }
    return BITCASK_OK;
    });
}

// --- S35：引擎原子批直通 ---------------------------------------------------

BITCASK_API bitcask_error_t bitcask_put_batch_atomic(bitcask_t* cask,
                                                     const bitcask_txn_op_t* ops,
                                                     size_t n_ops,
                                                     bitcask_fault_t* fault) {
    // S13-M2：extern "C" 异常隔离
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask) return BITCASK_ERR_INVALID_OPTION;
    if (n_ops == 0) return BITCASK_OK;
    if (!ops) return BITCASK_ERR_INVALID_OPTION;

    std::vector<bitcask::Cask::BatchOp> cpp_ops;
    cpp_ops.reserve(n_ops);
    for (size_t i = 0; i < n_ops; ++i) {
        if (ops[i].op > 1 || !slice_valid(ops[i].key))
            return BITCASK_ERR_INVALID_OPTION;
        bitcask::Cask::BatchOp op;
        op.type = static_cast<bitcask::Cask::BatchOp::Type>(ops[i].op);
        op.key = {static_cast<const std::byte*>(ops[i].key.data),
                  ops[i].key.size};
        if (op.type == bitcask::Cask::BatchOp::Type::kPut) {
            if (!slice_valid(ops[i].value)) return BITCASK_ERR_INVALID_OPTION;
            op.value = {static_cast<const std::byte*>(ops[i].value.data),
                        ops[i].value.size};
        }
        cpp_ops.push_back(op);
    }
    auto result = as_cpp_cask(cask)->put_batch_atomic(cpp_ops);
    if (!result) {
        to_c_error(result.error(), fault);
        return to_c_error_kind(result.error().kind);
    }
    return BITCASK_OK;
    });
}

// 下游反馈 2026-10-06：带文档的原子批（op = 2 → BatchOp::kPutDoc）。
BITCASK_API bitcask_error_t bitcask_put_batch_atomic_ex(bitcask_t* cask,
                                                        const bitcask_txn_op_ex_t* ops,
                                                        size_t n_ops,
                                                        bitcask_fault_t* fault) {
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask) return BITCASK_ERR_INVALID_OPTION;
    if (n_ops == 0) return BITCASK_OK;
    if (!ops) return BITCASK_ERR_INVALID_OPTION;

    std::vector<bitcask::Cask::BatchOp> cpp_ops;
    std::vector<bitcask::DocInput> docs;
    if (!to_cpp_batch_ops(ops, n_ops, cpp_ops, docs))
        return BITCASK_ERR_INVALID_OPTION;
    auto result = as_cpp_cask(cask)->put_batch_atomic(cpp_ops);
    if (!result) {
        to_c_error(result.error(), fault);
        return to_c_error_kind(result.error().kind);
    }
    return BITCASK_OK;
    });
}

// --- S34：多键事务（TxnCask 无状态，每调用栈上构造）-----------------------

BITCASK_API bitcask_error_t bitcask_txn_commit(bitcask_t* cask,
                                               const bitcask_txn_op_t* ops,
                                               size_t n_ops,
                                               int sync_on_commit,
                                               bitcask_fault_t* fault) {
    // S13-M2：extern "C" 异常隔离
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask || !ops || n_ops == 0) return BITCASK_ERR_INVALID_OPTION;

    std::vector<bitcask::TxnOp> cpp_ops;
    cpp_ops.reserve(n_ops);
    for (size_t i = 0; i < n_ops; ++i) {
        if (ops[i].op > 1 || !slice_valid(ops[i].key))
            return BITCASK_ERR_INVALID_OPTION;
        bitcask::TxnOp op;
        op.type = static_cast<bitcask::TxnOp::Type>(ops[i].op);
        op.key = {static_cast<const std::byte*>(ops[i].key.data),
                  ops[i].key.size};
        if (op.type == bitcask::TxnOp::Type::kPut) {
            if (!slice_valid(ops[i].value)) return BITCASK_ERR_INVALID_OPTION;
            op.value = {static_cast<const std::byte*>(ops[i].value.data),
                        ops[i].value.size};
        }
        cpp_ops.push_back(op);
    }
    bitcask::TxnCask txn(as_cpp_cask(cask),
                         sync_on_commit ? bitcask::TxnSyncPolicy::kSyncOnCommit
                                        : bitcask::TxnSyncPolicy::kNone);
    auto result = txn.commit(cpp_ops);
    if (!result) {
        to_c_error(result.error(), fault);
        return to_c_error_kind(result.error().kind);
    }
    return BITCASK_OK;
    });
}

BITCASK_API bitcask_error_t bitcask_txn_commit_ex(bitcask_t* cask,
                                                  const bitcask_txn_op_ex_t* ops,
                                                  size_t n_ops,
                                                  int sync_on_commit,
                                                  bitcask_fault_t* fault) {
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask || !ops || n_ops == 0) return BITCASK_ERR_INVALID_OPTION;

    std::vector<bitcask::Cask::BatchOp> batch;
    std::vector<bitcask::DocInput> docs;
    if (!to_cpp_batch_ops(ops, n_ops, batch, docs))
        return BITCASK_ERR_INVALID_OPTION;
    std::vector<bitcask::TxnOp> cpp_ops;
    cpp_ops.reserve(n_ops);
    for (const auto& b : batch) {
        bitcask::TxnOp op;
        op.type = static_cast<bitcask::TxnOp::Type>(b.type);
        op.key = b.key;
        op.value = b.value;
        op.doc = b.doc;
        cpp_ops.push_back(op);
    }
    bitcask::TxnCask txn(as_cpp_cask(cask),
                         sync_on_commit ? bitcask::TxnSyncPolicy::kSyncOnCommit
                                        : bitcask::TxnSyncPolicy::kNone);
    auto result = txn.commit(cpp_ops);
    if (!result) {
        to_c_error(result.error(), fault);
        return to_c_error_kind(result.error().kind);
    }
    return BITCASK_OK;
    });
}

BITCASK_API bitcask_error_t bitcask_put_batch_atomic_cond(bitcask_t* cask,
                                                          const bitcask_cond_op_t* ops,
                                                          size_t n_ops,
                                                          uint64_t* out_ords,
                                                          size_t* out_failed_op,
                                                          bitcask_fault_t* fault) {
    return guarded(fault, [&]() -> bitcask_error_t {
    if (out_failed_op) *out_failed_op = SIZE_MAX;
    if (!cask) return BITCASK_ERR_INVALID_OPTION;
    if (n_ops == 0) return BITCASK_OK;
    if (!ops) return BITCASK_ERR_INVALID_OPTION;

    std::vector<bitcask::Cask::BatchOp> cpp_ops;
    std::vector<bitcask::DocInput> docs;
    if (!to_cpp_cond_ops(ops, n_ops, cpp_ops, docs))
        return BITCASK_ERR_INVALID_OPTION;
    bitcask::Cask::BatchOutcome oc;
    auto result = as_cpp_cask(cask)->put_batch_atomic(cpp_ops, 0, &oc);
    fill_cond_outputs(oc, n_ops, result.has_value(), out_ords, out_failed_op);
    if (!result) {
        to_c_error(result.error(), fault);
        return to_c_error_kind(result.error().kind);
    }
    return BITCASK_OK;
    });
}

BITCASK_API bitcask_error_t bitcask_txn_commit_cond(bitcask_t* cask,
                                                    const bitcask_cond_op_t* ops,
                                                    size_t n_ops,
                                                    int sync_on_commit,
                                                    uint64_t* out_ords,
                                                    size_t* out_failed_op,
                                                    bitcask_fault_t* fault) {
    return guarded(fault, [&]() -> bitcask_error_t {
    if (out_failed_op) *out_failed_op = SIZE_MAX;
    if (!cask || !ops || n_ops == 0) return BITCASK_ERR_INVALID_OPTION;

    std::vector<bitcask::Cask::BatchOp> batch;
    std::vector<bitcask::DocInput> docs;
    if (!to_cpp_cond_ops(ops, n_ops, batch, docs))
        return BITCASK_ERR_INVALID_OPTION;
    std::vector<bitcask::TxnOp> cpp_ops;
    cpp_ops.reserve(n_ops);
    for (const auto& b : batch) {
        bitcask::TxnOp op;
        op.type = static_cast<bitcask::TxnOp::Type>(b.type);
        op.key = b.key;
        op.value = b.value;
        op.doc = b.doc;
        op.expect = b.expect;
        op.expect_ord = b.expect_ord;
        cpp_ops.push_back(op);
    }
    bitcask::TxnCask txn(as_cpp_cask(cask),
                         sync_on_commit ? bitcask::TxnSyncPolicy::kSyncOnCommit
                                        : bitcask::TxnSyncPolicy::kNone);
    bitcask::Cask::BatchOutcome oc;
    auto result = txn.commit(cpp_ops, &oc);
    fill_cond_outputs(oc, n_ops, result.has_value(), out_ords, out_failed_op);
    if (!result) {
        to_c_error(result.error(), fault);
        return to_c_error_kind(result.error().kind);
    }
    return BITCASK_OK;
    });
}

BITCASK_API bitcask_error_t bitcask_txn_recover(bitcask_t* cask,
                                                size_t* out_replayed,
                                                bitcask_fault_t* fault) {
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask) return BITCASK_ERR_INVALID_OPTION;
    bitcask::TxnCask txn(as_cpp_cask(cask));
    auto result = txn.recover();
    if (!result) {
        to_c_error(result.error(), fault);
        return to_c_error_kind(result.error().kind);
    }
    if (out_replayed) *out_replayed = *result;
    return BITCASK_OK;
    });
}

BITCASK_API bitcask_error_t bitcask_txn_pending_count(bitcask_t* cask,
                                                      size_t* out_count,
                                                      bitcask_fault_t* fault) {
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask || !out_count) return BITCASK_ERR_INVALID_OPTION;
    bitcask::TxnCask txn(as_cpp_cask(cask));
    auto result = txn.pending_txns();
    if (!result) {
        to_c_error(result.error(), fault);
        return to_c_error_kind(result.error().kind);
    }
    *out_count = result->size();
    return BITCASK_OK;
    });
}

// 同义词词典已改为 open 时配置（bitcask_options_t::synonym_file_path）；
// 运行期 bitcask_set_synonym_map 已移除。

BITCASK_API void bitcask_search_result_free(bitcask_search_result_t* result) {
    if (!result) return;
    for (std::size_t i = 0; i < result->count; ++i) {
        std::free(result->hits[i].key);
    }
    std::free(result->hits);
    std::free(result);
}

// S39：高亮结果释放。逐 hit 放 key + 片段文本 + 片段数组（物化侧
// internal.h::to_search_result_ex 的镜像；OOM 回滚也走同一个 free_hit_ex_range）。
BITCASK_API void bitcask_search_result_ex_free(bitcask_search_result_ex_t* result) {
    if (!result) return;
    free_hit_ex_range(result->hits, result->count);
    std::free(result->hits);
    std::free(result);
}

// 反馈 2026-10-06：全参版是实现主体；带前缀版 = want_meta 0 + 无 filter，
// 无前缀版再加空切片（见头文件契约）。
BITCASK_API bitcask_error_t bitcask_iter_start_ex(
    bitcask_t* cask, int maxage, int maxputs, int see_tombstones,
    bitcask_slice_t key_prefix, int want_meta,
    const bitcask_meta_filter_t* filter, bitcask_iter_t** out,
    bitcask_fault_t* fault) {
    // S13-M2：extern "C" 异常隔离
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask || !out) return BITCASK_ERR_INVALID_OPTION;
    if (!slice_valid(key_prefix)) return BITCASK_ERR_INVALID_OPTION;  // S25-M2
    *out = nullptr;

    // S9-P1-a：同 open——构造期 unique_ptr 持有，release 转交裸句柄给调用方。
    auto wrapper = std::make_unique<bitcask_iter_impl_t>();
    if (filter) {
        auto pf = parse_meta_filter(filter);
        if (!pf.ok) return BITCASK_ERR_INVALID_OPTION;
        wrapper->filter =
            std::make_unique<bitcask::meta::MetaFilter>(std::move(pf.storage));
    }
    auto iter = as_cpp_cask(cask)->make_iter();
    iter->set_want_meta(want_meta != 0);
    iter->set_filter(wrapper->filter.get());
    auto start_result = iter->start(maxage, maxputs, 0, see_tombstones != 0,
                                    to_span(key_prefix));
    if (!start_result) {
        if (start_result.error().kind == bitcask::CaskError::kInvalidOption) {
            return BITCASK_ERR_INVALID_OPTION;
        }
        to_c_error(start_result.error(), fault);
        return to_c_error_kind(start_result.error().kind);
    }
    wrapper->iter = std::move(iter);
    *out = reinterpret_cast<bitcask_iter_t*>(wrapper.release());
    return BITCASK_OK;
    });
}

BITCASK_API bitcask_error_t bitcask_iter_start_prefix(
    bitcask_t* cask, int maxage, int maxputs, int see_tombstones,
    bitcask_slice_t key_prefix, bitcask_iter_t** out,
    bitcask_fault_t* fault) {
    return bitcask_iter_start_ex(cask, maxage, maxputs, see_tombstones,
                                 key_prefix, /*want_meta=*/0, /*filter=*/nullptr,
                                 out, fault);
}

BITCASK_API bitcask_error_t bitcask_iter_start(bitcask_t* cask,
                                                  int maxage,
                                                  int maxputs,
                                                  int see_tombstones,
                                                  bitcask_iter_t** out,
                                                  bitcask_fault_t* fault) {
    bitcask_slice_t none = {NULL, 0};
    return bitcask_iter_start_prefix(cask, maxage, maxputs, see_tombstones,
                                     none, out, fault);
}

BITCASK_API int bitcask_iter_next(bitcask_iter_t* iter,
                                    bitcask_iter_entry_t* entry,
                                    bitcask_fault_t* fault) {
    // S13-M2：extern "C" 异常隔离
    try {
    if (!iter || !entry) return -1;

    auto result = as_cpp_iter(iter)->next();
    if (!result) {
        to_c_error(result.error(), fault);
        return -1;
    }
    if (!*result) {
        return 0;
    }

    if (!fill_iter_entry(**result, entry)) {  // S13-M2：OOM 检查
        set_oom_fault(fault);
        return -1;
    }
    return 1;
    } catch (...) {
        (void)fault_from_exception(fault);
        return -1;
    }
}

BITCASK_API int bitcask_iter_next_batch(bitcask_iter_t* iter,
                                          bitcask_iter_entry_t* entries,
                                          size_t max_n,
                                          bitcask_fault_t* fault) {
    // S13-M2：extern "C" 异常隔离
    try {
    if (!iter || !entries || max_n == 0) return -1;

    std::size_t count = 0;
    while (count < max_n) {
        auto result = as_cpp_iter(iter)->next();
        if (!result) {
            // S13-M1：中途失败时已填充的 entries[0..count-1] 持有 malloc
            // 缓冲，而契约只返回 -1、caller 无从得知已填充多少条——必须在
            // 此处释放，否则必然泄漏。
            for (std::size_t i = 0; i < count; ++i) {
                bitcask_iter_entry_free(&entries[i]);
            }
            to_c_error(result.error(), fault);
            return -1;
        }
        if (!*result) {
            break;
        }
        if (!fill_iter_entry(**result, &entries[count])) {  // S13-M2：OOM
            for (std::size_t i = 0; i < count; ++i) {
                bitcask_iter_entry_free(&entries[i]);
            }
            set_oom_fault(fault);
            return -1;
        }
        ++count;
    }
    return static_cast<int>(count);
    } catch (...) {
        (void)fault_from_exception(fault);
        return -1;
    }
}

BITCASK_API void bitcask_iter_release(bitcask_iter_t* iter) {
    // S13-M2：extern "C" 异常隔离（无可报告通道，吞掉）
    try {
    if (!iter) return;
    // adopt 回 unique_ptr：release() 后作用域结束自动 delete（与创建处 release 对称）。
    std::unique_ptr<bitcask_iter_impl_t> owned(reinterpret_cast<bitcask_iter_impl_t*>(iter));
    owned->iter->release();
    } catch (...) {
    }
}

BITCASK_API void bitcask_iter_entry_free(bitcask_iter_entry_t* entry) {
    if (!entry) return;
    if (entry->key.data) std::free(const_cast<void*>(entry->key.data));
    if (entry->value.data) std::free(const_cast<void*>(entry->value.data));
    entry->key.data = nullptr;
    entry->key.size = 0;
    entry->value.data = nullptr;
    entry->value.size = 0;
}

/* S75：免分配批视图。契约见头文件——切片借迭代器存储，下一次推进即失效；
 * 错误即整批作废，没有任何东西需要调用方释放。 */
BITCASK_API int bitcask_iter_next_batch_view(bitcask_iter_t* iter,
                                             bitcask_iter_entry_view_t* entries,
                                             size_t max_n,
                                             bitcask_fault_t* fault) {
    // S13-M2：extern "C" 异常隔离
    try {
    if (!iter || !entries || max_n == 0) return -1;

    auto batch = as_cpp_iter(iter)->next_batch_view(max_n);
    if (!batch) {
        to_c_error(batch.error(), fault);
        return -1;
    }
    // 借用：空 span 交 {NULL, 0}，与 *_ex 对空 meta / 空值的表示一致。
    const auto to_slice = [](std::span<const std::byte> s) {
        return bitcask_slice_t{s.empty() ? nullptr : s.data(), s.size()};
    };
    std::size_t count = 0;
    for (const auto& e : *batch) {
        bitcask_iter_entry_view_t& out = entries[count++];
        out.key = to_slice(e.key);
        out.value = to_slice(e.value);
        out.meta = to_slice(e.meta);
        out.tstamp = e.tstamp;
        out.file_id = e.file_id;
        out.offset = e.offset;
        out.total_sz = e.total_sz;
        out.is_tombstone = e.is_tombstone ? 1 : 0;
        out.ord = e.ord;
    }
    return static_cast<int>(count);
    } catch (...) {
        (void)fault_from_exception(fault);
        return -1;
    }
}

/* ---------------------------------------------------------------------------
 *  S33-6：有序 range 迭代（OKI）
 * ------------------------------------------------------------------------- */

BITCASK_API void bitcask_range_options_init(bitcask_range_options_t* opts) {
    if (!opts) return;
    opts->lo.data = NULL;
    opts->lo.size = 0;
    opts->hi.data = NULL;
    opts->hi.size = 0;
    opts->prefetch = 0;
    opts->prefetch_threads = 0;
}

BITCASK_API bitcask_error_t bitcask_range_iter_start_ex(
    bitcask_t* cask, const bitcask_range_options_t* opts, int want_meta,
    const bitcask_meta_filter_t* filter, bitcask_range_iter_t** out,
    bitcask_fault_t* fault) {
    // S13-M2：extern "C" 异常隔离
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask || !out) return BITCASK_ERR_INVALID_OPTION;
    *out = nullptr;

    // 同 iter_start：构造期 unique_ptr 持有，release 转交裸句柄给调用方。
    auto wrapper = std::make_unique<bitcask_range_iter_impl_t>();
    bitcask::RangeOptions ro;
    if (opts) {
        if (!slice_valid(opts->lo) || !slice_valid(opts->hi)) {  // S25-M2
            return BITCASK_ERR_INVALID_OPTION;
        }
        ro.lo = to_span(opts->lo);
        ro.hi = to_span(opts->hi);
        ro.prefetch = opts->prefetch;
        ro.prefetch_threads = opts->prefetch_threads;
    }
    if (filter) {
        auto pf = parse_meta_filter(filter);
        if (!pf.ok) return BITCASK_ERR_INVALID_OPTION;
        wrapper->filter =
            std::make_unique<bitcask::meta::MetaFilter>(std::move(pf.storage));
    }
    ro.want_meta = want_meta != 0;
    ro.filter = wrapper->filter.get();
    auto iter = as_cpp_cask(cask)->make_range_iter(ro);
    if (!iter) {
        to_c_error(iter.error(), fault);
        return to_c_error_kind(iter.error().kind);
    }

    wrapper->iter = std::move(*iter);
    *out = reinterpret_cast<bitcask_range_iter_t*>(wrapper.release());
    return BITCASK_OK;
    });
}

BITCASK_API bitcask_error_t bitcask_range_iter_start(
    bitcask_t* cask, const bitcask_range_options_t* opts,
    bitcask_range_iter_t** out, bitcask_fault_t* fault) {
    return bitcask_range_iter_start_ex(cask, opts, /*want_meta=*/0,
                                       /*filter=*/nullptr, out, fault);
}

BITCASK_API int bitcask_range_iter_next(bitcask_range_iter_t* iter,
                                        bitcask_range_entry_t* entry,
                                        bitcask_fault_t* fault) {
    // S13-M2：extern "C" 异常隔离
    try {
    if (!iter || !entry) return -1;

    auto result = as_cpp_range_iter(iter)->next();
    if (!result) {
        to_c_error(result.error(), fault);
        return -1;
    }
    if (!*result) return 0;

    if (!fill_range_entry(*std::move(*result), entry)) {  // S13-M2：OOM
        set_oom_fault(fault);
        return -1;
    }
    return 1;
    } catch (...) {
        (void)fault_from_exception(fault);
        return -1;
    }
}

BITCASK_API int bitcask_range_iter_next_batch(bitcask_range_iter_t* iter,
                                              bitcask_range_entry_t* entries,
                                              size_t max_n,
                                              bitcask_fault_t* fault) {
    // S13-M2：extern "C" 异常隔离
    try {
    if (!iter || !entries || max_n == 0) return -1;

    std::size_t count = 0;
    while (count < max_n) {
        auto result = as_cpp_range_iter(iter)->next();
        if (!result) {
            // S13-M1：中途失败必须释放已填充条目——契约只返回 -1，
            // caller 无从得知已填多少条。
            for (std::size_t i = 0; i < count; ++i) {
                bitcask_range_entry_free(&entries[i]);
            }
            to_c_error(result.error(), fault);
            return -1;
        }
        if (!*result) break;
        if (!fill_range_entry(*std::move(*result), &entries[count])) {
            for (std::size_t i = 0; i < count; ++i) {
                bitcask_range_entry_free(&entries[i]);
            }
            set_oom_fault(fault);
            return -1;
        }
        ++count;
    }
    return static_cast<int>(count);
    } catch (...) {
        (void)fault_from_exception(fault);
        return -1;
    }
}

BITCASK_API void bitcask_range_iter_release(bitcask_range_iter_t* iter) {
    // S13-M2：extern "C" 异常隔离（无可报告通道，吞掉）
    try {
    if (!iter) return;
    // adopt 回 unique_ptr：作用域结束自动 delete（与创建处 release 对称）。
    std::unique_ptr<bitcask_range_iter_impl_t> owned(
        reinterpret_cast<bitcask_range_iter_impl_t*>(iter));
    } catch (...) {
    }
}

BITCASK_API void bitcask_range_entry_free(bitcask_range_entry_t* entry) {
    if (!entry) return;
    if (entry->key.data) std::free(const_cast<void*>(entry->key.data));
    if (entry->value.data) std::free(const_cast<void*>(entry->value.data));
    entry->key.data = nullptr;
    entry->key.size = 0;
    entry->value.data = nullptr;
    entry->value.size = 0;
}

/* ---------------------------------------------------------------------------
 *  反馈 2026-10-06：带 meta 的条目（*_next_ex / *_next_batch_ex）
 * ------------------------------------------------------------------------- */

// 本文件主体在 extern "C" 内；重载与模板须回到 C++ 链接。
extern "C++" {
namespace {

// 填一条 ex 条目：base 走既有 fill_*_entry，meta 另填；OOM 时释放半成品。
bool fill_ex(bitcask::CaskIter::Entry& e, bitcask_iter_entry_ex_t* out) {
    if (!fill_meta_slice(e.meta, &out->meta)) return false;
    if (!fill_iter_entry(e, &out->base)) {
        std::free(const_cast<void*>(out->meta.data));
        out->meta = {nullptr, 0};
        return false;
    }
    return true;
}

bool fill_ex(bitcask::CaskRangeIter::Entry& e, bitcask_range_entry_ex_t* out) {
    if (!fill_meta_slice(e.meta, &out->meta)) return false;
    if (!fill_range_entry(std::move(e), &out->base)) {
        std::free(const_cast<void*>(out->meta.data));
        out->meta = {nullptr, 0};
        return false;
    }
    return true;
}

// next_ex / next_batch_ex 的公共骨架（iter 与 range 共用）。错误契约同
// 非 ex 版：-1 时已填条目由本函数释放（S13-M1）。
template <class CppIter, class EntryEx, class FreeFn>
int next_batch_ex_impl(CppIter* it, EntryEx* entries, std::size_t max_n,
                       FreeFn free_fn, bitcask_fault_t* fault) {
    std::size_t count = 0;
    while (count < max_n) {
        auto result = it->next();
        if (!result) {
            for (std::size_t i = 0; i < count; ++i) free_fn(&entries[i]);
            to_c_error(result.error(), fault);
            return -1;
        }
        if (!*result) break;
        if (!fill_ex(**result, &entries[count])) {
            for (std::size_t i = 0; i < count; ++i) free_fn(&entries[i]);
            set_oom_fault(fault);
            return -1;
        }
        ++count;
    }
    return static_cast<int>(count);
}

}  // namespace
}  // extern "C++"

BITCASK_API int bitcask_iter_next_ex(bitcask_iter_t* iter,
                                     bitcask_iter_entry_ex_t* entry,
                                     bitcask_fault_t* fault) {
    try {
    if (!iter || !entry) return -1;
    return next_batch_ex_impl(as_cpp_iter(iter), entry, 1,
                              bitcask_iter_entry_ex_free, fault);
    } catch (...) {
        (void)fault_from_exception(fault);
        return -1;
    }
}

BITCASK_API int bitcask_iter_next_batch_ex(bitcask_iter_t* iter,
                                           bitcask_iter_entry_ex_t* entries,
                                           size_t max_n,
                                           bitcask_fault_t* fault) {
    try {
    if (!iter || !entries || max_n == 0) return -1;
    return next_batch_ex_impl(as_cpp_iter(iter), entries, max_n,
                              bitcask_iter_entry_ex_free, fault);
    } catch (...) {
        (void)fault_from_exception(fault);
        return -1;
    }
}

BITCASK_API void bitcask_iter_entry_ex_free(bitcask_iter_entry_ex_t* entry) {
    if (!entry) return;
    bitcask_iter_entry_free(&entry->base);
    if (entry->meta.data) std::free(const_cast<void*>(entry->meta.data));
    entry->meta.data = nullptr;
    entry->meta.size = 0;
}

BITCASK_API int bitcask_range_iter_next_ex(bitcask_range_iter_t* iter,
                                           bitcask_range_entry_ex_t* entry,
                                           bitcask_fault_t* fault) {
    try {
    if (!iter || !entry) return -1;
    return next_batch_ex_impl(as_cpp_range_iter(iter), entry, 1,
                              bitcask_range_entry_ex_free, fault);
    } catch (...) {
        (void)fault_from_exception(fault);
        return -1;
    }
}

BITCASK_API int bitcask_range_iter_next_batch_ex(bitcask_range_iter_t* iter,
                                                 bitcask_range_entry_ex_t* entries,
                                                 size_t max_n,
                                                 bitcask_fault_t* fault) {
    try {
    if (!iter || !entries || max_n == 0) return -1;
    return next_batch_ex_impl(as_cpp_range_iter(iter), entries, max_n,
                              bitcask_range_entry_ex_free, fault);
    } catch (...) {
        (void)fault_from_exception(fault);
        return -1;
    }
}

BITCASK_API void bitcask_range_entry_ex_free(bitcask_range_entry_ex_t* entry) {
    if (!entry) return;
    bitcask_range_entry_free(&entry->base);
    if (entry->meta.data) std::free(const_cast<void*>(entry->meta.data));
    entry->meta.data = nullptr;
    entry->meta.size = 0;
}

BITCASK_API int bitcask_range_iter_next_batch_view(bitcask_range_iter_t* iter,
                                                   bitcask_range_entry_view_t* entries,
                                                   size_t max_n,
                                                   bitcask_fault_t* fault) {
    // S13-M2：extern "C" 异常隔离
    try {
    if (!iter || !entries || max_n == 0) return -1;

    auto batch = as_cpp_range_iter(iter)->next_batch_view(max_n);
    if (!batch) {
        to_c_error(batch.error(), fault);
        return -1;
    }
    // 借用：空 span 交 {NULL, 0}，与 *_ex 对空 meta / 空值的表示一致。
    const auto to_slice = [](std::span<const std::byte> s) {
        return bitcask_slice_t{s.empty() ? nullptr : s.data(), s.size()};
    };
    std::size_t count = 0;
    for (const auto& e : *batch) {
        bitcask_range_entry_view_t& out = entries[count++];
        out.key = to_slice(e.key);
        out.value = to_slice(e.value);
        out.meta = to_slice(e.meta);
        out.tstamp = e.tstamp;
        out.ord = e.ord;
    }
    return static_cast<int>(count);
    } catch (...) {
        (void)fault_from_exception(fault);
        return -1;
    }
}

BITCASK_API bitcask_error_t bitcask_parallel_scan_prefix(
    bitcask_t* cask, size_t n_threads, bitcask_slice_t key_prefix,
    bitcask_scan_fn fn, void* ctx, size_t* out_count,
    bitcask_fault_t* fault) {
    // S13-M2：extern "C" 异常隔离
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask || !fn) return BITCASK_ERR_INVALID_OPTION;
    if (!slice_valid(key_prefix)) return BITCASK_ERR_INVALID_OPTION;  // S25-M2
    if (out_count) *out_count = 0;

    // fn+ctx 按值捕获（函数指针 + void*，平凡可拷、多线程读安全）；wrapper 无共享
    // 可变态。回调本身的线程安全由 C 消费方负责（见头文件契约）。key/value 是零拷贝
    // view，仅在本次回调内有效。
    auto result = as_cpp_cask(cask)->parallel_scan(
        n_threads,
        [fn, ctx](std::span<const std::byte> key,
                  const bitcask::GetResultView& view) {
            bitcask_slice_t k{key.data(), key.size()};
            bitcask_slice_t v{view.value.data(), view.value.size()};
            fn(ctx, k, v);
        },
        to_span(key_prefix));
    if (!result) {
        to_c_error(result.error(), fault);
        return to_c_error_kind(result.error().kind);
    }
    if (out_count) *out_count = *result;
    return BITCASK_OK;
    });
}

BITCASK_API bitcask_error_t bitcask_parallel_scan(bitcask_t* cask,
                                                  size_t n_threads,
                                                  bitcask_scan_fn fn,
                                                  void* ctx,
                                                  size_t* out_count,
                                                  bitcask_fault_t* fault) {
    bitcask_slice_t none = {NULL, 0};
    return bitcask_parallel_scan_prefix(cask, n_threads, none, fn, ctx,
                                        out_count, fault);
}

BITCASK_API bitcask_error_t bitcask_status(bitcask_t* cask,
                                             bitcask_status_t* out,
                                             bitcask_fault_t* fault) {
    // S13-M2：extern "C" 异常隔离
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask || !out) return BITCASK_ERR_INVALID_OPTION;

    bitcask::StatusInfo info = as_cpp_cask(cask)->status();
    out->key_count = info.key_count;
    out->key_bytes = info.key_bytes;
    out->epoch = info.epoch;
    out->index_errors = info.index_errors;
    return BITCASK_OK;
    });
}

// S13-D8：扩展观测（additive）。
BITCASK_API bitcask_error_t bitcask_status_ex(bitcask_t* cask,
                                              bitcask_status_ex_t* out,
                                              bitcask_fault_t* fault) {
    // S13-M2：extern "C" 异常隔离
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask || !out) return BITCASK_ERR_INVALID_OPTION;

    bitcask::StatusInfo info = as_cpp_cask(cask)->status();
    out->key_count = info.key_count;
    out->key_bytes = info.key_bytes;
    out->epoch = info.epoch;
    out->index_errors = info.index_errors;
    out->hnsw_nodes = info.hnsw_nodes;
    out->search_cache_entries = info.search_cache_entries;
    out->read_handles = info.read_handles;
    return BITCASK_OK;
    });
}

BITCASK_API bitcask_error_t bitcask_needs_merge(bitcask_t* cask,
                                                  bitcask_needs_merge_t* out,
                                                  bitcask_fault_t* fault) {
    // S13-M2：extern "C" 异常隔离
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask || !out) return BITCASK_ERR_INVALID_OPTION;

    bitcask::Cask::NeedsMerge result = as_cpp_cask(cask)->needs_merge();
    out->needs = result.needs ? 1 : 0;
    out->files_count = result.files.size();
    if (result.files.empty()) {
        out->files = nullptr;
    } else {
        out->files = static_cast<char**>(std::malloc(sizeof(char*) * result.files.size()));
        if (!out->files) {  // S13-M2：OOM 检查
            out->files_count = 0;
            set_oom_fault(fault);
            return BITCASK_ERR_IO;
        }
        for (std::size_t i = 0; i < result.files.size(); ++i) {
            out->files[i] = strdup(result.files[i].c_str());
            if (!out->files[i]) {
                for (std::size_t j = 0; j < i; ++j) std::free(out->files[j]);
                std::free(out->files);
                out->files = nullptr;
                out->files_count = 0;
                set_oom_fault(fault);
                return BITCASK_ERR_IO;
            }
        }
    }
    return BITCASK_OK;
    });
}

BITCASK_API void bitcask_needs_merge_free(bitcask_needs_merge_t* nm) {
    if (!nm) return;
    if (nm->files) {
        for (std::size_t i = 0; i < nm->files_count; ++i) {
            std::free(nm->files[i]);
        }
        std::free(nm->files);
        nm->files = nullptr;
        nm->files_count = 0;
    }
}

BITCASK_API bitcask_error_t bitcask_merge(bitcask_t* cask,
                                            bitcask_fault_t* fault) {
    // S13-M2：extern "C" 异常隔离
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask) return BITCASK_ERR_INVALID_OPTION;

    auto result = as_cpp_cask(cask)->merge();
    if (!result) {
        to_c_error(result.error(), fault);
        return to_c_error_kind(result.error().kind);
    }
    return BITCASK_OK;
    });
}

// 6.4.0：显式文件表。名字与 active 文件的两道闸在 Cask::merge 里（active_file_id_
// 只有它看得见），这里只做 C 边界的形状检查与拷贝。
BITCASK_API bitcask_error_t bitcask_merge_files(bitcask_t* cask,
                                                  const char* const* files,
                                                  size_t files_count,
                                                  bitcask_fault_t* fault) {
    // S13-M2：extern "C" 异常隔离
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask) return BITCASK_ERR_INVALID_OPTION;
    std::vector<std::string> paths;
    if (files && files_count > 0) {
        paths.reserve(files_count);
        for (size_t i = 0; i < files_count; ++i) {
            if (!files[i] || files[i][0] == '\0') {
                if (fault) {
                    fault->code = BITCASK_ERR_INVALID_OPTION;
                    fault->errnum = 0;
                    snprintf(fault->detail, BITCASK_DETAIL_MAX,
                             "merge_files: files[%zu] is NULL or empty", i);
                }
                return BITCASK_ERR_INVALID_OPTION;
            }
            paths.emplace_back(files[i]);
        }
    }
    auto result = as_cpp_cask(cask)->merge(std::move(paths));
    if (!result) {
        to_c_error(result.error(), fault);
        return to_c_error_kind(result.error().kind);
    }
    return BITCASK_OK;
    });
}

// 6.4.0：手动 checkpoint。
BITCASK_API bitcask_error_t bitcask_checkpoint(bitcask_t* cask,
                                                 bitcask_fault_t* fault) {
    // S13-M2：extern "C" 异常隔离
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask) return BITCASK_ERR_INVALID_OPTION;
    auto result = as_cpp_cask(cask)->checkpoint();
    if (!result) {
        to_c_error(result.error(), fault);
        return to_c_error_kind(result.error().kind);
    }
    return BITCASK_OK;
    });
}

// S88：一次调用的压缩。
BITCASK_API void bitcask_compact_options_init(bitcask_compact_options_t* opts) {
    if (!opts) return;
    const bitcask::CompactOptions d{};
    opts->struct_size        = sizeof(bitcask_compact_options_t);
    opts->flags              = 0;
    opts->segment_dead_ratio = d.segment_dead_ratio;
    opts->vector_dead_ratio  = d.vector_dead_ratio;
}

BITCASK_API void bitcask_compact_report_init(bitcask_compact_report_t* report) {
    if (!report) return;
    std::memset(report, 0, sizeof(*report));
    report->struct_size = sizeof(bitcask_compact_report_t);
}

BITCASK_API bitcask_error_t bitcask_compact(bitcask_t* cask,
                                            const bitcask_compact_options_t* opts,
                                            bitcask_compact_report_t* report,
                                            bitcask_fault_t* fault) {
    // S13-M2：extern "C" 异常隔离
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!cask) return BITCASK_ERR_INVALID_OPTION;
    const auto bad = [&](const char* msg) {
        if (fault) {
            fault->code = BITCASK_ERR_INVALID_OPTION;
            fault->errnum = 0;
            snprintf(fault->detail, BITCASK_DETAIL_MAX, "compact: %s", msg);
        }
        return BITCASK_ERR_INVALID_OPTION;
    };
    constexpr uint32_t kKnownFlags = BITCASK_COMPACT_ALL_FILES |
                                     BITCASK_COMPACT_KEEP_ACTIVE |
                                     BITCASK_COMPACT_SKIP_SEGMENTS |
                                     BITCASK_COMPACT_SKIP_VECTORS;
    bitcask::CompactOptions co;
    if (opts) {
        // 按 struct_size 读前缀（同 bitcask_open_tuning_t）：连 flags 都没覆盖到 = 没经 init。
        constexpr std::size_t kNeedFlags =
            offsetof(bitcask_compact_options_t, flags) + sizeof(opts->flags);
        constexpr std::size_t kNeedRatio =
            offsetof(bitcask_compact_options_t, segment_dead_ratio) +
            sizeof(opts->segment_dead_ratio);
        constexpr std::size_t kNeedVecRatio =
            offsetof(bitcask_compact_options_t, vector_dead_ratio) +
            sizeof(opts->vector_dead_ratio);
        if (opts->struct_size < kNeedFlags) {
            return bad("options struct_size too small (call bitcask_compact_options_init first)");
        }
        if ((opts->flags & ~kKnownFlags) != 0) return bad("unknown flag bits");
        if (opts->flags & BITCASK_COMPACT_ALL_FILES) {
            co.files = bitcask::CompactOptions::FileSelection::kAll;
        }
        co.seal_active = (opts->flags & BITCASK_COMPACT_KEEP_ACTIVE) == 0;
        co.reclaim_segments = (opts->flags & BITCASK_COMPACT_SKIP_SEGMENTS) == 0;
        co.reclaim_vectors = (opts->flags & BITCASK_COMPACT_SKIP_VECTORS) == 0;
        if (opts->struct_size >= kNeedRatio) {
            co.segment_dead_ratio = opts->segment_dead_ratio;
        }
        if (opts->struct_size >= kNeedVecRatio) {
            co.vector_dead_ratio = opts->vector_dead_ratio;
        }
    }
    if (report) {
        constexpr std::size_t kNeedReport =
            offsetof(bitcask_compact_report_t, data_files_before) +
            sizeof(report->data_files_before);
        if (report->struct_size < kNeedReport) {
            return bad("report struct_size too small (call bitcask_compact_report_init first)");
        }
    }
    auto result = as_cpp_cask(cask)->compact(co);
    if (!result) {
        to_c_error(result.error(), fault);
        return to_c_error_kind(result.error().kind);
    }
    if (report) {
        bitcask_compact_report_t r;
        std::memset(&r, 0, sizeof(r));
        const auto& c = *result;
        r.data_files_before    = c.data_files_before;
        r.data_files_after     = c.data_files_after;
        r.data_bytes_before    = c.data_bytes_before;
        r.data_bytes_after     = c.data_bytes_after;
        r.files_merged         = c.files_merged;
        r.files_removed        = c.files_removed;
        r.merge_records_kept   = c.merge.records_kept;
        r.merge_bytes_written  = c.merge.bytes_written;
        r.active_sealed        = c.active_sealed ? 1 : 0;
        r.segments_before      = c.segments_before;
        r.segments_after       = c.segments_after;
        r.segment_bytes_before = c.segment_bytes_before;
        r.segment_bytes_after  = c.segment_bytes_after;
        r.segments_reclaimed   = c.segments_reclaimed;
        r.segments_written     = c.segments_written;
        r.segment_docs_dropped = c.segment_docs_dropped;
        r.total_bytes_before   = c.total_bytes_before;
        r.total_bytes_after    = c.total_bytes_after;
        r.vector_rebuild       = static_cast<int>(c.vector_rebuild);
        r.vector_nodes_before  = c.vector_nodes_before;
        r.vector_live_before   = c.vector_live_before;
        r.vector_nodes_after   = c.vector_nodes_after;
        r.vector_live_after    = c.vector_live_after;
        r.vector_nodes_dropped = c.vector_nodes_dropped;
        r.vector_bytes_before  = c.vector_bytes_before;
        r.vector_bytes_after   = c.vector_bytes_after;
        // 只写调用方认得的前缀（struct_size 本身不动）。
        const std::size_t n = std::min(report->struct_size, sizeof(r));
        constexpr std::size_t kHead = sizeof(r.struct_size);
        if (n > kHead) {
            std::memcpy(reinterpret_cast<char*>(report) + kHead,
                        reinterpret_cast<const char*>(&r) + kHead, n - kHead);
        }
    }
    return BITCASK_OK;
    });
}

BITCASK_API int bitcask_is_empty(bitcask_t* cask) {
    // S13-M2：extern "C" 异常隔离
    try {
    if (!cask) return 1;
    return as_cpp_cask(cask)->is_empty_estimate() ? 1 : 0;
    } catch (...) {
        return 1;
    }
}

BITCASK_API int bitcask_is_frozen(bitcask_t* cask) {
    // S13-M2：extern "C" 异常隔离
    try {
    if (!cask) return 0;
    return as_cpp_cask(cask)->is_frozen() ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

BITCASK_API void bitcask_flush_index(bitcask_t* cask) {
    // S13-M2：extern "C" 异常隔离（无可报告通道，吞掉）
    try {
    if (!cask) return;
    as_cpp_cask(cask)->flush_index();
    } catch (...) {
    }
}


/* ===========================================================================
 *  Meta 编解码（S39）——纯函数，不碰 cask 句柄
 * ========================================================================= */

// 6.7.0：extern "C++" 理由同 put_doc_common 处——否则 set_invalid 泄进动态表。
extern "C++" {
namespace {

void set_invalid(bitcask_fault_t* fault, const char* msg) {
    if (!fault) return;
    fault->code = BITCASK_ERR_INVALID_OPTION;
    fault->errnum = 0;
    snprintf(fault->detail, BITCASK_DETAIL_MAX, "%s", msg);
}

}  // namespace
}  // extern "C++"

// S62：两个编码入口共用的后半段——排序、查重、编码、拷进 malloc 缓冲。
extern "C++" {
namespace {
bitcask_error_t finish_meta_encode(std::vector<meta::MetaEntry>& es, const char* who,
                                   bitcask_slice_t* out_blob, bitcask_fault_t* fault) {
    // 格式不变式：key 字典序升序 + 无重复（meta_lookup 靠它提前退出）。
    // 排序由本层做——不外泄给调用方；重复 key 则是真错误：encode_meta 只有
    // assert 兜底，Release（NDEBUG）下放过去就是运行期**静默**的过滤失配。
    std::sort(es.begin(), es.end(),
              [](const meta::MetaEntry& a, const meta::MetaEntry& b) {
                  return a.key < b.key;
              });
    for (size_t i = 1; i < es.size(); ++i) {
        if (es[i - 1].key == es[i].key) {
            char msg[BITCASK_DETAIL_MAX];
            snprintf(msg, sizeof(msg), "%s: duplicate meta key: %s", who, es[i].key.c_str());
            set_invalid(fault, msg);
            return BITCASK_ERR_INVALID_OPTION;
        }
    }
    std::vector<std::byte> blob;
    meta::encode_meta(blob, es);
    if (blob.empty()) return BITCASK_OK;
    void* buf = std::malloc(blob.size());
    if (!buf) {
        if (fault) {
            fault->code = BITCASK_ERR_IO;
            fault->errnum = ENOMEM;
            snprintf(fault->detail, BITCASK_DETAIL_MAX, "out of memory");
        }
        return BITCASK_ERR_IO;
    }
    std::memcpy(buf, blob.data(), blob.size());
    out_blob->data = buf;
    out_blob->size = blob.size();
    return BITCASK_OK;
}

// S62：C 编码条目（含数组）→ C++ MetaEntry。who 用于报文。
bool to_cpp_meta_entry_ex(const bitcask_meta_entry_ex_t& e, meta::MetaEntry& out,
                          const char* who, bitcask_fault_t* fault) {
    char msg[BITCASK_DETAIL_MAX];
    if (!e.key) {
        snprintf(msg, sizeof(msg), "%s: entry key is NULL", who);
        set_invalid(fault, msg);
        return false;
    }
    out.key = e.key;
    if (e.value.type == BITCASK_META_VALUE_STRING_ARRAY) {
        if (e.items_count > 0 && !e.items) {
            snprintf(msg, sizeof(msg), "%s: array items is NULL but items_count > 0", who);
            set_invalid(fault, msg);
            return false;
        }
        meta::StringArray arr;
        arr.reserve(e.items_count);
        for (size_t i = 0; i < e.items_count; ++i) {
            if (!slice_valid(e.items[i])) {
                snprintf(msg, sizeof(msg), "%s: invalid array item slice", who);
                set_invalid(fault, msg);
                return false;
            }
            arr.emplace_back(static_cast<const char*>(e.items[i].data), e.items[i].size);
        }
        out.value = std::move(arr);
        return true;
    }
    if (!to_cpp_meta_value(e.value, out.value)) {
        snprintf(msg, sizeof(msg), "%s: bad value type or NULL string", who);
        set_invalid(fault, msg);
        return false;
    }
    return true;
}
}  // namespace
}  // extern "C++"

BITCASK_API bitcask_error_t bitcask_meta_encode(const bitcask_meta_entry_t* entries,
                                              size_t n,
                                              bitcask_slice_t* out_blob,
                                              bitcask_fault_t* fault) {
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!out_blob) return BITCASK_ERR_INVALID_OPTION;
    out_blob->data = nullptr;
    out_blob->size = 0;
    if (n == 0) return BITCASK_OK;  // 空 blob = 「不带 meta」，无需 free
    if (!entries) return BITCASK_ERR_INVALID_OPTION;

    std::vector<meta::MetaEntry> es;
    es.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        if (!entries[i].key) {
            set_invalid(fault, "bitcask_meta_encode: entry key is NULL");
            return BITCASK_ERR_INVALID_OPTION;
        }
        meta::MetaEntry e;
        e.key = entries[i].key;
        if (!to_cpp_meta_value(entries[i].value, e.value)) {
            set_invalid(fault, entries[i].value.type == BITCASK_META_VALUE_STRING_ARRAY
                ? "bitcask_meta_encode: STRING_ARRAY needs bitcask_meta_encode_ex"
                : "bitcask_meta_encode: bad value type or NULL string");
            return BITCASK_ERR_INVALID_OPTION;
        }
        es.push_back(std::move(e));
    }
    return finish_meta_encode(es, "bitcask_meta_encode", out_blob, fault);
    });
}

// S62：可写字符串数组的编码入口。
BITCASK_API bitcask_error_t bitcask_meta_encode_ex(const bitcask_meta_entry_ex_t* entries,
                                                 size_t n,
                                                 bitcask_slice_t* out_blob,
                                                 bitcask_fault_t* fault) {
    return guarded(fault, [&]() -> bitcask_error_t {
    if (!out_blob) return BITCASK_ERR_INVALID_OPTION;
    out_blob->data = nullptr;
    out_blob->size = 0;
    if (n == 0) return BITCASK_OK;
    if (!entries) return BITCASK_ERR_INVALID_OPTION;
    std::vector<meta::MetaEntry> es;
    es.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        meta::MetaEntry e;
        if (!to_cpp_meta_entry_ex(entries[i], e, "bitcask_meta_encode_ex", fault)) {
            return BITCASK_ERR_INVALID_OPTION;
        }
        es.push_back(std::move(e));
    }
    return finish_meta_encode(es, "bitcask_meta_encode_ex", out_blob, fault);
    });
}

// S62：逐个取字符串数组元素（region = 视图的 str）。
BITCASK_API int bitcask_meta_array_next(bitcask_slice_t region, size_t* cursor,
                                        bitcask_slice_t* out_item) {
    try {
    if (!cursor || !slice_valid(region) || *cursor >= region.size) return 0;
    const auto span = to_span(region);
    auto il = bitcask::codec::vbyte_read_checked(span, *cursor);
    if (!il || il->first > span.size() - il->second) return 0;
    if (out_item) {
        out_item->data = span.data() + il->second;
        out_item->size = static_cast<size_t>(il->first);
    }
    *cursor = il->second + static_cast<size_t>(il->first);
    return 1;
    } catch (...) {
        return 0;
    }
}

BITCASK_API void bitcask_meta_blob_free(bitcask_slice_t* blob) {
    if (!blob) return;
    if (blob->data) std::free(const_cast<void*>(blob->data));
    blob->data = nullptr;
    blob->size = 0;
}

BITCASK_API int bitcask_meta_iter_begin(bitcask_slice_t blob,
                                        bitcask_meta_iter_t* it) {
    try {
    if (!it) return 0;
    it->offset = 0;
    it->remaining = 0;
    if (!slice_valid(blob) || blob.size < 2) return 0;
    const auto span = to_span(blob);
    if (static_cast<std::uint8_t>(span[0]) != meta::kMetaFormatVersion) return 0;
    auto n_vr = bitcask::codec::vbyte_read_checked(span, 1);
    if (!n_vr) return 0;
    it->remaining = n_vr->first;
    it->offset = n_vr->second;
    return it->remaining > 0 ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

BITCASK_API int bitcask_meta_iter_next(bitcask_slice_t blob,
                                       bitcask_meta_iter_t* it,
                                       bitcask_slice_t* out_key,
                                       bitcask_meta_value_view_t* out_value) {
    try {
    if (!it || it->remaining == 0) return 0;
    if (!slice_valid(blob)) return 0;
    const auto span = to_span(blob);
    MetaEntryRaw raw;
    if (!meta_parse_entry(span, it->offset, raw)) {
        it->remaining = 0;  // 损坏：就地收尾（与 meta_lookup 的容错一致）
        return 0;
    }
    if (out_key) {
        out_key->data = raw.key.data();
        out_key->size = raw.key.size();
    }
    if (out_value) *out_value = raw.value;
    it->offset = raw.next;
    --it->remaining;
    return 1;
    } catch (...) {
        return 0;
    }
}

BITCASK_API int bitcask_meta_lookup(bitcask_slice_t blob,
                                    const char* key,
                                    bitcask_meta_value_view_t* out_value) {
    try {
    if (out_value) *out_value = bitcask_meta_value_view_t{};
    if (!key) return 0;

    // 走与 iter 同一个解析器；差别只在「key 升序 ⟹ 遇到更大的即可提前退出」，
    // 与 C++ meta_lookup 的剪枝同构。
    const std::string_view want(key);
    bitcask_meta_iter_t it;
    if (!bitcask_meta_iter_begin(blob, &it)) return 0;
    bitcask_slice_t k;
    bitcask_meta_value_view_t v;
    while (bitcask_meta_iter_next(blob, &it, &k, &v)) {
        const std::string_view ek(static_cast<const char*>(k.data), k.size);
        const int cmp = ek.compare(want);
        if (cmp > 0) return 0;  // 升序：后面只会更大
        if (cmp == 0) {
            if (out_value) *out_value = v;
            return 1;
        }
    }
    return 0;
    } catch (...) {
        return 0;
    }
}

// S61 / S62：文档部分更新。C 补丁 → C++ DocPatch（值借调用方存储，调用期间有效）。
// 两个补丁变体只差 set_meta 的条目类型，共用一个模板。
extern "C++" {
namespace {
template <class Patch, class MetaConv>
bitcask_error_t update_doc_common(bitcask_t* cask, bitcask_slice_t key, const Patch* patch,
                                  uint64_t tstamp, uint64_t* out_ord, bitcask_fault_t* fault,
                                  const char* who, MetaConv&& conv_meta) {
    if (!cask || !patch || !slice_valid(key)) return BITCASK_ERR_INVALID_OPTION;
    if ((patch->set_fields_count && !patch->set_fields) ||
        (patch->remove_fields_count && !patch->remove_fields) ||
        (patch->set_meta_count && !patch->set_meta) ||
        (patch->remove_meta_count && !patch->remove_meta)) {
        char msg[BITCASK_DETAIL_MAX];
        snprintf(msg, sizeof(msg), "%s: array is NULL but count > 0", who);
        set_invalid(fault, msg);
        return BITCASK_ERR_INVALID_OPTION;
    }
    bitcask::DocPatch p;
    for (size_t i = 0; i < patch->set_fields_count; ++i) {
        const auto& f = patch->set_fields[i];
        if (!slice_valid(f.name) || !slice_valid(f.value)) return BITCASK_ERR_INVALID_OPTION;
        p.set_fields.emplace_back(
            std::string(static_cast<const char*>(f.name.data), f.name.size), to_span(f.value));
    }
    for (size_t i = 0; i < patch->remove_fields_count; ++i) {
        const auto& n = patch->remove_fields[i];
        if (!slice_valid(n)) return BITCASK_ERR_INVALID_OPTION;
        p.remove_fields.emplace_back(static_cast<const char*>(n.data), n.size);
    }
    for (size_t i = 0; i < patch->set_meta_count; ++i) {
        meta::MetaEntry me;
        if (!conv_meta(patch->set_meta[i], me)) return BITCASK_ERR_INVALID_OPTION;
        p.set_meta.push_back(std::move(me));
    }
    for (size_t i = 0; i < patch->remove_meta_count; ++i) {
        if (!patch->remove_meta[i]) {
            char msg[BITCASK_DETAIL_MAX];
            snprintf(msg, sizeof(msg), "%s: remove_meta key is NULL", who);
            set_invalid(fault, msg);
            return BITCASK_ERR_INVALID_OPTION;
        }
        p.remove_meta.emplace_back(patch->remove_meta[i]);
    }
    auto r = as_cpp_cask(cask)->update_doc(to_span(key), p, tstamp);
    if (!r) {
        to_c_error(r.error(), fault);
        return to_c_error_kind(r.error().kind);
    }
    if (out_ord) *out_ord = *r;
    return BITCASK_OK;
}
}  // namespace
}  // extern "C++"

BITCASK_API bitcask_error_t bitcask_update_doc(bitcask_t* cask,
                                              bitcask_slice_t key,
                                              const bitcask_doc_patch_t* patch,
                                              uint64_t tstamp,
                                              uint64_t* out_ord,
                                              bitcask_fault_t* fault) {
    return guarded(fault, [&]() -> bitcask_error_t {
    return update_doc_common(cask, key, patch, tstamp, out_ord, fault, "bitcask_update_doc",
        [fault](const bitcask_meta_entry_t& e, meta::MetaEntry& me) {
            if (!e.key) {
                set_invalid(fault, "bitcask_update_doc: set_meta key is NULL");
                return false;
            }
            me.key = e.key;
            if (!to_cpp_meta_value(e.value, me.value)) {
                set_invalid(fault, e.value.type == BITCASK_META_VALUE_STRING_ARRAY
                    ? "bitcask_update_doc: STRING_ARRAY needs bitcask_update_doc_ex"
                    : "bitcask_update_doc: bad meta value type or NULL string");
                return false;
            }
            return true;
        });
    });
}

// S62：可写字符串数组的部分更新。
BITCASK_API bitcask_error_t bitcask_update_doc_ex(bitcask_t* cask,
                                                 bitcask_slice_t key,
                                                 const bitcask_doc_patch_ex_t* patch,
                                                 uint64_t tstamp,
                                                 uint64_t* out_ord,
                                                 bitcask_fault_t* fault) {
    return guarded(fault, [&]() -> bitcask_error_t {
    return update_doc_common(cask, key, patch, tstamp, out_ord, fault, "bitcask_update_doc_ex",
        [fault](const bitcask_meta_entry_ex_t& e, meta::MetaEntry& me) {
            return to_cpp_meta_entry_ex(e, me, "bitcask_update_doc_ex", fault);
        });
    });
}

}  // extern "C"
