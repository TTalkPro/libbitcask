// 文件式咨询锁，用于 bitcask 的 write / merge / create 串行化。
//
// 注意：不是 POSIX flock 也不是 fcntl 锁，bitcask 只依赖
// O_CREAT|O_EXCL 的原子性 + release 时 unlink 来达到「同时只有一个持有者」
// 的语义。所以：
//
//   - 跨进程是安全的（O_EXCL 在内核层是原子的）
//   - 持有进程崩溃后锁文件留在磁盘上，需要 stale-lock reclaim
//     （cask 在 open 时会做：检查锁文件里的 pid 是否还活着，死了就接管）
//   - NFS 上不可靠（O_EXCL 在 NFS 上有历史 bug，本来 bitcask 也不该跑
//     在网络盘上）
//
// === 线程模型 ===
// FileLock 提供的是「进程间互斥」语义；类对象本身没有内部锁。
//   - 同对象的方法（read_data / write_data / release_quiet / 移动）：
//     非线程安全——由对象所有者保证同时仅一个线程在用。
//   - 跨对象 / 跨进程：依赖 O_EXCL 原子性，acquire 自身可在任意线程并发
//     调用（互不冲突；冲突方拿到 EEXIST 错误）。
//   - 跨进程互斥 = bitcask 的「写锁 / merge 锁」语义。
// 上层（cask）通过把 FileLock 放在 std::optional<FileLock> write_lock_ 字段
// 里并保证仅一个 Erlang 进程持有该 Cask 来达成线程安全。

#pragma once

#include <cstddef>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "bitcask/io.hpp"  // IoError

namespace bitcask::lock {

// fd + filename 的所有者；移动语义、析构 release。
class FileLock {
public:
    FileLock() noexcept = default;
    FileLock(io::FileHandle fd, bool is_write_lock,
             std::string filename) noexcept
        : fd_(fd), is_write_lock_(is_write_lock),
          filename_(std::move(filename)) {}
    ~FileLock() noexcept { release_quiet(); }

    FileLock(const FileLock&) = delete;
    FileLock& operator=(const FileLock&) = delete;
    FileLock(FileLock&& o) noexcept
        : fd_(o.fd_), is_write_lock_(o.is_write_lock_),
          filename_(std::move(o.filename_)) { o.fd_ = io::kInvalidHandle; }
    FileLock& operator=(FileLock&& o) noexcept {
        if (this != &o) {
            release_quiet();
            fd_ = o.fd_; is_write_lock_ = o.is_write_lock_;
            filename_ = std::move(o.filename_); o.fd_ = io::kInvalidHandle;
        }
        return *this;
    }

    [[nodiscard]] bool is_open()       const noexcept { return io::handle_valid(fd_); }
    [[nodiscard]] bool is_write_lock() const noexcept { return is_write_lock_; }
    [[nodiscard]] io::FileHandle fd()  const noexcept { return fd_; }
    [[nodiscard]] const std::string& filename() const noexcept { return filename_; }

    // 读锁：O_RDONLY 打开已存在的锁文件——只是为了能读到当前持有者
    //       写进去的元数据（pid、active file 路径），不阻止别人写。
    // 写锁：O_CREAT | O_EXCL | O_RDWR | O_SYNC, mode 0600；EEXIST 表示
    //       已经有别人持有。stale 检查由调用方在拿到 EEXIST 后自己做。
    // 线程安全: 是（每次调用产出新对象；跨线程并发 acquire 由 O_EXCL 仲裁）。
    [[nodiscard]] static std::expected<FileLock, io::IoError>
    acquire(std::string_view filename, bool is_write_lock) noexcept;

    // S85：拿写锁，**锁文件一出现就带着 data**。acquire(filename, true) 之后再 write_data 有一段「锁文件
    // 已存在、内容还是空的」窗口，并发方在这时读到空文件会当成陈旧锁删掉、自己再拿 ⇒ 两方都持锁
    // （feedbacks/2026-12-03-writer-lock-empty-file-taken-as-stale-double-acquire.md）。这里先把 data 写进
    // 同目录的临时文件 `<filename>.tmp.<pid>.<序号>`（O_EXCL | O_SYNC），再 io::rename_no_replace 到 filename：
    // 已存在 ⇒ EEXIST（同 acquire）。文件系统两种不覆盖的挪法都不支持时，退回 acquire + write_data（旧行为，
    // 由调用方对空锁的宽限兜底）。返回的对象与 acquire(filename, true) 的一样（写锁、filename 是锁路径）。
    // 线程安全: 是（同 acquire）。
    [[nodiscard]] static std::expected<FileLock, io::IoError>
    acquire_published(std::string_view filename, std::span<const std::byte> data) noexcept;

    // 释放锁：close fd；如果是 write lock 还会 unlink 锁文件。
    // S85：只在锁路径上的文件仍是自己这把（设备号 + inode / 文件索引与 fd 相同）时才 unlink——锁若已被别人
    // 挪走换成新的，不删别人的。取不到身份时照旧 unlink。
    // 错误吞掉——legacy 行为；这一步出错也没有恢复路径。
    // 线程安全: 否（改 fd_）；caller 保证同一对象此刻无其它线程在用。
    void release_quiet() noexcept;

    // 把锁文件全部读出来。失败时 ReadError 区分 fstat / pread / 内存分配。
    // 线程安全: 是（pread 不动 fd offset）；但 caller 自己保证对象仍未 release。
    enum class ReadErrorKind { kFstat, kPread, kAlloc };
    struct ReadError { ReadErrorKind kind; int errnum = 0; };
    [[nodiscard]] std::expected<std::vector<std::byte>, ReadError>
    read_data() noexcept;

    // 覆盖写：S85 起先 pwrite(offset=0, data) 再 ftruncate 到 data 的长度（原为先 truncate 到 0 再写——
    // 两步之间文件是空的，并发方会把它当成陈旧锁）。cask 写的内容总以同一个 pid 开头，所以任何时刻读到的
    // 都以本进程 pid 开头。仅写锁可用——读锁会返回 kNotWritable。给 cask 写「我是当前 writer，pid=N，active=...」用。
    // 线程安全: 否（pwrite 与 ftruncate 两步，非原子，多线程并发会撕裂内容）；
    // caller 保证对同一对象 write_data 调用串行。
    enum class WriteErrorKind { kNotWritable, kTruncate, kPwrite };
    struct WriteError { WriteErrorKind kind; int errnum = 0; };
    [[nodiscard]] std::expected<void, WriteError>
    write_data(std::span<const std::byte> data) noexcept;

private:
    io::FileHandle fd_ = io::kInvalidHandle;
    bool is_write_lock_ = false;
    std::string filename_;
};

}  // namespace bitcask::lock
