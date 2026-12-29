// bitcask data file 抽象：磁盘上 append-only 的 record 序列。
//
//   - record 编码靠 codec::encode_data_record（见 format.hpp 的格式定义）
//   - I/O 走 PosixFile（io.hpp）
//
// 三种打开模式：
//   - kRead   ：已存在的文件，只读
//   - kAppend ：已存在的文件，追加（current_offset_ 初始化为文件尾）
//   - kCreate ：全新文件（O_EXCL，文件已存在会失败）
//
// 可选 `sync=true`：在底层 PosixFile 加 O_SYNC，每次 write 都同步落盘。
// 跟 kCreate 配合使用就是 cask 的 sync_strategy=o_sync 模式。
//
// === 线程模型 ===
// 类内部不持有互斥量，分两类方法看待并发：
//   - 读路径 read() / fold()：用 PosixFile::pread，OS 层 thread-safe。
//     允许多线程在同一 DataFile 对象上并发调用（典型场景：cask 多读者
//     并发 get 同一个文件）。
//   - 写路径 write() / truncate_here() / truncate_to() / sync()：
//     更新 current_offset_ 状态，不可并发；caller 必须保证同一对象写操作
//     串行（在 cask 里靠「单 Erlang 进程持有 active DataFile」保证）。
//   - 跨对象：完全独立、线程安全。
//   - 构造 / 析构 / open / close：单线程，由所有者控制。
// 本类不提供内部锁——并发约束由 cask 层（read_cache_mu_ + 单写者模型）维护。

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "bitcask/codec.hpp"
#include "bitcask/detail/file_fault.hpp"
#include "bitcask/io.hpp"

namespace bitcask::fileops {

// write() 的结果：record 落在文件的哪个偏移、占了多少字节。
// keydir 拿这两个值建索引（offset 给 get 用，total_size 给 read 用）。
struct WriteResult {
    std::uint64_t offset;     // 文件内字节偏移
    std::uint32_t total_size; // 实际写入的字节数（含 format::kHeaderSize=23B header）
};

// read() 的结果：解码完整的一条 record。key/value 是 owned vector
// （不是 view），因为底层的 pread buffer 离开 read() 就析构了。
struct ReadRecord {
    format::RecordType type;
    std::uint64_t tstamp;
    std::uint64_t ord;
    std::uint32_t total_size;
    std::vector<std::byte> key;
    std::vector<std::byte> value;
};

class DataFile {
public:
    enum class Mode { kRead, kAppend, kCreate };

    DataFile() = default;
    ~DataFile() = default;  // B3:映射归 io::MappedFile RAII,不再手写 munmap

    DataFile(const DataFile&) = delete;
    DataFile& operator=(const DataFile&) = delete;
    DataFile(DataFile&&) noexcept;
    DataFile& operator=(DataFile&&) noexcept;

    // 线程安全: 是（每次调用产出新对象）；不需任何锁。
    // P6:mmap_enabled 且 Mode::kRead 且 64 位 → 整文件 mmap 只读(零拷贝)。
    // **fd 保留不关**（read()/fold() 的 pread 仍需 fd；见 .cpp::open 注释）——故每个
    // sealed 读句柄同时占 1 fd + 1 mmap，两者由 cask 层 read_files_ LRU
    // (CaskOptions::max_read_handles) 统一界定。失败/active/32 位/禁用 → 走 pread。
    [[nodiscard]] static std::expected<DataFile, DataFileFault>
    open(std::string_view path, Mode mode, bool sync = false,
         bool mmap_enabled = true);

    // ---- 写入（仅 Mode::kAppend / kCreate 有效；kRead 调用是逻辑 bug）----

    // append 一条 record。内部先 pwrite 到 current_offset_ 然后推进；
    // 不支持同一 DataFile 对象的并发写入——concurrency 在更上层（cask）控制。
    // 线程安全: 否（修改 current_offset_）；caller 串行化对同一对象的写。
    [[nodiscard]] std::expected<WriteResult, DataFileFault>
    write(format::RecordType type,
          std::uint64_t tstamp,
          std::uint64_t ord,
          std::span<const std::byte> key,
          std::span<const std::byte> value);

    // S29-7 铺垫：append 一条 **caller 已编码**的完整 record（布局/CRC 由
    // caller 保证——encode_data_record [+ patch_data_record_ord] 产物）。
    // 与 write() 差别仅在编码位置：写路径把 O(V) 编码移出 write_mu_，锁内
    // 只剩本函数的 pwrite + 偏移推进（每条立即 pwrite，WAL 语义不变）。
    // 线程安全: 否（修改 current_offset_）；caller 串行化。
    [[nodiscard]] std::expected<WriteResult, DataFileFault>
    write_encoded(std::span<const std::byte> record);

    // S2:批量 append。语义同 write()，但把编码后的 record 累积到 batch_buf_，
    // 累计 ≥ kBatchFlushBytes 才一次 pwrite——把 N 条 pwrite 降到 N/batch。
    // 返回的 offset 是逻辑偏移（current_offset_，含尚未落盘的缓冲），确定性
    // 不依赖落盘时机，故 OKI/keydir 引用照旧正确。
    //   ⚠️ 仅用于「flush（+按策略 sync）之后才被 caller 采信」的场景：merge
    //   输出、put_batch（S13-D1，flush 后才 apply keydir）。单条 put 的 WAL
    //   语义必须每条立即 pwrite，不可用本 API（见 ⑪ 否决记录）。
    //   caller 必须在 sync()/采信前调 flush_batch()（sync() 已内部兜底 flush）。
    // 线程安全: 否（修改 current_offset_ + batch_buf_）；caller 串行化。
    [[nodiscard]] std::expected<WriteResult, DataFileFault>
    write_buffered(format::RecordType type,
                   std::uint64_t tstamp,
                   std::uint64_t ord,
                   std::span<const std::byte> key,
                   std::span<const std::byte> value);

    // 把 batch_buf_ 里尚未落盘的字节一次 pwrite 到磁盘并清空缓冲。
    // 空缓冲是 no-op。write() 路径从不缓冲，调用本函数恒为 no-op。
    // 线程安全: 否（pwrite + 改 batch_buf_）；与 write_buffered 串行。
    [[nodiscard]] std::expected<void, DataFileFault> flush_batch();

    // 截断到当前 write offset。给 undo / 部分写恢复用
    // （比 truncate_to(current_offset_) 更明确意图）。
    // 线程安全: 否（依赖 current_offset_ + ftruncate）；与 write() 互斥串行。
    [[nodiscard]] std::expected<void, DataFileFault> truncate_here();

    // fsync(2)。
    // 线程安全: 是（仅触发 fsync 系统调用）；可在多线程并发，但通常配合
    // 写路径同步使用 → 实际由 caller 单线程触发。
    [[nodiscard]] std::expected<void, DataFileFault> sync();

    // S36-5 B1：当前逻辑大小（追加游标，含未 flush 的批缓冲）。
    // 线程安全: 否（与写操作同线程使用；写者串行契约同 write()）。
    [[nodiscard]] std::uint64_t logical_size() const noexcept {
        return current_offset_;
    }

    // ---- S36-5 B1：持久水位（本文件已知 fsync 落盘的字节上界）----
    // 文件自维护：sync() 成功推进到当前逻辑大小；o_sync 打开的文件每次
    // pwrite 即持久（写路径顺手推进）；kAppend/kRead 打开初始化为现有
    // 大小（已在盘上的字节）。快照/OKI flush 的「引用 ≤ 持久」过滤依据。
    // 线程安全: 是（atomic；shared_ptr 保对象移动语义）。
    [[nodiscard]] std::uint64_t durable_bytes() const noexcept {
        return durable_->load(std::memory_order_acquire);
    }
    // 仅 fd 级 fdatasync（**不** flush 批缓冲——批缓冲归写者线程），把持久
    // 水位 CAS-max 推进到 floor（调用方先 stat 文件大小作 floor：fd fsync
    // 后内核态字节必然全部持久）。线程安全: 是——checkpoint 采集等跨线程
    // 站点专用；与写者的 pwrite/sync 并发安全。
    [[nodiscard]] bool sync_fd_only(std::uint64_t durable_floor) noexcept;

    // ---- 读取 ----

    // 在 offset 处读一条 record，size 必须等于当时写入时记录的 total_size
    // （即 kHeaderSize(23) + key_sz + value_sz）。CRC 会校验；不通过返回 kBadCrc。
    // 线程安全: 是（pread 不动 fd offset）；多读者并发 OK，且与并发的
    // write()/truncate_*() 仅在「读到刚被改写的偏移段」时不一致——cask 通过
    // 「读只读老文件」「写仅写 active」的拓扑避免该情况。
    [[nodiscard]] std::expected<ReadRecord, DataFileFault>
    read(std::uint64_t offset, std::uint32_t total_size);

    // P6:sealed mmap 命中时的零拷贝读。返回的 DataRecordView 的 key/value
    // span **指向映射内存**——调用方必须在 view 生命期内持有本 DataFile 的
    // shared_ptr 锚定映射(析构即 munmap → span 悬垂)。仅 mmapped() 为真时
    // 有效;CRC 不通过 → kBadCrc,越界 → kShortRead。
    // 线程安全: 是(只读映射 + 纯解码,不碰 fd/offset)。
    [[nodiscard]] bool mmapped() const noexcept {
        return map_.valid();
    }
    // S65：给**可写**句柄（活跃文件）建一段只读映射，供 read_mmap 用——点查命中
    // 活跃文件不再每次一个 pread 系统调用（没 roll 过的库全部数据都在活跃文件里；
    // feedbacks/2026-11-23-point-get-hit-cost-grows-with-unflushed-rows.md）。
    // 映射长度取 reserve_bytes，一次建好、可以超过文件当前大小：文件往后长，映射里
    // 对应的页随之变得可读（MAP_SHARED 文件映射），不用重映射，在途读者持有的 span
    // 也不会失效。read_mmap 以「已 pwrite 出去的字节数」为界（跨线程原子读），界外
    // 或超出预留长度 → kShortRead，调用方照旧退回 pread——文件尾之后的页碰了是
    // SIGBUS，所以界必须是已写出的字节，不是逻辑偏移。
    // 只在 Linux / FreeBSD / macOS 上生效（Windows 的只读映射不能超过文件大小）；别的平台、
    // 32 位、只读句柄、已有映射时什么都不做。须在句柄交给读者之前调用。
    void enable_growing_map(std::uint64_t reserve_bytes) noexcept;
    // S71：已有映射时恢复缺省预读（见 MappedFile::advise_normal）。keydir 扫描
    // 钉住的句柄用：值大体按文件顺序读，冷缓存下要靠预读。
    void advise_normal() noexcept { map_.advise_normal(); }
    [[nodiscard]] std::expected<codec::DataRecordView, DataFileFault>
    read_mmap(std::uint64_t offset, std::uint32_t total_size) const;

    // 顺序遍历整个文件的所有 record。fn 收到解码后的 view + 偏移 + 大小。
    //
    // CRC 错误默认会停下并 propagate；tolerate_crc_errors=true 时会继续
    // 跳到下一个看似合法的 record（mirror legacy 「最多跳过 20 条损坏
    // record 之后就放弃」的恢复策略；见 cpp/src/fileops/data_file.cpp）。
    //
    // out_last_valid_end 非空时回填最后一条成功解码 record 的「末尾偏移」；
    // caller 拿它跟 size() 比较，不一致就说明文件尾有 torn write，可以
    // truncate_to(out_last_valid_end) 修掉。
    using FoldFn = std::function<void(const codec::DataRecordView& view,
                                       std::uint64_t offset,
                                       std::uint32_t total_size)>;
    // 线程安全: 是（pread + 一次性 stream 读取，不修改 current_offset_ 状态）；
    // 多线程可并发 fold 同一对象，但 fn 自身需自带线程安全（caller 责任）。
    [[nodiscard]] std::expected<void, DataFileFault>
    fold(FoldFn fn,
         bool tolerate_crc_errors = false,
         std::uint64_t* out_last_valid_end = nullptr,
         std::uint64_t start_offset = 0);  // A4:从该偏移起扫(快照尾部回放)

    // S67：从 from 起向后找「下一处完好记录的起点」——损坏恢复用。fold 在某处停下
    // （记录头里的长度不可信 / 校验连续失败）之后，用它判断后面是否还有完好的数据：
    // 有 ⇒ 停下的地方是文件**中间**的坏区，不是没写完的尾巴；没有 ⇒ 尾部垃圾。
    // 判定「完好」：该处的记录头合理、整条 CRC 通过，并且紧接着的下一条也完好
    // （或它恰好结束在文件尾）。要求连续两条是为了不把某个 value 里嵌着的一条
    // 记录映像当成真记录。逐字节扫描，只在出了损坏时才会被调用。
    // 返回：找到 → 偏移；直到文件尾都没有 → nullopt；IO 失败 → unexpected。
    // 线程安全: 是（pread）。
    [[nodiscard]] std::expected<std::optional<std::uint64_t>, DataFileFault>
    find_next_record(std::uint64_t from);
    // S67：offset 处若是一条完好的原子批批头，返回它声明的成员区间的末尾偏移
    // （可能超过文件大小 = 批没写完）；不是批头 → nullopt。损坏恢复用它保证
    // 「跳过坏区」时不会把一个不完整的批的成员单独放出来。
    [[nodiscard]] std::expected<std::optional<std::uint64_t>, DataFileFault>
    batch_end_at(std::uint64_t offset);

    // 截断到 new_size。给 fold 发现 torn write 后做尾部修复用。
    // caller 必须处于 write/append 模式；截断后内部 seek 到末尾，
    // 后续 write 可以无缝继续。
    // 线程安全: 否（修改 current_offset_ + ftruncate）；与 write 互斥串行。
    [[nodiscard]] std::expected<void, DataFileFault>
    truncate_to(std::uint64_t new_size);

    // ---- 内省 ----
    [[nodiscard]] std::string_view path() const noexcept { return path_; }
    [[nodiscard]] std::uint64_t    size() const noexcept { return current_offset_; }

    // 内核视角的当前字节数（句柄级 fstat / GetFileSizeEx）。
    //
    // 与 size()（内存里的逻辑 offset）的差别：writer 可能已推进
    // current_offset_ 但 pwrite 尚未发出，此时逻辑值高估内核实况——
    // 拿它当 fsync 的持久 floor 会把未写出的字节计入「已持久」。
    // 反方向也不行：Windows 对「本进程仍打开写入的文件」stat 目录
    // 元数据（std::filesystem::file_size / directory_iterator 的
    // file_size）会拿到陈旧值（常为 0）——NTFS 的目录项大小在句柄
    // 存续期惰性更新。持久水位 floor（checkpoint 采集）、测试缝里
    // 需要真实已写字节数的站点一律用本方法；它两平台都即时准确。
    //
    // 线程安全: 是（不触碰 fd offset；与写者的 pwrite 并发安全，读到
    // 的恒是某个已完成的内核态字节数）。
    [[nodiscard]] std::expected<std::uint64_t, io::IoError>
    physical_size() const noexcept { return file_.size(); }

    void close() noexcept { file_.close_quiet(); }

private:
    DataFile(io::PosixFile&& f, std::string p, std::uint64_t off, Mode m,
             bool durable_writes) noexcept
        : file_(std::move(f)), path_(std::move(p)),
          current_offset_(off), mode_(m),
          durable_writes_(durable_writes),
          durable_(make_marks(off)) {}

    // S65：durable_ 指向的原子量与「已写出字节数」放在同一块堆对象里（类布局不能
    // 加成员）；open() 建出来的句柄都经这里。定义与访问器在 data_file.cpp。
    [[nodiscard]] static std::shared_ptr<std::atomic<std::uint64_t>>
    make_marks(std::uint64_t off);
    void note_written(std::uint64_t end) noexcept;       // 写者：pwrite 成功后
    void clamp_written(std::uint64_t new_size) noexcept; // 写者：截断之前

    io::PosixFile  file_;
    std::string    path_;
    std::uint64_t  current_offset_ = 0;
    Mode           mode_           = Mode::kRead;
    // S36-5 B1：持久水位（见 durable_bytes 注释）。o_sync 打开 = 逐条持久
    //（写路径顺手推进）；shared_ptr 使 DataFile 保持可移动。
    bool           durable_writes_ = false;
    std::shared_ptr<std::atomic<std::uint64_t>> durable_ =
        std::make_shared<std::atomic<std::uint64_t>>(0);  // 默认构造亦可用
    std::vector<std::byte> write_buf_;  // write() 复用的编码缓冲;容量跨调用保留
    // S2:write_buffered() 累积缓冲。对应文件区间 [current_offset_-size, current_offset_)；
    // flush_batch() 一次 pwrite 后清空（容量保留复用）。
    std::vector<std::byte> batch_buf_;
    static constexpr std::size_t kBatchFlushBytes = 1u << 20;  // 1 MiB
    // P6:sealed mmap。valid() 表示整文件已 mmap(PROT_READ, MAP_SHARED);
    // read_mmap 直读映射。fd 仍保留打开(read()/fold() 的 pread 需要,见
    // data_file.cpp::open 注释;fd 回收归 P9)。B3:RAII 归并进
    // io::MappedFile(析构 munmap/移动置空,不再手写)。
    io::MappedFile map_;
};

// ---------------------------------------------------------------------------
// 文件名约定：<dir>/<tstamp>.bitcask.data。S43-8 起不再生成 hint。
// tstamp 是文件创建时刻的 monotonic counter（不是 wall clock，避免
// 跨进程冲突；index registry 全局递增）。
// 以下都是纯字符串处理函数：线程安全、可重入、无锁。
// ---------------------------------------------------------------------------
[[nodiscard]] std::string mk_data_filename(std::string_view dirname,
                                            std::uint64_t tstamp);

// 从 "<tstamp>.bitcask.data" 解析出 tstamp；不匹配返回 nullopt。
[[nodiscard]] std::optional<std::uint64_t>
parse_data_tstamp(std::string_view filename) noexcept;

}  // namespace bitcask::fileops
