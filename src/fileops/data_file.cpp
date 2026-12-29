#include "bitcask/data_file.hpp"


#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <type_traits>
#include <filesystem>
#include <optional>
#include <utility>

#include "bitcask/format.hpp"
#include "bitcask/detail/chunked_reader.hpp"       // T23
#include "bitcask/detail/thread_local_buffer.hpp"  // S9-P1-d
#include "bitcask/detail/path_utf8.hpp"

namespace bitcask::fileops {

namespace {
// fold(tolerate_crc_errors=true) 模式下，连续遇到 CRC 错的 record 上限。
// legacy 是 20 条——超过就认定文件损坏程度太重，放弃恢复整个文件。
constexpr int kCrcSkipLimit = 20;

// S65：持久水位 + 已写出字节数。DataFile::durable_ 是指向 durable 的别名指针
// （durable 必须是首成员）；written 只在可写句柄上使用。
struct FileMarks {
    std::atomic<std::uint64_t> durable;
    std::atomic<std::uint64_t> written;
};
static_assert(std::is_standard_layout_v<FileMarks>);

std::atomic<std::uint64_t>&
written_mark(const std::shared_ptr<std::atomic<std::uint64_t>>& durable) noexcept {
    return reinterpret_cast<FileMarks*>(durable.get())->written;
}
}  // namespace

std::shared_ptr<std::atomic<std::uint64_t>> DataFile::make_marks(std::uint64_t off) {
    auto m = std::make_shared<FileMarks>();
    m->durable.store(off, std::memory_order_relaxed);
    m->written.store(off, std::memory_order_relaxed);
    return std::shared_ptr<std::atomic<std::uint64_t>>(m, &m->durable);
}

void DataFile::note_written(std::uint64_t end) noexcept {
    auto& w = written_mark(durable_);
    if (end > w.load(std::memory_order_relaxed)) w.store(end, std::memory_order_release);
}

void DataFile::clamp_written(std::uint64_t new_size) noexcept {
    auto& w = written_mark(durable_);
    if (new_size < w.load(std::memory_order_relaxed)) {
        w.store(new_size, std::memory_order_release);
    }
}

void DataFile::enable_growing_map(std::uint64_t reserve_bytes) noexcept {
#if defined(__linux__) || defined(__FreeBSD__) || defined(__APPLE__)
    if (mode_ == Mode::kRead || map_.valid() || sizeof(void*) < 8 || reserve_bytes == 0) {
        return;
    }
    // 失败 → 无效映射，读者照旧走 pread。
    map_ = io::MappedFile::map_readonly(file_.fd(),
                                        static_cast<std::size_t>(reserve_bytes),
                                        /*advise_random=*/true);
#else
    (void)reserve_bytes;
#endif
}

std::expected<DataFile, DataFileFault>
DataFile::open(std::string_view path, Mode mode, bool sync, bool mmap_enabled) {
    using io::OpenFlag;
    OpenFlag flags = OpenFlag::kNone;
    switch (mode) {
        case Mode::kRead:   flags = OpenFlag::kReadOnly; break;
        case Mode::kAppend: flags = OpenFlag::kNone; break;       // O_RDWR|O_APPEND default
        case Mode::kCreate: flags = OpenFlag::kCreate; break;     // O_EXCL
    }
    if (sync && mode != Mode::kRead) flags = flags | OpenFlag::kOSync;
    // W1:fd 不随 exec 泄漏给子进程(宿主 fork+exec 时,子进程持有 data
    // fd 会拖住已删除文件的空间、并能读到库内容)。Windows 句柄默认不继承。
    flags = flags | OpenFlag::kCloseOnExec;

    auto f = io::PosixFile::open(path, flags);
    if (!f) return std::unexpected(io_fault(f.error()));

    // 同时给 kRead（fold 要用 size 划界）和 kAppend（write 用 pwrite，
    // 不依赖 O_APPEND 的内核语义，要自己跟踪偏移）记录起始偏移。
    std::uint64_t initial_off = 0;
    if (mode != Mode::kCreate) {
        auto end = f->seek(0, SEEK_END);
        if (!end) return std::unexpected(io_fault(end.error()));
        initial_off = *end;
    }
    // S36-5 B1：o_sync（durable_writes）= 逐条持久；持久水位初值 =
    // 现有大小（盘上字节；kCreate 为 0）。
    DataFile df(std::move(*f), std::string(path), initial_off, mode,
                sync && mode != Mode::kRead);

    // P6:sealed 只读文件整文件 mmap(PROT_READ, MAP_SHARED)。只对 kRead
    // (sealed 不可变,无 torn-tail/SIGBUS)、64 位(地址空间)、非空文件。
    // read_mmap 直读映射(get 热路径零拷贝);read()/fold() 仍走 pread——
    // 故 **fd 保留不关**(关 fd 会让迭代器/恢复在 mmapped 句柄上的 pread 失效)。
    // fd 预算的回收(close + munmap)交给 P9(read_files_ LRU)。失败 → 纯 pread。
    // mmap_enabled=false(纯 fold 的恢复/merge/迭代器 pin)跳过,避免无谓映射。
    if (mode == Mode::kRead && mmap_enabled && sizeof(void*) >= 8 &&
        initial_off > 0) {
        // D3:get() 热路径按 offset 随机读 → advise_random 禁内核预读。
        // 失败 → 无效映射,纯 pread 回退（MappedFile 内部语义）。
        df.map_ = io::MappedFile::map_readonly(
            df.file_.fd(), static_cast<std::size_t>(initial_off),
            /*advise_random=*/true);
    }
    return df;
}

DataFile::DataFile(DataFile&& o) noexcept
    : file_(std::move(o.file_)), path_(std::move(o.path_)),
      current_offset_(o.current_offset_), mode_(o.mode_),
      durable_writes_(o.durable_writes_), durable_(std::move(o.durable_)),
      write_buf_(std::move(o.write_buf_)),
      map_(std::move(o.map_)) {}

DataFile& DataFile::operator=(DataFile&& o) noexcept {
    if (this != &o) {
        file_           = std::move(o.file_);
        path_           = std::move(o.path_);
        current_offset_ = o.current_offset_;
        mode_           = o.mode_;
        durable_writes_ = o.durable_writes_;
        durable_        = std::move(o.durable_);
        write_buf_      = std::move(o.write_buf_);
        map_            = std::move(o.map_);  // B3:双 munmap 防护在 MappedFile
    }
    return *this;
}

std::expected<codec::DataRecordView, DataFileFault>
DataFile::read_mmap(std::uint64_t offset, std::uint32_t total_size) const {
    if (!map_.valid()) {
        return std::unexpected(DataFileFault{DataFileError::kIo});
    }
    // 可写句柄的映射（enable_growing_map）比文件长：只认已 pwrite 出去的字节。
    std::uint64_t limit = map_.size();
    if (mode_ != Mode::kRead) {
        limit = std::min<std::uint64_t>(
            limit, written_mark(durable_).load(std::memory_order_acquire));
    }
    if (offset > limit || total_size > limit - offset) {
        return std::unexpected(DataFileFault{DataFileError::kShortRead});
    }
    auto rec = codec::decode_data_record(
        std::span<const std::byte>(map_.data() + offset, total_size));
    if (!rec) {
        // S67：区间已在映射的有效范围内（上面核过）——解不出来就是记录坏了。
        // 报 kShortRead 会让调用方当成「落在映射窗口之外」退回 pread 再读一遍。
        return std::unexpected(DataFileFault{DataFileError::kBadCrc});
    }
    return *rec;
}

// ---------------------------------------------------------------------------
// 写入
// ---------------------------------------------------------------------------

// append 一条 record 到当前 offset。流程：
//   1. 校验权限 + 字段大小
//   2. 在内存里 encode 整条 record
//   3. pwrite 到 current_offset_，并把 current_offset_ 向前推
// 注意是 pwrite 不是 write——即使打开时带了 O_APPEND，我们也要明确指定
// offset 来支持「自己追踪写入位置」的语义（下一步 truncate_to 会用到）。
std::expected<WriteResult, DataFileFault>
DataFile::write(format::RecordType type,
                std::uint64_t tstamp,
                std::uint64_t ord,
                std::span<const std::byte> key,
                std::span<const std::byte> value) {
    if (mode_ == Mode::kRead) {
        return std::unexpected(DataFileFault{DataFileError::kIo, 0});
    }
    if (key.size()   > format::kMaxKeySize)   return std::unexpected(DataFileFault{DataFileError::kTooLarge});
    if (value.size() > format::kMaxValueSize) return std::unexpected(DataFileFault{DataFileError::kTooLarge});

    write_buf_.clear();  // 复用容量:稳态零分配(encode 是 append 语义)
    const std::size_t total =
        codec::encode_data_record(write_buf_, type, tstamp, ord, key, value);

    const std::uint64_t off = current_offset_;
    auto w = file_.pwrite(off, write_buf_);
    if (!w) return std::unexpected(io_fault(w.error()));
    current_offset_ += total;
    note_written(current_offset_);
    if (durable_writes_) {  // S36-5 B1：O_SYNC pwrite 即持久
        durable_->store(current_offset_, std::memory_order_release);
    }
    return WriteResult{off, static_cast<std::uint32_t>(total)};
}

// S29-7 铺垫：写入 caller 已编码的完整 record（编码在 write_mu_ 外完成，
// 本函数在锁内只做 pwrite + 偏移推进；每条立即 pwrite，WAL 语义同 write()）。
std::expected<WriteResult, DataFileFault>
DataFile::write_encoded(std::span<const std::byte> record) {
    if (mode_ == Mode::kRead) {
        return std::unexpected(DataFileFault{DataFileError::kIo, 0});
    }
    const std::uint64_t off = current_offset_;
    auto w = file_.pwrite(off, record);
    if (!w) return std::unexpected(io_fault(w.error()));
    current_offset_ += record.size();
    // 批缓冲非空时（不应与逐条写混用）已写出的只到 off + 本条；取保守值。
    note_written(batch_buf_.empty() ? current_offset_ : off);
    if (durable_writes_) {  // S36-5 B1：O_SYNC pwrite 即持久
        durable_->store(current_offset_, std::memory_order_release);
    }
    return WriteResult{off, static_cast<std::uint32_t>(record.size())};
}

// S2:批量 append——编码进 batch_buf_，越过阈值才一次 pwrite。offset 取
// current_offset_（逻辑位置，含缓冲），与落盘时机解耦。
std::expected<WriteResult, DataFileFault>
DataFile::write_buffered(format::RecordType type,
                         std::uint64_t tstamp,
                         std::uint64_t ord,
                         std::span<const std::byte> key,
                         std::span<const std::byte> value) {
    if (mode_ == Mode::kRead) {
        return std::unexpected(DataFileFault{DataFileError::kIo, 0});
    }
    if (key.size()   > format::kMaxKeySize)   return std::unexpected(DataFileFault{DataFileError::kTooLarge});
    if (value.size() > format::kMaxValueSize) return std::unexpected(DataFileFault{DataFileError::kTooLarge});

    const std::uint64_t off = current_offset_;
    // encode 是 append 语义:累积到 batch_buf_ 尾部,不清空。
    const std::size_t total =
        codec::encode_data_record(batch_buf_, type, tstamp, ord, key, value);
    current_offset_ += total;
    if (batch_buf_.size() >= kBatchFlushBytes) {
        if (auto f = flush_batch(); !f) return std::unexpected(f.error());
    }
    return WriteResult{off, static_cast<std::uint32_t>(total)};
}

// 把 batch_buf_ 一次 pwrite 到它对应的文件区间起点并清空。
std::expected<void, DataFileFault> DataFile::flush_batch() {
    if (batch_buf_.empty()) return {};
    // 缓冲首字节对应的文件偏移 = 逻辑末尾 − 缓冲长度。
    const std::uint64_t flush_off = current_offset_ - batch_buf_.size();
    auto w = file_.pwrite(flush_off, batch_buf_);
    if (!w) return std::unexpected(io_fault(w.error()));
    batch_buf_.clear();  // 复用容量
    note_written(current_offset_);
    if (durable_writes_) {  // S36-5 B1：O_SYNC pwrite 即持久
        durable_->store(current_offset_, std::memory_order_release);
    }
    return {};
}

// 截到当前写入位置：先 lseek 到 current_offset_，再 ftruncate 到那里。
// 用于 undo——caller 想撤销最近一次 write 的话，可以记下 write 前的
// current_offset_，写完发现不对就 truncate_to(那个旧值)。
std::expected<void, DataFileFault> DataFile::truncate_here() {
    if (mode_ != Mode::kRead) clamp_written(current_offset_);  // 先收界，再截文件
    auto s = file_.seek(static_cast<std::int64_t>(current_offset_), SEEK_SET);
    if (!s) return std::unexpected(io_fault(s.error()));
    auto t = file_.truncate_here();
    if (!t) return std::unexpected(io_fault(t.error()));
    return {};
}

// fsync 包装。cask 的 sync_strategy=o_sync 模式下不会调到这里
//（已经在 write 时直接落盘）；none 模式下由调用方在合适时机主动调。
std::expected<void, DataFileFault> DataFile::sync() {
    // S2:兜底——sync 前确保 batch_buf_ 已落盘（write() 路径恒空,no-op），
    // 防 caller 漏调 flush_batch() 导致缓冲数据未落盘却被采信。
    if (auto f = flush_batch(); !f) return std::unexpected(f.error());
    auto s = file_.sync();
    if (!s) return std::unexpected(io_fault(s.error()));
    // S36-5 B1：全部逻辑字节已持久。
    durable_->store(current_offset_, std::memory_order_release);
    return {};
}

// S36-5 B1：跨线程 fd 级持久化（语义见头文件）。
bool DataFile::sync_fd_only(std::uint64_t durable_floor) noexcept {
    if (!file_.sync()) return false;
    std::uint64_t cur = durable_->load(std::memory_order_relaxed);
    while (cur < durable_floor &&
           !durable_->compare_exchange_weak(cur, durable_floor,
                                            std::memory_order_release)) {
    }
    return true;
}

// ---------------------------------------------------------------------------
// 读取
// ---------------------------------------------------------------------------

// 在指定 offset 读 total_size 字节并 decode 一条 record。
//
// total_size 必须正好等于当时写入的字节数（keydir 存的就是这个值）；
// 短读或 EOF 都翻成 kShortRead——意味着 keydir 跟磁盘不一致（极端情况
// 下数据损坏或被截断）。CRC 不通过翻成 kBadCrc。
std::expected<ReadRecord, DataFileFault>
DataFile::read(std::uint64_t offset, std::uint32_t total_size) {
    // get 热路径:per-thread 复用读缓冲,稳态零分配。pread 线程安全,
    // 多线程可并发调 read(),故缓冲必须 thread_local 而非成员。
    // S9-P1-d：ensure+防膨胀收敛进 ThreadLocalBuffer（默认 retain 1 MiB）。
    static thread_local detail::ThreadLocalBuffer read_buf;
    std::byte* rb = read_buf.ensure(total_size);

    auto n = file_.pread_into(offset, std::span(rb, total_size));
    if (!n) return std::unexpected(io_fault(n.error()));
    if (*n < total_size) {  // 含 EOF(0 字节)
        return std::unexpected(DataFileFault{DataFileError::kShortRead});
    }
    auto rec = codec::decode_data_record(
        std::span<const std::byte>(rb, total_size));
    if (!rec) {
        // S67：调用方给的 total_size 字节已经完整读到——再解不出来（CRC 不过，或
        // 记录头里的长度与索引记的对不上）就是这条记录坏了，一律报 kBadCrc。
        // 此前「头里的长度偏大」会报成 kShortRead，上层并进 kIo，下游分不清是
        // 读盘失败还是记录损坏。
        return std::unexpected(DataFileFault{DataFileError::kBadCrc});
    }
    ReadRecord out;
    out.type       = rec->type;
    out.tstamp     = rec->tstamp;
    out.ord        = rec->ord;
    if (rec->total_size > format::kMaxValueSize + format::kHeaderSize + format::kMaxKeySize) {
        return std::unexpected(DataFileFault{DataFileError::kTooLarge});
    }
    out.total_size = static_cast<std::uint32_t>(rec->total_size);
    out.key.assign(rec->key.begin(), rec->key.end());
    out.value.assign(rec->value.begin(), rec->value.end());
    // key/value 已拷出,缓冲可以安全收缩(防超大 value 撑住线程内存)。
    read_buf.maybe_shrink();
    return out;
}

std::expected<void, DataFileFault>
DataFile::fold(FoldFn fn, bool tolerate_crc_errors,
                std::uint64_t* out_last_valid_end,
                std::uint64_t start_offset) {
    if (out_last_valid_end) *out_last_valid_end = start_offset;
    // 进入 fold 时拍个文件大小快照（防止 fold 期间被人 append），再 seek 回头。
    auto eof = file_.seek(0, SEEK_END);
    if (!eof) return std::unexpected(io_fault(eof.error()));
    const std::uint64_t total = *eof;
    if (auto r = file_.seek_bof(); !r) return std::unexpected(io_fault(r.error()));

    std::uint64_t offset = start_offset;
    int crc_errors = 0;
    // S35 原子批（doc/atomic-batch-design-zh.md §1.3）：非 0 = 正处于批头
    // 声明的成员区间 [.., batch_until) 内。区间内不推进 out_last_valid_end
    // ——推进到区间末端才一次性推到位；区间不完整（越 EOF / 批头畸形 /
    // 嵌套批头 / 记录跨区间边界）→ break，lve 停在批头起点 ⟹ 整批不可见，
    // 写打开恢复按既有语义截断。区间内单条 CRC 腐蚀走 tolerate 跳过（位
    // 腐蚀逐条降级，与全引擎一致——原子性只承诺崩溃故障）。
    std::uint64_t batch_until = 0;
    // S69：当前批声明的成员条数、已读到的成员数、其中空值 tombstone 的条数——
    // 用来认出 ≤ 12.1.0 写端多算了 shadow 字节的已提交批（format.hpp
    // legacy_batch_closes）。
    std::uint32_t batch_count = 0;
    std::uint32_t batch_members = 0;
    std::uint32_t batch_empty_tombs = 0;
    const auto close_batch = [&] {
        batch_until = 0;
        batch_count = batch_members = batch_empty_tombs = 0;
        if (out_last_valid_end) *out_last_valid_end = offset;
    };
    // 成员读完后收口：到达声明的末尾；或是旧写端的批（剩余字节恰为多算的 shadow）。
    // 返回 false = 区间账坏（越界），调用方 break。
    const auto member_done = [&]() -> bool {
        if (batch_until == 0) return true;
        if (offset >= batch_until) {
            if (offset > batch_until) return false;
            close_batch();
            return true;
        }
        if (format::legacy_batch_closes(batch_count, batch_members, batch_empty_tombs,
                                        batch_until - offset)) {
            close_batch();
            return true;
        }
        return batch_members < batch_count;   // 成员已读满却没对上账：坏
    };

    // S13-P6：流式 chunked pread——原实现每条 record 2 次 pread（header 23B
    // + 整条 body），百万条即两百万次 syscall；现 256 KiB 一块 + 跨 record
    // 复用，syscall 数降 3 个数量级。
    // 影响面：merge 全部输入文件扫描、搜索模式恢复与纯 KV data fold。
    // buffer thread_local：fold
    // 可被多 reader 并发调同一 DataFile——pread 线程安全，buf 不能共享。
    // T23：refill 归并进 detail::ChunkedReader。
    static thread_local detail::ThreadLocalBuffer buf;
    detail::ChunkedReader rd(file_, buf, total);

    while (offset + format::kHeaderSize <= total) {
        // 1) header（kHeaderSize 字节）就位。
        if (rd.avail() < format::kHeaderSize) {
            auto r = rd.refill(offset, format::kHeaderSize);
            if (!r) return std::unexpected(io_fault(r.error()));
            if (*r == 0) break;  // EOF
        }
        if (rd.avail() < format::kHeaderSize) break;  // 短读

        // 只读出长度字段，CRC 等整条 record 就位再校验。盘格式为小端
        // (全引擎 LE-only 主机,见 codec 顶部 static_assert)→ 直接 memcpy。
        const auto* p = rd.cursor();
        std::uint16_t key_sz;
        std::uint32_t value_sz;
        std::memcpy(&key_sz,  p + format::kKeySzOffset,  sizeof(key_sz));
        std::memcpy(&value_sz, p + format::kValueSzOffset, sizeof(value_sz));

        const std::uint32_t rec_total =
            static_cast<std::uint32_t>(format::kHeaderSize) +
            static_cast<std::uint32_t>(key_sz) + value_sz;

        // 文件尾被 torn write 截断——header 说有 N 字节 body 但磁盘上没那么多。
        // 静默 break，out_last_valid_end 保持上一条 record 的末尾偏移；caller
        // 拿这个值跟 size() 比较，不一致就 truncate_to(out_last_valid_end)。
        if (offset + rec_total > total) break;

        // 2) 整条 record 就位才 decode——缺就再 refill（含巨型 record 扩容）。
        if (rd.avail() < rec_total) {
            auto r = rd.refill(offset, rec_total);
            if (!r) return std::unexpected(io_fault(r.error()));
        }
        if (rd.avail() < rec_total) break;  // 短读当 EOF

        auto rec = codec::decode_data_record(
            std::span<const std::byte>(rd.cursor(), rec_total));
        if (!rec) {
            if (rec.error() == codec::DecodeError::kBadCrc && tolerate_crc_errors) {
                if (++crc_errors > kCrcSkipLimit) {
                    return std::unexpected(DataFileFault{DataFileError::kBadCrc});
                }
                offset += rec_total;
                rd.consume(rec_total);
                // S35：跳过的坏记录也参与区间收口（区间是纯字节账）。
                if (batch_until != 0) {
                    ++batch_members;
                    if (!member_done()) break;  // 跨界 = 区间账坏
                }
                continue;
            }
            switch (rec.error()) {
                case codec::DecodeError::kBadCrc:
                    return std::unexpected(DataFileFault{DataFileError::kBadCrc});
                default:
                    return std::unexpected(DataFileFault{DataFileError::kShortRead});
            }
        }
        const bool is_header = rec->type == format::RecordType::kBatchHeader;
        if (is_header) {
            if (batch_until != 0) break;  // 嵌套批头 = 损坏，整批不可见
            auto bh = codec::decode_batch_header_value(rec->value);
            if (!bh) break;  // 批头 value 畸形：torn 语义
            const std::uint64_t until = offset + rec_total + bh->span_bytes;
            // 区间越 EOF：未提交，整批不可见。S69：旧写端最多多算 4 × count 字节，
            // 越界不超过这个数时先读成员，读满 count 条再按实际字节判（见 member_done）。
            if (until > total &&
                until - total > format::kLegacyTombShadowBytes * bh->count) {
                break;
            }
            batch_until = until;
            batch_count = bh->count;
            batch_members = batch_empty_tombs = 0;
        } else if (batch_until != 0) {
            ++batch_members;
            if (rec->type == format::RecordType::kTombstone && rec->value.empty()) {
                ++batch_empty_tombs;
            }
        }
        fn(*rec, offset, rec_total);
        offset += rec_total;
        rd.consume(rec_total);
        if (batch_until != 0) {
            // 批头本身不算成员；成员读完后收口（到达区间末尾或认出旧写端的批），
            // 区间未收口时不推进 lve
            if (!is_header && !member_done()) break;  // 记录跨区间边界 = 账坏
        } else if (out_last_valid_end) {
            *out_last_valid_end = offset;
        }
    }
    // 防线程内存膨胀：一次巨型 record 不应让 buffer 永久占住线程堆。
    rd.shrink();
    return {};
}

// S67：损坏恢复的重新同步（契约见头文件）。
std::expected<std::optional<std::uint64_t>, DataFileFault>
DataFile::find_next_record(std::uint64_t from) {
    const std::uint64_t total = current_offset_;
    // 块读：一块 1 MiB，块与块之间重叠一个记录头，候选记录整条落在块内时直接在
    // 内存里验，不落在块内（大记录）才单独 pread。
    constexpr std::size_t kChunk = 1u << 20;
    std::vector<std::byte> buf(kChunk + format::kHeaderSize);
    std::vector<std::byte> big;

    // 取 [off, off+len) 的字节：优先从当前块里拿，否则 pread 进 big。
    std::uint64_t chunk_off = 0;
    std::size_t chunk_len = 0;
    const auto bytes_at = [&](std::uint64_t off, std::size_t len)
        -> std::expected<std::span<const std::byte>, DataFileFault> {
        if (off >= chunk_off && off + len <= chunk_off + chunk_len) {
            return std::span<const std::byte>(buf.data() + (off - chunk_off), len);
        }
        big.resize(len);
        auto n = file_.pread_into(off, std::span(big.data(), len));
        if (!n) return std::unexpected(io_fault(n.error()));
        if (*n < len) return std::span<const std::byte>{};
        return std::span<const std::byte>(big.data(), len);
    };
    // off 处是否是一条完好的记录；是则给出它的总长。
    const auto valid_at = [&](std::uint64_t off)
        -> std::expected<std::uint64_t, DataFileFault> {  // 0 = 不是
        if (off + format::kHeaderSize > total) return std::uint64_t{0};
        auto h = bytes_at(off, format::kHeaderSize);
        if (!h) return std::unexpected(h.error());
        if (h->size() < format::kHeaderSize) return std::uint64_t{0};
        const auto type = static_cast<std::uint8_t>((*h)[format::kTypeOffset]);
        if (type > static_cast<std::uint8_t>(format::RecordType::kBatchHeader)) {
            return std::uint64_t{0};
        }
        std::uint16_t key_sz;
        std::uint32_t value_sz;
        std::memcpy(&key_sz, h->data() + format::kKeySzOffset, sizeof(key_sz));
        std::memcpy(&value_sz, h->data() + format::kValueSzOffset, sizeof(value_sz));
        const std::uint64_t rec_total =
            static_cast<std::uint64_t>(format::kHeaderSize) + key_sz + value_sz;
        if (off + rec_total > total) return std::uint64_t{0};
        auto r = bytes_at(off, static_cast<std::size_t>(rec_total));
        if (!r) return std::unexpected(r.error());
        if (r->size() < rec_total) return std::uint64_t{0};
        if (!codec::decode_data_record(*r)) return std::uint64_t{0};
        return rec_total;
    };

    for (std::uint64_t off = from; off + format::kHeaderSize <= total;) {
        // 装入以 off 起头的一块；本块能验的起点是「记录头整个落在块内」的那些。
        const std::size_t want = static_cast<std::size_t>(
            std::min<std::uint64_t>(buf.size(), total - off));
        auto n = file_.pread_into(off, std::span(buf.data(), want));
        if (!n) return std::unexpected(io_fault(n.error()));
        chunk_off = off;
        chunk_len = *n;
        if (chunk_len < format::kHeaderSize) break;
        const std::uint64_t last = chunk_off + chunk_len - format::kHeaderSize;  // 含
        for (; off <= last; ++off) {
            // 最便宜的筛：类型字节。
            const auto type = static_cast<std::uint8_t>(
                buf[static_cast<std::size_t>(off - chunk_off) + format::kTypeOffset]);
            if (type > static_cast<std::uint8_t>(format::RecordType::kBatchHeader)) continue;
            auto v = valid_at(off);
            if (!v) return std::unexpected(v.error());
            if (*v == 0) continue;
            const std::uint64_t next = off + *v;
            if (next == total) return std::optional<std::uint64_t>(off);
            auto v2 = valid_at(next);
            if (!v2) return std::unexpected(v2.error());
            if (*v2 != 0) return std::optional<std::uint64_t>(off);
        }
        // 下一块从 last + 1 起（与本块重叠一个记录头减一字节）。
    }
    return std::optional<std::uint64_t>{};
}

std::expected<std::optional<std::uint64_t>, DataFileFault>
DataFile::batch_end_at(std::uint64_t offset) {
    const std::uint64_t total = current_offset_;
    if (offset + format::kHeaderSize > total) return std::optional<std::uint64_t>{};
    std::byte head[format::kHeaderSize];
    auto n = file_.pread_into(offset, std::span(head, format::kHeaderSize));
    if (!n) return std::unexpected(io_fault(n.error()));
    if (*n < format::kHeaderSize) return std::optional<std::uint64_t>{};
    if (static_cast<std::uint8_t>(head[format::kTypeOffset]) !=
        static_cast<std::uint8_t>(format::RecordType::kBatchHeader)) {
        return std::optional<std::uint64_t>{};
    }
    std::uint16_t key_sz;
    std::uint32_t value_sz;
    std::memcpy(&key_sz, head + format::kKeySzOffset, sizeof(key_sz));
    std::memcpy(&value_sz, head + format::kValueSzOffset, sizeof(value_sz));
    const std::uint64_t rec_total =
        static_cast<std::uint64_t>(format::kHeaderSize) + key_sz + value_sz;
    if (rec_total > (1u << 16) || offset + rec_total > total) {
        return std::optional<std::uint64_t>{};  // 批头记录本身很小；否则不是批头
    }
    std::vector<std::byte> rec(static_cast<std::size_t>(rec_total));
    auto m = file_.pread_into(offset, std::span(rec.data(), rec.size()));
    if (!m) return std::unexpected(io_fault(m.error()));
    if (*m < rec.size()) return std::optional<std::uint64_t>{};
    auto view = codec::decode_data_record(rec);
    if (!view) return std::optional<std::uint64_t>{};
    auto bh = codec::decode_batch_header_value(view->value);
    if (!bh) return std::optional<std::uint64_t>{};
    return std::optional<std::uint64_t>(offset + rec_total + bh->span_bytes);
}

// 截到指定大小（torn-write 修复用）：seek 到 new_size 然后 ftruncate。
// 跟 truncate_here 区别：caller 显式给目标大小，不依赖当前 current_offset_。
// 必须处于 write 模式——只读 cask 不该乱动磁盘。
std::expected<void, DataFileFault>
DataFile::truncate_to(std::uint64_t new_size) {
    if (mode_ == Mode::kRead) {
        return std::unexpected(DataFileFault{DataFileError::kIo, 0});
    }
    clamp_written(new_size);  // S65：先收 read_mmap 的界，再截文件
    auto s = file_.seek(static_cast<std::int64_t>(new_size), SEEK_SET);
    if (!s) return std::unexpected(io_fault(s.error()));
    auto t = file_.truncate_here();
    if (!t) return std::unexpected(io_fault(t.error()));
    // 截断后 seek 到文件尾，让下一次 pwrite(current_offset_) 紧接着写。
    // current_offset_ 一般由 caller 主动设（恢复路径调用 truncate_to 时
    // 会把 current_offset_ 同步到 new_size）。
    auto e = file_.seek(0, SEEK_END);
    if (!e) return std::unexpected(io_fault(e.error()));
    current_offset_ = *e;
    return {};
}

// ---------------------------------------------------------------------------
// 文件名工具
// ---------------------------------------------------------------------------

std::string mk_data_filename(std::string_view dirname, std::uint64_t tstamp) {
    std::filesystem::path p = bitcask::detail::from_utf8(dirname);
    p /= (std::to_string(tstamp) + ".bitcask.data");
    return bitcask::detail::to_utf8(p);
}

std::optional<std::uint64_t>
parse_data_tstamp(std::string_view filename) noexcept {
    // 去掉目录前缀；没分隔符就当 basename 用。
    //
    // S37-5：分隔符集合按平台取，等价于 std::filesystem::path::filename()
    // 的判定（此处不用它是因为本函数 noexcept，而构造 path 会分配、可能抛）。
    // **原先只认 '/'**：Windows 上 scanner 交出的是 `C:\dir\42.bitcask.data`，
    // 剥不掉目录 → base 变成 `C:\dir\42` → 数字校验失败 → 返回 nullopt。
    // 后果是 merger.cpp:292 把**每一个**输入文件都判为「不是 data 文件」而跳过，
    // merge 于是「成功」但 records_kept 恒为 0——不报错、不崩，只是从来没干活。
    // 首轮 ctest 里 12 个 merge 相关用例全挂在这一处。
    // Linux 侧分隔符集合仍只有 '/'（'\' 在 POSIX 是合法文件名字符，
    // 不能一并当分隔符），行为逐字不变。
#if defined(_WIN32)
    constexpr std::string_view kSeps = "/\\";
#else
    constexpr std::string_view kSeps = "/";
#endif
    auto slash = filename.find_last_of(kSeps);
    std::string_view base =
        (slash == std::string_view::npos) ? filename : filename.substr(slash + 1);

    constexpr std::string_view kSuffix = ".bitcask.data";
    if (base.size() <= kSuffix.size()) return std::nullopt;
    if (base.compare(base.size() - kSuffix.size(), kSuffix.size(), kSuffix) != 0) {
        return std::nullopt;
    }
    base = base.substr(0, base.size() - kSuffix.size());

    if (base.empty()) return std::nullopt;
    std::uint64_t tstamp = 0;
    for (char c : base) {
        if (c < '0' || c > '9') return std::nullopt;
        tstamp = tstamp * 10 + static_cast<std::uint64_t>(c - '0');
    }
    return tstamp;
}

}  // namespace bitcask::fileops
