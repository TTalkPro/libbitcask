// bitcask 高层门面：把索引权威、data file、scanner、merger 串起来，
// 整合成一个进程级 handle。专为 M3.4 的「粗粒度 NIF 暴露」设计——
// 一次 open / close / get / put / delete 就够，替代 legacy 那 30+ 个细粒度
// legacy 索引内部调用。
//
// === 线程模型（S11：通用 C++ 库,handle 内部线程安全；docs/design/thread-safety.md）===
//
// 同一个 Cask handle 可被多线程安全共享：
//   - **读**（get / search* / search_vector / 批量搜索）：并发安全,无锁/共享锁。
//     authority get + DataFile pread thread-safe;read_files_ cache 受 read_cache_mu_ 护;
//     搜索读 cache_/doc_texts_ shared_mutex、倒排/HNSW shared_lock、analyzer const。
//   - **写**（put / remove / put_doc / sync / close_write_file）：并发安全,由内部
//     `write_mu_` 串行化（S11-W1）。写在文件层本就串行 → 锁不损吞吐;需要更高写
//     并发 → 按目录分片多个 Cask 实例（横向扩展）。
//   - **读写并发**：安全;搜索可见性遵循 near-real-time 契约（prepare_search flush
//     覆盖调用前的写）。
//   - **merge**：与读写并发,经 authority shared_mutex 协调（不取 write_mu_,写自有
//     输出文件）。
//
// 例外（非 handle 级线程安全,见各方法注释）：
//   - `CaskIter`：每线程一个迭代器（同 std 容器迭代器约定）;不同迭代器并发安全。
//   - `close()`：caller 须保证关闭时刻无在途操作。
// （同义词词典已改为 open-time 不可变配置 `CaskOptions::synonym_map`，不再是运行期
//  可变项 → 无并发竞态。）
//
// 底层索引权威可在同目录多个 Cask 间共享（IndexRegistry 管 refcount）。

#pragma once

#include <atomic>
#include <cstdint>
#include <expected>
#include <functional>
#include <chrono>
#include <memory>
#include <shared_mutex>
#include <condition_variable>  // S29-7:组提交 follower 等待
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include "bitcask/data_file.hpp"
#include "bitcask/codec.hpp"
#include "bitcask/file_lock.hpp"
#include "bitcask/docmap_ckpt.hpp"    // S18-2:docmap 持久化归宿主
#include "bitcask/index_manifest.hpp"  // S17-2:per-component commit
#include "bitcask/index_authority.hpp"
#include "bitcask/index_registry.hpp"
#include "bitcask/oki_merge_cursor.hpp"  // 统一归并游标（CaskIter/CaskRangeIter）
#include "bitcask/oki_state.hpp"  // S33-5：CaskRangeIter 的 ReadView/Cursor
#include "bitcask/merge_policy.hpp"
#include "bitcask/merger.hpp"
#include "bitcask/meta_file.hpp"
#include "bitcask/field_schema.hpp"
#include "bitcask/meta_filter.hpp"
#include "bitcask/plugin_api.hpp"
#include "bitcask/hybrid_searcher.hpp"  // S19-2：Cask 直持融合器
#include "bitcask/search_config.hpp"    // S19-2：公开配置面（SearchLayerConfig）
#include "bitcask/text_plugin.hpp"
#include "bitcask/vector_plugin.hpp"
#include "bitcask/thread_pool.hpp"
#include "bitcask/index_dispatch.hpp"  // S45-4：宿主索引分发

namespace bitcask {

// 前置声明：registry_ 仅用作裸指针，完整定义在 cask.cpp 内 include。
namespace oki { class IndexAuthority; class IndexRegistry; }
namespace fileops { struct DataFileEntry; }

// --- 配置 --------------------------------------------------------------------
struct CaskOptions {
    bool          read_write       = false;
    std::uint64_t max_file_size    = 2ULL * 1024ULL * 1024ULL * 1024ULL;  // 2 GiB
    // P9/S12-1：read 句柄缓存上限（每句柄 = 1 fd + 1 sealed mmap，故此值同时界定
    // fd 数与 mmap 映射数）。取值：
    //   0（默认）              → **自动**：由 RLIMIT_NOFILE 软上限推导安全上限
    //                            （约一半，**夹在 [64, 1024]**——S33-6 加的绝对
    //                            上限：rlimit 一大时"一半"等于没有上限），开箱即
    //                            防大库无界累积 fd/mmap 撞 `ulimit -n` /
    //                            `vm.max_map_count`。同进程开多个库时，自动档的库
    //                            平分 RLIMIT_NOFILE 的一半（每库仍不超过 1024）；
    //   kUnlimitedReadHandles → 不限（旧默认行为：最大吞吐、无淘汰 churn，caller 自负 fd 预算）；
    //   其它 N                → 显式上限。
    // 超额时近似 LRU 淘汰**空闲**句柄（在途读者持 shared_ptr 续命，随最后引用析构才释放）。
    static constexpr std::size_t kUnlimitedReadHandles = static_cast<std::size_t>(-1);
    std::size_t   max_read_handles = 0;
    bool          o_sync           = false;
    // P4 单写者组提交：每 N 次写（put/remove）后对 active data file fsync 一次，
    // 兼顾持久性与吞吐（区别于 o_sync 的每条 durable）。0 = 关闭（默认）。
    // o_sync 为真时本项无意义（已逐条 durable）。
    std::uint32_t sync_every_n     = 0;
    // S14-1/S31.5 自动 checkpoint：自上次 ckpt 以来 ord 增量 ≥ 本值即异步
    // （reducer RunFn，fire-and-forget，不阻塞写者）落 keydir 快照 +
    // search ckpt——崩溃恢复重放窗口恒 ≤ 本值(分词重放是恢复的主成本,
    // 下游 zhwiki 实测反馈)。S31.5 起锚点为 ord 增量本身(原需数据文件
    // roll 配合——字节锚点与分词算力脱钩,大文档语料下窗口失控)。
    // 默认 65536 与 building 段封口阈值对齐(封口后一个阈值内清单必提交);
    // 0 = 关闭。仅索引模式生效(纯 KV 恢复走 data-only 主路径);
    // 精细节奏控制用 checkpoint() API。
    std::uint32_t auto_checkpoint_min_docs = 65536;
    bool          require_hint_crc = false;  // legacy 默认 false；M5 之后可能改 true
    // tstamp < (now - expiry_secs) 的 record 在 get/fold 中被过滤，
    // 同时进入「过期触发 merge」的候选。0 = 禁用。
    std::uint32_t expiry_secs      = 0;

    // merge_only 模式（M5.1 task 2）。true 时：
    //   - 拿 bitcask.merge.lock 而不是 bitcask.write.lock：原 writer 仍能
    //     正常运行（持有 write.lock），并发 merge 不冲突；
    //   - 不创建 active writer 文件——merger 自己生成新输出文件
    //     （keydir->increment_file_id()）；
    //   - open 时读 bitcask.write.lock，得知 live writer 当前 active file id，
    //     在 needs_merge 里把它从候选里排除（不能并别人正在写的文件）。
    //
    // 这是 bitcask:merge/N 在 cask_cpp 模式下的实现机制——周期性的
    // merge_worker 不会跟主 writer 互相阻塞。
    // 跟普通 read_write 模式互斥；merge_only 隐含 read_write 文件语义
    // （要写新文件），但不在该 Cask handle 上提供 put/delete API。
    bool          merge_only       = false;

    // S36-4 Level B（keydir 磁盘驻留，doc/keydir-disk-resident-design-zh.md）：
    // keydir 热点缓存条目预算。0 = 不限 = 现状全内存（默认）。>0 = opt-in：
    //   - keydir 降级为热点缓存（超预算分片内采样逐出），点查权威 =
    //     缓存 → memdelta → BCOK v2 run（bloom + 块 LRU，冷 get ≤2 次
    //     pread）；fold/scan 枚举走组合视图；快照写 BCKS v4（缓存子集）；
    //   - 首次在未带 Level B 戳（BCOM v3）的目录上开启会**全量重建 OKI**
    //     （既有 run 的位置字段不可信）；此后 manifest 带戳，重开快速；
    //   - Level A 写者重开该目录会自动清戳（其 merge 不维护 run 位置），
    //     再回 Level B 时重建自愈；**merge_only 旁车与 Level B 目录互斥**
    //     （open 拒绝——旁车的无挂钩搬迁会静默腐蚀组合视图）；
    //   - 预算是软目标（fold 活跃期暂停逐出）；只读句柄不受预算影响，
    //     但同样以组合视图服务点查（带戳目录的 RO 打开内存有界）。
    std::size_t keydir_cache_entries = 0;

    // remove() 写入哪种墓碑格式。读时三种 (v0/v1/v2) 都接受。
    //   0 → "bitcask_tombstone"            (17 B)  默认，最简单
    //   2 → "bitcask_tombstone2" + FileId  (22 B)  支持「shadow file_id 仍存在
    //                                              才允许 merge 时回收」的精细
    //                                              并发控制
    // (v1 在磁盘上跟 v2 同形不同前缀；legacy 用作中间态，cask 不写它，
    //  只读时识别。)
    std::uint8_t  tombstone_version = 0;

    merge::PolicyOptions policy{};
    // Phase 4: enable_search 用于 meta 检查；search_config 用于搜索插件创建。
    // search_config.has_value() 时才真正创建搜索插件（Text/Vector）。
    bool enable_search = false;
    std::optional<search::SearchLayerConfig> search_config;
    // V3.1:向量配置(hnsw-design §1)。dim>0 即启用,要求 enable_search;
    // 创建时写入 meta,重开校验不符 → kModeMismatch。库内 dim 恒定。
    std::uint16_t vector_dim = 0;
    bool          vector_quantized = false;  // P3b：向量落盘 int8 量化（4× 磁盘，有损）
    bool          vector_inmem_int8 = false; // P5b：HNSW int8-only 内存（−80% 向量内存，仅 kDot；与 quantized 正交）
    meta::VectorMetric vector_metric = meta::VectorMetric::kCosineNormalized;
    // S32-M0：向量引擎（设计 doc/vector-dual-engine-selection-zh.md §4）。
    // 建库时一次性选定、写入 meta；重开不符 → kModeMismatch；运行期不可
    // 切换（唯一切换路径 = 离线转换工具）。当前仅 kHnsw 已实现，其余值
    // open 返回 kInvalidOption（kIvfRq = S32-M3，kDiskann = S32-M5）。
    meta::VectorEngine vector_engine = meta::VectorEngine::kHnsw;
    // 同义词词典（**Cask 级、open-time、不可变**）。查询时 search_text/search_fields
    // 自动展开同义词。构造后只读 → 并发查询安全（取代了曾经的运行期
    // set_synonym_map setter，那是配置项里唯一的 reader-vs-writer 竞态源）。
    // 空 = 不展开。仅在 enable_search 时生效；运行期更换词典请重开库。
    std::shared_ptr<const text::SynonymMap> synonym_map;

    // S13-D7：日志回调（**open-time、不可变**——沿 synonym_map 的「不可变
    // 配置无竞态」模式）。库内 best-effort 静默失败点（checkpoint/快照保存
    // 失败、索引 worker 异常、merge 收尾 unlink 失败、stuck 重定位等）经此
    // 上报。空 = 不上报（默认，零开销）。
    // 契约：可能从**任意内部线程**（写线程、reducer、merge 调用线程）调用；
    // 回调自身必须线程安全、不得抛出（抛出被吞掉）、不得回调进本 Cask
    // （死锁风险）。消息为一行人类可读文本，仅在回调期间有效。
    enum class LogLevel : std::uint8_t { kWarn = 0, kError = 1 };
    std::function<void(LogLevel, std::string_view)> log_fn;
};

// --- 错误码 ------------------------------------------------------------------
enum class CaskError {
    kIo,
    kBadCrc,
    kNotFound,            // get 不到 key
    kKeyTooLarge,
    kValueTooLarge,
    kAlreadyExists,       // CAS race
    kReadOnly,            // 写操作给到只读 cask
    kWriteLocked,         // 别人已经持有 write.lock / merge.lock
    kInvalidOption,
    kNoIndex,           // 索引在本句柄上本就不存在：KV 模式调 search 接口；
                        // merge_only 句柄调 range（它不建读视图）。S54：只读打开
                        // **不会**到这里——open 期从 data 建内存读视图（不写盘）
    kModeMismatch,      // 文件模式与打开选项不匹配
    kAnalyzerMismatch,  // 分析器类型不匹配
    kClosed,            // 对已 close 的 handle 发起调用（S12-5：与 kInvalidOption 区分）
    kIndexRebuildFailed,  // OKI 试建而败（可写 open 重建 / 只读 open 建内存读视图
                          // 失败——IO/环境问题，见 log；与 kNoIndex 的「本就不建」
                          // 区分。追加在尾：
                          // 既有枚举值不动，C API 映射 +1 偏移不破）
    kIndexCorrupt,        // S43-1：定位记录存在，但读回 record 的 key 不同。
                          // 这是索引损坏/陈旧错误的硬证据，绝不能返回 value。
    kConditionFailed,     // S46：原子批前置条件不成立（key 已被别人改过 /
                          // 存在性不符）——整批零副作用，调用方重读后重试。
                          // 不是故障：与 kIo / kIndexCorrupt 严格区分。
};

struct CaskFault {
    CaskError kind;
    int errnum = 0;
    std::string detail;
};

// V6.1 零拷贝 get 结果——span 借用 ReadRecord 缓冲，无堆分配。
// 声明顺序决定初始化顺序：storage_ 必须在 spans 之前声明。
// (前置声明 GetResult:to_owned() 返回类型仅在 .cpp 中需要完整定义)
struct GetResult;
struct DocField;

// S41：get_doc_view() 返回的命名字段。name 由 field.schema 复制；value 是
// zero-copy span，借用底层 pread 缓冲或 mmap，生命周期随 GetResultView。
// 普通 get() 不填充 fields，保持 KV 热路径零开销。
struct DocFieldView {
    std::string name;
    std::span<const std::byte> value{};
};

// S41：get_doc_owned() 返回的命名字段。name/value 均为 owning 拷贝。
struct DocField {
    std::string name;
    std::vector<std::byte> value;
};

struct GetResultView {
private:
    friend class Cask;
    fileops::ReadRecord storage_;          // ① owned(pread)路径：持 pread 数据
    // P6:② mmap 路径——持 sealed DataFile 的 shared_ptr 锚定映射(view 生命内
    // 映射不撤,即便期间 merge unlink),value_bytes_ 指向映射,storage_ 空。
    std::shared_ptr<fileops::DataFile> map_holder_;
    // DocValue 原始字节来源(owned: 借 storage_.value;mmap: 指向映射)。
    std::span<const std::byte> value_bytes_{};
    format::RecordType rec_type_ = format::RecordType::kDoc;
    // P3b:量化文档落盘是 int8，无法零拷贝成 f32 span——dequant 进此拥有缓冲，
    // vector span 指向它。未量化时为空，vector span 直接借底层字节（零拷贝）。
    std::vector<float> vector_dequant_;

public:
    std::span<const std::byte> value{};    // text 段（指向底层字节内部）
    std::span<const std::byte> meta{};     // meta 段（可为空）
    std::span<const float> vector{};       // 向量段（空=无向量）
    std::uint64_t tstamp = 0;
    std::uint64_t ord = 0;
    std::uint64_t expiry_at = 0;           // S13-D5：per-key 过期时刻（0=永不）
    // S41：仅 get_doc_view() 填充；get() 保持空 vector，避免 KV 点查热路径
    // 新增分配。value 借底层字节；name 由 field.schema 复制。追加在末位，
    // 既有聚合初始化 / 成员布局不前移。
    std::vector<DocFieldView> fields;

    /// 拷贝为 owned 版本
    GetResult to_owned() const;

    // 可移动（std::expected 要求），不可拷贝
    GetResultView(GetResultView&& other) noexcept;
    GetResultView(const GetResultView&) = delete;
    GetResultView& operator=(const GetResultView&) = delete;

private:
    explicit GetResultView(fileops::ReadRecord&& rec,
                           bool want_fields = false);  // owned(pread)
    // P6:mmap 命中——holder 锚定映射,value_bytes 指向映射内的 DocValue 字节。
    GetResultView(std::shared_ptr<fileops::DataFile> holder,
                  std::span<const std::byte> value_bytes,
                  format::RecordType type,
                  std::uint64_t tstamp, std::uint64_t ord,
                  bool want_fields = false);
    // 从 value_bytes_ 解出 value/meta/vector span（量化则 dequant 进
    // vector_dequant_）。want_fields 时额外暂存 field id/value；字段名由
    // attach_fields() 翻译。三个 ctor 共用，避免漂移。
    void derive_from_storage(bool want_fields);
    // S41：把 derive_from_storage() 解出的 field id 翻译成字段名。
    // dangling id 是 field.schema 损坏 / 记录与 schema 代际不一致，不静默丢。
    [[nodiscard]] bool attach_fields(const FieldSchema& schema);

    bool fields_requested_ = false;
    bool storage_decode_failed_ = false;
    std::vector<codec::DocField> decoded_fields_;
};

struct GetResult {
    std::vector<std::byte> value;  // DocValue 解码后的 text 段（纯 binary）
    std::vector<std::byte> meta;   // DocValue 解码后的 meta 段（可为空）
    std::vector<float> vector;     // V3.1:向量段(空 = 该文档无向量)
    std::uint64_t tstamp = 0;
    std::uint64_t ord = 0;
    // S41：get_doc_owned() 填充；get_owned() 恒空。追加在末位，既有聚合
    // 初始化 / 成员布局不前移。
    std::vector<DocField> fields;
};

struct TextSearchResult {
    std::vector<search::SearchHit> hits;
};

// put_doc 的输入结构：text 是必须的，meta 可选。
// S8.6：fields 非空时走多字段路径（编码进 DocValue v2 fields 段 + 多字段索引）。
//
// === 编码契约（S38）===
// **text / fields 的值必须是 UTF-8。** 库内部全程只认 UTF-8——分词、
// NFKC_Casefold 归一化、highlight 的 byte offset 都以 UTF-8 码点边界为准。
//
// 要不要转码是**调用方的决定**，库只提供机制，不猜编码、不自动转换：
//
//     #include "bitcask/text_encoding.hpp"
//     std::string utf8;
//     if (bitcask::text::transcode_to_utf8(raw, "GB18030", utf8)
//             != bitcask::text::TranscodeStatus::kOk) { /* 拒绝这条文档 */ }
//     doc.text = as_bytes(utf8);
//
// 不转码直接喂非 UTF-8 字节（GB18030、Big5、windows-1252 …）不会崩，但那段
// 文本的索引结果没有意义：非法序列会被替换成 U+FFFD，整段退化成一个不可检索
// 的 token。这是**静默**的——存得进去、搜不出来，没有任何错误信号会浮到这一层。
// 拿不准输入是否合法时，先过 bitcask::text::detail::validate_utf8()。
//
// 注：key / value（get/put 那条路）**不受**此约束——它们全程是不透明字节，
// 库不做任何编码解释。约束只在进索引的文本上。
struct DocInput {
    std::span<const std::byte> text;    // required（多字段时可空，作默认字段）
    std::span<const std::byte> meta;    // optional
    // V3.1:文档向量(空 = 无)。长度必须 == meta 配置的 vector_dim;
    // cosine_normalized 度量下引擎写入前归一化(存储的即归一化值)。
    std::span<const float> vector{};
    std::vector<std::pair<std::string, std::span<const std::byte>>> fields;  // S8.6
    std::uint64_t expiry_at = 0;  // S13-D5：per-key 过期时刻（0 = 永不）
};

// S61（反馈 2026-11-13 #3）：文档部分更新的补丁（Cask::update_doc）。只动命名字段与
// meta 的若干键；正文（text）、向量、过期时刻原样保留。
// - set_fields：新增或整值替换命名字段（名字非空；同名出现两次 ⇒ kInvalidOption）；
// - remove_fields：删除命名字段（本来没有 ⇒ 忽略）；
// - set_meta：新增或替换 meta 键；remove_meta：删除 meta 键（本来没有 ⇒ 忽略）；
// - 同一个名字 / 键既在 set 又在 remove ⇒ kInvalidOption。
// 字段值必须是 UTF-8（同 DocInput::fields）。值借调用方存储，调用期间有效即可。
struct DocPatch {
    std::vector<std::pair<std::string, std::span<const std::byte>>> set_fields;
    std::vector<std::string> remove_fields;
    std::vector<meta::MetaEntry> set_meta;
    std::vector<std::string> remove_meta;
};

// S45-5：索引一致性核对报告（Cask::verify_index_consistency）。诊断用，不在
// 启动路径上。「索引」以宿主 docmap 为代表（插件写入恒在 docmap 之后、按同
// 一裁决），权威 = OKI。
struct IndexConsistencyReport {
    std::uint64_t kv_live_keys = 0;      // OKI 当前存活 key 数
    std::uint64_t docmap_live = 0;       // docmap 存活行数
    std::uint64_t matched = 0;           // docmap 行与 OKI 当前版本（key+ord）一致
    std::uint64_t version_mismatch = 0;  // docmap 行的 ord ≠ OKI 当前版本 ord
    std::uint64_t ghost_in_index = 0;    // docmap 有、OKI 无（已删 / 不存在）
    std::uint64_t missing_in_index = 0;  // OKI 存活但 docmap 无（= kv_live − matched − mismatch）
    std::vector<std::string> samples;    // 前若干条问题描述
    [[nodiscard]] bool consistent() const noexcept {
        return version_mismatch == 0 && ghost_in_index == 0 && missing_in_index == 0;
    }
};

struct StatusInfo {
    std::uint64_t key_count = 0;
    std::uint64_t key_bytes = 0;
    std::uint64_t epoch     = 0;
    std::vector<merge::FileStatus> files;
    // indexed worker 抛异常时自增；非零 = 索引可能漂移，搜索结果可能陈旧
    std::uint64_t index_errors = 0;
    // S45-2：索引应用时被 key+LSN 裁决判为过期而丢弃的写任务数（乱序到达的
    // 旧版本、已被后续删除覆盖的写）。正常并发写下非零是预期行为。
    std::uint64_t index_stale_dropped = 0;
    // S13-D8：观测扩展（无索引/不适用时为 0）。
    std::uint64_t hnsw_nodes = 0;            // HNSW 图节点数（含软删死节点）
    std::uint64_t search_cache_entries = 0;  // 查询缓存当前条目数
    std::uint64_t read_handles = 0;          // read 句柄缓存当前大小（fd+mmap 数）
    // OKI memdelta 体量（未 flush 的行数/字节；OKI 不可用时为 0）。这是
    // range 首查视图构建的最坏成本上界——下游反馈 2026-09-18：装载后
    // range 变慢时，先看这里是不是胀起来了。
    std::uint64_t oki_delta_rows = 0;
    std::uint64_t oki_delta_bytes = 0;
    // S44：OKI run 与归并（诊断；计数自本进程打开该目录起单调累计）。
    std::uint64_t oki_runs = 0;
    std::uint64_t oki_flushed_rows = 0;          // flush 写入 run 的行数
    std::uint64_t oki_compactions = 0;           // 已提交归并次数（含全归并）
    std::uint64_t oki_full_compactions = 0;      // 其中含最老 run 的全归并
    std::uint64_t oki_young_compactions = 0;     // 其中年轻道完成的
    std::uint64_t oki_compaction_rows = 0;       // 归并输出行数（写放大 = 它 / flushed_rows）
    std::uint64_t oki_compaction_tomb_rows = 0;  // 其中墓碑行
    std::uint64_t oki_compaction_aborts = 0;     // 校验失败 / IO 失败放弃
    std::uint64_t oki_compaction_ns = 0;         // 归并累计耗时
    std::uint64_t oki_backpressure_waits = 0;    // flush 因 run 数超限而等待的次数
    std::uint64_t oki_backpressure_ns = 0;
    // 注：倒排 posting 总量（total_postings）未纳入——其统计需遍历
    // concurrent_hash_map，与 reducer 插入并发不安全（S13-F6 同类）；待
    // InvertedIndex 维护原子计数器后再暴露。
};

// S88（反馈 2026-12-28 no-auto-compaction）：Cask::compact 的选项与回报。
// 新结构、纯追加；既有结构布局不动。
struct CompactOptions {
    enum class FileSelection : std::uint8_t {
        kPolicy = 0,  // 与 needs_merge 同一策略（CaskOptions::policy）选文件；策略说不需要 ⇒ 不并 data 文件
        kAll    = 1,  // 全部已封口 data 文件（重写一遍，不管碎片率）
    };
    FileSelection files = FileSelection::kPolicy;
    // 先把 active 文件封口（同步落盘、换下；写锁不放，下次写入建新 active）——active 从不进
    // merge 候选，不封口的话刚写的死数据要等它自然写满才回收。merge_only 旁车没有 active，忽略。
    bool   seal_active = true;
    // 检索库：按死文档占比回收 bm25 段（TextPlugin::reclaim_segments）。纯 KV 库 / merge_only 旁车忽略。
    bool   reclaim_segments = true;
    // 段内死文档占比 ≥ 此值（且至少一篇死）即重写该段。取值 [0, 1]：0 = 有死文档就重写，
    // 1 = 只摘全死段。越界 / NaN ⇒ kInvalidOption（不碰盘）。
    double segment_dead_ratio = text::kDefaultSegmentReclaimDeadRatio;
    // 检索库带向量：按死节点占比重建向量索引（VectorEnginePlugin::rebuild——HNSW clone_live 换图；
    // IVF / DiskANN 下一次 base 只收活条目）。第 ② 步已 merge 过（merge 收尾本就重建）⇒ 不再重复。
    // 纯 KV 库 / 无向量配置 / merge_only 旁车忽略。
    bool   reclaim_vectors = true;
    // 死节点占比 ≥ 此值（且至少一个死节点）即重建。取值 [0, 1]：0 = 有死节点就重建，1 = 只在全死
    // 时重建。越界 / NaN ⇒ kInvalidOption（不碰盘）。
    double vector_dead_ratio = vec::kDefaultVectorReclaimDeadRatio;
};

struct CompactReport {
    // data 文件（库目录下 `*.bitcask.data`，含尚未删除的退休文件）。
    std::uint64_t data_files_before = 0;
    std::uint64_t data_files_after  = 0;
    std::uint64_t data_bytes_before = 0;
    std::uint64_t data_bytes_after  = 0;
    std::uint64_t files_merged  = 0;  // 进 merge 的输入文件数
    std::uint64_t files_removed = 0;  // 本次当场删除的退休 data 文件数（含此前 merge 留下的）
    bool          active_sealed = false;
    // bm25 段（已登记的段文件 + live 旁车；纯 KV 库恒 0）。
    std::uint64_t segments_before = 0;
    std::uint64_t segments_after  = 0;
    std::uint64_t segment_bytes_before = 0;
    std::uint64_t segment_bytes_after  = 0;
    std::uint64_t segments_reclaimed   = 0;  // 被回收的输入段数（重写的 + 全死摘除的）
    std::uint64_t segments_written     = 0;  // 新写出的合并段数
    std::uint64_t segment_docs_dropped = 0;  // 物理清掉的死文档槽位数
    // 向量索引（检索库带向量时；否则恒 0 / kNone）。节点 = 索引条目（含软删死节点）；before 取
    // compact 开始时、after 取结束时（并发写入时各是那一刻的值）。字节 = 盘上向量组件文件。
    enum class VectorRebuild : std::uint8_t {
        kNone  = 0,  // 本次没重建
        kMerge = 1,  // 第 ② 步 merge 收尾重建（on_merge_commit）——不再按阈值重复
        kRatio = 2,  // 第 ② 步没 merge，死节点占比达 vector_dead_ratio ⇒ compact 自己重建
    };
    VectorRebuild vector_rebuild = VectorRebuild::kNone;
    std::uint64_t vector_nodes_before = 0;
    std::uint64_t vector_live_before  = 0;
    std::uint64_t vector_nodes_after  = 0;
    std::uint64_t vector_live_after   = 0;
    // 重建清掉的死节点数：kRatio = 独占闭包里重建那一刻的死节点数（精确）；kMerge = merge 前一刻的
    // 死节点数（并发删 / 覆盖写时为近似）；kNone = 0。
    std::uint64_t vector_nodes_dropped = 0;
    std::uint64_t vector_bytes_before  = 0;
    std::uint64_t vector_bytes_after   = 0;
    // 库目录（递归）全部普通文件的字节数——下游打日志看「压了多少」用这一对。
    std::uint64_t total_bytes_before = 0;
    std::uint64_t total_bytes_after  = 0;
    merge::MergeStats merge;  // 本次 merge 的明细（没并文件 ⇒ 全零）
};

// S88：向量索引统计（Cask::vector_stats）。
struct VectorStats {
    meta::VectorEngine engine = meta::VectorEngine::kHnsw;
    std::uint16_t dim = 0;
    // 索引条目（HNSW = 图节点；IVF / DiskANN = 封口段记录 + 内存窗口节点），含软删死节点——
    // 删除 / 覆盖写只在 docmap 里标死，条目与盘上字节要等重建（merge 收尾 / compact）才清。
    std::uint64_t total_nodes = 0;
    std::uint64_t live_nodes  = 0;
    // 库目录下本引擎组件文件的盘上字节：base ckpt + `.prev` + delta 链 + 侧车（HNSW `vec.vec` /
    // `vec.qc8`；IVF `ivf.biv`；DiskANN `diskann.bda`）。还没 checkpoint 过 ⇒ 0。
    std::uint64_t bytes = 0;
};

class Cask;

// --- fold 迭代器 -------------------------------------------------------------
// 遍历 OKI 组合视图在创建时刻的全部活跃 (key, value)。视图由 runs 共享
// Reader + memdelta 排序快照组成；每条 entry 的 value 在 next() 时按需
// pread 并核对 key/ord。设计上是「per-step 一次 NIF 调用」，方便上层在
// BEAM scheduler 之间让出。
//
// === 线程模型 ===
// CaskIter 自身不持锁，方法非线程安全——同一对象只能由一个线程使用。
// 但不同 CaskIter 对象之间可在多线程并发使用同一个 parent Cask
// （OKI Reader 与 data pread 都支持并发读者）。
//
// === 生命周期契约（T9 / 见 X1）===
// 1. CaskIter **可以** 跨越 `Cask::close()` 存活：OKI ReadView 持有 runs
//    共享所有权，start() 后 pin_files() 再持有 sealed data fd；close() 后
//    `next/release` 仍可用（未 pin 文件退回 parent_->read_file lazy-open，
//    文件仍在盘上）。多 iterator 不共享 pending/epoch 状态，release 只释放
//    自身视图和文件句柄。
// 2. CaskIter **必须先于 Cask 对象本身析构**。`parent_` 是裸 `Cask*`（非
//    weak/shared）：若 Cask 对象被销毁（持有它的 unique_ptr 析构）而 iterator
//    仍存活，则 `next()` 访问 `parent_->opts_/dirname_/read_file` 即悬空 UAF。
//    这与 close() 正交——close() 不销毁 Cask 对象。裸 parent_ 的结构性约束
//    不变：OKI ReadView 兜索引/文件生命周期，但不兜 Cask 对象本身。
class CaskIter {
public:
    explicit CaskIter(Cask* parent) noexcept : parent_(parent) {}
    ~CaskIter() noexcept;
    CaskIter(const CaskIter&) = delete;
    CaskIter& operator=(const CaskIter&) = delete;

    // see_tombstones：true 时被删除的 key 也会作为一条 entry 出现在
    // next() 里——is_tombstone=true，value 是墓碑标记字节
    // （对应 legacy fold/6 + fold_keys/6 的 SeeTombstones=true 行为）。
    // false（默认）下墓碑被静默跳过。
    //
    // 返回历史 StartIterResult 以维持 ABI：OKI 视图创建成功恒 kOk。
    // 非 -1 的 pending freshness 参数在 OKI-only 视图下不再触发 authority
    // pending freeze；视图自身就是创建时的不可变来源。
    // CaskFault 留给真正的失败（比如 handle 已经在迭代）。
    // 线程安全: 否（修改自身字段）；同一 CaskIter 不可并发使用。
    //
    // S13-D4 / S43-6：key_prefix 非空时先在 OKI 有序结构上 seek，并从越过
    // 前缀处截断；不依赖 shard 表，也不做全表值读取。
    [[nodiscard]] std::expected<void, CaskFault>
    start(int maxage = -1, int maxputs = -1, std::uint64_t now_sec = 0,
          bool see_tombstones = false,
          std::span<const std::byte> key_prefix = {});

    // 下游反馈 2026-10-06 第 2、4 条：迭代时顺带交出 / 按 meta 筛选。
    // 两者都在 start() 前后任意时刻可设，对其后的 next() 生效。
    //   want_meta — true 时 Entry::meta 填 DocValue 的 meta 段原样 blob（不解码；
    //     无 meta / 纯 KV 为空）。与 value 出自**同一条记录**，不存在下游补 get
    //     时 text 与 meta 版本错配的问题。默认 false（不付拷贝）。
    //   filter    — 非空时只交出 meta 满足条件的条目（MetaFilter::evaluate，
    //     无 meta 的不通过，与检索侧同语义）；不通过的条目连 value 都不拷。
    //     借用指针：迭代期间调用方须保其存活。只作用于活条目——
    //     see_tombstones=true 时墓碑照常交出（墓碑没有 meta 可判）。
    void set_want_meta(bool on) noexcept { want_meta_ = on; }
    void set_filter(const meta::MetaFilter* filter) noexcept { filter_ = filter; }

    // 取下一项；end-of-iteration 返回 nullopt。Entry 内部的 vector 拥有
    // 自己的存储，调用方持有期间可任意使用。
    struct Entry {
        std::vector<std::byte> key;
        std::vector<std::byte> value;
        std::uint64_t tstamp = 0;
        std::uint32_t file_id = 0;
        std::uint64_t offset = 0;
        std::uint32_t total_sz = 0;
        bool is_tombstone = false;
        std::uint64_t ord = 0;
        std::vector<std::byte> meta;  // set_want_meta(true) 时填，否则恒空
    };
    // 线程安全: 否（推进 iter_ + 内部 pread）；同一对象不可并发使用。
    [[nodiscard]] std::expected<std::optional<Entry>, CaskFault> next();

    // 批量取最多 max_n 条 entry；内部循环调 next()。
    // 返回空 vector 表示迭代结束（EOI），非空表示本次批量结果。
    // 中途出错返回 unexpected。空 vector 和 nullopt 语义不同：
    //   empty vector = EOI（正常结束）
    //   unexpected  = 错误
    [[nodiscard]] std::expected<std::vector<Entry>, CaskFault>
    next_batch(std::size_t max_n);

    // S75：免分配批视图（反馈 2026-11-23-keydir-scan 第 3 条）。语义同
    // next_batch（同一快照、同一过滤 / 墓碑 / meta 开关），但 key/value/meta
    // **借迭代器内部的存储**，整批零堆分配——映射命中时 value 直达文件映射，
    // pread 兜底时记录留在迭代器里，都不拷给调用方。
    // 生命周期：返回的 span 与其中各字段的 span 只在下一次推进调用之前有效
    // （next / next_batch / next_batch_view / start / release 都算推进；
    // Cask::close() 不算）。要保留请当下复制。
    // ⚠ 典型误用：先把一批 key 记下来，回头再读 value——中间调过 next 就悬垂。
    // 返回：空 span = 迭代结束；unexpected = 故障，**整批不可依赖**（与
    // next_batch 不同，后者不产出半批）。max_n == 0 返回空 span。
    // 线程安全: 否（同 next）。
    struct EntryView {
        std::span<const std::byte> key;
        std::span<const std::byte> value;   // 墓碑恒空
        std::span<const std::byte> meta;    // set_want_meta(true) 时填，否则空
        std::uint64_t tstamp = 0;
        std::uint32_t file_id = 0;
        std::uint64_t offset = 0;
        std::uint32_t total_sz = 0;
        bool is_tombstone = false;
        std::uint64_t ord = 0;
    };
    [[nodiscard]] std::expected<std::span<const EntryView>, CaskFault>
    next_batch_view(std::size_t max_n);

    // 线程安全: 否；幂等。同一对象的 start/next/release 串行调用。
    void release() noexcept;
    [[nodiscard]] bool is_iterating() const noexcept { return iterating_; }

private:
    friend class Cask;  // S11-W4：Cask::parallel_scan 调用 drain_live_keys()

    // S11-W4：排干所有 live key（仅 key 拷贝，**不读 value**——走 OKI
    // 归并游标）。供 Cask::parallel_scan 取快照后分区并行 get。
    // S24-M7：扁平承载（单缓冲 + N+1 偏移哨兵）——原 vector<vector<byte>>
    // 每 key 一个堆 vector（24B 头 + malloc），百万 key 快照 N 次分配 →
    // 恒 2 次，峰值内存约减半。切片经 operator[] 以 span 消费。
    struct FlatKeys {
        std::vector<std::byte>   buf;
        std::vector<std::size_t> offs;  // N+1 哨兵；empty = 空集
        [[nodiscard]] std::size_t size() const noexcept {
            return offs.empty() ? 0 : offs.size() - 1;
        }
        [[nodiscard]] std::span<const std::byte>
        operator[](std::size_t i) const noexcept {
            return {buf.data() + offs[i], offs[i + 1] - offs[i]};
        }
    };
    [[nodiscard]] FlatKeys drain_live_keys();
    // OKI 组合视图的公共归并层：产出下一个胜出 key 及其视图行。
    // see_tombstones 决定墓碑是否透传出归并层（S75 顺带修复：此前恒按
    // 「归并层抵消」调用，see_tombstones=true 从不交出墓碑）；是否交出由
    // 调用方再判。CaskIter 与 drain_live_keys 共用；错误必须显式上抛，
    // 不得折叠成 EOI。
    [[nodiscard]] std::expected<std::optional<oki::OkiState::DeltaRow>, CaskFault>
    next_merged_key();

    // S75：next() / next_batch_view() 共用的单行步骤——归并出一个活 key，
    // 读记录、做 key/ord 自证与 TTL / meta 过滤，结果以 span 交出。false = 结束。
    // span 的存活担保也在这个结构里：file_holder 锚定 pin 表外的文件映射，
    // owned 持 pread 兜底的记录；key_from_cursor 表示 key 借 cur_key_（OKI
    // 墓碑行不读记录），只在下一次推进之前有效。
    struct RowView {
        std::span<const std::byte> key;
        std::span<const std::byte> value;
        std::span<const std::byte> meta;
        bool key_from_cursor = false;
        std::uint64_t tstamp = 0;
        std::uint32_t file_id = 0;
        std::uint64_t offset = 0;
        std::uint32_t total_sz = 0;
        bool is_tombstone = false;
        std::uint64_t ord = 0;
        std::shared_ptr<fileops::DataFile> file_holder;
        std::optional<fileops::ReadRecord> owned;
    };
    [[nodiscard]] std::expected<bool, CaskFault> next_row(RowView& out);

    // S75：当批视图的存储。容量跨批保留 ⇒ 稳态零分配。view_owned_ 扩容会
    // 搬 ReadRecord 对象，但其 key/value 是堆上的 vector，缓冲不搬 ⇒ span 不受
    // 影响。墓碑行的 key 落 view_key_buf_：批内只记偏移，整批填完再回填 span
    // （缓冲批内增长会 realloc，提前填的 span 会悬垂）。
    struct ScratchKey {
        std::size_t entry;
        std::size_t off;
        std::size_t len;
    };
    std::vector<EntryView> view_entries_;
    std::vector<std::shared_ptr<fileops::DataFile>> view_files_;
    std::vector<fileops::ReadRecord> view_owned_;
    std::vector<ScratchKey> view_scratch_keys_;
    std::string view_key_buf_;
    void reset_view_batch() noexcept;

    // S13：fold 启动时 pin 一份「目录下全部 data file」的只读句柄快照。
    // 并发 merge 在 fold 期间 unlink 旧文件时，已 open 的 fd 让 inode 在
    // Linux 上存活，next() 仍能从 pin 的句柄 pread——不会因文件被删而失败。
    // 不含 active write file（merge 从不合并它，交给 parent_->read_file）。
    void pin_files();

    Cask* parent_ = nullptr;
    // S43-6：CaskIter 直接持有 OKI 组合视图。runs Reader 是共享所有权，
    // memdelta 是不可变快照；close/rebuild 只会让后续新迭代器看到新视图，
    // 在途迭代器不依赖 authority shard 表或 pending/epoch 协调。
    oki::OkiState::ReadView view_;
    std::optional<oki::OkiMergeCursor> merged_;  // 统一归并规则（见 oki_merge_cursor.hpp）
    std::string cur_key_;
    bool iterating_ = false;
    bool done_ = false;
    bool see_tombstones_ = false;
    bool want_meta_ = false;                    // 反馈 2026-10-06
    const meta::MetaFilter* filter_ = nullptr;  // 借用；空 = 不过滤
    std::string key_prefix_;  // S13-D4：空 = 不过滤
    std::unordered_map<std::uint32_t,
                       std::unique_ptr<fileops::DataFile>> pinned_files_;
};

// --- CaskRangeIter（S33-5：OKI 有序 Range 迭代器）--------------------------
//
// 按 key 字典序遍历 [lo, hi)：k 路归并 OKI runs + memdelta（同 key 按
// (ord, 来源序) 胜、墓碑抵消）→ 按归并出的位置读记录（与 CaskIter 同一条
// 路径：映射读、key/ord 自证、merge 搬迁后重定位）。
//
// 一致性：**ReadView 快照**（S76 起，与 CaskIter 相同）——key 集合与值都是
// make_range_iter 那一刻的版本；之后的并发写（含删除）不可见。例外：迭代期间
// merge 把快照里的旧版本合并掉了（该 key 之后被改写过），这一个 key 交出当前值。此前（≤ 13.0.0）
// 是 per-key 弱一致：key 集合取自快照，值在取的那一刻回查 public get，之后被
// 删的 key 跳过、被改的 key 交出新值。生命周期契约同 CaskIter：不可跨线程
// 共享；须在 Cask 对象析构前用完（close() 之后 next() 返回 kClosed）。
struct RangeOptions {
    std::span<const std::byte> lo{};  // inclusive；空 = 从头
    std::span<const std::byte> hi{};  // exclusive；空 = 到尾

    // S33-6：值预取。0/1 = 关闭（默认，逐 key 惰性 get）；>1 = 归并出至多
    // prefetch 个 key 后一次性并发取值填缓冲，next() 从缓冲出货。收益来自
    // value 的 pread 被并行化（与 parallel_scan 同款分段 std::thread），
    // 对「窗口大 + 值不在页缓存」的扫描明显；小窗口/命中缓存时线程创建
    // 成本可能反超，故默认关闭。
    // 语义不变量：预取只改变取值时机，**输出序与内容与惰性路径一致**
    // （S76 起取值都按快照位置读，取值时刻不影响内容）。
    std::size_t prefetch = 0;
    // 预取线程数；0 = 自动：至多 min(hardware_concurrency, 4)，且每批先串行
    // 取 32 条计时，估算剩下的串行耗时盖不过起线程的成本（页缓存热、值小）
    // 就整批串行（S71）。>0 = 按给的线程数并行。批内 key 数不足时按 key 数
    // 收窄（不会为 1 个 key 起一堆线程）。
    std::size_t prefetch_threads = 0;

    // 下游反馈 2026-10-06 第 2、4 条（语义同 CaskIter::set_want_meta /
    // set_filter）：want_meta → Entry::meta 填原样 meta blob，与 value 出自
    // 同一次读；filter 非空 → 只交出 meta 满足条件的 key（C++ 侧逐条求值，
    // 不通过的不拷值）。filter 为借用指针，迭代器存活期间调用方须保其存活。
    // 二者合用即「只按 meta 筛选的有序扫描」：make_range_iter({lo, hi, ...,
    // .want_meta = true, .filter = &f})。
    bool want_meta = false;
    const meta::MetaFilter* filter = nullptr;
};

class CaskRangeIter {
public:
    struct Entry {
        std::vector<std::byte> key;
        std::vector<std::byte> value;   // DocValue text 段（纯 KV 即 value）
        std::uint64_t tstamp = 0;
        std::uint64_t ord = 0;          // 记录内核对后的权威 ord
        std::vector<std::byte> meta;    // RangeOptions::want_meta 时填，否则恒空
    };

    // 下一条：有 → Entry；到尾（或越过 hi）→ nullopt；错误 → unexpected。
    [[nodiscard]] std::expected<std::optional<Entry>, CaskFault> next();

    // S75-3：免分配批视图（与 CaskIter::next_batch_view 同一契约）。同一快照、
    // 同一 lo/hi / filter / want_meta / 预取设置，输出序与内容与 next() 一致，
    // 但 key/value/meta **借迭代器内部的存储**，稳态零堆分配——映射命中时
    // key/value 直达文件映射，pread 兜底与退回 get 的记录留在迭代器里。
    // 生命周期：返回的 span 与其中各字段的 span 只在下一次推进调用之前有效
    // （next / next_batch_view / 迭代器析构都算推进；Cask::close() 不算——
    // 已取到的这一批仍可读，但 close 之后再推进返回 kClosed）。要保留请当下复制。
    // ⚠ 典型误用：先把一批 key 记下来，回头再读 value——中间调过 next 就悬垂。
    // 返回：空 span = 迭代结束；unexpected = 故障，**整批不可依赖**。
    // max_n == 0 返回空 span。与 next() 可混用（预取缓冲共用，不丢不乱序）。
    // 线程安全: 否（同 next）。
    struct EntryView {
        std::span<const std::byte> key;
        std::span<const std::byte> value;
        std::span<const std::byte> meta;   // RangeOptions::want_meta 时填，否则空
        std::uint64_t tstamp = 0;
        std::uint64_t ord = 0;
    };
    [[nodiscard]] std::expected<std::span<const EntryView>, CaskFault>
    next_batch_view(std::size_t max_n);

private:
    friend class Cask;
    CaskRangeIter() = default;

    // 归并层：产出下一个「胜出且非墓碑」的视图行（key + 位置 + ord），写进 row
    // （复用其 key 容量）；到尾或越过 hi → false。取值与预取都建在它之上。
    [[nodiscard]] std::expected<bool, CaskFault>
    next_merged_key(oki::OkiState::DeltaRow& row);

    // S75-3：取到的一行，只有 span + 存活担保，不拷贝。next() 在它上面物化
    // Entry，next_batch_view() 把它整个留在当批存储里。span 的担保：
    // file_holder 锚定文件映射，owned 持 pread 兜底的记录，got 持退回 public
    // get 时的视图；key_from_row = key 借视图行（退回 get 的两条路，记录里
    // 没有 key 可借），只在下一次取行之前有效，消费方须当下拷走。
    // 可移动赋值（惰性路径逐行复用 cur_，不每行构造 / 析构）——为此 got 包
    // unique_ptr：GetResultView 只能移动构造。这条路本身少见（v1 run / 快照
    // 版本被 merge 合并掉），一次分配无妨。
    struct Fetched {
        std::span<const std::byte> key;
        std::span<const std::byte> value;
        std::span<const std::byte> meta;
        bool key_from_row = false;
        std::uint64_t tstamp = 0;
        std::uint64_t ord = 0;
        std::shared_ptr<fileops::DataFile> file_holder;
        std::optional<fileops::ReadRecord> owned;
        std::unique_ptr<GetResultView> got;

        // 释放上一行的担保（span 一并清空）。
        void reset() noexcept {
            key = {};
            value = {};
            meta = {};
            key_from_row = false;
            file_holder.reset();
            owned.reset();
            got.reset();
        }
    };

    // 下一行（惰性或预取，按 prefetch_ 分流），out 指向它：有 → true；到尾 →
    // false。惰性路径指向 cur_（只活到下一次取行），预取路径指向 pbuf_ 的槽位
    // （活到下一次 fill_prefetch）；要留过下一个 next_fetched 就得搬走。
    [[nodiscard]] std::expected<bool, CaskFault> next_fetched(Fetched*& out);

    // S33-6：预取一批——归并至多 prefetch_ 个视图行进 pkeys_，并发取值，按 key
    // 序压实进 pbuf_。跳过的行不进 pbuf_，故 pbuf_ 可能为空而迭代未结束。
    [[nodiscard]] std::expected<void, CaskFault> fill_prefetch();

    // 按视图行的位置取值（S76，Cask::read_located，与 CaskIter 同一条路径）+
    // filter（惰性与预取共用；只读成员，可并发调）。TTL 过期、filter 不通过、
    // 该 key 已不可读 → false。row 须在 out 被消费完之前保持不动（key_from_row）。
    [[nodiscard]] std::expected<bool, CaskFault>
    fetch_row(const oki::OkiState::DeltaRow& row, Fetched& out) const;
    // 视图行没有位置（v1 run）或快照版本已被 merge 合并掉时退回 public get。
    [[nodiscard]] std::expected<bool, CaskFault>
    fetch_by_get(const std::string& key, Fetched& out) const;

    Cask* cask_ = nullptr;
    oki::OkiState::ReadView view_;
    std::optional<oki::OkiMergeCursor> merged_;  // 统一归并规则
    std::string hi_;
    bool has_hi_ = false;
    bool done_ = false;

    std::size_t prefetch_ = 0;
    std::size_t prefetch_threads_ = 0;
    bool want_meta_ = false;
    const meta::MetaFilter* filter_ = nullptr;

    // 惰性路径的当前视图行（复用 key 容量；key_from_row 的 span 借它）。
    oki::OkiState::DeltaRow cur_row_;
    // 惰性路径的当前取值结果，逐行复用。
    Fetched cur_;
    // S33-6 / S75-3：预取缓冲（prefetch_ ≤ 1 时恒空）。next() 与
    // next_batch_view() 共用同一份，混用不丢不乱序。pkeys_ 只在下一次
    // fill_prefetch 时覆盖（容量复用），在此之前 pbuf_ 里 key_from_row 的
    // span 借它；pslots_ 是并发取值时与 pkeys_ 一一对应的槽位。
    std::vector<oki::OkiState::DeltaRow> pkeys_;
    std::vector<std::optional<Fetched>> pslots_;
    std::vector<Fetched> pbuf_;
    std::size_t pbuf_pos_ = 0;

    // S75-3：当批视图的存储，容量跨批保留。view_rows_ 扩容会搬 Fetched，但
    // span 指向的是堆缓冲 / 映射，不随之移动。key_from_row 的 key 落
    // view_key_buf_：批内只记偏移，整批填完再回填 span（批内增长会 realloc）。
    struct ScratchKey {
        std::size_t entry;
        std::size_t off;
        std::size_t len;
    };
    std::vector<EntryView> view_entries_;
    std::vector<Fetched> view_rows_;
    std::vector<ScratchKey> view_scratch_keys_;
    std::string view_key_buf_;
    void reset_view_batch() noexcept;
};

// --- Cask ------------------------------------------------------------------
class Cask {
public:
    Cask() = default;
    ~Cask();
    Cask(const Cask&) = delete;
    Cask& operator=(const Cask&) = delete;

    // 打开一个 Cask。通过命名 keydir 跟同目录的其它 Cask 共享 keydir
    // （典型生产形态：每个 NIF 实例一个全局 registry）。
    // S6-P0-pre：registry **强制非空**——双池（异步索引 MapReduce）归属 registry，
    //   无 registry 则池无处可挂。传 nullptr 返回 kInvalidOption（无 nullptr fallback）。
    // 线程安全: 是（每次调用产生独立的 Cask 对象）；registry 自身的并发
    // 由 IndexRegistry 内部锁保证。
    // 锁要求: 无。
    [[nodiscard]] static std::expected<std::unique_ptr<Cask>, CaskFault>
    open(std::string_view dirname, const CaskOptions& opts,
         oki::IndexRegistry* registry);

    // 离线升级：将 KV 模式目录升级为索引模式。
    // 前提条件：目录必须存在且当前为 KV 模式；目录必须处于离线状态（无活跃 writer）。
    // 流程：读取 bitcask.meta 验证 KV 模式 → 写入新 meta 标记为索引模式 →
    //       创建搜索插件（Text/Vector）→ 扫描所有数据文件重建索引 → 返回只读索引模式 Cask。
    // 线程安全: 是（产生独立的 Cask 对象）。
    // 锁要求: 无（离线操作，不获取 write.lock 或 merge.lock）。
    [[nodiscard]] static std::expected<std::unique_ptr<Cask>, CaskFault>
    upgrade(std::string_view dirname, const search::SearchLayerConfig& search_config);

    // 释放资源。**幂等**（二次 close no-op）。
    // 线程安全: 否（生命周期方法，修改对象状态、释放资源）；caller 须保证关闭
    // 时刻没有其它线程仍在调用 get/put/remove/sync/iter。
    // S11-W3：close 后**新发起**的公共调用 fail-fast 返回 kClosed（"cask
    // is closed"，S12-5 前为 kInvalidOption）而非解引用已释放状态；但与 close
    // **并发在途**的调用仍是 UB
    // （上面的契约）——这是 best-effort 防误用,非完整 rundown。
    void close() noexcept;

    // 单 key 读：keydir.get → DataFile.read 一次 pread。kNotFound 用
    // {error, not_found} 表达，对应 NIF 的 atom not_found。
    // 线程安全: 是（读路径无锁；read_files_ cache 受 read_cache_mu_ 保护，
    // 底层 DataFile::read 用 pread 是 thread-safe 的）。
    // 锁要求: 无外部锁；内部按需取 read_cache_mu_ + keydir mutex。
    // 返回 zero-copy view：value/meta/vector 是指向 pread 缓冲的 span，
    // 生命周期与 returned GetResultView 绑定——move 走就是 move，复制则
    // 仍指向同一缓冲。NIF 即取即用，benchmark / 测试需要持久化用 get_owned。
    [[nodiscard]] std::expected<GetResultView, CaskFault>
    get(std::span<const std::byte> key);

    // S41：结构化文档读取（含命名字段）。fields 的 value 借底层 pread/mmap
    // 缓冲，生命周期与 GetResultView 绑定；字段名从 field.schema 翻译。
    // dangling field id / DocValue 损坏 → kIo（get() 对 fields 不感知，行为不变）。
    [[nodiscard]] std::expected<GetResultView, CaskFault>
    get_doc_view(std::span<const std::byte> key);

    // S41：get_doc_view() 的 owning 版本。text/meta/vector/fields 全部拷出，
    // 与 GetResultView 生命周期解耦。
    [[nodiscard]] std::expected<GetResult, CaskFault>
    get_doc_owned(std::span<const std::byte> key);

    /// 拷贝语义版本——benchmark 等需要 owned 数据的场景
    [[nodiscard]] std::expected<GetResult, CaskFault>
    get_owned(std::span<const std::byte> key);

    // S41：get/get_doc_view 共用定位、TTL、CRC 与 merge-retry 读路径。
    // want_fields=true 时额外解码 fields 并翻译 field id；否则 KV 热路径
    // 保持现状（不建 fields 容器）。
    [[nodiscard]] std::expected<GetResultView, CaskFault>
    read_doc(std::span<const std::byte> key, bool want_fields);

    /// P9:当前常驻的 read 句柄数（read_files_ 大小）。内省用（测试断言 fd
    /// 预算上限生效）。线程安全：共享锁读。
    [[nodiscard]] std::size_t read_handle_count() const;

    /// 自动档（`max_read_handles == 0`）的上下界。S33-6 加绝对上限：rlimit
    /// 一大（容器/systemd 常见 5×10^5+），"取一半"等于没有上限。
    static constexpr std::size_t kAutoReadHandleFloor   = 64;
    static constexpr std::size_t kAutoReadHandleCeiling = 1024;

    /// S12-1：把 `CaskOptions::max_read_handles` 解析为 evict 使用的有效上限。
    ///   kUnlimitedReadHandles → 0（evict 语义下的「不限」）；
    ///   0                     → 由 `nofile_soft`（RLIMIT_NOFILE 软上限）推导的
    ///                           安全默认（约一半，**夹在 [64, 1024]**）；
    ///   其它 N                → N（原样，不夹）。
    /// 纯函数（不查询系统），便于确定性单测。
    [[nodiscard]] static std::size_t
    resolve_read_handle_cap(std::size_t opt, std::size_t nofile_soft) noexcept;

    // S11-W4：并行全表扫描回调。`fn(key, value)` 对每个 live 文档调用一次；
    // value 是借用本工作线程 read 缓冲的零拷贝 view（仅在本次回调内有效）。
    // **fn 必须线程安全**——不同工作线程并发调用,各处理不相交 key 段。
    using ScanFn = std::function<void(std::span<const std::byte> key,
                                      const GetResultView& value)>;

    // S11-W4：并行全表扫描——单次快照所有 live key（在调用线程串行,仅 key 拷贝,
    // 不读 value），按 `n_threads` 分段,各线程并发 `get()` 读值并调 `fn`。把 W1-W3
    // 建立的「多线程读安全」用于全表扫描（analytics/export/reindex）。读值的 pread+
    // decode 是被并行化的成本;单 append WAL 写串行不受影响。
    //   n_threads==0 → hardware_concurrency()。
    //   并发删除致某 key 在 get 时 kNotFound → 跳过（near-real-time,与搜索一致）；
    //   其它错误（IO/CRC）→ 停止并返回该错误。返回成功遍历到的 key 数。
    //   S13-D4：key_prefix 非空时只扫描以该前缀开头的 key（快照阶段在
    //   keydir proxy 层过滤，非匹配 key 零拷贝零 pread）。
    // 线程安全: 是（快照串行建立 + get 并发安全）。Cask 已 close → kClosed。
    [[nodiscard]] std::expected<std::size_t, CaskFault>
    parallel_scan(std::size_t n_threads, const ScanFn& fn,
                  std::span<const std::byte> key_prefix = {});

    // 写入。tstamp=0 表示用当前 wall-clock 秒。
    // 线程安全: **是**（S11-W1：内部 `write_mu_` 串行化整个写序列;同一 handle 可
    // 被多线程并发写而不损坏。写在文件层本就串行 → 锁不损吞吐;更高写并发 → 按
    // 目录分片多 Cask 实例）。与并发 merge / 并发读（get/search）安全。
    // S13-D5：expiry_at = per-key 过期时刻（绝对 unix 秒；0 = 永不过期）。
    // 过期后 get/iter/scan 视作不存在（kNotFound/跳过），空间在 merge 时回收
    // （merge 对过期记录同时清 keydir）。与整库 opts_.expiry_secs 叠加：任一
    // 判过期即过期。旧版本库读带 TTL 的记录 = 忽略 TTL（永不过期，静默降级）。
    [[nodiscard]] std::expected<void, CaskFault>
    put(std::span<const std::byte> key,
        std::span<const std::byte> value,
        std::uint64_t tstamp = 0,
        std::uint64_t expiry_at = 0);

    // S13-D1：批量写（语义同 put 的 KV 路径）。整批一次提交：记录经
    // write_buffered 聚合成 1MiB 块 pwrite、单次 flush **之后**才 apply
    // keydir / 提交索引任务并返回——批内 syscall 开销从 N 次摊到少数几次。
    // 语义契约：
    //   - 成功返回 ⟹ 整批已写入且全部可见（keydir apply 在数据 flush 之后，
    //     本进程内 all-or-nothing——读者不会观察到批的中间态）。durability
    //     与单条 put 的 sync 策略对齐：o_sync 即时（O_DSYNC）；
    //     sync_every_n>0 时整批为一次组提交、返回前 fdatasync；
    //     sync_every_n==0 时同单条 put，由 caller 的 sync() 控制。
    //   - 失败返回 ⟹ 整批在本进程内不可见（keydir 未动）。磁盘上可能残留
    //     批的前缀（每条记录独立自洽，崩溃重启 fold 后可见）——与连续单条
    //     put 的崩溃语义一致；本 API 不提供跨崩溃的原子性。
    //   - 校验（key/value 大小）在任何写发生前全批完成——校验失败零副作用。
    //   - 整批写入同一 active 文件；巨批允许该文件超出 max_file_size（软上限）。
    // 线程安全: **是**（同 put，内部 write_mu_）。
    struct BatchItem {
        std::span<const std::byte> key;
        std::span<const std::byte> value;
    };
    [[nodiscard]] std::expected<void, CaskFault>
    put_batch(std::span<const BatchItem> items, std::uint64_t tstamp = 0);

    // S35：跨崩溃原子批（doc/atomic-batch-design-zh.md）。语义 = put_batch
    // 的超集。三个范围要分开说（S63 起，feedbacks/2026-11-20）：
    //   1. 条件判定：全部前置条件在写锁内对照批前状态判断，失败整批零副作用；
    //   2. 崩溃/掉电：整批要么全可见要么全不可见（盘上批头声明区间，恢复时
    //      区间不完整 ⟹ 整批截断）；
    //   3. 并发读者：成功提交后对 get / get_owned / read_doc / CaskIter /
    //      CaskRangeIter **一次性生效**——不存在某个时刻批内一部分 key 是
    //      新值而另一部分是批前值。这是原子可见，不是快照隔离；两次 get
    //      之间仍可能插入一个完整批。
    // - 支持批内 REMOVE（kRemove 忽略 value；墓碑成员 v0 编码）。
    // - 同 key 多次出现时最后一个 op 生效；各 key 之间没有可观察的先后。
    // - **首次调用把目录 meta 懒升级为 v6**——旧于 5.1.0 的读端拒开该
    //   目录（unsupported meta version）。从不调用本方法的目录停留 v5。
    // - durability 与 put_batch 相同（o_sync / sync_every_n / caller sync()）；
    //   原子性与持久性正交——未 fsync 掉电可能整批丢失，但绝不半批。
    // - kPutDoc（下游反馈 2026-10-06）：批内写结构化文档——编码、向量归一化、
    //   字段 intern、索引登记（text / fields / vector / meta）与 put_doc 逐项
    //   相同，expiry_at 同样生效；value 被忽略，doc 必填（nullptr →
    //   kInvalidOption，零副作用）。用途：文档与它的二级索引项同批落盘。
    // - 前置条件（S46，下游反馈 2026-11-17）：每个 op 可带 expect——
    //     kNone       无条件（缺省，与旧行为相同）；
    //     kAbsent     该 key 当前不存在（从未写过 / 已删 / 已过期，判定口径
    //                 与 get() 返回 kNotFound 完全一致）；
    //     kOrdEquals  该 key 当前存在且其 LSN（GetResult::ord）== expect_ord。
    //   全部条件在 write_mu_ 内、任何字节进入写缓冲之前，对照**批开始前**的
    //   状态判断（批内同 key 多次出现时各自对照批前状态）；任一不成立 ⇒ 整批
    //   零副作用，返回 kConditionFailed，outcome->failed_op = 首个不成立的 op
    //   下标。条件只在写入时判断，落盘的仍是普通记录——恢复重放不感知条件。
    //   kCheck 型 op 只校验不写（expect 必须非 kNone；value / doc 忽略）。
    //   只含 kCheck 的批在写锁内校验全部条件后返回：不写任何字节、不分配
    //   LSN、不升级 bitcask.meta。可用它确认一组先前读到的 (key, ord) 此刻
    //   仍是当前版本。
    //   LSN 契约：一个 key 的 LSN 只在它被写入时改变——merge 搬迁原样保留
    //   record 的 ord，重开恢复 / OKI 重建均从 record 读回 ord。
    // - outcome（可空）：成功时 ords[i] = 第 i 个 op 落盘记录的 LSN（kCheck
    //   为 0）；即 get() 随后会返回的 ord，可直接作为下一轮 kOrdEquals 的
    //   期望值。批内同 key 多次时只有最后一个 op 的 LSN 是该 key 的当前版本。
    // - 不保证：
    //     * 不是快照。要多 key 一致读，用头条件写回，或用只含 kCheck 的批校验。
    //     * CaskRangeIter / CaskIter 读的是迭代器建立时的快照（S76 起 range 也是），
    //       迭代途中生效的批整批不可见。
    //     * 检索索引（text / vector / meta filter）仍异步提交，search_* 的
    //       可见时刻晚于 get；要读自己写的，沿用 flush_index()。
    //     * put_batch（非原子批）仍逐条生效。
    //     * 跨进程读者不在本契约内。
    // 线程安全: **是**（同 put_batch，内部 write_mu_）。
    struct BatchOp {
        enum class Type : std::uint8_t {
            kPut = 0, kRemove = 1, kPutDoc = 2, kCheck = 3
        };
        enum class Expect : std::uint8_t {
            kNone = 0, kAbsent = 1, kOrdEquals = 2
        };
        Type type = Type::kPut;
        std::span<const std::byte> key;
        std::span<const std::byte> value{};   // kRemove / kPutDoc / kCheck 忽略
        // kPutDoc 必填，其余类型忽略。借调用方存储，调用期间有效即可。
        const DocInput* doc = nullptr;
        Expect expect = Expect::kNone;
        std::uint64_t expect_ord = 0;         // 仅 kOrdEquals
    };
    struct BatchOutcome {
        static constexpr std::size_t kNoFailedOp = ~std::size_t{0};
        std::size_t failed_op = kNoFailedOp;  // 仅 kConditionFailed 时有效
        std::vector<std::uint64_t> ords;      // 仅成功时填充，与 ops 等长
    };
    [[nodiscard]] std::expected<void, CaskFault>
    put_batch_atomic(std::span<const BatchOp> ops, std::uint64_t tstamp = 0,
                     BatchOutcome* outcome = nullptr);

    // 软删除：写一条墓碑 record。空间在下一次 merge 时回收。
    // 线程安全: **是**（同 put，内部 write_mu_）。
    [[nodiscard]] std::expected<void, CaskFault>
    remove(std::span<const std::byte> key, std::uint64_t tstamp = 0);

    // 写入结构化文档（text + 选填 meta）。用于索引模式。
    // 线程安全: **是**（同 put，内部 write_mu_）。
    [[nodiscard]] std::expected<void, CaskFault>
    put_doc(std::span<const std::byte> key, const DocInput& doc,
            std::uint64_t tstamp = 0);

    // S61（反馈 2026-11-13 #3）：文档部分更新——在引擎内读出当前版本、套上 patch、写回新
    // 版本，对调用方是一次原子的读-改-写：写回走 S46 条件写（期望 LSN 仍是读到的那一版），
    // 期间被并发写改过就重读重试（至多 16 次，仍冲突 ⇒ kConditionFailed，调用方可再试）。
    // - key 不存在 / 已删 / 已过期 ⇒ kNotFound；只读 / merge_only ⇒ kReadOnly；
    // - 正文、向量、per-key 过期时刻原样保留；fields 保持原顺序，新字段追加在后；
    //   meta 键合并后按格式要求重排；
    // - 返回新版本的 LSN（同 get 的 ord）。
    // ⚠️ 不省盘：bitcask 只追加写，新版本仍是一条完整记录、整篇重建索引。省掉的是调用方
    // 自己读-改-写的往返与竞态（不必外部加锁）。
    // 线程安全: **是**（同 put_doc）。
    [[nodiscard]] std::expected<std::uint64_t, CaskFault>
    update_doc(std::span<const std::byte> key, const DocPatch& patch,
               std::uint64_t tstamp = 0);

    // BM25 文本搜索（词袋模式）。
    // 线程安全: **是**（并发读安全：cache_/doc_texts_ 各 shared_mutex、倒排/HNSW
    // shared_lock、analyzer const;S6/S7 TSan 已证）。与并发写安全,可见性遵循
    // near-real-time 契约（prepare_search flush 覆盖调用前的写)。
    // V5:filter 非空时 meta 过滤（后过滤：首轮 overfetch max(k×4, 64)，命中
    // 仍不足 k 则翻倍补取，直到凑满 k 或候选穷尽——返回少于 k 条即满足条件
    // 的就这么多；无 meta 的文档不通过）。phrase / bool / fields / near /
    // fuzzy / wildcard 的末位 filter 形参同此语义（下游反馈 2026-10-06）。
    // S13-D10：offset = 跳过排名前 offset 条（分页）。实现为 overfetch
    // k+offset 后截断——深分页成本线性增长（offset 大时考虑游标式方案）。
    // 不提供总命中数：WAND/BMW 剪枝下 total 只能给下界，误导大于价值（详见
    // TASK.md S13-D10 注）。
    [[nodiscard]] std::expected<TextSearchResult, CaskFault>
    search_text(std::string_view query, std::size_t k = 10,
                const meta::MetaFilter* filter = nullptr,
                std::size_t offset = 0);

    // S7-4:批量 BM25 文本搜索——K 条**独立**查询并发跑在进程级共享「有界
    // Search 池」上（inter-query 并发；非每 Cask 一个线程），按输入序返回各自
    // 结果。每条查询内部仍串行。单条查询失败只影响该槽（其余照常）。一次
    // flush（prepare_search）覆盖全批。
    // 线程安全: **是**（并发只读 search_：cache_/doc_texts_ 各 shared_mutex、
    // 倒排/HNSW shared_lock、analyzer const）。与并发写安全（S11-W1 后写路径内部
    // 串行）;可见性遵循 near-real-time 契约（一次 flush 覆盖全批调用前的写）。
    [[nodiscard]] std::vector<std::expected<TextSearchResult, CaskFault>>
    search_text_batch(std::span<const std::string_view> queries,
                      std::size_t k = 10,
                      const meta::MetaFilter* filter = nullptr);

    // BM25 文本搜索（短语模式）。
    // 线程安全: **是**（并发读安全，同 search_text）。
    [[nodiscard]] std::expected<TextSearchResult, CaskFault>
    search_phrase(std::string_view query, std::size_t k = 10,
                  std::size_t offset = 0,  // S13-D10
                  const meta::MetaFilter* filter = nullptr);

    // BM25 布尔搜索（AND/OR/NOT）。线程安全: **是**（并发读安全，同 search_text）。
    [[nodiscard]] std::expected<TextSearchResult, CaskFault>
    bool_search(std::string_view query, std::size_t k = 10,
                std::size_t offset = 0,  // S13-D10
                const meta::MetaFilter* filter = nullptr);

    // V3.3:HNSW 向量检索。query 长度必须 == meta 配置的 vector_dim;
    // cosine 配置时内部归一化查询向量(零向量返回空命中)。ef=0 →
    // max(k,64)。结果按相似度降序(kDot:内积;kL2:-平方距离),
    // 死文档经 live 过滤不出现。
    // 无 search_ → kNoIndex;无向量配置 → kInvalidOption。
    // V5:filter 与 is_live 组合成 HNSW live callback(无需 overfetch);
    // 结果可能少于 k。
    // 线程安全: 是(HNSW 读路径线程安全,V3.3)。
    [[nodiscard]] std::expected<TextSearchResult, CaskFault>
    search_vector(std::span<const float> query, std::size_t k = 10,
                  std::size_t ef = 0,
                  const meta::MetaFilter* filter = nullptr);

    // S67（下游反馈 2026-11-23）：**在给定的一组 key 里**按与 query 的向量相似度排序，
    // 取最好的 k 个。候选已经由别处给出时用它——图上某个顶点的邻居、一次全文检索的
    // 命中、二级索引筛出的一批 key——不必把候选条件硬翻译成 meta filter 去走图遍历，
    // 也不必把每个候选的向量读回宿主语言自己算。
    // - 精确计算、不经向量索引：逐个点读候选文档、取它存的向量算分，所以与引擎类型
    //   无关，结果不受 HNSW 召回影响，也**不需要先 flush_index**（读到的就是 get 读到的）。
    // - 分数口径与 search_vector 相同（cosine / dot：内积；L2：负的平方距离），降序；
    //   同分按候选在 keys 里的先后。cosine 配置下 query 内部归一化，零向量返回空。
    // - 跳过：不存在 / 已删 / 已过期的 key、没有向量的文档；重复的 key 只算一次。
    //   量化落盘（vector_quantized）的库用还原后的向量算，与写入的原向量有量化误差。
    // - 代价与候选数成正比（每个候选一次点读 + 一次距离计算）。
    // query 长度必须等于 vector_dim；无向量配置 → kInvalidOption。
    // 线程安全: 是（只走读路径）。
    [[nodiscard]] std::expected<TextSearchResult, CaskFault>
    rank_by_vector(std::span<const float> query,
                   std::span<const std::span<const std::byte>> keys,
                   std::size_t k = 10);

    // S7-4:批量 HNSW 向量检索——K 条独立向量查询并发跑共享 Search 池，保序
    // 返回。HNSW 读路径本身线程安全（V3.3）。语义/约束同 search_text_batch。
    [[nodiscard]] std::vector<std::expected<TextSearchResult, CaskFault>>
    search_vector_batch(std::span<const std::span<const float>> queries,
                        std::size_t k = 10, std::size_t ef = 0,
                        const meta::MetaFilter* filter = nullptr);

    // V3.6:RRF 混合检索(hnsw-design §4)。两路各取 K'=max(k×4,64):
    // BM25 走 search_text 内核,向量走 search_vector 内核;融合
    // score = Σ 1/(60+rank),rank 从 1 起;平局 → ord 小者在前。
    // text 空 → 纯向量;vec 空 → 纯文本;两路都空 / 无向量配置 /
    // vec 维度不符 → kInvalidOption;无 search_ → kNoIndex。
    // V5:filter 同时作用于两路(text 后过滤;vec 折 HNSW live callback),
    // 仅双路都通过的文档进 RRF 融合。
    // 返回沿用 TextSearchResult,score = RRF 分。
    [[nodiscard]] std::expected<TextSearchResult, CaskFault>
    search_hybrid(std::string_view text_query,
                  std::span<const float> vec_query, std::size_t k = 10,
                  const meta::MetaFilter* filter = nullptr);

    // S7-4:hybrid 批量查询项（文本 + 向量一对）。
    struct HybridQuery {
        std::string_view       text;
        std::span<const float> vec;
    };
    // S7-4:批量 RRF 混合检索——K 条独立 (text, vec) 查询并发跑共享 Search 池，
    // 保序返回。每条 hybrid 内部仍串行两路（见 S7-3）；并发发生在查询之间。
    [[nodiscard]] std::vector<std::expected<TextSearchResult, CaskFault>>
    search_hybrid_batch(std::span<const HybridQuery> queries,
                        std::size_t k = 10,
                        const meta::MetaFilter* filter = nullptr);

    // BM25 多字段搜索（S8.6）：支持 `field:term^boost` 语法，跨字段加权合并。
    // 无字段限定的词等价于默认字段词袋搜索。线程安全: **是**（并发读安全，同 search_text）。
    [[nodiscard]] std::expected<TextSearchResult, CaskFault>
    search_fields(std::string_view query, std::size_t k = 10,
                  const meta::MetaFilter* filter = nullptr);

    // S83：BM25F 多字段搜索。fields 给参与的字段（空串 = 默认字段）与权重 w_f、长度归一 b_f；
    // 先按文档合成 tf̃ = Σ_f w_f·tf_f / (1 − b_f + b_f·dl_f/avgdl_f)，每个词饱和一次，df = 任一参与字段含该词的文档数。
    // 与 search_fields（逐字段各算 BM25 再乘权重相加）不同：短字段（标题）加权不会被放大；穷举打分，
    // 没有逐字段先截 top-k 的近似。query = 词袋（可带 `^boost`），不收 `+` / `-` / `field:`。
    // 参数不合法（见 TextPlugin::bm25f_check）⇒ kInvalidOption。线程安全: **是**（同 search_text）。
    [[nodiscard]] std::expected<TextSearchResult, CaskFault>
    search_fields_bm25f(std::string_view query,
                        std::span<const search::FieldWeight> fields,
                        std::size_t k = 10,
                        const meta::MetaFilter* filter = nullptr);

    // 反馈 2026-11-13 #4：search_fields 的归属版——命中附「命中的字段名列表」
    //（去重、首次命中序；默认字段记空串）。排序与语义同 search_fields。
    // 线程安全: **是**（并发读安全，同 search_fields）。
    [[nodiscard]] std::expected<std::vector<search::SearchFieldHit>, CaskFault>
    search_fields_attributed(std::string_view query, std::size_t k = 10,
                             const meta::MetaFilter* filter = nullptr);

    // S60（反馈 2026-11-13 #1 后半）：search_fields_attributed + **逐字段片段**。排序、
    // 命中与 fields 同 search_fields_attributed；每条命中再按它命中的字段各切一组片段：
    // - 原文从存储读回（get_doc_view 同一条读路径）：命名字段取该字段的值，默认字段取正文
    //   （正文空取第一个命名字段，同原文 LRU 口径）；
    // - 每个字段只用查询里属于该字段的词切（`title:rust body:memory` 的 title 片段只标 rust），
    //   默认字段用无字段限定的词；同义词展开后的词也标；
    // - 只认命中的那一版：读回的 ord ≠ 命中的 ord（已被覆盖 / 删除）⇒ 该条不给片段。
    // 代价：每条命中一次点查 + 每个命中字段一次分析。读回的原文不进原文 LRU。
    // 线程安全：是（同 search_fields）。
    [[nodiscard]] std::expected<std::vector<search::SearchFieldHitEx>, CaskFault>
    search_fields_highlight(std::string_view query, std::size_t k = 10,
                            const search::HighlightOptions& opts = {},
                            const meta::MetaFilter* filter = nullptr);

    // BM25 近邻搜索（S8.7）：term 按序出现且相邻间隙 ≤ slop。slop=0 即短语。
    // 线程安全: **是**（并发读安全，同 search_text）。
    [[nodiscard]] std::expected<TextSearchResult, CaskFault>
    search_near(std::string_view query, std::uint32_t slop, std::size_t k = 10,
                const meta::MetaFilter* filter = nullptr);

    // S8.3：BM25 模糊搜索（Levenshtein 编辑距离匹配）。
    // 线程安全: **是**（并发读安全，同 search_text）。
    [[nodiscard]] std::expected<TextSearchResult, CaskFault>
    search_fuzzy(std::string_view query, std::size_t k, std::uint32_t max_edit_distance,
                 const meta::MetaFilter* filter = nullptr);

    // S8.4：BM25 通配符搜索（* / ? 模式匹配）。
    // 线程安全: **是**（并发读安全，同 search_text）。
    [[nodiscard]] std::expected<TextSearchResult, CaskFault>
    search_wildcard(std::string_view pattern, std::size_t k,
                    const meta::MetaFilter* filter = nullptr);

    // S13-D3：带高亮的 BM25 文本搜索。README 功能表早已宣称本方法，此前却
    // 只在 SearchLayer 上——绕过门面调用会丢失 closed_ fail-fast 与
    // prepare_search flush（near-real-time 可见性）契约。命中含高亮片段
    // （SearchHitEx.highlights），截取策略由 opts 控制。
    // 线程安全: **是**（并发读安全，同 search_text）。
    struct HighlightSearchResult {
        std::vector<search::SearchHitEx> hits;
    };
    [[nodiscard]] std::expected<HighlightSearchResult, CaskFault>
    search_text_highlight(std::string_view query, std::size_t k = 10,
                          const search::HighlightOptions& opts = {});
    // S53：片段只取原文 LRU（缺省 1024 篇，只在写入 / 建索引时填，读文档不填）⇒ 冷文档的命中
    // 片段为空——新开进程 / 只读快照里每条都冷（feedbacks/2026-11-19-highlight-cold-docs-never-
    // get-snippets.md）。`cold = ColdText::kLoad` ⇒ 片段为空的命中从存储读回正文（get_doc_view
    // 同一条读路径）再按本库分析器切片段（TextPlugin::highlight_snippets，与 LRU 命中同一条路）。
    // - 取哪段文字与原文 LRU 同口径：正文非空取正文，否则取第一个命名字段（纯 KV 写入的正文即 value）。
    // - 只认命中的那一版：读回的 ord ≠ 命中的 ord（文档已被覆盖 / 删除）⇒ 该条不补。
    // - 读回的原文 ⛔ 回填 LRU（批量看冷文档不把热条目挤出去）。
    // 代价：每条冷命中一次点查 + 一次分析。`kSkip` 与上面的三参版同义。线程安全：是（同上）。
    [[nodiscard]] std::expected<HighlightSearchResult, CaskFault>
    search_text_highlight(std::string_view query, std::size_t k,
                          const search::HighlightOptions& opts,
                          search::ColdText cold);

    // S80：用本库建库时定的分析器切 text（TextPlugin::analyze_tokens）。query_side =
    // true ⇒ 再加查询侧同义词展开（search_text 对查询串做的那一步）。只读、不过读屏障。
    // 未启用搜索 ⇒ kNoIndex；已关 ⇒ kClosed。线程安全：是。
    [[nodiscard]] std::expected<text::AnalyzedText, CaskFault>
    analyze_text(std::string_view text, bool query_side = false);
    // S80：已切好的 terms 的 N / Σdl / df（TextPlugin::term_stats）——先过读屏障（同
    // search_text：调用前的写入可见），数字与此刻 BM25 打分所用的逐位一致；删除后
    // 按段收敛、之前可能高估（见 text::TermStats）。field 空 ⇒ 默认字段（同 search_text），
    // 否则该命名字段（同 search_fields）。未启用搜索 ⇒ kNoIndex。线程安全：是。
    [[nodiscard]] std::expected<text::TermStats, CaskFault>
    term_stats(std::optional<std::string_view> field,
               std::span<const std::string_view> terms);

    // 同义词词典在 **open 时**经 `CaskOptions::synonym_map` 配置（不可变、并发安全）；
    // 运行期 setter 已移除（曾是配置项里唯一的竞态源，见 docs/design/thread-safety.md）。

    // S19-2：`search()` 访问器已删（shim 降级测试夹具）；查询走 Searcher
    // 门面或下方插件句柄。
    [[nodiscard]] bool has_search() const { return text_ != nullptr; }

    // ---- S19-1：插件句柄与读屏障（Searcher 门面的消费面，设计 §3.5）----
    // 查询前的 read-your-writes 读屏障（原私有 prepare_search 公开化）：
    // closed 检查 + flush 索引流水线（submitted ⇒ applied）。未启用搜索
    // 返回 kNoIndex。
    [[nodiscard]] std::expected<void, CaskFault> drain_plugins();
    // S45-5：索引与权威（OKI）逐 key 一致性核对（先过读屏障）。O(docmap 行数)
    // 次点查——诊断/离线工具用，勿放热路径。未启用搜索 → kNoIndex。
    // 注意：值为空且无向量/字段/meta 的文档不进索引（恢复路径口径），会计入
    // missing_in_index。
    [[nodiscard]] std::expected<IndexConsistencyReport, CaskFault>
    verify_index_consistency(std::size_t max_samples = 16);
    // ---- S45-2 测试接缝（生产代码不得调用）----
    // 关闭 key+LSN 裁决（对照组：乱序应用下必须观察到幽灵/复活文档）。
    void set_index_arbitration_for_test(bool on) {
        index_arbitration_.store(on, std::memory_order_relaxed);
    }
    // S45-4：索引提交前随机延迟 [0, max_us] µs（放大并发写同 key 的提交
    // 乱序窗口，让乱序裁决测试在真并发管线上稳定命中）。0 = 关闭。
    void set_submit_jitter_for_test(std::uint32_t max_us) {
        submit_jitter_us_.store(max_us, std::memory_order_relaxed);
    }
    // ---- S45-0 测试接缝（生产代码不得调用）----
    // close 等在途写的超时上界（默认 30s）。
    void set_close_wait_timeout_for_test(std::chrono::milliseconds t) {
        close_wait_timeout_ = t;
    }
    // 模拟「在途写线程被 kill」：持有期间 writes_in_flight_ 计 1；释放（析构
    // 返回值）即归还。返回值必须在 Cask 析构前释放。
    [[nodiscard]] std::shared_ptr<void> pin_write_gate_for_test() {
        writes_in_flight_.fetch_add(1, std::memory_order_seq_cst);
        return std::shared_ptr<void>(this, [](void* p) {
            static_cast<Cask*>(p)->writes_in_flight_.fetch_sub(
                1, std::memory_order_seq_cst);
        });
    }
    // 插件句柄（未启用搜索 = nullptr）。生命周期 = Cask open..close。
    [[nodiscard]] const text::TextPlugin* text_plugin() const {
        return text_.get();
    }
    // S32-M3：返回引擎契约基类（实现按 meta.vector_engine 定——HNSW/IVF）。
    [[nodiscard]] const vec::VectorEnginePlugin* vector_plugin() const {
        return vec_plugin_.get();
    }
    [[nodiscard]] const search::HybridSearcher* hybrid_searcher() const {
        return hybrid_ ? &*hybrid_ : nullptr;
    }
    // SearchError → CaskFault 翻译（Cask 门面与 Searcher 门面共享）。
    [[nodiscard]] static CaskFault search_error_fault(search::SearchError e);
    // S16-1：DocMap 宿主服务句柄（索引模式下非空；与插件借用的 docmap
    // 同一实例——所有权在 Cask，Text/Vector 插件借用）。
    [[nodiscard]] const std::shared_ptr<index::Index>& docmap() const {
        return docmap_;
    }

    // 索引读屏障：调用时刻之前分配的全部 LSN 均已应用（S45-3：改为等 LSN
    // 连续完成前缀，持续写入下不饿死；原「in_flight==0」谓词在持续写入下
    // 可能长时间不成立）。无界——搜索读己之写依赖（T8）。
    void flush_index() {
        // S58：merge_only 句柄不接受写，车道上不会有它提交的任务；其 next_ord
        // 在受控重建后才推进到数据末尾，等它只会无界挂住。
        if (opts_.merge_only) return;
        if (index_pool_ && index_lane_) {
            (void)index_pool_->wait_lsn(index_lane_,
                                        authority_->peek_next_ord());
        }
    }

    // fsync active data file。o_sync 模式下退化为 no-op。
    // 线程安全: **是**（S11-W1：内部 write_mu_，与 put/remove 互斥）。
    [[nodiscard]] std::expected<void, CaskFault> sync();

    // 强制关 active write file：丢掉 active data
    // 句柄、释放 bitcask.write.lock。Cask 仍可用——下次 put/delete 自动
    // 重新拿锁、新建 active file（对应 legacy bitcask:close_write_file 语义）。
    // 只读 / merge_only 句柄返回 kReadOnly。
    // 线程安全: **是**（S11-W1：内部 write_mu_，与 put/remove/sync 互斥）。
    [[nodiscard]] std::expected<void, CaskFault> close_write_file();

    // 线程安全: 是（只读 keydir + opts 快照）；不需任何锁。
    [[nodiscard]] StatusInfo status();
    // O(1) 估算「keydir 是否为空」。写过 key 后即使删光也不会再回 true。
    // 线程安全: 是（仅读 keydir info）；不需任何锁。
    [[nodiscard]] bool is_empty_estimate();
    // keydir 是否被某个 fold/iterator pin 住（影响 pending 表合并时机）。
    // 线程安全: 是（仅读 keydir info）；不需任何锁。
    [[nodiscard]] bool is_frozen();

    // 包装 decide()：返回是否需要 merge + 候选文件列表。
    struct NeedsMerge {
        bool needs;
        std::vector<std::string> files;
        std::vector<std::string> expired_files;
    };
    // 候选统计取实时 per-file 账本（与 status() 同源，含本次打开之后的覆盖写 /
    // 删除产生的死字节；S57）。merge_only 旁车：与写者同进程（共享 registry ⇒
    // 共享索引权威）时看到的就是写者的实时账本；跨进程时旁车打开不折叠数据、
    // 实时账本为空，退回上一个提交点的 v4 清单（S58 更正）。
    // 线程安全: 是（读 keydir info 拿快照 + 纯函数策略）；不需外部锁。
    [[nodiscard]] NeedsMerge needs_merge(std::uint64_t now_sec = 0);

    // 在指定文件上跑 merge。files 为空时先调 needs_merge。caller 自己负责
    // 外部调度 / 锁——这个方法只是把 run_merge 包了一层。
    // 6.4.0：files 非空时先过两道闸（kInvalidOption，不碰盘）：每个名字都得
    // parse 得出 data 文件 tstamp（此前不合形状的是静默跳过），且不得是当前
    // active 写文件（并它 = 收尾 unlink 掉 writer 正在追加的文件；先
    // close_write_file()）。C API bitcask_merge_files 走的就是这条。
    // 线程安全（S13-F7 统一措辞，对齐 thread-safety.md §7.6）: **是**。
    //   - KV 路径：merge 与并发 put/remove/get 安全——keydir 重定位是条件
    //     CAS（newest_put=false，S13-F1），收尾对 stuck 文件跳过 unlink 兜底；
    //     get 对 merge unlink 窗口有一次重查重试（S13-F5）。
    //   - 索引模式：merge 内的 compact/ckpt 序列化经索引池维护线程独占执行
    //     （S45-4：执行期间本库暂停应用）——段内倒排遍历与并发 add 无交错。
    // 锁要求: caller 须保证同一 dirname 上同时仅一次 merge 在跑。
    [[nodiscard]] std::expected<merge::MergeStats, CaskFault>
    merge(std::vector<std::string> files = {}, std::uint64_t now_sec = 0);

    // S13-D6：不停机备份到 dst_dir（不存在则创建）。流程：持 write_mu_ 关闭
    // active writer 关闭 → 快照文件清单 → 逐文件 hardlink（跨设备回退 copy）
    // data + bitcask.meta +
    // field.schema + keydir/search checkpoint（有则带上，加速备份目录首次
    // open）。sealed 文件不可变 ⟹ hardlink 即一致快照。
    // 备份目录可直接以只读或读写模式 open。
    // 锁要求：**caller 须保证 backup 与 merge 不并发**（merge 收尾会 unlink
    // 输入文件；与同目录 merge 的单实例约束同级）。与并发 put/get 安全
    // （put 被 write_mu_ 挡在备份期间外，get 不受影响）。
    [[nodiscard]] std::expected<void, CaskFault> backup(std::string_view dst_dir);

    // 手动 checkpoint（s13-review §P1 后续②）：把 keydir 快照 + search.ckpt
    // 主动落盘，把崩溃恢复的重放窗口收敛到「自本次调用以来的增量」——否则
    // ckpt 只在干净 close / merge 收尾保存，长期运行不重启的大库崩溃后要
    // 重放全部历史（10M 级库重分词 + HNSW 重建可达小时级）。调用节奏由
    // caller 决定（每 N 万写 / 定时 / 业务低峰），库内不做周期策略。
    // 保存顺序与 merge 收尾一致（成对性）：先落 keydir 快照（较早水位），
    // 后存 search.ckpt（覆盖必然 ≥ 快照水位）——并发写入下方向安全（下次
    // open 从快照水位重放尾部，重叠区由各索引 ord 自门幂等丢弃）。
    // 阻塞语义（S45-4）：① 有界等待本调用之前分配的 LSN 全部应用（LSN 前缀
    // 读屏障，持续写入下不饿死）；② 维护线程独占执行成对保存——期间本库暂停
    // 应用（写者照常提交，分片队列满后才被背压），覆盖水位 = 暂停时刻的 LSN
    // 连续完成前缀。两段各 30s 上界，超时返回 kIo。大库序列化可达秒~分钟级。
    // 纯 KV 库（无 search）只落 keydir 快照。
    // 线程安全: **是**。checkpoint 间由内部 ckpt_mu_ 串行；与 put/get 并发
    // 安全（不取 write_mu_）；与 close 并发由 WriteOpGate 收敛（close 等待
    // 本调用完成）。与 merge 收尾并发时快照/ckpt 为最后写者赢——两者内容
    // 皆自洽无损坏风险（ckpt 有 .prev 代际回退，快照损坏退全量 fold），但
    // 建议与 merge 同一运维线程串行调度。
    // 只读 / merge_only 句柄返回 kReadOnly。
    [[nodiscard]] std::expected<void, CaskFault> checkpoint();

    // S88（反馈 2026-12-28 no-auto-compaction）：一次调用的压缩——把下游原先要自己编排的
    // close_write_file → needs_merge → merge → checkpoint 收成一步，并当场回收：
    //   ① 封口 active（CompactOptions::seal_active；写锁不放）；
    //   ② 选文件（kPolicy = needs_merge 同一策略；kAll = 全部已封口文件）并 merge；
    //   ③ 检索库：独占维护上下文里按死文档占比回收 bm25 段（reclaim_segments）、按死节点占比
    //      重建向量索引（reclaim_vectors；② 已 merge 过则不重复——merge 收尾本就重建），同一闭包内
    //      成对保存 checkpoint——段清单提交、被回收段的文件随之删除、向量组件走 base（盘上缩小）；
    //      纯 KV 库只落 keydir 快照；
    //   ④ 删除退休 data 文件（不等下一次 checkpoint / merge / close）。
    // KV merge 本身不碰 bm25 段；段回收只在这里（任意阈值）与 checkpoint 静止点（live ≤ 1/2、
    // 每次至多一组）发生。没有写入的库同样能回收。
    // 线程安全：与并发 put/remove/get/检索安全——段换入与向量重建在维护线程独占执行（本库暂停应用，
    // 与 flush 同一静止点保证），查询经 pin / 图快照并发；merge 的并发契约同 merge()。
    // 锁要求：**compact 算一次 merge**——同一目录同时只许一次 merge / compact（含 merge_only 旁车）。
    // merge_only 旁车：只做 ②④（不封口、不碰段 / 向量、不写 checkpoint）。只读句柄 ⇒ kReadOnly。
    // 阻塞：merge + 段重写 + 向量重建 + checkpoint 的总时长；独占段各有 30 s 上界，超时 ⇒ kIo（merge 已完成的部分不回滚）。
    [[nodiscard]] std::expected<CompactReport, CaskFault>
    compact(const CompactOptions& co = {});

    // S88：逐段统计（已封口的 bm25 段；building 段不在内）。无检索索引 ⇒ kNoIndex；已关闭 ⇒ kClosed。
    // 线程安全：是（段清单快照 + 原子 live 计数；并发写入时是某一刻的近似值）。
    [[nodiscard]] std::expected<std::vector<text::SegmentStat>, CaskFault>
    segment_stats();

    // S88：向量索引统计（总条目 / 存活条目 / 盘上字节）。无检索索引 ⇒ kNoIndex；检索库但没配向量
    // ⇒ kInvalidOption（同 search_vector）；已关闭 ⇒ kClosed。只读句柄可用。
    // 线程安全：是（索引快照 + 批量 is_live；并发写入时是某一刻的近似值）。代价 O(条目数)。
    [[nodiscard]] std::expected<VectorStats, CaskFault> vector_stats();

    // 线程安全: 是；不需任何锁。返回的 CaskIter 自身非线程安全。
    [[nodiscard]] std::unique_ptr<CaskIter> make_iter() {
        return std::make_unique<CaskIter>(this);
    }

    // S33-5：有序 Range 迭代器（语义/契约见 CaskRangeIter 类注释）。
    // OKI 不可用按成因拆码：merge_only 不建读视图 → kNoIndex；打开恢复
    // /运行期受控重建失败（试建而败，IO/环境问题）→ kIndexRebuildFailed。
    // RO 打开可从 data 建内存读视图，不写 run/manifest。
    // 线程安全: 是（可多线程各自 make 并发迭代）；返回的迭代器自身非线程安全。
    [[nodiscard]] std::expected<std::unique_ptr<CaskRangeIter>, CaskFault>
    make_range_iter(const RangeOptions& opts);

    [[nodiscard]] std::string_view dirname() const noexcept { return dirname_; }
    [[nodiscard]] oki::IndexAuthority& index_authority() noexcept { return *authority_; }

    // S36-5 B1 诊断：active data file 已知持久（fsync 过）的字节上界
    // （水位由 DataFile 自维护，见 data_file.hpp durable_bytes）。
    // 不变量（B1 收口）：checkpoint()/OKI flush 返回后，快照与 run 引用的
    // active 字节 ≤ 此值（引用不跑赢持久）。测试观测点。
    [[nodiscard]] std::uint64_t active_durable_bytes() const noexcept;
    [[nodiscard]] const CaskOptions& options() const noexcept { return opts_; }

private:
    friend class CaskIter;
    friend class CaskRangeIter;  // S76：range 取值按视图位置读（read_located）

    std::string dirname_;
    CaskOptions opts_;

    // 字段名 ↔ id 注册表（#1）：put_doc 把多字段名 intern 成 id 写进 DocValue。
    // open/upgrade 时加载 <dir>/field.schema。
    FieldSchema field_schema_;

    // keydir（多个 Cask 可能通过 registry 共享同一个）
    std::shared_ptr<oki::IndexAuthority> authority_;
    // 非拥有指针：IndexRegistry 由 Erlang/NIF 层创建和销毁，Cask 仅借
    // 用以调 acquire/release。close() 时 release 后置 nullptr，不 delete。
    oki::IndexRegistry* registry_ = nullptr;
    std::string authority_name_;

    // 当前 active write file。只读 / merge_only 时为 nullptr。
    // shared_ptr:读路径(read_file)可能在锁外持有 active 句柄,roll/close
    // 时旧对象由在途读者的引用计数续命,不会析构正在被 pread 的对象。
    std::shared_ptr<fileops::DataFile> active_data_;
    // S13-F4：atomic——写者仅持 write_mu_、读者（read_file/needs_merge/
    // CaskIter::pin_files）持 read_cache_mu_ 或无锁，双方无公共锁、无
    // happens-before。值仅作提示（读到陈旧值最多多开一次文件句柄，良性），
    // relaxed 序即可，但按 C++ 内存模型必须是原子避免 UB/TSan 报告。
    std::atomic<std::uint32_t> active_file_id_{0};
    // P4 组提交计数：自上次 fsync 以来的写次数。写路径单线程（caller 串行），
    // 无需原子。sync_every_n>0 时由 maybe_group_commit() 维护。
    std::uint32_t writes_since_sync_ = 0;


    // S11-W1：写路径互斥——把「调用方串行化所有写」的外部契约**内化**为内部锁，
    // 使同一 Cask 可被多线程并发写而不损坏数据（通用 C++ 库定位，
    // docs/design/thread-safety.md）。覆盖 put/remove/put_doc/sync/close_write_file
    // 的整个写序列（含内部 ensure_active_writer/roll_active/maybe_group_commit/
    // write_and_keydir）。保护对象：active_data_ 的 current_offset_/write_buf_/
    // batch_buf_、writes_since_sync_、active_file_id_ 等写态。
    // 锁序：write_mu_ 最外层 → 内部再取 read_cache_mu_/keydir 锁；**读路径不取
    // write_mu_**（get/搜索保持无锁/共享锁，吞吐不变）。merge 不取本锁（写自有
    // 输出文件，经 keydir shared_mutex 协调，与写并发）；flush_index 不取本锁
    // （读/写共用、IndexPool flush 自带 cv 同步）。
    std::mutex write_mu_;

    // S11-W3：生命周期 fail-fast 标志。close() 置位后,公共方法入口检查 → 返回
    // 错误码而非解引用已释放的 authority_/search_/active_data_（UB）。这是**尽力
    // 而为的 fail-fast**,非完整 rundown：已在途的操作与 close() 并发仍是 caller
    // 责任（契约：close 时刻无在途调用）。close() 用 exchange 兼作幂等门。
    std::atomic<bool> closed_{false};
    [[nodiscard]] bool is_closed() const noexcept {
        return closed_.load(std::memory_order_acquire);
    }

    // H1（s13-review §P1）：在途写操作计数。写路径（put/put_batch/remove/
    // put_doc）与 checkpoint() 在整个调用期间持有 WriteOpGate——含释放
    // write_mu_ 之后的索引提交尾段。close() 置 closed_ 后等待归零，才注销 index lane /
    // 清空 index_pool_ 指针；否则锁外的 submit_index_task 可能解引用已
    // erase 的 lane（UAF）。这是对「close 时刻无在途调用」契约（见上）的
    // 防御性收敛：违约的并发 close 从 UB 变为阻塞等待写者退出。收敛性：
    // 池由 registry 持有、close 不停池，队列背压中的 push 必然返回；
    // closed_ 置位后新写者在入口检查处退出，计数单调排空。
    // 内存序：fetch_add/fetch_sub 与 close 侧 load 均 seq_cst——写者
    // 「inc 后读 closed_」与 close「写 closed_ 后读计数」构成 store-buffer
    // 形状，RMW 的全序 + seq_cst load 保证两侧不会同时读到旧值。
    // checkpoint() 调用间互斥（并发手动 checkpoint 串行化；ckpt 文件的实际
    // 写入统一在 reducer 线程 RunFn 内做，见 checkpoint()/S14-1 注释）。
    // 不与 write_mu_ 交叉：checkpoint 不取 write_mu_，写路径不取本锁。
    std::mutex ckpt_mu_;

    // S14-1/S31.5 自动 checkpoint 状态。inflight：防重入（一次只挂一个
    // RunFn），RunFn 完成时清；last_ckpt_ord_：上次 ckpt 覆盖水位（open 末尾
    // 初始化为当前 next_ord，RunFn/checkpoint() 保存成功后推进），增量 =
    // peek_next_ord − 本值，达 opts_.auto_checkpoint_min_docs 即提交
    // （S31.5:ord 增量自锚点,原 roll-pending 标记退役）。
    std::atomic<bool> auto_ckpt_inflight_{false};
    std::atomic<std::uint64_t> last_ckpt_ord_{0};
    // 写路径释放 write_mu_ 后调用（WriteOpGate 持有中 → close 竞态安全）：
    // 消费 pending 标记，增量达阈值则 fire-and-forget 提交 ckpt RunFn。
    void maybe_submit_auto_checkpoint();
    // S88：checkpoint() 的主体（不含入口的 drain / 只读检查 / WriteOpGate）。in_exclusive 非空时
    // 在成对保存的同一个独占闭包里、保存之前执行（compact 的段回收）。前置：持 ckpt_mu_。
    std::expected<void, CaskFault> checkpoint_locked(
        const std::function<void()>& in_exclusive);

    // IndexPool 分发闭包的命名方法（原 register_lib 内联 lambda 体提取）。
    // lambda 退化为薄捕获委托——逻辑可独立测试，消除契约测试里的闭包复刻。
    // S45-4：宿主索引分发（规则 R 裁决 + docmap + 分片/串行插件扇出）。车道
    // 回调委托于此；配置在注册车道前完成，之后只读。
    IndexDispatcher dispatcher_;
    // S45-2 规则 R（designs/index-pipeline-unordered-design-zh.md §4.1）：写任务
    // (key, ord) 仅当应用时刻仍是该 key 的最新版本才生效。权威 = OKI（写线程
    // 先更新 OKI 再提交索引任务 ⇒ 任务到达时权威至少已含它自己）。OKI 不可判定
    // （受控重建中 / 点查未开）时放行，退由各结构的 LSN 守卫兜底。
    [[nodiscard]] bool index_put_is_current(std::string_view key,
                                            std::uint64_t ord) const noexcept;
    void on_index_worker_error() noexcept;

    // S14-7：成对保存——search.ckpt（delta 或 base）+ keydir 推进的统一
    // 入口。delta 路径把 keydir 元数据（水位/标量/fstats，caller 于提交
    // 时刻构建）内联进 delta 文件（**同文件原子成对**，无写序窗口，且
    // 不再另写旧 KV 快照——它曾是 delta 时代 per-save I/O 的
    // 大头）；base 路径照旧全量快照（先 ckpt 后快照）。
    // S17-3 改造为 P3：先写 per-component 段（docmap/bm25/vec），再写
    // manifest（commit point），最后才写 keydir 快照（仅 base 路径）。
    bool save_search_ckpt_paired(
        const std::string& path, std::uint64_t wm,
        const std::optional<std::vector<
            std::pair<std::uint32_t, std::uint64_t>>>& wms,
        const std::vector<std::byte>& authority_delta);

    // S17-3 显式 commit 入口：先 per-component base（或 delta），再写
    // manifest 作为 commit point，最后 base 路径下写 keydir 快照。
    // delta 路径不写 keydir 快照（元数据已内联进 delta 文件）。返回
    // manifest 是否成功提交。
    bool save_checkpoint_paired(
        const std::string& dir, std::uint64_t wm,
        const std::optional<std::vector<
            std::pair<std::uint32_t, std::uint64_t>>>& wms,
        const std::vector<std::byte>& authority_delta);

    // S17-2:当前 manifest。save 时按组件结果更新；load 时初始化。每组件
    // 链状态也镜像一份（各插件内部维护，Cask 在 commit 时同步）。
    bitcask::Manifest current_manifest_;

    // S18-2：docmap 组件链状态镜像（宿主直驱 docmap 持久化后，替代原
    // SearchLayer comp_*[kDocmap]）。组件文件写成功即推进——独立于 manifest
    // commit 成败：manifest 写失败后重试续写 .d{seq+1}，链走 .d1..dN 完整
    // 重放（与旧 SearchLayer 行为一致，防止已清空的删除日志丢失）。
    bitcask::ManifestEntry docmap_chain_{};

    std::atomic<std::uint32_t> writes_in_flight_{0};
    // S45-0：close() 改为有界轮询，不再 atomic::wait——析构无需 notify
    // （单线程连续写时每次析构都归零，原 notify_all 是每写一次的白付调用）。
    // 握手不变：写者先加计数再查 closed_，close 先置 closed_ 再读计数（seq_cst）。
    struct WriteOpGate {
        Cask* cask;
        explicit WriteOpGate(Cask* c) : cask(c) {
            cask->writes_in_flight_.fetch_add(1, std::memory_order_seq_cst);
        }
        WriteOpGate(const WriteOpGate&) = delete;
        WriteOpGate& operator=(const WriteOpGate&) = delete;
        ~WriteOpGate() {
            cask->writes_in_flight_.fetch_sub(1, std::memory_order_seq_cst);
        }
    };
    // S45-0：close 等在途写的上界（默认 30s；测试注入毫秒级以覆盖超时路径）。
    std::chrono::milliseconds close_wait_timeout_{std::chrono::seconds(30)};

    // 按 file_id 缓存的 DataFile 读句柄。read 路径懒打开。
    // 多读者并发，read_cache_mu_ 保护 unordered_map 本身；DataFile 内部
    // 的 pread 是 thread-safe 的。
    mutable std::shared_mutex read_cache_mu_;  // 命中走共享锁;lazy open/清理走独占（const 内省也需锁）
    // P9:近似 LRU read 句柄缓存。值含 atime(命中在共享锁下置位,近似 LRU);
    // 超 opts_.max_read_handles 时在独占锁下淘汰最旧的**空闲**(use_count==1)
    // 句柄——在途读者持 shared_ptr 续命,fd/mmap 随最后引用析构才释放(与
    // O10/merge-unlink 同模式)。atomic atime 非可移/拷,unordered_map 节点
    // 稳定(rehash 不移动节点),emplace 原地构造即可。
    struct ReadHandle {
        std::shared_ptr<fileops::DataFile> df;
        mutable std::atomic<std::uint64_t> atime{0};
        ReadHandle(std::shared_ptr<fileops::DataFile> d, std::uint64_t a)
            : df(std::move(d)), atime(a) {}
    };
    std::unordered_map<std::uint32_t, ReadHandle> read_files_;
    std::atomic<std::uint64_t> read_clock_{0};  // 近似 LRU 单调访问计数

    // 目录锁。read_write 模式下是 bitcask.write.lock（live writer 持有），
    // merge_only 模式下是 bitcask.merge.lock（merger 跟 writer 并行）。
    std::optional<lock::FileLock> write_lock_;

    // merge_only 模式下，open 时从 write.lock 里读出来的「live writer 的
    // active file id」。needs_merge 用它把 live writer 正在写的文件从候选
    // 里排除——不能并别人正在写的文件。
    // 0 表示「没探测到 live writer」（保守：不额外排除）。
    std::uint32_t merger_writer_active_id_ = 0;

    // bitcask.meta 配置（open 时读写）
    meta::MetaConfig meta_config_{};
    // S62：目录已到 v7（可写字符串数组 meta）——写路径快判，免每次持锁读纪元。
    std::atomic<bool> meta_multivalue_{false};
    // S62：把 bitcask.meta 懒升到 v7（持 write_mu_；已是 v7 则只置标志）。调用方须在
    // 含数组值的记录进入写缓冲之前调用，且调用时不得持有 write_mu_。
    [[nodiscard]] std::expected<void, CaskFault> ensure_multivalue_epoch();

    // S16-1：DocMap 宿主服务（ord↔ext/live/meta 身份表）。Cask 持有、
    // Text/Vector 插件借用（设计 §4：docmap 属「文档身份」域而非「搜索」域）。
    // reducer 先于插件 apply 它（S16-2）。
    std::shared_ptr<index::Index> docmap_;

    // 搜索插件（enable_search 时创建）。
    // S19-2：Cask 直持插件（SearchLayer shim 已降级为测试夹具）。声明序 =
    // 析构逆序：hybrid_ 引用两插件须先析构；插件借用 docmap_（shared_ptr）。
    // S32-M3：向量引擎工厂（meta_config_.vector_engine 分发；cask.cpp 定义，
    // open 与 upgrade 两条构造路径共用）。
    [[nodiscard]] std::unique_ptr<vec::VectorEnginePlugin>
    create_vector_plugin(const search::SearchLayerConfig& scfg) const;

    std::unique_ptr<text::TextPlugin>  text_;
    // S32-M3：引擎契约基类持有（工厂按 meta_config_.vector_engine 实例化；
    // legacy 统一 ckpt 路径以 engine==kHnsw 为门 static_cast 取具体类型）。
    std::unique_ptr<vec::VectorEnginePlugin> vec_plugin_;
    std::optional<search::HybridSearcher> hybrid_;
    // S14-4 legacy 全局 rebase 标志（自 shim 迁来）：管 docmap base 决策 +
    // 收链联动（force_ckpt_rebase 同步两插件自持标志）。
    std::atomic<bool> ckpt_rebase_needed_{true};

    // S18-5：插件分发表 = {TextPlugin, VectorPlugin}（实体归 search_ 持有，
    // 指针注册；注册序 = reducer 扇出序 = 原 reduce_apply 内顺序）。
    std::vector<plugin::CaskPlugin*> plugins_;

    // S18-5：plugin::PluginHost 落地——read_at（重建/回填读回）、
    // run_serialized（RunFn 通道正式化：reducer 静止点串行，S18-7 merge
    // 收尾经此变异单写者状态）、log。生命周期 = Cask（覆盖插件 open..close）；
    // S18-6 经 OpenContext 注入插件。
    class CaskPluginHost final : public plugin::PluginHost {
    public:
        explicit CaskPluginHost(Cask* c) : cask_(c) {}
        std::optional<std::string> read_at(plugin::RecordLoc loc) override;
        void run_serialized(std::function<void()> fn) override;
        void log(plugin::LogLevel level, std::string_view msg) override;
    private:
        Cask* cask_;
    };
    CaskPluginHost plugin_host_{this};

    // S6-P3: 索引双池现由 registry 共享所有（非本 Cask 拥有）。index_pool_
    // 是借用指针（= registry_->index_pool()）；index_lane_ 是本库在共享池里
    // 注册的车道句柄（register_lib 返回，close 时 unregister_lib）。
    IndexPool* index_pool_ = nullptr;
    IndexLane* index_lane_ = nullptr;
    // indexed worker 异常计数器：catch(...) 时 fetch_add(1)；非零 = 索引可能漂移
    std::atomic<std::uint64_t> index_errors_{0};
    std::atomic<bool> index_arbitration_{true};          // S45-2（测试可关：对照组）
    std::atomic<std::uint32_t> submit_jitter_us_{0};     // S45-4（仅测试）

    // T3: 提交索引任务到 IndexPool（异步索引）。背压由 IndexPool 的有界
    // 队列提供：队列满（capacity 10240）时 submit 内部的 push 阻塞写线程，
    // 自然限速，避免任务无限堆积撑爆内存。
    // H1（s13-review §P1）：常规路径（put/put_batch/remove/put_doc 的
    // Add/Delete）在 **write_mu_ 释放之后** 调用——背压只阻塞本写者，
    // 不冻结其他写路径。失败补偿的 Skip（OrdSkipGuard/写内重试）可能仍在
    // 锁内提交（罕见路径，可接受）。锁外调用由 WriteOpGate 保护，close()
    // 等其归零后才清 index_pool_/index_lane_。
    void submit_index_task(IndexTask task);

    // S13-D7：日志上报（best-effort：未配置 log_fn 为 no-op；回调抛出被吞）。
    void log(CaskOptions::LogLevel lvl, std::string_view msg) const noexcept {
        if (!opts_.log_fn) return;
        try {
            opts_.log_fn(lvl, msg);
        } catch (...) {
            // 回调契约不得抛出；违约吞掉，日志不能反过来搞挂引擎。
        }
    }
    void log_warn(std::string_view msg) const noexcept {
        log(CaskOptions::LogLevel::kWarn, msg);
    }
    void log_error(std::string_view msg) const noexcept {
        log(CaskOptions::LogLevel::kError, msg);
    }

    // S13-F2: ord 泄漏守卫。写路径 alloc_ord 后、真任务提交前的任何错误
    // return 都必须让该 ord 记完成——否则 LSN 连续完成前缀永久停住，读屏障
    // （flush_index / 搜索）与 checkpoint 挂住。S45-4：析构时未 disarm 则
    // complete_index_ord（直接记完成：不排队、不分配、不抛）；真任务
    // （Add/Delete）已覆盖该 ord 后调 disarm()。以下 P5/P6 记录为历史背景
    // （彼时补洞靠提交 Skip 任务，可抛 bad_alloc）。
    //
    // P5-MEM-1：析构隐式 noexcept，但 IndexTask::make（buf 分配）与
    // submit_index_task→queue_.push（TBB 有界队列内部分配）均可抛 bad_alloc。
    // 若在栈回退（另一异常正在传播，如 submit 首次抛出触发本 guard 析构）中
    // 再次抛出，直接 std::terminate。此处吞掉分配异常：代价是极端 OOM 下泄漏
    // 该 ord，收益是避免不可恢复的进程终止。
    //
    // P6-MEM-1 修正：原注释称该泄漏「可恢复——checkpoint/close 走 30s 超时
    // 路径」，**对 ord 成立，但当时漏了 in_flight**——首次抛出的那次
    // submit 已递增 in_flight（IndexPool::submit 内 push 之前），本 catch
    // 救不了它，而 close 路径的 flush 当时无超时 → 永久挂死。现已双向闭合：
    // ① IndexPool::submit 自身补偿 dec_in_flight 后重抛（根因）；
    // ② unregister_lib 的 flush 有界 30s（兜底）。故此处泄漏的 ord 只在
    // reducer 留一个空洞，不再阻塞拆卸。
    struct OrdSkipGuard {
        Cask* cask;
        std::uint64_t ord;
        bool armed = true;
        OrdSkipGuard(Cask* c, std::uint64_t o) : cask(c), ord(o) {}
        OrdSkipGuard(const OrdSkipGuard&) = delete;
        OrdSkipGuard& operator=(const OrdSkipGuard&) = delete;
        void disarm() { armed = false; }
        ~OrdSkipGuard() {
            if (!armed) return;
            cask->complete_index_ord(ord);
        }
    };
    // S45-3：失败/不进索引的 LSN 记完成（原各处手工提交 Skip 的收口点）。
    // noexcept——可在析构函数里调用；内部吞异常（OOM 时 ord 泄漏，依赖下游
    // 有界等待兜底）。
    void complete_index_ord(std::uint64_t ord) noexcept;
    // S45-3：本库索引的 LSN 连续完成前缀——ckpt 覆盖水位必须在**执行时刻**
    // 由此取得（提交时刻的 peek_next_ord 会把尚未应用的 LSN 计入覆盖，配合
    // 重放门的「< 水位即已在」语义会丢索引）。无车道（纯 KV / 恢复期）时
    // 退化为 peek_next_ord。
    [[nodiscard]] std::uint64_t index_coverage() const;
    // S45-4：共享索引池的分片数 / key 所属分片（无 registry = 1 / 0）。
    [[nodiscard]] unsigned index_shard_count() const;
    [[nodiscard]] unsigned index_shard_of(std::string_view key) const;
    // S45-4：独占执行 fn（维护线程，按库暂停应用）并有界等待其完成。
    // 返回 0=超时 / 1=fn 返回 true / 2=fn 返回 false 或抛异常。前置：
    // index_pool_ && index_lane_。
    int run_exclusive_and_wait(std::function<bool()> fn,
                               std::chrono::milliseconds timeout);

    // S7-4: 批量搜索公共骨架（去 search_*_batch 三方法的重复）。
    //   ① 空批早退；② 一次 prepare_search()（flush，覆盖全批）；
    //   ③ require_vector 时校验 vector_dim；④ N 条查询经共享 Search 池并发跑，
    //      保序写各自结果槽（槽间不重叠 → 无锁）。
    // run_one(i) 执行第 i 条查询并返回其结果（含 expected 错误）。
    [[nodiscard]] std::vector<std::expected<TextSearchResult, CaskFault>>
    run_search_batch(
        std::size_t n, bool require_vector,
        const std::function<
            std::expected<TextSearchResult, CaskFault>(std::size_t)>& run_one);

    // S8-R3: 单条搜索公共骨架（去 9 个 search_* 单查询方法的重复）。
    //   prepare_search()（flush）→ require_vector 时校验 vector_dim → run() 跑内核
    //   → 失败经 search_fault 把 SearchError 翻译成 CaskFault → 包成 TextSearchResult。
    // S9-P2-d：run() 返回 expected<vector<SearchHit>, SearchError>（强类型错误），
    //   不再由 caller 静态指定 err_kind——边界统一翻译，消除 leaky abstraction。
    [[nodiscard]] std::expected<TextSearchResult, CaskFault>
    run_search_one(
        bool require_vector,
        const std::function<
            std::expected<std::vector<search::SearchHit>, search::SearchError>()>& run);

    // S43-9：OKI manifest 本身就是提交点；关闭/merge 收尾不再另写
    // BCKS。保留空操作以收敛历史调用点。
    void write_authority_snapshot() noexcept;
    [[nodiscard]] bool commit_oki_cut() noexcept;
    void write_authority_snapshot(
        const std::vector<std::pair<std::uint32_t, std::uint64_t>>& wms) noexcept;

    // S33-4：OKI 恢复收尾（缺口检查 + 全量重建；实现见 cask_recovery.cpp）
    // 与写路径阈值 flush（memdelta 达阈值时同步落 run，罕见且有界）。
    void finish_oki_recovery(bool snap_loaded,
                             std::uint64_t snap_next_ord) noexcept;
    // S43-3：健康 BCOM v4 + 有效 run 的 data-only streaming recovery。
    // 成功返回 true 并直接结束 load_authority_from_disk；false 表示该目录
    // 交回传统全量 fold / rebuild 兜底（search 模式与旧 manifest 等）。
    [[nodiscard]] bool try_data_only_recovery(
        const std::vector<fileops::DataFileEntry>& entries);
    // S43-1：运行期 OKI 冷路径不可用时的受控降级重建。持 authority 写者
    // 屏障扫 data（唯一持久真相），产出 v3 单 run；期间 rebuilding 标志
    // 让其他读者显式失败，而不是误判 NotFound 或继续走坏索引。
    [[nodiscard]] bool rebuild_oki_from_data() noexcept;
    [[nodiscard]] bool oki_manifest_consistent() const;
    // S43-5：写路径使用 OKI 前的可信视图门。旧 Level A / 未加载态先做
    // 一次 data 受控重建；失败必须显式报 kIndexCorrupt，不能退回哈希
    // 语义或把 unavailable 当 miss。
    [[nodiscard]] bool ensure_oki_for_write() noexcept;
    enum class RebuildOutcome { kRebuilt, kBusy, kFailed };
    [[nodiscard]] RebuildOutcome run_controlled_rebuild(bool wait,
                                                        bool force) noexcept;
    // S59：定位指向的数据文件在盘上已不存在（跨进程 merge_only 旁车合并后删了
    // 输入文件，本句柄内存索引不知道那次搬迁）⇒ 一次等待式受控重建（从 data
    // 重建，合并输出就在 data 里）。返回 true = 已重建，调用方重查定位重试；
    // 文件还在（真 I/O 错误）/ merge_only / 重建失败 ⇒ false。
    [[nodiscard]] bool heal_stale_location(std::uint32_t file_id) noexcept;

    // S76：按 OKI 视图行的位置读一条记录——CaskIter（全表扫描）与 CaskRangeIter
    // 共用。先映射读、界外退回 pread；key / ord 与视图行自证；DocValue 的 TTL、
    // meta filter 在这里判；位置陈旧（merge 搬走 / 跨进程旁车合并删了文件）时按
    // S59 重查、必要时重建一次再按新位置重读。kSkip = 该行不交出（TTL 过期、
    // filter 不通过、记录是墓碑而调用方不看墓碑）；kSuperseded = 这个版本已读
    // 不到（merge 合并掉了），而该 key 有更新的版本。span 借 holder / owned。
    // 只读成员，可并发调（range 预取的多个线程同时用）。
    struct LocatedRecord {
        std::span<const std::byte> key;
        std::span<const std::byte> value;   // DocValue text 段；墓碑时是记录原值
        std::span<const std::byte> meta;    // want_meta 时填
        bool tomb = false;
        std::uint64_t tstamp = 0;
        std::uint32_t file_id = 0;          // 最终读到的位置（重定位后可能变）
        std::uint64_t offset = 0;
        std::uint32_t total_sz = 0;
        std::shared_ptr<fileops::DataFile> holder;
        std::optional<fileops::ReadRecord> owned;
    };
    enum class LocatedStatus { kHit, kSkip, kSuperseded };
    using PinnedFiles =
        std::unordered_map<std::uint32_t, std::unique_ptr<fileops::DataFile>>;
    [[nodiscard]] std::expected<LocatedStatus, CaskFault>
    read_located(std::string_view key, std::uint64_t ord, const oki::RowLoc& loc,
                 const PinnedFiles* pinned, bool see_tombstones,
                 const meta::MetaFilter* filter, bool want_meta,
                 LocatedRecord& out);
    // 运行期重建一次只允许一个执行者；读者看到 true 时必须返回显式
    // 索引不可用/损坏错误，禁止当 miss。
    std::atomic<bool> oki_rebuilding_{false};
    // S43-5：写入口共享同一受控重建窗口。后续写者等待重建完成后重读
    // 状态，而不是把“正在自愈”误报成索引损坏。
    std::mutex oki_rebuild_mu_;
    std::condition_variable oki_rebuild_cv_;
    // OKI 试建而败的记账——make_range_iter 据此把「不可用」拆成
    // kIndexRebuildFailed（可写 open 重建 / 只读 open 建内存读视图失败）vs
    // kNoIndex（merge_only 本就不建；S54：只读打开会建内存读视图，不属此类）。open 期单线程置位，此后只读；loaded_ 置真后不会再翻回，
    // 故不可用性（连同本标志）在 open 期定型。
    std::atomic<bool> oki_rebuild_failed_{false};
    // B4：延迟删除队列——merge 输入退休而非当场 unlink（文件留在原路径，
    // 惰性重开的 ENOENT 假失败窗口从源头消失；O10 的临界区文件系统操作
    // 一并退役）。排水点 = 下次 merge 开始 / checkpoint 入口 / close——
    // 上一代在途读者（单次 get 是 µs 级）届时早已完成。崩溃丢队列无害
    // （退休文件即普通 data 文件，恢复 LWW/ord 门正确处理，后续 merge
    // 自愈收编）。空间回收因此**延后一拍**（下一个落点），CHANGELOG 已注。
    std::mutex retired_mu_;
    std::vector<std::string> retired_files_;  // data 路径（S43-8 起 data-only）
    void retire_files(std::vector<std::string> paths) noexcept;
    void drain_retired_files() noexcept;

    void maybe_flush_oki() noexcept;            // 前置：write_mu_ 已持有
    void maybe_flush_oki_unlocked() noexcept;   // 锁外站点包装（自取锁）
    // S14-1：水位捕获与快照写入拆分。RunFn 路径（checkpoint()/自动 ckpt）
    // 必须在**提交时刻**（writer 侧）捕获字节水位、reducer 执行时刻写快照
    // 本体——执行时取水位会被并发写者推进，反转「authority_covered ≤
    // search_covered」保存序不变量（路线 A §4），fold 跳过 search 未覆盖区。
    [[nodiscard]] std::optional<
        std::vector<std::pair<std::uint32_t, std::uint64_t>>>
    collect_snapshot_watermarks() const noexcept;
    // S70：同上，但活跃文件不在这里 fdatasync——水位取它此刻的大小，(文件 id,
    // 大小) 写进 *defer_active，由调用方在闸门外同步后再使用水位（commit_oki_cut）。
    [[nodiscard]] std::optional<std::vector<std::pair<std::uint32_t, std::uint64_t>>>
    collect_snapshot_watermarks(std::pair<std::uint32_t, std::uint64_t>* defer_active) const noexcept;

public:
    // 访问共享 IndexPool（借用自 registry）
    [[nodiscard]] IndexPool* index_pool() { return index_pool_; }

    // 内部辅助
    [[nodiscard]] std::expected<void, CaskFault> load_authority_from_disk();
    // 15.4.2：同目录已有句柄时，键值权威直接共用，检索侧仍须自己装载（checkpoint +
    // 从 data 重放）。期间别的句柄可以照常读写、合并。
    [[nodiscard]] std::expected<void, CaskFault> load_search_for_shared_authority();
    // 向共享索引池注册本库车道，并登记到同目录的车道表。
    void register_index_lane();
    [[nodiscard]] std::expected<void, CaskFault> ensure_active_writer();

    // P4：组提交。每次写后调用；sync_every_n>0 且累计写数达阈值时 fsync 一次
    // active data file 并清零计数。force=true（close/sync 收尾）则只要有未落盘
    // 写就立即 fsync。o_sync 模式或 sync_every_n==0 时为 no-op。
    [[nodiscard]] std::expected<void, CaskFault> maybe_group_commit(bool force = false);
    [[nodiscard]] std::expected<void, CaskFault> roll_active_if_needed(std::size_t about_to_write);
    // 无条件 finalize 当前 active writer 并开新一轮（新 file_id）。
    // put() 在 keydir.biggest_file_id 被并发 merger 顶过去时调用——
    // 必须放弃当前文件，让出 file_id 单调递增的不变量。
    [[nodiscard]] std::expected<void, CaskFault> roll_active();
    [[nodiscard]] std::shared_ptr<fileops::DataFile>
    read_file(std::uint32_t file_id);
    // P9：read_files_ 超 max_read_handles 时淘汰最旧空闲句柄。
    // 调用方须已持 read_cache_mu_ 独占锁。
    void evict_read_handles_locked();

    // ---- open() 拆分出来的私有阶段 ----

    // T2.4:open 阶段一——锁分配(writer / merger / 只读不锁)。
    // 出错时返回 unexpected,失败路径由 caller 回滚(RAII 自管)。
    [[nodiscard]] std::expected<void, CaskFault> acquire_open_locks();

    // T2.4:open 阶段二——bitcask.meta 读取或创建(决定 KV / 索引模式、
    // 向量配置一致性校验)。必须先于搜索插件创建。
    [[nodiscard]] std::expected<void, CaskFault> check_or_create_meta();

    // T2.4:open 阶段三——搜索插件（Text/Vector）+ IndexPool 创建(只在 search_config
    // 配置时启动 worker)。opts 是 caller 的选项快照,内含 search_config。
    [[nodiscard]] std::expected<void, CaskFault>
    create_search_infra(const CaskOptions& opts);

    // P14e/P14b:加载 keydir 快照 + search.ckpt 分段快照。snap_loaded=true
    // 表示搜索索引健康（全段 CRC 通过）且 keydir 快照可用 → fold 阶段从
    // keydir 水位起跳过已覆盖字节。snap_wms 是每文件水位表。
    struct RecoverySnapshots {
        bool snap_loaded = false;
        std::vector<std::pair<std::uint32_t, std::uint64_t>> snap_wms;
        // S33-4：快照自身的 next_ord（**链重放之前**捕获）。快照字节水位
        // 跳过的行 ord 全部 < 此值——OKI 缺口检查（wm < 此值 → 重建）用。
        std::uint64_t snap_next_ord = 0;
        // S45-5：重放起点——replay_floor_of(min(docmap/各插件覆盖水位))；任一
        // 组件未载入 = 0（全量重放）。fold 跳过 ord 低于它的记录（免重分析）。
        std::uint64_t replay_floor = 0;
        // min(docmap/各插件覆盖水位) 本身(未减 kReplayFloorMargin);任一组件未载入 = 0。
        // post-recovery 回存的阈值只数它之上的文档(见 replay_search_from_data ①)。
        std::uint64_t replay_wm = 0;
    };
    [[nodiscard]] std::expected<RecoverySnapshots, CaskFault>
    load_recovery_snapshots();
    struct SharedDirScan {
        std::unordered_map<std::uint32_t, std::uint64_t> done;
        bool vanished = false;
    };
    // 检索侧恢复重放（原 load_authority_from_disk 的 pass 2）。shared_dir = 同目录
    // 有别的句柄开着：文件可能正被追加，活跃文件的末尾按「没写完」处理。
    // scan 非空时（shared_dir）：列目录之后被并发合并删掉的文件跳过并置 scan->vanished，
    // 调用方重新列目录再来；scan->done 记各文件已读到的大小，没再变大的不重读。
    [[nodiscard]] std::expected<void, CaskFault>
    replay_search_from_data(const std::vector<fileops::DataFileEntry>& entries,
                            const RecoverySnapshots& recovery, bool shared_dir,
                            SharedDirScan* scan);

    // checkpoint delta 链重放钩子——把 delta 行/删除/authority 元数据应用到
    // authority，推进恢复水位。S18-2：类型换 index::（docmap 持久化归宿主，
    // 钩子只被 index::load_docmap 消费）。
    void replay_delta_to_authority(
        const std::vector<index::DocmapDeltaRow>& rows,
        const std::vector<index::DocmapDeltaRemoval>& rems,
        std::span<const std::byte> authority_meta,
        RecoverySnapshots& recovery);

    // S17-5:legacy search.ckpt → 3 个组件文件 + manifest 的一次性迁移。
    // 仅在 open 阶段、manifest 不存在但 search.ckpt 存在时触发。成功
    // 后写 index.manifest + docmap.ckpt/bm25.ckpt/vec.ckpt + 删旧文件。
    // 失败返回 false（caller 退全量 fold）。
    [[nodiscard]] bool migrate_legacy_search_ckpt();
    // S14-4/S19-2：merge/close 收链入口——置全局标志 + 联动两插件自持标志。
    void force_ckpt_rebase();

    // ---- 搜索方法共用基础设施 ----

    // 搜索前置检查 + flush。返回错误则 caller 直接 propagate。
    [[nodiscard]] std::expected<void, CaskFault> prepare_search();

    // ---- 写入共用基础设施 ----

    // write_and_keydir：写 data record + keydir put，
    // 若 keydir put 返回 kAlreadyExists 则 roll_active 后重试一次。
    // 返回最终使用的 ord / offset / total_size（供 caller 构造 IndexTask）。
    // S29-7 铺垫：record 是 caller **锁外预编码**的完整 data record（可变
    // ——本函数用 patch_data_record_ord 补真实 ord/重试 ord2 后 pwrite），
    // 锁内不再做 O(V) 编码。key 仅用于 OKI/keydir。
    struct PersistedRecord {
        std::uint64_t ord;
        std::uint64_t offset;
        std::uint32_t total_size;
        std::uint32_t file_id;
    };
    [[nodiscard]] std::expected<PersistedRecord, CaskFault>
    write_and_keydir(std::span<const std::byte> key,
                     std::span<std::byte> record,
                     std::uint64_t tstamp, std::uint64_t ord);

    // ---- S29-7:put 写路径组提交(flat-combining leader-follower) ----
    //
    // 病根:write_mu_ 短临界区 + 高争用 = mutex collapse(1→2 线程即
    // 902k→175k ops/s)。方案:并发 put 把「锁外预编码的 record + 结果槽」
    // 入队;拿到 write_mu_ 者为 leader,按**队列序**整批处理——逐条
    // alloc_ord + patch + 累积,一次 pwrite 落盘整批(合并 syscall,字节仍
    // 在各 caller 返回前持久 → [WAL data file = immediate durable] 语义
    // 不变),再逐条 OKI/keydir/收尾;follower 只在自己的结果槽上等
    // (gc_cv_,100µs 超时兜底自转 leader——避免给所有 write_mu_ 释放点
    // 加通知)。**队列序 == ord 序 == 文件序**(恢复硬不变量)由「leader
    // 独占 write_mu_ + 按队列序 alloc_ord + 顺序追加」保证。
    // remove/put_batch/merge 照旧直接拿 write_mu_,与批处理天然互斥。
    struct GcRequest {
        // 输入(caller 线程栈/thread_local 缓冲;等待期间稳定)
        std::span<const std::byte> key;
        std::span<std::byte>       record;  // 预编码(占位 ord),leader patch
        std::uint64_t              tstamp = 0;
        // 结果:done 为发布点(原子,acquire/release)——follower 自旋
        // 读免锁;其余字段 leader 在 done=true 前独占写,follower 在
        // done=true 后独占读,无并发。
        std::atomic<bool> done{false};
        bool ok   = false;
        CaskFault err{};
        // 数据已持久但组提交 fsync 失败:沿旧语义 Add 照提、error 照返。
        std::optional<CaskFault> post_err;
        PersistedRecord rec{};
    };
    std::mutex              gc_mu_;      // 护 gc_queue_ 与各请求 done/结果
    std::condition_variable gc_cv_;
    std::vector<GcRequest*> gc_queue_;

    // 入队 + leader/follower 循环;返回本请求最终结果(post_err 见 GcRequest)。
    [[nodiscard]] std::expected<PersistedRecord, CaskFault>
    submit_group_commit(GcRequest& req);
    // 前置:持 write_mu_。leader 循环 re-drain 队列直到空(批随争用增长)。
    void process_gc_batch_locked();
    // 前置:持 write_mu_。处理一轮(单次 drain 的批)。
    void process_one_gc_round_locked();

    // 向量校验 + 可选 L2 归一化。norm_buf 仅在 cosine 指标时填充；
    // 非 cosine 返回的 span 直接指向 input（零拷贝）。
    [[nodiscard]] std::expected<std::span<const float>, CaskFault>
    prepare_vector(std::span<const float> input,
                   std::vector<float>& norm_buf) const;

    // ---- 进程级读句柄预算（fd 是进程级资源，单库各算各的会合起来撞上限）----
    //
    // 登记本进程所有打开的 Cask：自动档的库平分 RLIMIT_NOFILE 的一半；任何库开
    // 读句柄撞 EMFILE / ENFILE 时，可回收全体的空闲句柄。锁序：登记表锁 →
    // read_cache_mu_，持 read_cache_mu_ 时不得碰登记表。成员放在类尾，不挪动
    // 既有成员的偏移。
    struct ReadHandlePool;
    static ReadHandlePool& read_handle_pool();
    void join_read_handle_pool(bool auto_cap);
    void leave_read_handle_pool() noexcept;
    // 前置：持 read_cache_mu_ 独占锁。淘汰最旧空闲句柄直到不超过 keep 个。
    void evict_idle_down_to_locked(std::size_t keep);
    // 生效中的上限（0 = 不限）；自动档随同进程库数变化。
    std::atomic<std::size_t> read_handle_cap_{0};

    // 15.4.2（同上，放在类尾）：open 期间检索侧还在装载。插件此时提交的独占维护
    // （自动压实等）推迟到装载完成——重放任务不走本库车道，暂停车道挡不住它们。
    void begin_search_load();
    void finish_search_load();
    std::mutex search_load_mu_;
    bool search_loading_ = false;
    std::vector<std::function<void()>> deferred_maintenance_;
    // 检索侧已完整装载。为假时（open 中途失败）close 不得把残缺的索引存成 checkpoint。
    std::atomic<bool> search_loaded_{false};
};

}  // namespace bitcask
