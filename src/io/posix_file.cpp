#include "bitcask/io.hpp"

#include <signal.h>
#include <sys/resource.h>
#include <cerrno>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <utility>

namespace bitcask::io {

namespace {

// 把 bitcask 的 OpenFlag 翻成 POSIX open(2) 的 flag 位。
// 规则跟 legacy bitcask_nifs.c::get_file_open_flags 完全一致：
//   默认       = O_RDWR | O_APPEND | O_CREAT
//   kCreate    = O_CREAT | O_EXCL | O_RDWR | O_APPEND   （覆盖默认）
//   kTruncate  = O_RDWR | O_CREAT | O_TRUNC             （覆盖默认，无 APPEND）
//   kReadOnly  = O_RDONLY                               （覆盖默认）
//   kWriteOnly = O_WRONLY                               （覆盖默认）
//   kOSync     = 在以上基础上 OR 一个 O_DSYNC
//   kSyncAll   = 在以上基础上 OR 一个 O_SYNC
//   kCloseOnExec = 在以上基础上 OR 一个 O_CLOEXEC
//
// 基模式四选一，按 kTruncate → kCreate → kReadOnly → kWriteOnly 顺序覆盖；
// 调用方保证不同时给互斥的基模式位（与收编前各站点一一对应，无混用形态）。
int translate_open_flags(OpenFlag in) noexcept {
    int flags = O_RDWR | O_APPEND | O_CREAT;
    if (has_flag(in, OpenFlag::kCreate)) {
        flags = O_CREAT | O_EXCL | O_RDWR | O_APPEND;
    }
    if (has_flag(in, OpenFlag::kTruncate)) {
        // **不带 O_APPEND**：向量段 build 走 pwrite 定位写，O_APPEND 会让
        // 每次写强制落到文件尾，破坏「回头补文件头」的写法。
        flags = O_RDWR | O_CREAT | O_TRUNC;
    }
    if (has_flag(in, OpenFlag::kReadOnly)) {
        flags = O_RDONLY;
    }
    if (has_flag(in, OpenFlag::kWriteOnly)) {
        flags = O_WRONLY;
    }
    if (has_flag(in, OpenFlag::kOSync)) {
        // S13-P2：O_DSYNC 而非 O_SYNC——追加写场景下 fdatasync 语义已保证
        // 数据 + 文件大小（检索数据所需的全部元数据）落盘，省去每次写的
        // mtime 等 journal 元数据提交。durability 语义不变。
        flags |= O_DSYNC;
    }
    if (has_flag(in, OpenFlag::kSyncAll)) {
        flags |= O_SYNC;  // 全同步（含元数据）——仅 write.lock 用
    }
    if (has_flag(in, OpenFlag::kCloseOnExec)) {
        flags |= O_CLOEXEC;
    }
    if (has_flag(in, OpenFlag::kNoAppend)) {
        flags &= ~O_APPEND;  // 见 OpenFlag::kNoAppend 注释（pwrite × O_APPEND）
    }
    return flags;
}

// 单次 read / write 的字节上限。取 Linux 的 MAX_RW_COUNT：Linux 对更大的请求自己截成短读 /
// 短写；macOS 则对 > INT_MAX 的请求直接 EINVAL（实测 pread / pwrite 2^31 字节均如此）。
// 统一先截到这个值 ⇒ 各平台都是「短读 / 短写」语义，Linux 行为逐字不变。
constexpr std::size_t kMaxIoBytes = 0x7ffff000u;

constexpr std::size_t clamp_io(std::size_t n) noexcept {
    return std::min(n, kMaxIoBytes);
}

// 把 fd 的数据 + 取回数据所需的元数据落到**介质**上。0 = 成功，否则返回 −1 并置 errno。
//
// macOS：没有公开的 fdatasync；fsync(2) 只保证数据交给了驱动器，**不刷驱动器写缓存**（手册明载，
// 掉电可丢、可乱序），要落介质必须 fcntl(F_FULLFSYNC)。本库的持久化契约（sync_strategy、批提交、
// tmp + rename 前的 sync）说的是掉电不丢，故用 F_FULLFSYNC。代价实测（Apple M4 内置盘，写 4 KiB
// 后同步）：fsync 28 µs、F_FULLFSYNC 4.1 ms。
// 不支持它的文件系统（部分网络盘 / FUSE）退回 fsync；其他错误（EIO 等）如实上报，不拿 fsync 的
// 成功把它盖掉。
int sync_to_media(int fd) noexcept {
#if defined(__APPLE__)
    if (::fcntl(fd, F_FULLFSYNC) != -1) return 0;
    if (errno != ENOTSUP && errno != EOPNOTSUPP && errno != ENOTTY && errno != EINVAL) {
        return -1;
    }
    return ::fsync(fd);
#else
    return ::fdatasync(fd);
#endif
}

// kOSync 句柄（O_DSYNC）写完之后要不要补一次介质同步。Linux / BSD 的 O_DSYNC 写返回即落盘，
// 不用补。macOS 的 O_DSYNC 与 fsync 同级、不刷驱动器缓存（实测 49 µs / 次，与 F_FULLFSYNC 差两个
// 数量级），而 DataFile 把 kOSync 写当成「返回即持久」推进持久水位 ⇒ 必须补。
// File 是公开类型、不能加数据成员（ABI），故向内核问 fd 的 flag（0.2 µs）。
// write.lock 用的是 kSyncAll（O_SYNC，另一个位），只求对别的进程可见，不在此列。
bool finish_dsync_write([[maybe_unused]] int fd) noexcept {
#if defined(__APPLE__)
    const int fl = ::fcntl(fd, F_GETFL);
    if (fl != -1 && (fl & O_DSYNC) != 0) return sync_to_media(fd) == 0;
#endif
    return true;
}

constexpr mode_t translate_mode(FileMode m) noexcept {
    switch (m) {
        case FileMode::kWorldReadable:  // 0644
            return static_cast<mode_t>(S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH);
        case FileMode::kUmaskDefault:   // 0666——与 std::fopen 建档权限一致
            return static_cast<mode_t>(S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP |
                                       S_IROTH | S_IWOTH);
        case FileMode::kOwnerOnly:
        default:                        // 0600
            return static_cast<mode_t>(S_IRUSR | S_IWUSR);
    }
}

}  // namespace

std::expected<FileHandle, IoError>
open_handle(std::string_view path, OpenFlag flags, FileMode mode) noexcept {
    // open(2) 需要 NUL-terminated 字符串；caller 给的 string_view 可能不带
    // 末尾 NUL（NIF 那边先 copy 进固定缓冲区再传过来），所以这里再 copy 一份。
    std::string p(path);
    const int fd =
        ::open(p.c_str(), translate_open_flags(flags), translate_mode(mode));
    if (fd < 0) return std::unexpected(IoError{errno});
    return fd;
}

std::expected<File, IoError>
File::open(std::string_view path, OpenFlag flags, FileMode mode) noexcept {
    auto h = open_handle(path, flags, mode);
    if (!h) return std::unexpected(h.error());
    return File{*h};
}

void close_handle(FileHandle h) noexcept {
    if (handle_valid(h)) ::close(h);
}

// 关 fd；幂等（多次调用安全）。close 错误吞掉——legacy 行为，反正
// close 失败没有合理的恢复路径。
void File::close_quiet() noexcept {
    if (handle_valid(fd_)) {
        ::close(fd_);
        fd_ = kInvalidHandle;
    }
}

// fdatasync(2)：确保 fd 的脏数据页 + 检索所需元数据（文件大小）落盘。
// bitcask 的 sync_strategy 控制何时调用。S13-P2：fdatasync 替代 fsync——
// 追加写下持久性等价，每次省一笔 mtime 等元数据 journal 提交（ext4/xfs 可观）。
// macOS 走 F_FULLFSYNC，见 sync_to_media。
std::expected<void, IoError> File::sync() noexcept {
    if (sync_to_media(fd_) == -1) return std::unexpected(IoError{errno});
    return {};
}

// pread：保留「短读不当 EOF」的语义。返回值三种：
//   ReadOk{data}  — 读到 data.size() 字节（可能 < count，是合法短读）
//   ReadEof       — 0 字节（真 EOF）
//   IoError       — errno（不重试 EINTR——caller 需要的话自己重试）
ReadResult File::pread(std::uint64_t offset, std::size_t count) noexcept {
    std::vector<std::byte> buf(count);
    const ssize_t n = ::pread(fd_, buf.data(), clamp_io(count), static_cast<off_t>(offset));
    if (n > 0) {
        if (static_cast<std::size_t>(n) < count) buf.resize(static_cast<std::size_t>(n));
        return ReadOk{std::move(buf)};
    }
    if (n == 0) return ReadEof{};
    return std::unexpected(IoError{errno});
}

// pread 零分配版：读进 caller 缓冲区，返回读到的字节数（0 = EOF）。
std::expected<std::size_t, IoError>
File::pread_into(std::uint64_t offset, std::span<std::byte> buf) noexcept {
    const ssize_t n =
        ::pread(fd_, buf.data(), clamp_io(buf.size()), static_cast<off_t>(offset));
    if (n < 0) return std::unexpected(IoError{errno});
    return static_cast<std::size_t>(n);
}

// pwrite：循环写直到全部完成或出错。部分写不会被当作成功返回。
// 注意 w==0 也算错误（极少见，通常意味着 EAGAIN 在 non-blocking fd 上）。
std::expected<void, IoError>
File::pwrite(std::uint64_t offset, std::span<const std::byte> data) noexcept {
    const std::byte* buf = data.data();
    std::size_t remaining = data.size();
    off_t off = static_cast<off_t>(offset);
    while (remaining > 0) {
        const ssize_t w = ::pwrite(fd_, buf, clamp_io(remaining), off);
        if (w <= 0) return std::unexpected(IoError{errno});
        buf += w;
        off += w;
        remaining -= static_cast<std::size_t>(w);
    }
    if (!finish_dsync_write(fd_)) return std::unexpected(IoError{errno});
    return {};
}

// 顺序 read：用当前 fd 偏移。返回语义跟 pread 一致。
ReadResult File::read(std::size_t count) noexcept {
    std::vector<std::byte> buf(count);
    const ssize_t n = ::read(fd_, buf.data(), clamp_io(count));
    if (n > 0) {
        if (static_cast<std::size_t>(n) < count) buf.resize(static_cast<std::size_t>(n));
        return ReadOk{std::move(buf)};
    }
    if (n == 0) return ReadEof{};
    return std::unexpected(IoError{errno});
}

// 顺序 write：循环到全部写完。跟 pwrite 一致，部分写继续。
std::expected<void, IoError>
File::write(std::span<const std::byte> data) noexcept {
    const std::byte* buf = data.data();
    std::size_t remaining = data.size();
    while (remaining > 0) {
        const ssize_t w = ::write(fd_, buf, clamp_io(remaining));
        if (w <= 0) return std::unexpected(IoError{errno});
        buf += w;
        remaining -= static_cast<std::size_t>(w);
    }
    if (!finish_dsync_write(fd_)) return std::unexpected(IoError{errno});
    return {};
}

// lseek 包装。返回新偏移。whence: SEEK_SET/CUR/END。
std::expected<std::uint64_t, IoError>
File::seek(std::int64_t offset, int whence) noexcept {
    const off_t r = ::lseek(fd_, static_cast<off_t>(offset), whence);
    if (r == static_cast<off_t>(-1)) return std::unexpected(IoError{errno});
    return static_cast<std::uint64_t>(r);
}

// 便捷：seek 到文件头。
std::expected<void, IoError> File::seek_bof() noexcept {
    const off_t r = ::lseek(fd_, 0, SEEK_SET);
    if (r == static_cast<off_t>(-1)) return std::unexpected(IoError{errno});
    return {};
}

// ftruncate 到当前 offset：截断 offset 之后的所有内容。注意是「截到这里」
// 而不是「截到 0」——给 torn-write 修复用。
std::expected<void, IoError> File::truncate_here() noexcept {
    const off_t cur = ::lseek(fd_, 0, SEEK_CUR);
    if (cur == static_cast<off_t>(-1)) return std::unexpected(IoError{errno});
    if (::ftruncate(fd_, cur) == -1) return std::unexpected(IoError{errno});
    return {};
}

// --- S37-1 新增成员 ---------------------------------------------------------

std::expected<void, IoError> File::truncate(std::uint64_t length) noexcept {
    if (::ftruncate(fd_, static_cast<off_t>(length)) == -1) {
        return std::unexpected(IoError{errno});
    }
    return {};
}

std::expected<std::uint64_t, IoError> File::size() const noexcept {
    struct stat st{};
    if (::fstat(fd_, &st) != 0) return std::unexpected(IoError{errno});
    return static_cast<std::uint64_t>(st.st_size);
}

std::expected<FileIdentity, IoError> File::identity() const noexcept {
    struct stat st{};
    if (::fstat(fd_, &st) != 0) return std::unexpected(IoError{errno});
    return FileIdentity{static_cast<std::uint64_t>(st.st_dev),
                        static_cast<std::uint64_t>(st.st_ino)};
}


// ---------------------------------------------------------------------------
// S36 后续（backlog B3）：MappedFile——只读整文件 mmap 的 RAII（语义与
// 线程模型见 io.hpp 类注释）。
// ---------------------------------------------------------------------------

MappedFile::~MappedFile() { reset(); }

MappedFile& MappedFile::operator=(MappedFile&& o) noexcept {
    if (this != &o) {
        reset();
        base_ = o.base_;
        len_ = o.len_;
        o.base_ = nullptr;
        o.len_ = 0;
    }
    return *this;
}

MappedFile MappedFile::map_readonly(FileHandle fd, std::size_t len,
                                    bool advise_random) noexcept {
    MappedFile m;
    if (!handle_valid(fd) || len == 0) return m;
    void* base = ::mmap(nullptr, len, PROT_READ, MAP_SHARED, fd, 0);
    if (base == MAP_FAILED) return m;  // 无效对象——caller 走 pread 回退
    if (advise_random) {
        ::madvise(base, len, MADV_RANDOM);  // best-effort
    }
    m.base_ = static_cast<const std::byte*>(base);
    m.len_ = len;
    return m;
}

void MappedFile::advise_normal() noexcept {
    if (base_ != nullptr) {
        ::madvise(const_cast<std::byte*>(base_), len_, MADV_NORMAL);  // best-effort
    }
}

void MappedFile::reset() noexcept {
    if (base_ != nullptr) {
        ::munmap(const_cast<std::byte*>(base_), len_);
        base_ = nullptr;
        len_ = 0;
    }
}

// ---------------------------------------------------------------------------
// S37-1：句柄级 / 路径级自由函数（POSIX 后端）
// ---------------------------------------------------------------------------

bool sync_data(FileHandle h) noexcept {
    return sync_to_media(h) == 0;
}

bool truncate_handle(FileHandle h, std::uint64_t length) noexcept {
    return ::ftruncate(h, static_cast<off_t>(length)) == 0;
}

std::optional<std::uint64_t> handle_size(FileHandle h) noexcept {
    struct stat st{};
    if (::fstat(h, &st) != 0) return std::nullopt;
    return static_cast<std::uint64_t>(st.st_size);
}

std::optional<FileIdentity> handle_identity(FileHandle h) noexcept {
    struct stat st{};
    if (::fstat(h, &st) != 0) return std::nullopt;
    return FileIdentity{static_cast<std::uint64_t>(st.st_dev),
                        static_cast<std::uint64_t>(st.st_ino)};
}

std::optional<FileIdentity> path_identity(const std::string& path) noexcept {
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0) return std::nullopt;
    return FileIdentity{static_cast<std::uint64_t>(st.st_dev),
                        static_cast<std::uint64_t>(st.st_ino)};
}

// EINTR 重试（审计修复 2026-07-13：此前 w<0 一律判失败——极端信号压力下
// build 假失败）。w==0 仍判失败（磁盘满等无进展场景防死循环）。
bool pwrite_all(FileHandle h, const void* buf, std::size_t len,
                std::uint64_t off) noexcept {
    const auto* p = static_cast<const std::uint8_t*>(buf);
    while (len > 0) {
        const ssize_t w = ::pwrite(h, p, clamp_io(len), static_cast<off_t>(off));
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        p   += w;
        off += static_cast<std::uint64_t>(w);
        len -= static_cast<std::size_t>(w);
    }
    return true;
}

bool pread_all(FileHandle h, void* buf, std::size_t len,
               std::uint64_t off) noexcept {
    auto* p = static_cast<std::uint8_t*>(buf);
    while (len > 0) {
        const ssize_t r = ::pread(h, p, clamp_io(len), static_cast<off_t>(off));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;  // EOF 短读 = 失败（调用方读已知长度）
        p   += r;
        off += static_cast<std::uint64_t>(r);
        len -= static_cast<std::size_t>(r);
    }
    return true;
}

std::optional<std::size_t> pread_once(FileHandle h, void* buf, std::size_t len,
                                      std::uint64_t off) noexcept {
    const ssize_t n = ::pread(h, buf, clamp_io(len), static_cast<off_t>(off));
    if (n < 0) return std::nullopt;
    return static_cast<std::size_t>(n);
}

std::optional<std::size_t> pwrite_once(FileHandle h, const void* buf,
                                       std::size_t len,
                                       std::uint64_t off) noexcept {
    const ssize_t n = ::pwrite(h, buf, clamp_io(len), static_cast<off_t>(off));
    if (n < 0) return std::nullopt;
    return static_cast<std::size_t>(n);
}

// POSIX 的 rename(2) 目标存在时原子覆盖——正是各原子写站点依赖的语义。
// Windows 后端须改 MoveFileExW(MOVEFILE_REPLACE_EXISTING|
// MOVEFILE_WRITE_THROUGH)，因为 CRT 的 rename 目标存在即失败（见 io.hpp）。
bool atomic_rename(const std::string& from, const std::string& to) noexcept {
    return std::rename(from.c_str(), to.c_str()) == 0;
}

// S85：见 io.hpp。link 在所有 POSIX 上都是「目标已存在即 EEXIST」；文件系统不支持硬链接（vfat / exFAT 等）
// 时 Linux 退到 renameat2(RENAME_NOREPLACE)（直接走 syscall：glibc 2.28 之前没有包装），macOS 退到
// renamex_np(RENAME_EXCL)。
int rename_no_replace(const std::string& from, const std::string& to) noexcept {
    if (::link(from.c_str(), to.c_str()) == 0) {
        (void)::unlink(from.c_str());
        return 0;
    }
    int e = errno;
    if (e == EEXIST) return EEXIST;
#if defined(__linux__) && defined(SYS_renameat2)
    constexpr unsigned kRenameNoReplace = 1U;  // RENAME_NOREPLACE（<linux/fs.h>）
    if (::syscall(SYS_renameat2, AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(),
                  kRenameNoReplace) == 0) {
        return 0;
    }
    e = errno;
#elif defined(__APPLE__)
    if (::renamex_np(from.c_str(), to.c_str(), RENAME_EXCL) == 0) return 0;
    e = errno;
#endif
    return e != 0 ? e : EIO;
}

void sync_directory(const std::string& path) noexcept {
    const int dfd = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0) {
#if defined(__APPLE__)
        (void)sync_to_media(dfd);  // rename 的目录项也要过驱动器缓存（目录 fd 支持 F_FULLFSYNC）
#else
        ::fsync(dfd);
#endif
        ::close(dfd);
    }
}

// P4：POSIX 下 std::filesystem 的 error_code 本就装 errno，恒等即可。
int errno_of_native(int native_error) noexcept { return native_error; }

std::size_t page_size() noexcept {
    const long ps = ::sysconf(_SC_PAGESIZE);
    return ps > 0 ? static_cast<std::size_t>(ps) : 4096u;
}

void prefetch_range(const void* addr, std::size_t len) noexcept {
    if (addr == nullptr || len == 0) return;
    // best-effort：返回值故意丢弃（失败时页仍会在缺页时按需装入）。
    ::madvise(const_cast<void*>(addr), len, MADV_WILLNEED);
}

bool remove_file(const std::string& path) noexcept {
    return ::unlink(path.c_str()) == 0;
}

// --- 进程原语 ---------------------------------------------------------------

int current_process_id() noexcept {
    return static_cast<int>(::getpid());
}

// 对应 legacy bitcask_lockops:os_pid_exists/1 的 `kill -0 <pid>` 做法：
//   返回 0     — 信号能投递，进程在
//   -1 + ESRCH — 进程已死
//   -1 + EPERM — 进程在但我们无权 signal（保守地视为「活着」，避免误删
//                别人的 lock）
bool process_alive(int pid) noexcept {
    if (pid <= 0) return false;
    if (::kill(pid, 0) == 0) return true;
    return errno != ESRCH;
}

// S37-5：POSIX 侧不提供进程实例令牌，恒返回 0 ——理由见 io.hpp 的长注释
// （Linux pid 顺序分配、绕 pid_max 才回卷，仅按 pid 判断是本库长期既有行为；
// 引入 /proc/<pid>/stat 的 starttime 属本届不涉及的行为变更）。
// 于是 process_alive(pid, token) 在 POSIX 上恒等于 process_alive(pid)，
// Linux 行为逐字不变。
std::uint64_t process_start_token(int /*pid*/) noexcept { return 0; }

bool process_alive(int pid, std::uint64_t /*expect_token*/) noexcept {
    return process_alive(pid);
}

std::optional<std::uint64_t> max_open_files() noexcept {
    struct ::rlimit rl{};
    if (::getrlimit(RLIMIT_NOFILE, &rl) != 0) return std::nullopt;
    if (rl.rlim_cur == RLIM_INFINITY) return std::nullopt;
    return static_cast<std::uint64_t>(rl.rlim_cur);
}

}  // namespace bitcask::io
