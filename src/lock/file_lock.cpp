#include "bitcask/file_lock.hpp"

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <string>
#include <utility>

#include "bitcask/detail/file_util.hpp"

namespace bitcask::lock {

std::expected<FileLock, io::IoError>
FileLock::acquire(std::string_view filename, bool is_write_lock) noexcept {
    io::OpenFlag flags = io::OpenFlag::kReadOnly;
    if (is_write_lock) {
        // kSyncAll（O_SYNC，**非** O_DSYNC）：保证 write_data 写进去的内容
        // （pid / active file 路径等）立刻被其它进程的读锁看到——bitcask 用
        // 这个机制做 stale-lock 检查。S37-1 收编时原样保留该区别：库内其余
        // 写路径用的 kOSync 是 O_DSYNC，只有本处需要元数据也同步。
        flags = io::OpenFlag::kCreate | io::OpenFlag::kSyncAll |
                io::OpenFlag::kNoAppend;  // 见 kNoAppend 注释
    }
    // W1:锁 fd 不随 exec 传给子进程。**这对锁语义是必需的**:若锁基于 fd
    // (flock/OFD),子进程继承 fd 会在父进程关库后仍持锁;且子进程可经该
    // fd 改写锁文件内容(pid 等 stale 检查依据)。
    flags = flags | io::OpenFlag::kCloseOnExec;
    std::string path(filename);
    auto fh = io::open_handle(path, flags);  // mode 0600 = kOwnerOnly（默认）
    if (!fh) return std::unexpected(io::IoError{fh.error()});
    return FileLock(*fh, is_write_lock, std::move(path));
}

std::expected<FileLock, io::IoError>
FileLock::acquire_published(std::string_view filename, std::span<const std::byte> data) noexcept {
    // 临时文件名：pid 区分进程、序号区分本进程内的线程 / 次数。不同进程 / 线程永不同名 ⇒ O_EXCL 不会撞。
    static std::atomic<std::uint64_t> seq{0};
    const std::string path(filename);
    std::string tmp;
    try {
        tmp = path + ".tmp." + std::to_string(io::current_process_id()) + "." +
              std::to_string(seq.fetch_add(1, std::memory_order_relaxed));
    } catch (...) {
        return std::unexpected(io::IoError{ENOMEM});
    }
    const io::OpenFlag flags = io::OpenFlag::kCreate | io::OpenFlag::kSyncAll |
                               io::OpenFlag::kNoAppend | io::OpenFlag::kCloseOnExec;
    auto fh = io::open_handle(tmp, flags);  // 0600
    if (!fh) return std::unexpected(io::IoError{fh.error()});
    // O_SYNC ⇒ 写完即落盘；放上锁路径之前内容已经完整。
    if (!data.empty() && !io::pwrite_all(*fh, data.data(), data.size(), 0)) {
        const int e = errno != 0 ? errno : EIO;
        io::close_handle(*fh);
        (void)io::remove_file(tmp);
        return std::unexpected(io::IoError{e});
    }
    const int rc = io::rename_no_replace(tmp, path);
    if (rc == 0) return FileLock(*fh, /*is_write_lock=*/true, path);
    io::close_handle(*fh);
    (void)io::remove_file(tmp);
    if (rc == EEXIST) return std::unexpected(io::IoError{EEXIST});
    // 文件系统做不到不覆盖地挪：退回旧做法（建空文件再写）。
    auto fl = acquire(path, /*is_write_lock=*/true);
    if (!fl) return fl;
    (void)fl->write_data(data);
    return fl;
}

void FileLock::release_quiet() noexcept {
    // S37-5：原为 `fd_ >= 0`——把 FileHandle 当成 int 的硬编码。Windows 下
    // 该别名是 void*，此式不再可编译。统一走 io::handle_valid。
    if (io::handle_valid(fd_)) {
        // 必须先 unlink 后 close：让仍持有 fd 的 reader 还能从老 inode 读到
        // 一致的内容；如果反过来先 close 后 unlink，新建同名锁文件的进程
        // 可能会被旧 reader 读出 garbage。这是 legacy lock_release 里的
        // 既定顺序，照搬。
        if (is_write_lock_ && !filename_.empty()) {
            // S85：锁路径上若已不是自己这把（被别人当陈旧锁挪走、换上了新锁），不删别人的。
            const auto mine = io::handle_identity(fd_);
            const auto there = io::path_identity(filename_);
            if (!mine || !there || *mine == *there) {
                bitcask::detail::remove_utf8(filename_);
            }
        }
        io::close_handle(fd_);
        fd_ = io::kInvalidHandle;
    }
}

// 把锁文件全部读到内存。两步：fstat 拿大小、pread 一次读完。
// 错误分三种是为了让上层精确判断（fstat 失败可能是 fd 已坏；alloc 失败
// 是 OOM；pread 失败是真正的 I/O 错误）。
std::expected<std::vector<std::byte>, FileLock::ReadError>
FileLock::read_data() noexcept {
    const auto sz = io::handle_size(fd_);
    if (!sz) {
        return std::unexpected(ReadError{ReadErrorKind::kFstat, errno});
    }
    std::vector<std::byte> buf;
    try {
        buf.resize(static_cast<std::size_t>(*sz));
    } catch (...) {
        return std::unexpected(ReadError{ReadErrorKind::kAlloc, 0});
    }
    if (*sz > 0) {
        // S37-1：单次定位读。不套 io::pread_all——后者把短读判为失败，
        // 会改变下面注释所述的 legacy 行为。
        const auto n = io::pread_once(fd_, buf.data(), buf.size(), 0);
        if (!n) {
            return std::unexpected(ReadError{ReadErrorKind::kPread, errno});
        }
        // legacy 这里不检测短读——锁文件本来就 < 一页，pread 不太可能短读，
        // 出现的话就当合法的「内容比 fstat 看到的小」处理（resize 截断）。
        if (*n < buf.size()) buf.resize(*n);
    }
    return buf;
}

// pwrite(0, data) 然后 ftruncate 到 data 的长度：等价于「覆盖整个文件」。
// 仅写锁可用——读锁返回 kNotWritable。给 cask 把「pid + active file 路径」
// 写到 write.lock 里用。
// S85：原为先 truncate 到 0 再 pwrite——两步之间锁文件是空的，并发打开方读到空锁会判陈旧删掉。
// 现在先写后截：新内容盖住开头、截掉旧内容多出的尾巴，任何时刻文件都不空（cask 写的内容总以
// 同一个 pid 开头）。
std::expected<void, FileLock::WriteError>
FileLock::write_data(std::span<const std::byte> data) noexcept {
    if (!is_write_lock_) {
        return std::unexpected(WriteError{WriteErrorKind::kNotWritable, 0});
    }
    // legacy 是单次 pwrite——不循环。这里照搬，以便错误语义完全一致：
    // 部分写在 legacy 里也算成功，不重试。锁文件容量极小，这种简化没
    // 实际风险。
    std::size_t written = 0;
    if (!data.empty()) {
        // legacy 是单次 pwrite——不循环，故不用 io::pwrite_all（那会重试补齐，
        // 改变「部分写也算成功」的既有语义）。
        const auto n = io::pwrite_once(fd_, data.data(), data.size(), 0);
        if (!n) {
            return std::unexpected(WriteError{WriteErrorKind::kPwrite, errno});
        }
        written = *n;
    }
    if (!io::truncate_handle(fd_, written)) {
        return std::unexpected(WriteError{WriteErrorKind::kTruncate, errno});
    }
    return {};
}

}  // namespace bitcask::lock
