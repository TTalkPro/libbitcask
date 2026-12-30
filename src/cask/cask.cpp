#include "bitcask/cask.hpp"
#include "bitcask/detail/cpu_features.hpp"
#include "bitcask/detail/icu_util.hpp"  // S38：Unicode 数据版本比对
#include "bitcask/detail/cpu_relax.hpp"  // S89-2：cpu_relax（x86 pause / AArch64 yield）
#include "bitcask/diskann_plugin.hpp"  // S32-M5：DiskANN 引擎工厂
#include "bitcask/ivf_plugin.hpp"  // S32-M3：IVF 引擎工厂


#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>   // EMFILE / ENFILE
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <limits>   // S37-5：parse_start_token 的溢出保护
#include <map>
#include <random>  // S45-4：提交抖动（仅测试）
#include <thread>

#include "bitcask/format.hpp"
#include "bitcask/index_registry.hpp"
#include "bitcask/jieba_analyzer.hpp"  // S57：jieba_missing_dict_file（open 报文）
#include "bitcask/merger.hpp"
#include "bitcask/oki_state.hpp"  // S33-4：flush 搭快照车 / 阈值 flush
#include "bitcask/detail/scanner.hpp"
#include "bitcask/codec.hpp"   // V6.1: GetResultView::ctor 解码 DocValue

#include "cask_internal.hpp"  // S21-3 B1：拆分 TU 共用助手/常量
#include "bitcask/detail/path_utf8.hpp"

namespace bitcask {

namespace {
namespace fs = std::filesystem;

// S37-1：进程存活探测下沉到 io seam（原 kill(pid,0)）。**Windows 下 PID
// 复用快，仅凭 pid 判断会误判——见 io::process_alive 的告警注释。**

// 锁文件内容格式（legacy 和我们都遵守）：
//   "<pid> <active_data_file_path>\n"
//   或者只有 "<pid>\n"（active 文件还没建好的时候）
// 这个函数从路径 basename 里抠出 tstamp/file_id，给 merger 在 needs_merge
// 时排除「writer 正在写的文件」用。返回 0 表示没路径或解不出来。
[[nodiscard]] std::uint32_t
parse_active_file_id_from_lock(std::span<const std::byte> bytes) noexcept {
    // Skip leading PID digits.
    std::size_t i = 0;
    while (i < bytes.size() && static_cast<char>(bytes[i]) >= '0' &&
                                static_cast<char>(bytes[i]) <= '9') {
        ++i;
    }
    if (i == bytes.size() || static_cast<char>(bytes[i]) != ' ') return 0;
    ++i;  // skip the space

    // Take the rest up to newline as the path.
    std::size_t end = i;
    while (end < bytes.size() && static_cast<char>(bytes[end]) != '\n') ++end;
    std::string path(reinterpret_cast<const char*>(bytes.data() + i), end - i);
    if (path.empty()) return 0;

    auto t = fileops::parse_data_tstamp(path);
    if (!t) return 0;
    return static_cast<std::uint32_t>(*t);
}

// Parse the leading positive integer from `bytes` (the lock-file payload
// is "<pid> <activefile>\n" — we only care about the pid).
[[nodiscard]] int parse_leading_pid(std::span<const std::byte> bytes) noexcept {
    int pid = 0;
    bool any_digit = false;
    for (auto byte : bytes) {
        char c = static_cast<char>(byte);
        if (c >= '0' && c <= '9') {
            // S25-M4:先检查再乘，避免有符号整数溢出 UB。
            if (pid > (1 << 30)) return -1;
            pid = pid * 10 + (c - '0');
            any_digit = true;
        } else {
            break;
        }
    }
    return any_digit ? pid : -1;
}

// ---------------------------------------------------------------------------
// S37-5（风险 #2）：锁文件的**第二行** = 进程实例令牌。
//
// 格式演进为：
//     "<pid> <activefile>\n<start_token>\n"
//                          ^^^^^^^^^^^^^ 本届新增
//
// **刻意加成第二行而不是扩到第一行**：现有两个解析器都只看首行——
// parse_leading_pid 只读开头的连续数字，parse_active_file_id_from_lock
// 把第一个空格到第一个 '\n' 之间整段当作路径。往第一行追加任何东西都会被
// 当成路径的一部分（file_id 解析随之失效）；加第二行则对两者完全不可见，
// 于是新旧锁文件双向兼容：旧库被新代码读到 → 令牌缺失（0）→ 退化为按 pid 判，
// 与升级前行为一致；新库被旧代码读到 → 第二行被忽略。
[[nodiscard]] std::uint64_t
parse_start_token(std::span<const std::byte> bytes) noexcept {
    std::size_t i = 0;
    while (i < bytes.size() && static_cast<char>(bytes[i]) != '\n') ++i;
    if (i == bytes.size()) return 0;  // 只有一行 → 无令牌
    ++i;                              // 跳过换行
    std::uint64_t tok = 0;
    bool any_digit = false;
    for (; i < bytes.size(); ++i) {
        const char c = static_cast<char>(bytes[i]);
        if (c < '0' || c > '9') break;
        if (tok > (std::numeric_limits<std::uint64_t>::max() - 9) / 10) return 0;
        tok = tok * 10 + static_cast<std::uint64_t>(c - '0');
        any_digit = true;
    }
    return any_digit ? tok : 0;
}

// 组装锁文件内容。active_path 为空则只写 pid 行（active data file 还没建）。
[[nodiscard]] std::string make_lock_payload(const std::string& active_path) {
    const int pid = io::current_process_id();
    std::string s = std::to_string(pid);
    if (!active_path.empty()) {
        s += ' ';
        s += active_path;
    }
    s += '\n';
    // 令牌行。POSIX 后端恒给 0，此时仍写出来（"0\n"）——让格式在两平台一致，
    // 解析端把 0 当作「无令牌」处理。
    s += std::to_string(io::process_start_token(pid));
    s += '\n';
    return s;
}

// S67：本线程最近一次回收的陈旧写锁里记的活跃文件 id（0 = 锁里还没写路径）。
// 有值 ⇒ 上一个写者没有正常关闭（崩溃 / 掉电），它当时正在写的文件可能带一段没
// 写完的尾巴。Cask::open 在同一线程上先拿锁、后做恢复，恢复开头取走这份证据
// （detail::take_stale_writer_evidence）。Cask 不能加数据成员，所以走线程局部。
thread_local std::optional<std::uint32_t> tl_stale_writer_active;

// S85：读不出 pid 的锁（空文件 / 内容残缺）在这段时间内当作「正在建」，不回收。15.0.0 及更早的写端
// 先 O_EXCL 建空文件、之后才写 pid，并发打开方在两步之间读到的就是空锁；新写端
// （FileLock::acquire_published）的锁一出现就带 pid，但目录里可能还有旧版本进程。崩溃留下的空锁过了宽限照旧回收。
constexpr auto kUnreadableLockGrace = std::chrono::seconds(5);

// 锁文件最后修改距今是否还在宽限内。取不到 mtime（文件已消失等）按「还在」算——宁可这次报 kWriteLocked。
[[nodiscard]] bool lock_recently_touched(const std::string& path) noexcept {
    std::error_code ec;
    const auto mtime = fs::last_write_time(bitcask::detail::from_utf8(path), ec);
    if (ec) return true;
    const auto age = fs::file_time_type::clock::now() - mtime;
    return age < kUnreadableLockGrace;
}

// 陈旧锁先挪到这个唯一的墓碑名，再核对挪走的是不是刚才判死的那一把。
[[nodiscard]] std::string stale_tombstone_name(const std::string& path) {
    static std::atomic<std::uint64_t> seq{0};
    return path + ".stale." + std::to_string(io::current_process_id()) + "." +
           std::to_string(seq.fetch_add(1, std::memory_order_relaxed));
}

// 如果锁文件里记录的 pid 已死（或读不出 pid 且过了宽限），回收它，让 caller 重试拿锁。返回 true = 值得重试。
//
// S85：此前注释说「从读 pid 到 unlink 之间的竞态只在 crash recovery 路径出现」——不对：15.0.0 的写端建锁时
// 先建空文件、后写 pid，任何两个并发打开都会撞上「读到空锁 ⇒ pid = −1 ⇒ 判死 ⇒ 删掉别人刚建的锁」，
// 两方都拿到写锁（feedbacks/2026-12-03-writer-lock-empty-file-taken-as-stale-double-acquire.md）。现在：
//   1. 写端用 FileLock::acquire_published，锁文件一出现就带 pid；write_data 先写后截，任何时刻都不空；
//   2. 读不出 pid 的锁在 kUnreadableLockGrace 内不回收（兼容旧写端的空锁窗口）；
//   3. 回收不直接 unlink 锁路径：先 rename 到唯一的墓碑名，再核对墓碑与判死时读的是同一个文件（设备号 +
//      inode / 文件索引）。不是 ⇒ 判死之后锁已被别人回收并换上新锁，我们挪走的是活锁 ⇒ 不覆盖地挪回去、
//      报 kWriteLocked。挪回去时若又有第三方放上了锁（三方同时撞同一把陈旧锁），被挪走的那一方就丢了锁的
//      目录项——它关库时 release_quiet 认得出不是自己的锁、不会删别人的，但这一刻会有两个持有者；需要三个
//      打开方在微秒级窗口里同时撞同一把陈旧锁，不再往下处理。
[[nodiscard]] bool try_remove_stale_lock(const std::string& path) noexcept {
    auto rl = lock::FileLock::acquire(path, /*write*/ false);
    if (!rl) return true;  // 已经没了（持有者刚释放 / 别人刚回收）：重试一次拿锁，结果自会说明

    const auto ident = io::handle_identity(rl->fd());
    auto data = rl->read_data();
    bool dead = false;
    if (data) {
        const std::span<const std::byte> payload(data->data(), data->size());
        const int pid = parse_leading_pid(payload);
        // S37-5：带令牌比对。令牌为 0（老锁文件 / POSIX）时 process_alive
        // 退化为纯 pid 判断，与本届之前逐字一致。Windows 上它是唯一能挡住
        // 「新进程复用了崩溃进程 PID → 有效 stale lock 永远回收不掉 →
        // 库彻底打不开」的东西。
        const std::uint64_t token = parse_start_token(payload);
        if (pid == -1) {
            // 读不出 pid：旧写端正在建（空文件），或崩在建文件与写 pid 之间。见 kUnreadableLockGrace。
            dead = !lock_recently_touched(path);
        } else if (!io::process_alive(pid, token)) {
            dead = true;
        }
    } else {
        dead = !lock_recently_touched(path);  // 读不出来：同上
    }
    rl->release_quiet();  // closes fd; read locks don't unlink
    if (!dead) return false;

    std::string tomb;
    try {
        tomb = stale_tombstone_name(path);
    } catch (...) {
        return false;
    }
    if (!io::atomic_rename(path, tomb)) {  // 已被别人挪走 / 删掉：重试一次拿锁
        // S89-11：OpenBSD 的 rename(2) 在两方同时挪同一个源时不是原子的——后到的一方可能先建好目标名、
        // 再去摘源名时发现已被先到的一方挪走，于是报 ENOENT，**目标名却留下了**（满载下实测撞到，见
        // TASK.md S89-11）。墓碑名对本次调用唯一，此时那个名字下若有文件只可能是我们这次 rename 建出的
        // 多余硬链接；删掉它不影响其他任何目录项（同一 inode 的别的名字照旧）。各平台都安全，不按平台分支。
        (void)io::remove_file(tomb);
        return true;
    }
    const auto moved = io::path_identity(tomb);
    if (ident && moved && !(*ident == *moved)) {
        // 挪走的不是判死的那一把：放回去（不覆盖）。放不回去就删掉墓碑，免得留垃圾。
        if (io::rename_no_replace(tomb, path) != 0) (void)io::remove_file(tomb);
        return false;
    }
    (void)io::remove_file(tomb);
    // S67：记下「上一个写者是崩掉的」以及它当时的活跃文件。
    tl_stale_writer_active =
        data ? parse_active_file_id_from_lock(
                   std::span<const std::byte>(data->data(), data->size()))
             : std::uint32_t{0};
    return true;
}

// 拿一把写锁 / merge 锁（锁文件一出现就带 pid 行 + 进程令牌行），自带陈旧锁回收。被别人持有 ⇒ kWriteLocked。
[[nodiscard]] std::expected<lock::FileLock, CaskFault>
acquire_lock_file(const std::string& lock_path) {
    // S37-5：pid 行 + 进程实例令牌行（见 make_lock_payload / parse_start_token）。
    const std::string pid_line = make_lock_payload(/*active_path=*/"");
    const auto pid_bytes = std::span<const std::byte>(
        reinterpret_cast<const std::byte*>(pid_line.data()), pid_line.size());
    auto fl = lock::FileLock::acquire_published(lock_path, pid_bytes);
    if (!fl && fl.error().errnum == EEXIST) {
        if (try_remove_stale_lock(lock_path)) {
            fl = lock::FileLock::acquire_published(lock_path, pid_bytes);
        }
    }
    if (!fl) {
        if (fl.error().errnum == EEXIST) {
            return std::unexpected(err(CaskError::kWriteLocked, lock_path));
        }
        return std::unexpected(io_fault(fl.error().errnum, lock_path));
    }
    return std::move(*fl);
}

// 拿 bitcask.write.lock，自带 stale-lock 回收。先只写一行 pid；active
// data file 路径要等 ensure_active_writer 创建文件后才能补上。
// Cask::open 跟 close_write_file → 下一次 put 重新拿锁时都走这条路径。
[[nodiscard]] std::expected<lock::FileLock, CaskFault>
acquire_writer_lock(const std::string& dirname) {
    const auto lock_path = bitcask::detail::to_utf8(bitcask::detail::from_utf8(dirname) / "bitcask.write.lock");
    auto fl = acquire_lock_file(lock_path);
    if (!fl) return std::unexpected(fl.error());
    // S67：让「写锁文件存在」这件事本身持久。恢复用它判断上一个写者是否正常关闭
    // （正常关闭 = 先 fsync 活跃文件、后删锁）：锁文件的目录项若可能随掉电丢失，
    // 「没有锁文件」就不能当作「已正常关闭」的证据。每次拿锁一次目录 fsync。
    io::sync_directory(dirname);
    return std::move(*fl);
}

}  // namespace

namespace detail {

std::optional<std::uint32_t> take_stale_writer_evidence() noexcept {
    auto v = tl_stale_writer_active;
    tl_stale_writer_active.reset();
    return v;
}

std::optional<std::uint32_t> peek_live_writer_active(const std::string& dirname) {
    const auto wlock_path = bitcask::detail::to_utf8(
        bitcask::detail::from_utf8(dirname) / "bitcask.write.lock");
    auto wl = lock::FileLock::acquire(wlock_path, /*write*/ false);
    if (!wl) return std::nullopt;  // 没有写锁文件
    std::uint32_t id = 0;
    if (auto data = wl->read_data()) {
        id = parse_active_file_id_from_lock(
            std::span<const std::byte>(data->data(), data->size()));
    }
    wl->release_quiet();
    return id;
}

}  // namespace detail

// =============================================================================
// Cask 主体实现
//
// open   ：拿锁 / 注册 authority / 扫盘重建索引 / 准备 active writer
// upgrade：离线 KV→索引升级（不拿锁，只读扫盘重建索引）
// close  ：落 active data 尾批，释放锁，registry release
// get    ：authority 查 → DataFile pread → 校验 → 返回 value
// put    ：append 到 active data file → 更新 OKI/authority
// remove ：append 一条墓碑 record → 更新 authority 标记为墓碑
// merge  ：跑 run_merge → 合并完后从 read_files_ 缓存里淘汰旧句柄、
//          然后 unlink 老文件
// =============================================================================

Cask::~Cask() { close(); }

// Cask 启动入口。流程：
//   1. ensure dir 存在
//   2. 拿锁：read_write 拿 bitcask.write.lock；merge_only 拿 bitcask.merge.lock；
//      只读模式不拿任何锁
//   3. 拿 authority：通过 registry 共享 / 单独 new；首次创建的需要 load_authority_from_disk
// 失败路径会回滚已分配的资源（unique_ptr 自带 RAII，锁也是 optional<FileLock> 自管）。
// 内部按阶段拆为 acquire_open_locks() → check_or_create_meta() →
// create_search_infra() → authority 装配,本函数只做编排。
std::expected<std::unique_ptr<Cask>, CaskFault>
Cask::open(std::string_view dirname, const CaskOptions& opts,
            oki::IndexRegistry* registry) {
    // S6-P0-pre：registry 强制非空（双池归属 registry，无 nullptr fallback）。
    if (registry == nullptr) {
        return std::unexpected(err(CaskError::kInvalidOption,
            "open() requires a non-null IndexRegistry"));
    }
    auto cask = std::make_unique<Cask>();
    cask->dirname_ = std::string(dirname);
    cask->opts_    = opts;

    // S12-1：解析 read 句柄上限。默认(0)从 RLIMIT_NOFILE 软上限推导安全上限，
    // 避免大库无界累积 fd/mmap 撞 `ulimit -n` / `vm.max_map_count`。显式值/不限
    // 哨兵原样透传（见 resolve_read_handle_cap）。
    {
        std::size_t nofile = 1024;  // 取不到/INFINITY 时的保守兜底
        if (const auto lim = io::max_open_files()) {
            nofile = static_cast<std::size_t>(*lim);
        }
        cask->opts_.max_read_handles =
            resolve_read_handle_cap(opts.max_read_handles, nofile);
    }
    cask->join_read_handle_pool(/*auto_cap=*/opts.max_read_handles == 0);

    // 目录不存在就建（mkdir -p 语义）。已存在不报错。
    std::error_code ec;
    // dirname_ 是 UTF-8 窄串，必须经 from_utf8：`fs::create_directories(窄)`
    // 在 Windows 上按系统 ACP 解码，中文路径要么建错目录、要么直接抛
    // std::system_error（2026-11-23 守门复核）。
    fs::create_directories(bitcask::detail::from_utf8(cask->dirname_), ec);

    // 字段名 ↔ id 注册表（#1）：加载已有 + 打开追加句柄。
    if (!cask->field_schema_.open(
            bitcask::detail::to_utf8(bitcask::detail::from_utf8(cask->dirname_) / "field.schema"),
            /*writable=*/opts.read_write && !opts.merge_only)) {
        return std::unexpected(err(CaskError::kIo,
            "field.schema corrupt or incompatible version"));
    }

    if (auto r = cask->acquire_open_locks(); !r) {
        return std::unexpected(r.error());
    }

    if (auto r = cask->check_or_create_meta(); !r) {
        return std::unexpected(r.error());
    }

    // S55：传 cask->opts_ 而非入参 opts——check_or_create_meta 可能已按 meta 记录改写了
    // search_config->analyzer_config（analyzer_from_meta），插件必须用改写后的。
    if (auto r = cask->create_search_infra(cask->opts_); !r) {
        return std::unexpected(r.error());
    }

    // 拿 / 建 keydir。
    //
    // 走 registry：多个同目录的 Cask 共享同一个 keydir。
    //   - kCreated：我们是初始化者，扫盘建 keydir 后调 mark_ready
    //   - kReady：有其他 cask 已经初始化好了，直接拿来用
    //   - kNotReady：别人正在初始化，最多等 40 × 50 ms = 2 秒
    //
    // 不走 registry：每个 cask 独占一个 keydir（unit test 常见）。
    if (registry != nullptr) {
        // MEM-MED-1 修复：先在局部变量上完成 acquire（含失败重试），
        // 仅当确认 acquire 成功后才把 registry_ / authority_name_ 提交给 cask。
        //
        // 原 bug：先设 registry_/authority_name_ 再 acquire。kNotReady 路径
        // acquire 不增 refcount，2 秒超时返回后 ~Cask→close() 仍会执行
        // registry_->release()——把初始化方的活动 slot refcount 从 1 减到 0
        // 并 erase。后果：biggest_file_id 持久化被跳过 → 老文件 ID 复用 →
        // keydir 误判旧 entry 为最新（tombstone-resurrection 等价类）。
        // 报告 MEM-MED-1；触发条件：同进程并发 open + 初始化 >2s（大库冷启动）。
        std::string authority_name(dirname);
        auto a = registry->acquire(authority_name);
        if (a.status == oki::AcquireStatus::kNotReady) {
            for (int i = 0; i < 40; ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                a = registry->acquire(authority_name);
                if (a.status != oki::AcquireStatus::kNotReady) break;
            }
            if (a.status == oki::AcquireStatus::kNotReady) {
                return std::unexpected(err(CaskError::kIo,
                    "keydir not_ready after wait"));
            }
        }
        // acquire 成功后才登记到 cask——close() 的 release 现严格配对
        cask->registry_    = registry;
        cask->authority_name_ = std::move(authority_name);
        cask->authority_ = a.authority;
        cask->begin_search_load();
        if (a.status == oki::AcquireStatus::kCreated) {
            if (auto r = cask->load_authority_from_disk(); !r) return std::unexpected(r.error());
            // 先登记车道再放行同目录的其他句柄：否则它们在这中间的写入既不在本
            // 句柄的恢复范围里，也送不到本句柄的车道。
            cask->register_index_lane();
            cask->authority_->mark_ready();
        } else if (cask->text_) {
            if (auto r = cask->load_search_for_shared_authority(); !r) {
                return std::unexpected(r.error());
            }
        }
    } else {
        cask->authority_ = std::make_shared<oki::IndexAuthority>();
        if (auto r = cask->load_authority_from_disk(); !r) return std::unexpected(r.error());
        cask->authority_->mark_ready();
    }
    cask->finish_search_load();
    // S14-1：自动 ckpt 增量基线 = 当前水位（open 恢复路径①已按需回存，
    // 从零起算会导致老库首个 roll 必触发一次全量 ckpt）。
    cask->last_ckpt_ord_.store(cask->authority_->peek_next_ord(),
                               std::memory_order_relaxed);
    // S70：memdelta 到阈值的落段交给后台线程（见 maybe_flush_oki）。close 在拆
    // 任何资源之前先停它。
    if (cask->opts_.read_write && !cask->opts_.merge_only) {
        auto* c = cask.get();
        cask->authority_->start_background_flush([c] { return c->commit_oki_cut(); });
    }
    return cask;
}

void Cask::begin_search_load() {
    std::lock_guard<std::mutex> lk(search_load_mu_);
    search_loading_ = true;
}

void Cask::finish_search_load() {
    std::vector<std::function<void()>> todo;
    {
        std::lock_guard<std::mutex> lk(search_load_mu_);
        search_loading_ = false;
        todo.swap(deferred_maintenance_);
    }
    for (auto& fn : todo) plugin_host_.run_serialized(std::move(fn));
    search_loaded_.store(true, std::memory_order_release);
}

void Cask::register_index_lane() {
    if (!text_ || !registry_) return;
    // S6-P3: 仅 search 模式注册车道（KV 模式无 search_）。索引池由 registry
    // 共享所有——本库向其注册一条 lane，拿到稳定句柄 index_lane_。线程数与
    // 库数解耦（G2）：所有同 registry 的库共用一组分片/串行/维护线程。
    //
    // 起始 LSN 对齐 keydir 当前水位——[0, peek_next_ord) 已由恢复期建好索引，
    // 车道的 LSN 完成跟踪视为已完成（S45-4）。必须在 authority_/registry_
    // 就绪后（create_search_infra 早于此装配）。
    //
    // S15-3：闭包按 CaskPlugin 接口分发（捕获 plugins_ 快照 by value；P1 恒
    // = {TextPlugin, VectorPlugin}，S18-5）。生命周期见 close()：先 unregister_lib（flush
    // 排空 ⇒ 闭包不再被调用）再 reset adapter/search_/docmap_。
    index_pool_ = registry_->index_pool();
    // S45-4：分片执行器车道。分发语义集中在 IndexDispatcher（规则 R
    // 裁决 + docmap + 分片/串行插件扇出），回调退化为薄委托。
    auto* c = this;
    c->dispatcher_.set_plugins(c->plugins_);
    c->dispatcher_.docmap = c->docmap_.get();
    c->dispatcher_.is_current = [c](std::string_view k, std::uint64_t o) {
        return c->index_put_is_current(k, o);
    };
    c->dispatcher_.on_error = [c] { c->on_index_worker_error(); };
    LaneCallbacks cb;
    cb.shard_apply = [c](IndexTask& t, unsigned s) {
        return c->dispatcher_.shard_apply(t, s);
    };
    if (c->dispatcher_.has_serial()) {
        cb.serial_apply = [c](IndexTask& t) { c->dispatcher_.serial_apply(t); };
    }
    cb.on_error = [c] { c->on_index_worker_error(); };
    // 起始 LSN：之前的 LSN 由恢复期建好索引（或登记之后从 data 扫到），视为已完成。
    // 在登记表的独占锁内取，见 index_lane_set.hpp。
    const auto make = [&] {
        return index_pool_->register_lib(std::move(cb), authority_->peek_next_ord());
    };
    // merge_only 旁车没有自己的索引（S58），不接收别的句柄的写入，读屏障对它是空操作。
    index_lane_ = opts_.merge_only ? make() : authority_->index_lanes().attach(make);
}

// T2.4:open 阶段一——锁分配:
//   - read_write → 拿 bitcask.write.lock（acquire_writer_lock 内部含 stale 检测）
//   - merge_only → 拿 bitcask.merge.lock（独立文件,stale 检测 + 写 pid +
//     拍 live writer 的 active file id 快照供 needs_merge 排除）
//   - 只读 → 不拿锁
// 任何失败路径都返回 unexpected,unique_ptr<cask> 在 caller 析构时按 RAII
// 回滚已分配的资源（write_lock_/search_ RAII 自管；S6-P3 共享池车道
// index_lane_ 由 ~Cask→close()→unregister_lib 注销，见 close()）。
std::expected<void, CaskFault> Cask::acquire_open_locks() {
    tl_stale_writer_active.reset();  // 本次 open 的证据从零开始
    if (opts_.read_write && !opts_.merge_only) {
        auto fl = acquire_writer_lock(dirname_);
        if (!fl) return std::unexpected(fl.error());
        write_lock_ = std::move(*fl);
        return {};
    }
    if (!opts_.merge_only) {
        // 只读模式:不拿任何锁。
        return {};
    }
    // merge_only 路径。
    const auto lock_path =
        bitcask::detail::to_utf8(bitcask::detail::from_utf8(dirname_) / "bitcask.merge.lock");
    // S85：与写锁同一条路径（锁文件一出现就带 pid；陈旧回收见 try_remove_stale_lock）。
    auto fl = acquire_lock_file(lock_path);
    if (!fl) return std::unexpected(fl.error());
    write_lock_ = std::move(*fl);

    // 拍 live writer 的 active file id 快照，给 needs_merge 用。
    // 竞态窗口：从我们读 write.lock 到 merger 真的选文件之间，writer
    // 可能 roll 过去了——这个 race 在 legacy 里也有（见
    // bitcask_lockops:read_activefile），后果最多是少并掉一个刚 roll 的
    // 文件，下一轮 merge 自然会处理。
    const auto wlock_path =
        bitcask::detail::to_utf8(bitcask::detail::from_utf8(dirname_) / "bitcask.write.lock");
    auto wl = lock::FileLock::acquire(wlock_path, /*write*/ false);
    if (wl) {
        if (auto data = wl->read_data()) {
            merger_writer_active_id_ =
                parse_active_file_id_from_lock(
                    std::span<const std::byte>(data->data(), data->size()));
        }
        wl->release_quiet();
    }
    // If write.lock doesn't exist or can't be parsed, no active
    // writer is detected (id stays 0).
    return {};
}

// T2.4:open 阶段二——bitcask.meta 读取或创建。必须在插件创建之前——meta
// 决定 KV / 索引模式以及向量配置,VectorPlugin 内部 HnswIndex 创建依赖
// meta_config_。vector_dim/metric 不符 → kModeMismatch。
// S32-M3：向量引擎工厂——meta_config_.vector_engine 分发（建库时定死；
// 非法组合已被 check_or_create_meta 拒绝）。open 与 upgrade 构造路径共用。
std::unique_ptr<vec::VectorEnginePlugin>
Cask::create_vector_plugin(const search::SearchLayerConfig& scfg) const {
    switch (meta_config_.vector_engine) {
        case meta::VectorEngine::kHnsw:
            return std::make_unique<vec::VectorPlugin>(scfg.vector_config(),
                                                       *docmap_);
        case meta::VectorEngine::kIvfRq:
            return std::make_unique<vec::IvfPlugin>(scfg.vector_config(),
                                                    *docmap_);
        case meta::VectorEngine::kDiskann:  // S32-M5
            return std::make_unique<vec::DiskannPlugin>(scfg.vector_config(),
                                                        *docmap_);
    }
    return std::make_unique<vec::VectorPlugin>(scfg.vector_config(),
                                               *docmap_);
}

namespace {

// S55：记进 meta 的分析器配置——去掉 dict_path（机器相关路径，不入 meta）。
text::AnalyzerConfig recorded_analyzer(const text::AnalyzerConfig& c) {
    text::AnalyzerConfig r = c;
    r.dict_path.clear();
    return r;
}

// S55：只有 C1 指纹（S55 之前建）的库，按指纹认缺省配置：三种分析器 × 停用词（内置表）× 词干，
// 其余字段取缺省。认不出 ⇒ nullopt。指纹是 32 位 FNV-1a，十几个候选里误认的概率可忽略。
std::optional<text::AnalyzerConfig> default_analyzer_matching(std::uint32_t fp) {
    for (auto type : {text::AnalyzerType::Ngram, text::AnalyzerType::Whitespace,
                      text::AnalyzerType::Jieba}) {
        for (bool stop : {false, true}) {
            for (bool stem : {false, true}) {
                text::AnalyzerConfig c;
                c.type = type;
                c.enable_stop_words = stop;
                c.enable_stemming = stem;
                if (text::analyzer_fingerprint(c) == fp) return c;
            }
        }
    }
    return std::nullopt;
}

}  // namespace

std::expected<void, CaskFault> Cask::check_or_create_meta() {
    // P5b:int8-only 仅 kDot(int8 距离=重建内积);kL2 不支持,干净拒绝。
    if (opts_.vector_dim > 0 && opts_.vector_inmem_int8 &&
        opts_.vector_metric == meta::VectorMetric::kL2) {
        return std::unexpected(err(CaskError::kInvalidOption,
            "vector_inmem_int8 requires kDot/cosine metric (kL2 unsupported)"));
    }
    // S32-M3/M5:磁盘档引擎（ivfrq/diskann）仅 kDot/cosine（int8 内积语义）。
    if (opts_.vector_dim > 0 &&
        opts_.vector_engine != meta::VectorEngine::kHnsw &&
        opts_.vector_metric == meta::VectorMetric::kL2) {
        return std::unexpected(err(CaskError::kInvalidOption,
            "disk vector engines require kDot/cosine metric (kL2 unsupported)"));
    }
    if (meta::meta_exists(dirname_)) {
        auto mc = meta::read_meta(dirname_);
        // S33：透传 MetaError 详情（纪元门禁的迁移提示必须到达用户）。
        if (!mc) {
            return std::unexpected(err(CaskError::kIo,
                "read meta failed: " + mc.error().message));
        }
        if (opts_.enable_search && mc->mode != meta::Mode::kIndex) {
            return std::unexpected(err(CaskError::kModeMismatch,
                "directory is KV mode, cannot open with search"));
        }
        if (!opts_.enable_search && mc->mode == meta::Mode::kIndex) {
            return std::unexpected(err(CaskError::kModeMismatch,
                "directory is index mode, cannot open as KV"));
        }
        // V3.1:向量配置必须与 meta 完全一致(dim 库内恒定)。
        const auto want_metric = opts_.vector_dim > 0
                                     ? opts_.vector_metric
                                     : meta::VectorMetric::kNone;
        const bool want_quant = opts_.vector_dim > 0 && opts_.vector_quantized;
        const bool want_inmem_int8 =
            opts_.vector_dim > 0 && opts_.vector_inmem_int8;
        // S32-M0:引擎同组校验(无向量时归一 kHnsw——保留字节全零语义)。
        const auto want_engine = opts_.vector_dim > 0
                                     ? opts_.vector_engine
                                     : meta::VectorEngine::kHnsw;
        if (mc->vector_dim != opts_.vector_dim ||
            mc->vector_metric != want_metric ||
            mc->vector_quantized != want_quant ||
            mc->vector_inmem_int8 != want_inmem_int8 ||
            mc->vector_engine != want_engine) {
            return std::unexpected(err(CaskError::kModeMismatch,
                "vector config mismatch (meta dim/metric/quantized/inmem_int8/engine vs options)"));
        }
        meta_config_ = *mc;
        // S38：Unicode 数据版本比对。分词结果 = NFKC_Casefold 表 = Unicode
        // 版本 = ICU 版本；换个 ICU 版本打开旧索引，新写入的文档会被切成与
        // 老文档不同的 term，两边互相搜不到。这个失败**没有任何显式症状**，
        // 只是召回悄悄少一块，所以必须主动报。
        //
        // 只告警、不拒开：跨版本的索引仍然可读可写，绝大多数码点的切分也没
        // 变——把它做成硬门禁会让「升级发行版的 libicu」变成「所有库打不开」，
        // 代价远大于风险。是否重建由用户按自己的语料决定。
        // icu_major == 0 = S38 之前建的目录或 KV 模式，无从比对，跳过。
        if (mc->mode == meta::Mode::kIndex && mc->icu_major != 0 &&
            mc->icu_major != text::detail::icu_major_version()) {
            log_warn(
                "Unicode data version differs from when this index was built: "
                "index built with ICU " + std::to_string(mc->icu_major) +
                " (Unicode " + std::to_string(mc->unicode_major) +
                "), current runtime is ICU " +
                std::to_string(text::detail::icu_major_version()) +
                " (Unicode " +
                std::to_string(text::detail::unicode_major_version()) +
                "). NFKC_Casefold tables change between Unicode versions, so "
                "newly indexed documents may be tokenized differently from "
                "existing ones and the two may not match each other. "
                "Rebuild the index, or use the original ICU version, if recall "
                "consistency matters for your corpus.");
        }
        // S55：按库里记的分词器打开（SearchLayerConfig::analyzer_from_meta /
        // C BITCASK_ANALYZER_STORED）。必须在下面的指纹比对与插件创建之前。
        if (mc->mode == meta::Mode::kIndex && opts_.search_config.has_value() &&
            opts_.search_config->analyzer_from_meta) {
            auto recorded = mc->analyzer;
            if (!recorded && mc->analyzer_fp != 0) {
                recorded = default_analyzer_matching(mc->analyzer_fp);
            }
            if (!recorded) {
                return std::unexpected(err(CaskError::kInvalidOption,
                    "analyzer_from_meta: this index does not record its analyzer "
                    "configuration (built before libbitcask 9.2.0 with non-default "
                    "settings, or bitcask.meta was rewritten by an older binary); "
                    "open with explicit analyzer settings"));
            }
            auto& ac = opts_.search_config->analyzer_config;
            std::string dict = std::move(ac.dict_path);
            ac = std::move(*recorded);
            ac.dict_path = std::move(dict);
        }
        // C1：analyzer 配置指纹比对——与上面同一失败形态（新旧文档 term 集
        // 静默分叉），同样只告警不拒开。0 = 未记录；本次无 search_config
        // （不建文本插件、不分词）无从比对，跳过。
        if (mc->mode == meta::Mode::kIndex && mc->analyzer_fp != 0 &&
            opts_.search_config.has_value()) {
            const auto fp =
                text::analyzer_fingerprint(opts_.search_config->analyzer_config);
            if (fp != mc->analyzer_fp) {
                log_warn(
                    "analyzer configuration differs from when this index was "
                    "built (fingerprint " + std::to_string(mc->analyzer_fp) +
                    " recorded, " + std::to_string(fp) + " now): analyzer type, "
                    "n-gram range, stop words, token length limits or stemming "
                    "changed. Newly indexed documents and queries are tokenized "
                    "differently from existing documents and may not match "
                    "them. Reopen with the original analyzer settings, or "
                    "rebuild the index.");
            } else if (!mc->analyzer && opts_.read_write && !opts_.merge_only) {
                // S55：S55 之前建的库只有 C1 指纹。可写打开且配置与指纹相符 ⇒ 顺手补记 C2
                // （此后只读方就能按记录打开）。失败只告警：补记是便利，不是开库条件。
                meta::MetaConfig upd = meta_config_;
                upd.analyzer = recorded_analyzer(opts_.search_config->analyzer_config);
                if (auto wr = meta::write_meta(dirname_, upd); wr) {
                    meta_config_ = std::move(upd);
                } else {
                    log_warn("recording analyzer configuration into bitcask.meta "
                             "failed: " + wr.error().message);
                }
            }
        }
        return {};
    }
    // 首次创建:无 meta 时写一份。vector_dim > 0 隐含 enable_search。
    if (opts_.vector_dim > 0 && !opts_.enable_search) {
        return std::unexpected(err(CaskError::kInvalidOption,
            "vector_dim requires enable_search"));
    }
    meta::MetaConfig mc;
    mc.mode = opts_.enable_search ? meta::Mode::kIndex : meta::Mode::kKV;
    // S38：索引模式才记 Unicode 数据版本——KV 模式没有文本分析，记了也无从
    // 比对，留 0（未记录）语义更干净。
    if (mc.mode == meta::Mode::kIndex) {
        mc.icu_major = text::detail::icu_major_version();
        mc.unicode_major = text::detail::unicode_major_version();
        // C1：有 search_config 才有分词，才记指纹（否则留 0 = 未记录）。
        // S55：连同配置本身（C2）。
        if (opts_.search_config.has_value()) {
            mc.analyzer_fp =
                text::analyzer_fingerprint(opts_.search_config->analyzer_config);
            mc.analyzer = recorded_analyzer(opts_.search_config->analyzer_config);
        }
    }
    if (opts_.vector_dim > 0) {
        mc.vector_dim = opts_.vector_dim;
        mc.vector_metric = opts_.vector_metric;
        mc.vector_quantized = opts_.vector_quantized;  // P3b
        mc.vector_inmem_int8 = opts_.vector_inmem_int8;  // P5b
        mc.vector_engine = opts_.vector_engine;  // S32-M0
    }
    auto wr = meta::write_meta(dirname_, mc);
    if (!wr) return std::unexpected(err(CaskError::kIo, "write meta failed"));
    meta_config_ = mc;
    return {};
}

// T2.4:open 阶段三——搜索插件（Text/Vector）+ IndexPool 创建。只在 search_config
// 配置时启动;worker 闭包内的所有 on_* / set_meta / on_vector 路径
// 严格保持原顺序(单写者 = 本 worker 线程,与 on_vector 同线程维持
// HNSW 单写者约束)。

// S18-7：docmap 的 merge 搬迁参与者（设计 §3.9）——不入 plugins_ 注册表，
// 仅由 Cask::merge 置于 run_merge 插件 span 首位（docmap 恒先于插件收到
// relocate）。语义 = 原 SearchLayer::on_relocate：get 旧 slot → put_doc 换
// loc（tstamp/doc_len 保留）。Index 自带锁 → 与 reducer 并发安全（现状
// merger 直调时代的并发面不变）。
namespace {
class DocmapRelocator final : public bitcask::plugin::CaskPlugin {
public:
    explicit DocmapRelocator(bitcask::index::Index* d) : docmap_(d) {}
    std::string_view name() const override { return "docmap-relocator"; }
    bitcask::plugin::PluginStatus
    open(const bitcask::plugin::OpenContext&) override {
        return bitcask::plugin::PluginStatus::kOk;
    }
    std::uint64_t watermark() const override { return 0; }
    bitcask::plugin::PluginStatus close() override {
        return bitcask::plugin::PluginStatus::kOk;
    }
    void on_put(const bitcask::plugin::PutEvent&,
                bitcask::plugin::PreparedPtr) override {}
    void on_delete(const bitcask::plugin::DeleteEvent&) override {}
    bitcask::plugin::FlushResult
    flush(const bitcask::plugin::FlushRequest&) override {
        return {bitcask::plugin::PluginStatus::kOk, 0, 0};
    }
    void on_relocate(const bitcask::plugin::RelocateEvent& e) override {
        // S45-2：原子 CAS（当前版本 == e.ord 才改定位）。旧实现 get→put_doc
        // 两步：间隙里 reducer 应用了更新版本，put_doc(e.ord) 会把它改回旧
        // 版本；且 put_doc 现带 LSN 守卫，同 ord 改写本就不再生效。
        (void)docmap_->relocate(
            e.key, e.ord,
            bitcask::index::DocLoc{.offset   = e.loc.offset,
                                   .file_id  = e.loc.file_id,
                                   .total_sz = e.loc.total_sz});
    }
private:
    bitcask::index::Index* docmap_;
};
}  // namespace

// ---- S18-5：CaskPluginHost（plugin::PluginHost 实现）----

std::optional<std::string>
Cask::CaskPluginHost::read_at(plugin::RecordLoc loc) {
    auto df = cask_->read_file(loc.file_id);
    if (!df) return std::nullopt;
    auto rec = df->read(loc.offset, loc.total_sz);
    if (!rec || rec->type == format::RecordType::kTombstone) {
        return std::nullopt;
    }
    return std::string(reinterpret_cast<const char*>(rec->value.data()),
                       rec->value.size());
}

void Cask::CaskPluginHost::run_serialized(std::function<void()> fn) {
    // S45-4：维护线程独占执行（按库暂停应用）。不再分配 LSN、不再排进数据
    // 任务流。无池（纯 KV / 理论不可达）：调用线程直跑。
    Cask* c = cask_;
    {
        std::lock_guard<std::mutex> lk(c->search_load_mu_);
        if (c->search_loading_) {
            c->deferred_maintenance_.push_back(std::move(fn));
            return;
        }
    }
    if (c->index_pool_ && c->index_lane_) {
        c->index_pool_->run_exclusive(c->index_lane_, std::move(fn));
    } else {
        fn();
    }
}

void Cask::CaskPluginHost::log(plugin::LogLevel level, std::string_view msg) {
    if (level == plugin::LogLevel::kError) {
        cask_->log_error(msg);
    } else {
        cask_->log_warn(msg);
    }
}

std::expected<void, CaskFault>
Cask::create_search_infra(const CaskOptions& opts) {
    if (!opts.search_config) {
        return {};
    }
    // V3.3:向量配置从 meta 透传进 SearchLayerConfig(dim>0 时
    // VectorPlugin 内部创建 HnswIndex)。以 meta 为准——open 已校验
    // opts 与 meta 一致。
    auto scfg = *opts.search_config;
    scfg.vector_dim = meta_config_.vector_dim;
    scfg.vector_metric = meta_config_.vector_metric;
    scfg.vector_inmem_int8 = meta_config_.vector_inmem_int8;  // P5b
    scfg.synonym_map = opts.synonym_map;  // S11：Cask 级 open-time 同义词词典透传
    // S16-1/S19-2：docmap 宿主先建，插件直构注入（shim 退役）。
    docmap_ = std::make_shared<index::Index>();
    text_ = std::make_unique<text::TextPlugin>(scfg.text_config(), *docmap_,
                                               *docmap_, *docmap_);
    // analyzer 构造失败（无效配置 / 分词器未注册 / 词典加载失败）则 analyzer_
    // 为空——决不能带病打开，否则首次带 text 的 put 段错误。干净拒绝。
    if (!text_->has_analyzer()) {
        text_.reset();
        docmap_.reset();
        // S57：jieba 词典缺失报出具体缺的文件（此前 cppjieba 直接 abort 进程，
        // 这条报文到不了）。
        if (scfg.analyzer_config.type == text::AnalyzerType::Jieba) {
            const auto missing =
                text::jieba_missing_dict_file(scfg.analyzer_config.dict_path);
            if (!missing.empty()) {
                return std::unexpected(err(CaskError::kInvalidOption,
                    "jieba dictionary not found or unreadable: " + missing +
                    " (check dict_path)"));
            }
        }
        return std::unexpected(err(CaskError::kInvalidOption,
                                   "analyzer creation failed (check analyzer type / dict_path)"));
    }
    vec_plugin_ = create_vector_plugin(scfg);
    hybrid_.emplace(*text_, *vec_plugin_);
    // S18-5：TextPlugin/VectorPlugin 直接注册进分发表。注册序 text 先 vec
    // 后 = 原 reduce_apply 内「add_doc → on_vector」顺序。
    plugins_ = {text_.get(), vec_plugin_.get()};
    // S6-P3: 不再每库自建池。共享池借用 + 车道注册推迟到 keydir 就绪后。
    // 此处仅建好插件，标记本库为 search 模式（text_ != nullptr）。
    return {};
}

bool Cask::index_put_is_current(std::string_view key,
                                std::uint64_t ord) const noexcept {
    if (!index_arbitration_.load(std::memory_order_relaxed) || !authority_) {
        return true;
    }
    const auto r = authority_->state().locate(key);
    using LS = oki::OkiState::LocateStatus;
    if (r.status == LS::kUnavailable) return true;  // 不可判定：结构守卫兜底
    if (r.status == LS::kMiss) return false;        // 已删除且墓碑已归并掉 / 过期
    // kHit：权威版本更新（覆盖写或删除）⇒ 本任务过期。权威版本**更旧**理论
    // 不可达（任务提交前 OKI 已含它），防御性放行——宁可多索引一次（结构
    // 守卫仍裁决），不丢文档。
    return r.ord <= ord && !(r.tomb && r.ord == ord);
}

void Cask::on_index_worker_error() noexcept {
    index_errors_.fetch_add(1, std::memory_order_relaxed);
    // S13-D7：索引 worker 吞异常此前仅计数——现同步上报。
    log_error("index worker exception swallowed (index may drift; "
              "see StatusInfo::index_errors)");
}

// 收尾顺序很关键：
//   1. 落 active data 尾批；
//   2. 关 active data；
//   3. 清 read cache（关掉缓存的 fd，避免泄漏）；
//   4. registry release（refcount -1，归零时 keydir 真正销毁）；
//   5. 释放 write/merge lock。
// 失败全部静默——close 路径上的错误没有合理的恢复动作，硬抛会让调用方
// 进程意外崩溃（close 标 noexcept，抛出即 std::terminate）。
void Cask::close() noexcept {
    // S11-W3：置 closed_ 标志（兼作幂等门——二次 close 直接返回）。后续公共方法
    // 入口 is_closed() 检查 → fail-fast 返回错误码而非解引用已释放状态。
    if (closed_.exchange(true)) return;
    // 先退出进程级句柄登记：返回后别的库不会再来碰本库的读句柄缓存。
    leave_read_handle_pool();
    // H1：等在途写操作退出（含其 write_mu_ 外的索引提交尾段）再拆资源。
    // 契约上 close 时刻不应有在途写调用（closed_ 注释），此处防御性收敛：
    // 违约时 close 阻塞等待而非 UAF。被队列背压挡住的写者也会收敛——池由
    // registry 持有仍在消费，push 必然返回；closed_ 已置位，新写者入口即退。
    // S25-T1:加超时兜底(默认 30s)——若写线程被 kill（pthread_cancel/信号）致
    // writes_in_flight_ 卡在非零，close 不永久阻塞；超时后 log_error 并强制继续
    // 释放（接受潜在 UAF 风险优于进程永久挂死）。
    // S45-0：有界轮询（退避 50µs→10ms）。原实现超时判断在循环头，随后进
    // std::atomic::wait(n)——它**没有超时**，值不变就永不返回，计数卡住时
    // 循环头的超时判断再也执行不到（逃生门形同虚设）。close 是冷路径：常态
    // 计数已为 0，一次 load 即过；有在途写时最多多等一个睡眠片。
    {
        const auto deadline = std::chrono::steady_clock::now() +
                              close_wait_timeout_;
        auto nap = std::chrono::microseconds(50);
        for (auto n = writes_in_flight_.load(std::memory_order_seq_cst); n != 0;
             n = writes_in_flight_.load(std::memory_order_seq_cst)) {
            if (std::chrono::steady_clock::now() >= deadline) {
                log_error("close: writes_in_flight_=" + std::to_string(n) +
                          " after " +
                          std::to_string(close_wait_timeout_.count()) +
                          "ms — proceeding with teardown (write thread "
                          "may have been killed; potential UAF risk)");
                break;
            }
            std::this_thread::sleep_for(nap);
            nap = std::min<std::chrono::microseconds>(
                nap * 2, std::chrono::milliseconds(10));
        }
    }
    // S70：先停后台落段线程（等在途的那次提交做完）——它调 commit_oki_cut，用到
    // 下面要拆的 active_data_ / authority_。之后 close 自己的提交照常同步进行。
    // 只有写者启动过它；只读 / 旁车句柄关闭时不得停掉同目录写者的线程。
    if (authority_ && opts_.read_write && !opts_.merge_only) {
        authority_->stop_background_flush();
    }
    // close 内部步骤（save_ckpt/snapshot 的 vector 操作）可能抛 bad_alloc；
    // noexcept 函数抛出 → std::terminate。整个 body 包 try/catch 兜底：吞掉
    // 异常让后续资源释放仍能执行，优于进程硬死。错误可见性靠 index_errors_
    // 计数 + 未来可观测性梯队，不在 close 加日志。
    try {
        (void)maybe_group_commit(/*force*/ true);  // P4:落最后一批未 fsync 的写
        // S36-5 B1：封口即持久——close 路径不经 roll/close_write_file，补
        // 同款 seal fsync（sync_every_n==0 时上面是 no-op，这里才是唯一
        // 落盘点）。best-effort：失败则持久水位不推进，随后的快照/OKI
        // flush 据实过滤（宁可少收录，不引用未持久字节）。
        if (!opts_.o_sync && active_data_) {
            (void)active_data_->sync();
        }
        {
            std::scoped_lock lk(read_cache_mu_);
            active_data_.reset();
            read_files_.clear();
        }
        // B4：close 兜底排水（退休文件不过夜）。必须排在释放读句柄之后：
        // Windows 上仍被映射的文件 DeleteFileW 必然失败（feedbacks/
        // 2026-10-10），先排水会让本该删掉的退休文件滞留到下次 open。
        drain_retired_files();
        {
            std::size_t pending = 0;
            {
                std::lock_guard<std::mutex> lk(retired_mu_);
                pending = retired_files_.size();
            }
            if (pending > 0) {
                // 仍有句柄/映射占着（或删除失败）：析构时队列即被丢弃，
                // 留一条日志让下游看得见「还有 N 个退休文件没删」。
                log_error("close: " + std::to_string(pending) +
                          " retired data file(s) not deleted (still open or "
                          "mapped); they will be collected by a later merge");
            }
        }
        // A4-P2/P3 顺序要点:先排干本库车道(flush → Index 覆盖全部已分配
        // ord),再在 keydir 仍在手时做 search 双保存(bm25 + sidecar,覆盖标记
        // 取 peek_next_ord),最后落 keydir 快照并释放。顺序不可颠倒:sidecar
        // 存点须在 authority_.reset() 之前，否则恒被跳过。
        //
        // S6-P3: 池由 registry 共享，close 只注销本库车道（flush 排空 + 从
        // lanes_ 移除），不停池（其它库仍在用）。unregister_lib 内含 flush，
        // 保证 search_ 析构前本 lane 的 reduce 闭包已不再被 reducer 调用。
        // 整池停在 registry 析构。
        // S45-3：ckpt 覆盖水位 = 注销前一刻的 LSN 连续完成前缀（超时未排空时
        // peek_next_ord 会冒充未应用的 LSN）。无车道 = 纯 KV，不用。
        std::uint64_t close_coverage = authority_ ? authority_->peek_next_ord() : 0;
        if (index_pool_ && index_lane_) {
            // 先退出登记表：返回后同目录的写者不会再往本车道投递。
            if (authority_) authority_->index_lanes().detach(index_lane_);
            // P6-DL-1：unregister_lib 内含 30s 有界 flush。超时 = 索引车道未
            // 排空（写线程被 kill 于 submit 中途，或 in_flight 泄漏）——此时
            // lane 仍被 erase，与在途 map worker 可能竞态。取舍同上方
            // writes_in_flight_ 逃生门（S25-T1）：潜在 UAF 优于永久挂死。
            if (!index_pool_->unregister_lib(index_lane_, &close_coverage)) {
                log_error("close: index lane not drained after 30s — "
                          "proceeding with teardown (potential UAF risk; "
                          "index may be incomplete)");
            }
            index_lane_ = nullptr;
            index_pool_ = nullptr;  // 仅清借用指针，不动共享池本体
        }
        if (text_ && opts_.read_write && authority_ &&
            search_loaded_.load(std::memory_order_acquire)) {
            // P14e:统一分段 search.ckpt（docmap + bm25 + hnsw 单文件）。
            // S14-4：close 强制全量 base——干净关闭收敛为单一 base，
            // .prev 代际刷新、delta 链坍缩（链不跨干净重启累积）。
            force_ckpt_rebase();
            const std::string search_ckpt = dirname_ + "/" + kSearchCkptName;
            (void)save_search_ckpt_paired(search_ckpt, close_coverage,
                                          collect_snapshot_watermarks(), {});
        }
        if (opts_.read_write) write_authority_snapshot();
    } catch (...) {
        // 吞掉：close 是终结路径，没有合理的恢复动作。后续 keydir/lock
        // release 仍需执行，所以不 return。S13-D7：上报（log 自身 noexcept）。
        log_error("close: exception during shutdown (resources still released; "
                  "checkpoint/snapshot may be missing)");
    }
    // 资源释放步骤放 try 外，确保即使上面 catch 触发也一定执行。
    // unique_ptr::reset（析构隐式 noexcept）与 FileLock::release_quiet（显式
    // noexcept）不抛；唯 registry_->release 内部取 mutex + 构造 std::string，
    // 理论上可抛 system_error/bad_alloc——单独包 try 兜底，保证 close() 整体
    // 真正 noexcept（否则此处抛出仍会 std::terminate）。
    if (registry_ && !authority_name_.empty()) {
        try {
            registry_->release(authority_name_);
        } catch (...) {
            // 极罕见（mutex 资源耗尽 / OOM）；吞掉，继续释放本地资源。
        }
        registry_ = nullptr;
        authority_name_.clear();
    }
    authority_.reset();
    // S18-5：plugins_ 指向 search_ 内部插件，先清分发表再重置 search_
    // （lane 已在上方 unregister（含 flush），闭包不会再触碰）。
    plugins_.clear();
    // S19-2：析构序——融合器（引用两插件）先行，插件次之，docmap 最后。
    hybrid_.reset();
    text_.reset();
    vec_plugin_.reset();
    docmap_.reset();  // S16-1：shared_ptr 共持，序无关；此处只清宿主句柄
    if (write_lock_) {
        write_lock_->release_quiet();
        write_lock_.reset();
    }
}

// A4:写 keydir 段快照(best-effort,设计 doc/recovery-unified-checkpoint-design-zh.md 附录 A)。
// 水位 = 各 data 文件当前磁盘大小,**先于** dump 捕获(尾部回放重叠区
// 幂等,方向安全)。
// S14-1：水位捕获与快照写入拆分。无参版本 = 捕获+写入（调用点须在写者
// 静止处：close / merge 末尾 / open 恢复①）；RunFn 路径（checkpoint()/
// 自动 ckpt）在**提交时刻**捕获水位、reducer 执行时刻写快照本体——执行时
// 取水位会被并发写者推进，反转「authority_covered ≤ search_covered」保存序
// 不变量（路线 A §4），fold 从超前字节水位起跳、search 丢失
// [ckpt_wm, 快照时刻) 区间。快照 entries 比水位新无害：fold 尾部重放对
// keydir 幂等覆盖。
std::optional<std::vector<std::pair<std::uint32_t, std::uint64_t>>>
Cask::collect_snapshot_watermarks() const noexcept {
    return collect_snapshot_watermarks(nullptr);
}

std::optional<std::vector<std::pair<std::uint32_t, std::uint64_t>>>
Cask::collect_snapshot_watermarks(
    std::pair<std::uint32_t, std::uint64_t>* defer_active) const noexcept {
    if (!authority_) return std::nullopt;
    auto entries = fileops::scan_dir(dirname_);
    if (!entries) return std::nullopt;
    std::vector<std::pair<std::uint32_t, std::uint64_t>> wms;
    wms.reserve(entries->size());
    // S36-5 B1：active 句柄快照（S13-F3 同款纪律——shared_ptr 对象本体的
    // 并发读写须在 read_cache_mu_ 下）。
    std::shared_ptr<fileops::DataFile> adf;
    {
        std::shared_lock lk(read_cache_mu_);
        adf = active_data_;
    }
    for (const auto& e : *entries) {
        std::uint64_t sz = 0;
        if (adf && e.data_path == adf->path()) {
            // active 文件句柄还在本进程手里：Windows 上 stat 目录元数据
            // 拿到的是陈旧值（常为 0，见 data_file.hpp physical_size 注），
            // 必须走句柄级 fstat/GetFileSizeEx。sealed 文件已随 roll/close
            // 封口，目录元数据即准确，无需额外开句柄。
            const auto phys = adf->physical_size();
            if (!phys) return std::nullopt;
            sz = *phys;
        } else {
            std::error_code ec;
            sz = std::filesystem::file_size(bitcask::detail::from_utf8(e.data_path), ec);
            if (ec) return std::nullopt;  // 文件态不稳定,放弃本次快照
        }
        // S36-5 B1：active 文件的水位 = **已知持久**字节（sealed 文件由
        // roll/close 的封口 fsync 保证全量持久，不需钳）。采集点顺手做一次
        // fd 级 fdatasync（线程安全，不碰写者的批缓冲）把持久水位推进到
        // 当前 stat 大小——checkpoint 因此恒能覆盖到采集时刻。由此所有
        // 消费方（keydir 快照过滤、OKI flush 持留、search delta 字节水位）
        // 统一拿到「引用 ≤ 持久」的水位——快照/ckpt/run 永不引用可能随
        // 掉电蒸发的字节；未持久尾巴留给恢复期 fold 重放（数据活着就补
        // 回，方向安全）。
        std::uint64_t wm = sz;
        if (adf && e.data_path == adf->path()) {
            if (defer_active != nullptr) {
                // S70：调用方在闸门外同步到 sz 之后再用这个水位
                *defer_active = {static_cast<std::uint32_t>(e.tstamp), sz};
            } else {
                (void)adf->sync_fd_only(sz);  // best-effort；失败退持久旧值
                wm = std::min<std::uint64_t>(sz, adf->durable_bytes());
            }
        }
        wms.emplace_back(static_cast<std::uint32_t>(e.tstamp), wm);
    }
    return wms;
}

// S36-5 B1 诊断（声明见 cask.hpp）。
std::uint64_t Cask::active_durable_bytes() const noexcept {
    std::shared_lock lk(read_cache_mu_);
    return active_data_ ? active_data_->durable_bytes() : 0;
}

// OKI 唯一提交入口：一致切面（写序闸门内采集 data 水位 + 账本 + cut_seq）
// → flush。所有提交点（close/checkpoint/merge/阈值/备份）都走这里——run 与
// v4 元数据、data 水位必须同属一个切面；任何「只推进 run 不带元数据」的提交
// 都会让崩溃重放漏记账或重复记账。
bool Cask::commit_oki_cut() noexcept {
    if (!authority_ || !authority_->state().loaded()) return false;
    // S70：活跃文件的 fdatasync 挪到写序闸门（writer_mu_）之外。闸门内只记下它此刻
    // 的大小作水位；出闸门后同步到这个大小，之后才写 run 与 manifest——仍满足
    //「run 不引用未持久字节」（S36-5 B1）。此前同步在闸门内做：落段时活跃文件里
    // 有约 64 MiB 未同步的数据，文件长度也变了，fdatasync 连同日志提交挡全部写者
    // 约 10 ms（feedbacks/2026-11-23-write-path-stalls-on-memdelta-flush-and-growth.md）。
    std::pair<std::uint32_t, std::uint64_t> active{0, 0};
    std::shared_ptr<fileops::DataFile> adf;
    {
        std::shared_lock lk(read_cache_mu_);
        adf = active_data_;
    }
    auto cut = authority_->capture_commit_cut(
        [this, &active] { return collect_snapshot_watermarks(&active); });
    if (!cut) return false;
    if (active.first != 0 && adf) {
        for (auto& [fid, wm] : cut->second) {
            if (fid != active.first) continue;
            if (adf->durable_bytes() < wm && !adf->sync_fd_only(wm)) {
                // 同步失败：水位退回已知持久的字节；引用了更后面字节的行会让这次
                // 落段放弃（OkiState::flush 的持久性检查），下次重试
                wm = std::min<std::uint64_t>(wm, adf->durable_bytes());
            }
        }
    }
    return authority_->state().flush(dirname_, cut->second,
                                     std::move(cut->first));
}

void Cask::write_authority_snapshot(
    const std::vector<std::pair<std::uint32_t, std::uint64_t>>& wms) noexcept {
    // 调用方的水位可能早于当下（paired 入口在 search ckpt 前捕获），不能与
    // 现在的账本拼成一个提交点；OKI 侧总是重新取一致切面。
    (void)wms;
    write_authority_snapshot();
}

void Cask::write_authority_snapshot() noexcept {
    if (!authority_ || !authority_->state().loaded()) return;
    // S43-9：OKI manifest 是唯一权威快照；不再写 BCKS。
    if (!commit_oki_cut()) {
        log_warn("oki snapshot commit failed (will retry at next commit point)");
    }
}

// B4：延迟删除队列（语义见 merge 收尾注释与 cask.hpp 成员注释）。
void Cask::retire_files(std::vector<std::string> paths) noexcept {
    if (paths.empty()) return;
    std::lock_guard<std::mutex> lk(retired_mu_);
    retired_files_.insert(retired_files_.end(),
                          std::make_move_iterator(paths.begin()),
                          std::make_move_iterator(paths.end()));
}

void Cask::drain_retired_files() noexcept {
    // 同目录有句柄正在按目录列表扫描 data：这次不删，队列留到下一次。
    std::unique_lock<std::shared_mutex> no_loader;
    if (authority_) {
        no_loader = std::unique_lock(authority_->unlink_mutex(), std::try_to_lock);
        if (!no_loader) return;
    }
    std::vector<std::string> batch;
    {
        std::lock_guard<std::mutex> lk(retired_mu_);
        batch.swap(retired_files_);
    }
    for (const auto& path : batch) {
        std::error_code ec;
        std::filesystem::remove(bitcask::detail::from_utf8(path), ec);
        // S43-8：retirement 的清理面收敛为 .data；旧 hint 在 open 时惰性删除。
        // 删除失败（非 POSIX 语义下仍被打开等）→ 放回队列下代再试。
        if (ec && std::filesystem::exists(bitcask::detail::from_utf8(path))) {
            std::lock_guard<std::mutex> lk(retired_mu_);
            retired_files_.push_back(path);
        }
    }
}

// S70：后台落段跟不上（memdelta 已到阈值的两倍）→ 写者自己同步落段。
static bool oki_flush_backpressure(const oki::OkiState& oki) {
    return oki.delta_rows() >= 2 * oki::OkiState::kFlushRowLimit ||
           oki.delta_bytes() >= 2 * oki::OkiState::kFlushByteLimit;
}

// S33-4：写路径阈值 flush——memdelta 超限（1M 行 / 64MiB）时落 run，防长时间
// 不 ckpt 的写负载把 memdelta 撑爆。**前置：write_mu_ 已持有**；与 checkpoint
// 侧 flush 由 OkiState 内部 flush_mu_ 互斥。
// S70：常态下只把落段请求交给后台线程（IndexAuthority::request_background_flush）
// 就返回——此前在写者线程里同步做，每次挡住全部写者 170～200 ms（300 B 值约每
// 64.6 万次写一次；feedbacks/2026-11-23-write-path-stalls-on-memdelta-flush-and-
// growth.md）。后台落段期间写者照常写；memdelta 涨到阈值的两倍（后台跟不上）时
// 回到同步落段，作为背压（内存有界）。
// S36-5 B1：flush 前先把 active fsync（写者线程，安全）——固化的 run 不
// 得引用未持久字节；sync 后全部行持久，flush 免过滤。sync 失败放弃本轮
// （delta 原状，下次重试）。
void Cask::maybe_flush_oki() noexcept {
    if (!authority_) return;  // S36-4：close 竞态（组提交尾可达）
    auto& oki = authority_->state();
    if (!oki.loaded() || !oki.should_flush()) return;
    if (!oki_flush_backpressure(oki) && authority_->request_background_flush()) return;
    // 与其它提交点同一协议（切面内 fsync active）。原实现裸 flush 不带
    // 元数据与水位：run/wm 前进而 metadata 停在旧点，崩溃后 tail 行被当作
    //「已在 run」跳过记账，active_keys/fstats 永久少计。
    // 归并一律由 OkiState 交后台线程（S44-4）；run 数超硬上限时 flush 内部
    // 等待归并追上（背压）。
    if (!commit_oki_cut()) {
        log_warn("oki threshold flush failed (will retry)");
    }
}

// S36-5：锁外站点（put_batch/put_batch_atomic/remove/put_doc 尾部）的
// 阈值探询包装——先无锁快查，命中才取 write_mu_ 做同步 flush
// （罕见；与并发写者短暂互斥可接受）。
void Cask::maybe_flush_oki_unlocked() noexcept {
    if (!authority_) return;
    auto& oki = authority_->state();
    if (!oki.loaded() || !oki.should_flush()) return;
    // S70：常态只交给后台线程，不取 write_mu_；背压时才取锁同步落段。
    if (!oki_flush_backpressure(oki) && authority_->request_background_flush()) return;
    std::lock_guard<std::mutex> wlk(write_mu_);
    if (is_closed()) return;
    maybe_flush_oki();
}

// T3: 提交索引任务到 IndexPool。背压由有界队列提供：队列满（10240）时
// index_pool_->submit 的 push 阻塞写线程，让 put 路径自然减速、避免内存溢出。
// H1（s13-review §P1）：常规写路径在 write_mu_ 释放后才调本函数——push
// 阻塞只挡本写者，不再全队冻结。锁外读 index_pool_/index_lane_ 由
// WriteOpGate 与 close() 的排空等待同步（见 cask.hpp）。
void Cask::complete_index_ord(std::uint64_t ord) noexcept {
    // S45-4：直接记 LSN 完成（不排队、不阻塞、不分配——可在析构里调用）。
    // 同目录的全部检索句柄都要记（它们的读屏障等同一个 next_ord）。
    if (!index_pool_ || !index_lane_) return;
    authority_->index_lanes().for_each(
        [&](IndexLane* l) { index_pool_->complete(l, ord); });
}

unsigned Cask::index_shard_count() const {
    if (index_pool_) return index_pool_->shard_count();
    return registry_ ? registry_->index_pool()->shard_count() : 1u;
}

unsigned Cask::index_shard_of(std::string_view key) const {
    if (index_pool_) return index_pool_->shard_of(key);
    return registry_ ? registry_->index_pool()->shard_of(key) : 0u;
}

std::uint64_t Cask::index_coverage() const {
    if (index_pool_ && index_lane_) return index_pool_->coverage(index_lane_);
    return authority_ ? authority_->peek_next_ord() : 0;
}

void Cask::submit_index_task(IndexTask task) {
    if (!index_pool_ || !index_lane_) return;
    if (const auto j = submit_jitter_us_.load(std::memory_order_relaxed); j > 0) {
        thread_local std::minstd_rand rng(std::random_device{}());
        std::this_thread::sleep_for(std::chrono::microseconds(rng() % (j + 1)));
    }
    // 同目录的其他检索句柄各收一份（各自的 docmap / 倒排 / 向量）。给它们的投递失败
    // （内存不足）只影响那个句柄：记完成以免其读屏障挂住，并计入索引错误。
    const std::uint64_t ord = task.ord;
    authority_->index_lanes().for_each([&](IndexLane* l) {
        if (l == index_lane_) return;
        bool handed_over = false;
        try {
            IndexTask copy = task.clone();
            handed_over = true;  // submit 自己补偿它的失败
            index_pool_->submit(l, std::move(copy));
        } catch (...) {
            if (!handed_over) index_pool_->complete(l, ord);
            on_index_worker_error();
        }
    });
    index_pool_->submit(index_lane_, std::move(task));
}

// ---- active writer 管理 ----------------------------------------------------
// ensure_active_writer：第一次写入或 close_write_file 之后调用，
// 创建新的 data 文件、把路径补到 write.lock 内容里。
// roll_active_if_needed：写之前判断是否会撑爆 max_file_size，是的话切下一个。
// roll_active：无条件切——给 put 在 keydir.biggest_file_id 被并发 merger
// 顶过去时使用。
std::expected<void, CaskFault> Cask::ensure_active_writer() {
    if (active_data_) return {};
    if (!opts_.read_write) return std::unexpected(err(CaskError::kReadOnly));
    if (opts_.merge_only) {
        // merger 从不打开自己的 active writer——merge::run_merge 自己用
        // keydir->increment_file_id() 分配输出文件。
        return std::unexpected(err(CaskError::kReadOnly,
                                     "merge_only mode: no active writer"));
    }

    // close_write_file 之前可能已经把 write.lock 释放了；这里如果发现
    // 锁不在就重新拿。stale-lock 回收逻辑跟 open 一样——上次崩溃的 writer
    // 留下的锁会被探测到并回收。
    if (!write_lock_) {
        auto fl = acquire_writer_lock(dirname_);
        if (!fl) return std::unexpected(fl.error());
        write_lock_ = std::move(*fl);
    }

    active_file_id_ = authority_->increment_file_id();
    auto data_path = fileops::mk_data_filename(dirname_, active_file_id_);

    auto df = fileops::DataFile::open(data_path,
                                       fileops::DataFile::Mode::kCreate,
                                       opts_.o_sync);
    if (!df) return std::unexpected(io_fault(df.error().errnum, data_path));
    // S65：活跃文件的点查走映射（零拷贝、无系统调用），不再每次 pread。预留长度取
    // max_file_size 加一点余量（巨批可以让文件超出软上限——超出预留的部分读者
    // 自动退回 pread），封顶 16 GiB：只占地址空间，页按访问才进来。
    {
        constexpr std::uint64_t kSlack = 64ull << 20;
        constexpr std::uint64_t kCap = 16ull << 30;
        df->enable_growing_map(std::min<std::uint64_t>(opts_.max_file_size, kCap) + kSlack);
    }
    {
        // active_data_ 被 read_file 在 read_cache_mu_ 下读取,
        // 写点必须同锁互斥(O10:shared_ptr 拷贝与替换需要串行化)。
        std::unique_lock lk(read_cache_mu_);
        active_data_ = std::make_shared<fileops::DataFile>(std::move(*df));
    }
    // 把新 active file 路径记到 write.lock 里：merger（merge_only=true）
    // 通过读 write.lock 知道我们正在写哪个 file_id，从 needs_merge 候选里
    // 排除它。格式跟 legacy 一致："<pid> <active_data_path>\n"。
    if (write_lock_) {
        // S37-5：同上，第二行补进程实例令牌。
        const std::string line = make_lock_payload(data_path);
        auto bytes = std::span<const std::byte>(
            reinterpret_cast<const std::byte*>(line.data()), line.size());
        if (!write_lock_->write_data(bytes)) {  // best-effort：失败不阻断
            log_warn("write.lock active-path update failed "
                     "(merge_only handles may not exclude active file)");
        }
    }
    return {};
}

// P4 单写者组提交。put/remove/put_doc 每次写后调用。o_sync 已逐条 durable、
// 或 sync_every_n==0、或无 active writer → no-op。累计写数达阈值（或 force）
// 时对 active data file fsync 一次并清零计数。写路径单线程，计数无需原子。
std::expected<void, CaskFault> Cask::maybe_group_commit(bool force) {
    if (opts_.o_sync || opts_.sync_every_n == 0 || !active_data_) return {};
    if (!force) ++writes_since_sync_;
    const bool flush_now =
        force ? (writes_since_sync_ > 0) : (writes_since_sync_ >= opts_.sync_every_n);
    if (!flush_now) return {};
    if (auto r = active_data_->sync(); !r) {
        return std::unexpected(io_fault(r.error().errnum,
                                        std::string(active_data_->path())));
    }
    writes_since_sync_ = 0;
    return {};
}

// 写入前的预检：要么没 active writer（首次写入或 close_write_file 之后），
// 要么 active 写满了——两种情况都需要建一个新文件。
std::expected<void, CaskFault>
Cask::roll_active_if_needed(std::size_t about_to_write) {
    if (!active_data_) return ensure_active_writer();
    // merge 输出分配的 file_id 已越过 active：权威会以 kAlreadyExists 拒收
    // 落在更小 id 文件里的新行。原流程是先写进旧 active、被拒、再 roll 重写
    // ——每次 merge 后首个写白写一条记录（留下垃圾 + 补 Skip 任务）。这里
    // 写前先换文件；write_and_keydir 的拒收重试保留为并发兜底。
    if (active_file_id_.load(std::memory_order_relaxed) <
        authority_->biggest_file_id()) {
        return roll_active();
    }
    if (active_data_->size() + about_to_write <= opts_.max_file_size) return {};
    return roll_active();
}

// 无条件 roll：先把 active data 尾批封口持久，然后丢句柄并新建
// 一个新 file_id 的 active writer。
// put 在 keydir.biggest_file_id 被并发 merger 顶过去时也走这条路径。
std::expected<void, CaskFault> Cask::roll_active() {
    if (auto r = maybe_group_commit(/*force*/ true); !r) return r;  // P4:落旧文件尾批
    // S36-5 B1：**封口即持久**——sealed 文件全量 fsync（o_sync 已逐条持久；
    // sync_every_n>0 时上面 force 组提交已同步，此处为快速 no-op fsync）。
    // 每文件生命周期一次。由此「sealed ⟹ durable」成为可依赖的不变量：
    // 快照/OKI flush 的持久性过滤只需盯 active 尾巴。
    if (!opts_.o_sync && active_data_) {
        if (auto s = active_data_->sync(); !s) {
            return std::unexpected(io_fault(s.error().errnum,
                                            std::string(active_data_->path())));
        }
    }
    {
        std::unique_lock lk(read_cache_mu_);
        active_data_.reset();  // 在途读者持 shared_ptr,旧对象由引用计数续命
    }
    // S14-1 曾在此置 auto-ckpt pending(roll = 字节锚点);S31.5 改为写路径
    // 直接按 ord 增量评估(字节锚点与分词算力脱钩,见
    // maybe_submit_auto_checkpoint 注),roll 点无需再做任何事。
    return ensure_active_writer();
}

std::expected<void, CaskFault> Cask::close_write_file() {
    std::lock_guard<std::mutex> wlk(write_mu_);  // S11-W1：写路径互斥
    if (is_closed()) return std::unexpected(err(CaskError::kClosed, "cask is closed"));  // S11-W3
    if (!opts_.read_write) {
        return std::unexpected(err(CaskError::kReadOnly,
                                     "close_write_file: read-only cask"));
    }
    if (opts_.merge_only) {
        return std::unexpected(err(CaskError::kReadOnly,
                                     "close_write_file: merge_only handle"));
    }
    // S36-5 B1：封口即持久（同 roll_active——sealed ⟹ durable 不变量；
    // 持久水位由 DataFile::sync 自行推进）。
    if (!opts_.o_sync && active_data_) {
        if (auto s = active_data_->sync(); !s) {
            return std::unexpected(io_fault(s.error().errnum,
                                            std::string(active_data_->path())));
        }
    }
    {
        std::unique_lock lk(read_cache_mu_);
        active_data_.reset();
    }
    active_file_id_ = 0;
    if (write_lock_) {
        write_lock_->release_quiet();
        write_lock_.reset();
    }
    // 之后的 put/delete 进 ensure_active_writer 会发现 write_lock_ 是空，
    // 自动重新拿锁、创建新 active 文件——不需要在这里多设状态。
    return {};
}

// 见 cask.hpp「进程级读句柄预算」。
struct Cask::ReadHandlePool {
    // 每库至少留几个句柄；库多到连这都超预算时，靠撞上限后的回收兜底。
    static constexpr std::size_t kMinShare = 8;

    struct Member {
        Cask* cask;
        bool  auto_cap;
    };
    std::mutex          mu;
    std::vector<Member> members;

    // 前置：持 mu。按当前自动档库数重算各库上限，并立即收掉超额的空闲句柄
    // （不等它下次开文件——闲置的库可能再也不开）。
    void rebalance_locked() {
        const auto n = static_cast<std::size_t>(std::count_if(
            members.begin(), members.end(),
            [](const Member& m) { return m.auto_cap; }));
        if (n == 0) return;
        std::size_t share = 0;  // 0 = 不必平分，用各库自己解析出的值
        if (n > 1) {
            std::size_t nofile = 1024;
            if (const auto lim = io::max_open_files()) {
                nofile = static_cast<std::size_t>(*lim);
            }
            share = std::max(nofile / 2 / n, kMinShare);
        }
        for (const auto& m : members) {
            if (!m.auto_cap) continue;
            const std::size_t own = m.cask->opts_.max_read_handles;
            const std::size_t cap = share == 0 ? own : std::min(own, share);
            if (m.cask->read_handle_cap_.exchange(
                    cap, std::memory_order_relaxed) <= cap) {
                continue;  // 没变小，不用收
            }
            std::unique_lock lk(m.cask->read_cache_mu_);
            m.cask->evict_read_handles_locked();
        }
    }

    // 回收全体的空闲句柄：all=false 每库收掉较旧的一半，true 全收。显式上限 /
    // 不限的库也参与——句柄只是缓存，收掉的代价是再开一次，好过读失败。
    void reclaim_idle(bool all) {
        std::lock_guard<std::mutex> g(mu);
        for (const auto& m : members) {
            std::unique_lock lk(m.cask->read_cache_mu_);
            m.cask->evict_idle_down_to_locked(
                all ? 0 : m.cask->read_files_.size() / 2);
        }
    }
};

// ---- 按 file_id 缓存的 read 句柄 -------------------------------------------
// get / fold 频繁通过 file_id 拿 DataFile 来 pread。每次都 open 太重，
// 这里维护一个 unordered_map 做 lazy open；read_cache_mu_ 保护 map 本身，
// DataFile::read 内部 thread-safe 所以多读者并发没问题。
// merge 完成后会从这个 cache 里淘汰被合掉的旧 file_id。
// 按 file_id 拿一个 DataFile 读句柄。优先：
//   1. 缓存 hit
//   2. 当前 active writer 自身（避免重复 open）
//   3. 新 open 一个只读句柄并加入缓存
// 失败返回 nullptr——caller 用 errno 包装。
std::shared_ptr<fileops::DataFile> Cask::read_file(std::uint32_t file_id) {
    // 热路径(缓存命中)共享锁,多读者并发;miss 才升级独占做 lazy open。
    // 返回 shared_ptr:调用方在锁外使用句柄期间,并发 merge 的 erase /
    // roll_active 的替换不会析构它(O10 UAF 修复)。
    {
        std::shared_lock lk(read_cache_mu_);
        auto it = read_files_.find(file_id);
        if (it != read_files_.end()) {
            // P9:命中置 atime(近似 LRU)。atomic store 在共享锁下安全
            // (不改 map 结构);多读者并发 store 无 race。
            it->second.atime.store(
                read_clock_.fetch_add(1, std::memory_order_relaxed),
                std::memory_order_relaxed);
            return it->second.df;
        }
        if (active_data_ && file_id == active_file_id_) {
            return active_data_;
        }
    }

    const auto path = fileops::mk_data_filename(dirname_, file_id);
    // fd 用光（EMFILE / ENFILE）时回收空闲句柄再试：先收一半，再不够就全收。
    constexpr int kMaxAttempts = 3;
    for (int attempt = 1;; ++attempt) {
        {
            std::unique_lock lk(read_cache_mu_);
            // 双检:没持锁的间隙可能有人已 open。
            auto it = read_files_.find(file_id);
            if (it != read_files_.end()) return it->second.df;

            // active writer 也能给自己当 reader 用——pread 不影响 append 写入位置。
            if (active_data_ && file_id == active_file_id_) {
                return active_data_;
            }

            auto df = fileops::DataFile::open(path, fileops::DataFile::Mode::kRead);
            if (df) {
                auto sp = std::make_shared<fileops::DataFile>(std::move(*df));
                read_files_.try_emplace(
                    file_id, sp,
                    read_clock_.fetch_add(1, std::memory_order_relaxed));
                // P9:刚插入的 sp 本地仍持有(use_count==2)→ 淘汰会跳过它(只淘空闲)。
                evict_read_handles_locked();
                return sp;
            }
            const int e = df.error().errnum;
            if ((e != EMFILE && e != ENFILE) || attempt == kMaxAttempts) {
                return nullptr;
            }
        }
        // 必须已放开 read_cache_mu_（锁序：登记表锁 → read_cache_mu_）。
        read_handle_pool().reclaim_idle(/*all=*/attempt > 1);
    }
}

Cask::ReadHandlePool& Cask::read_handle_pool() {
    // 有意不析构：宿主可能在静态析构期才 close。
    static auto* pool = new ReadHandlePool;
    return *pool;
}

void Cask::join_read_handle_pool(bool auto_cap) {
    read_handle_cap_.store(opts_.max_read_handles, std::memory_order_relaxed);
    auto& pool = read_handle_pool();
    std::lock_guard<std::mutex> g(pool.mu);
    pool.members.push_back({this, auto_cap});
    if (auto_cap) pool.rebalance_locked();
}

void Cask::leave_read_handle_pool() noexcept {
    // 从未 open 的 Cask 析构也会走到这里：不在表里就什么都不做。
    auto& pool = read_handle_pool();
    std::lock_guard<std::mutex> g(pool.mu);
    const auto it = std::find_if(
        pool.members.begin(), pool.members.end(),
        [this](const ReadHandlePool::Member& m) { return m.cask == this; });
    if (it == pool.members.end()) return;
    const bool auto_cap = it->auto_cap;
    pool.members.erase(it);
    // 剩下的库份额只会变大，不触发淘汰（不分配内存）。
    if (auto_cap) pool.rebalance_locked();
}

std::size_t Cask::read_handle_count() const {
    std::shared_lock lk(read_cache_mu_);
    return read_files_.size();
}

std::size_t Cask::resolve_read_handle_cap(std::size_t opt,
                                          std::size_t nofile_soft) noexcept {
    if (opt == CaskOptions::kUnlimitedReadHandles) return 0;  // 显式不限
    if (opt != 0) return opt;                                 // 显式上限
    // 自动（opt==0）：留约一半 fd 给 active writer / WAL / meta / lock 等
    // 非缓存 fd，其余给 read 句柄缓存。
    //   下限 64      ——避免极低 ulimit 下 cap 过小；
    //   绝对上限 1024——S33-6：rlimit 一大（容器/systemd 常见 5×10^5 甚至
    //     10^6），"一半"就等于**没有上限**，实测 89 个 data 文件的库把 89 个
    //     fd + 88 个 mmap 全留着；封顶后 fd/mmap 与库规模脱钩。1024 个句柄在
    //     默认 max_file_size=2GiB 下对应约 2TB 数据，正常库根本碰不到；真需要
    //     更多的显式给 N 或 kUnlimitedReadHandles。
    const std::size_t derived = nofile_soft / 2;
    if (derived < kAutoReadHandleFloor) return kAutoReadHandleFloor;
    return derived > kAutoReadHandleCeiling ? kAutoReadHandleCeiling : derived;
}

// P9:read_files_ 超上限(read_handle_cap_)时,淘汰 atime 最旧的**空闲**句柄
// (use_count==1:仅 map 持有,无在途读者)。在途句柄(use_count>1)跳过——
// 其 fd 正被使用,erase 也不能立即释放,留到下次;故 cap 是软上限。
// 调用方须持 read_cache_mu_ 独占锁。
void Cask::evict_read_handles_locked() {
    const std::size_t cap = read_handle_cap_.load(std::memory_order_relaxed);
    if (cap != 0) evict_idle_down_to_locked(cap);
}

void Cask::evict_idle_down_to_locked(std::size_t keep) {
    if (read_files_.size() <= keep) return;
    std::vector<std::pair<std::uint64_t, std::uint32_t>> idle;  // {atime,file_id}
    idle.reserve(read_files_.size());
    for (auto& [fid, h] : read_files_) {
        if (h.df.use_count() == 1) {
            idle.emplace_back(h.atime.load(std::memory_order_relaxed), fid);
        }
    }
    const std::size_t over = read_files_.size() - keep;
    if (idle.size() <= over) {
        for (auto& [at, fid] : idle) read_files_.erase(fid);  // 全部空闲都淘汰
        return;
    }
    std::partial_sort(idle.begin(), idle.begin() + static_cast<std::ptrdiff_t>(over),
                      idle.end());
    for (std::size_t i = 0; i < over; ++i) read_files_.erase(idle[i].second);
}

// S43-5：OKI 成为写前存在性/CAS 裁决面之前，必须先消除旧 Level A 的
// “hash 可信但 OKI 可能 stale/unavailable”迁移态。可写 open 首次写在此
// 做一次受控重建；重建失败不允许静默退回 hash-first 行为。
bool Cask::ensure_oki_for_write() noexcept {
    auto& oki = authority_->state();
    // 点查开关可能被影子对拍/Level B 读路径提前打开；只有 loaded 的
    // 组合视图才是可写权威。unavailable/v1 mixed 仍走受控重建。
    if (oki.write_probe_ready()) return true;
    // 无锁读到「未就绪」可能只是撞上了别处（同目录共享 authority 的另一个
    // Cask、或直调 rebuild_from_data）正在进行的重建：其「降级 → 发布」全程
    // 持写序闸门，故在闸门内复核得到的是稳定态。复核之后即便又有新重建
    // 开始，本写者的 apply_put 也会排在它之后、且重建在释放闸门前已开点查。
    const auto ready_under_gate = [&] {
        bool ready = false;
        authority_->with_writer_lock(
            [&] { ready = authority_->state().write_probe_ready(); });
        return ready;
    };
    if (ready_under_gate()) return true;
    if (!opts_.read_write && !opts_.merge_only) return false;
    (void)run_controlled_rebuild(/*wait=*/true, /*force=*/false);
    return ready_under_gate();
}

// 运行期受控重建的唯一闸（读路径 / 写前 / range / fold 共用）。同一时刻
// 至多一个重建；wait=true 时排队等在途重建结束并复核（新视图可能已可用），
// wait=false 时遇在途重建立即返回 kBusy。force=false 时视图已具备写权威
// 即视为无需重建；force=true（读路径：某 key 不可判定，如单个坏块）总是
// 重建。重建本身在 IndexAuthority 内全程持写序闸门，与并发写/merge 搬迁互斥。
Cask::RebuildOutcome Cask::run_controlled_rebuild(bool wait,
                                                  bool force) noexcept {
    auto& oki = authority_->state();
    std::unique_lock<std::mutex> lk(oki_rebuild_mu_);
    if (oki_rebuilding_.load(std::memory_order_acquire)) {
        if (!wait) return RebuildOutcome::kBusy;
        oki_rebuild_cv_.wait(lk, [&] {
            return !oki_rebuilding_.load(std::memory_order_acquire);
        });
        // 刚有一次重建完成：交调用方复核，不连环重建。
        return oki_rebuild_failed_.load(std::memory_order_acquire)
                   ? RebuildOutcome::kFailed
                   : RebuildOutcome::kRebuilt;
    }
    if (!force && oki.write_probe_ready()) return RebuildOutcome::kRebuilt;
    oki_rebuilding_.store(true, std::memory_order_release);
    lk.unlock();
    const bool rebuilt = opts_.merge_only
        ? authority_->rebuild_memory_from_data(dirname_)
        : rebuild_oki_from_data();
    if (rebuilt) authority_->state().enable_point_query();
    lk.lock();
    oki_rebuilding_.store(false, std::memory_order_release);
    oki_rebuild_cv_.notify_all();
    if (!rebuilt) {
        oki_rebuild_failed_.store(true, std::memory_order_release);
        return RebuildOutcome::kFailed;
    }
    return RebuildOutcome::kRebuilt;
}

// S59：跨进程 merge_only 旁车在本句柄开着时合并并删除输入文件，本句柄的内存
// 索引（memdelta / 已载 run）仍指向旧位置——旁车的搬迁只进了它自己的权威，
// 本进程无从得知。读到「定位所指的数据文件已不存在」时，从 data 受控重建一次
// （等待式：并发读者排在同一次重建后面，不重复重建），合并输出在 data 里，
// 重建后定位指向新位置。只认「文件确实不在」：打不开但文件还在是真 I/O 错误，
// 照常上报。merge_only 句柄自身不触发（它不拥有写权威）。
bool Cask::heal_stale_location(std::uint32_t file_id) noexcept {
    if (opts_.merge_only) return false;
    std::error_code ec;
    const bool present = fs::exists(
        bitcask::detail::from_utf8(fileops::mk_data_filename(dirname_, file_id)), ec);
    if (present || ec) return false;
    log_warn("data file " + std::to_string(file_id) +
             " referenced by the index is gone (merged by another process?); "
             "rebuilding the index from data");
    return run_controlled_rebuild(/*wait=*/true, /*force=*/true) ==
           RebuildOutcome::kRebuilt;
}

// ---- 搜索 / 写入共用辅助 ---------------------------------------------------

std::expected<void, CaskFault> Cask::prepare_search() {
    if (!text_) return std::unexpected(err(CaskError::kNoIndex));
    flush_index();
    // 插件 drain 钩子(S27-4 builder 时代的读屏障补齐)。S45-4 起分片线程
    // 同步应用、无插件内部异步队列,内置插件为空操作;保留给第三方插件。
    for (auto* p : plugins_) p->drain();
    return {};
}

std::expected<Cask::PersistedRecord, CaskFault>
Cask::write_and_keydir(std::span<const std::byte> key,
                       std::span<std::byte> record,
                       std::uint64_t tstamp, std::uint64_t ord) {
    // S29-7 铺垫：record 已在锁外编码（占位 ord）——此处补真实 ord + CRC
    // 后直接 pwrite。锁内 O(V) 工作从「编码 memcpy + CRC」降为一次 CRC 扫描。
    codec::patch_data_record_ord(record, ord);
    auto w = active_data_->write_encoded(record);
    if (!w) return std::unexpected(io_fault(w.error().errnum,
                                             std::string(active_data_->path())));
    auto pr = authority_->apply_put(bytes_to_view(key), active_file_id_,
                            w->total_size, w->offset, tstamp,
                            ord);
    if (pr == oki::PutResult::kIndexUnavailable) {
        return std::unexpected(err(
            CaskError::kIndexCorrupt,
            "oki unavailable while applying put"));
    }
    if (pr != oki::PutResult::kAlreadyExists) {
        maybe_flush_oki();  // S33-4：memdelta 阈值检查
        return PersistedRecord{ord, w->offset, w->total_size, active_file_id_};
    }

    // 合并刚领了更大的文件号 → 换新文件重写。合并接连很快时换完又可能被拒，所以
    // 有界地多试几次（此前只重试一次，之后把 kAlreadyExists 报给调用方）。
    for (int attempt = 0; attempt < kMergeRaceRetries; ++attempt) {
        if (auto r = roll_active(); !r) return std::unexpected(r.error());
        const std::uint64_t ord2 = authority_->alloc_ord();
        // S13-F2: ord2 守卫——被拒重来或失败 return 都补 Skip，防 reorder
        // buffer 空洞（原始 ord 由 caller 的守卫覆盖）。
        OrdSkipGuard g2(this, ord2);
        codec::patch_data_record_ord(record, ord2);  // S29-7：重试换 ord2 重 patch
        auto w2 = active_data_->write_encoded(record);
        if (!w2) return std::unexpected(io_fault(w2.error().errnum,
                                                  std::string(active_data_->path())));
        auto pr2 = authority_->apply_put(bytes_to_view(key), active_file_id_,
                                 w2->total_size, w2->offset, tstamp,
                                 ord2);
        if (pr2 == oki::PutResult::kIndexUnavailable) {
            return std::unexpected(err(
                CaskError::kIndexCorrupt,
                "oki unavailable while applying put retry"));
        }
        if (pr2 == oki::PutResult::kAlreadyExists) continue;
        // S6-P1: 原始 ord 在 keydir 竞争中落败（kAlreadyExists），数据已写入但
        // keydir 未收录。发 Skip 填充 ord 空洞，防 reorder buffer stall。
        // 必须在 caller 提交 ord2 的真任务之前提交（队列 FIFO 保序）。
        complete_index_ord(ord);
        g2.disarm();  // S13-F2: ord2 将由 caller 的真任务（Add）覆盖
        maybe_flush_oki();  // S33-4：memdelta 阈值检查
        return PersistedRecord{ord2, w2->offset, w2->total_size, active_file_id_};
    }
    return std::unexpected(err(CaskError::kAlreadyExists,
                               "put rejected by concurrent merge"));
}

// ---------------------------------------------------------------------------
// S29-7:组提交(设计见 cask.hpp GcRequest 注释)
// ---------------------------------------------------------------------------

std::expected<Cask::PersistedRecord, CaskFault>
Cask::submit_group_commit(GcRequest& req) {
    {
        std::lock_guard<std::mutex> g(gc_mu_);
        gc_queue_.push_back(&req);
    }
    for (;;) {
        if (req.done.load(std::memory_order_acquire)) break;
        if (write_mu_.try_lock()) {
            // 我是 leader:循环整批处理(必含自己——入队先于 try_lock 成功)。
            process_gc_batch_locked();
            write_mu_.unlock();
            gc_cv_.notify_all();
            continue;  // 回到循环头取结果
        }
        // follower 先自旋(~几 µs):leader 每记录 ~1.5µs,绝大多数请求在
        // 自旋窗口内完成——cv futex 睡/醒一轮 ~10-20µs,直接睡会把组提交
        // 的收益全部吃掉(首版实测 4/8 线程反而 3× 恶化)。
        bool spun_done = false;
        for (int i = 0; i < 4096; ++i) {
            bitcask::detail::cpu_relax();  // S89-2：原 x86 才有 _mm_pause，ARM 上是纯忙等
            if (req.done.load(std::memory_order_acquire)) {
                spun_done = true;
                break;
            }
        }
        if (spun_done) break;
        // 退化:cv 睡,100µs 超时兜底(write_mu_ 可能被 remove/put_batch/
        // merge 等非组提交持有者占着——它们不 notify,超时自转 leader)。
        std::unique_lock<std::mutex> g(gc_mu_);
        if (req.done.load(std::memory_order_acquire)) break;
        gc_cv_.wait_for(g, std::chrono::microseconds(100), [&] {
            return req.done.load(std::memory_order_acquire);
        });
        if (req.done.load(std::memory_order_acquire)) break;
    }
    if (!req.ok) return std::unexpected(req.err);
    return req.rec;
}

// 前置:持 write_mu_。按队列序整批:逐条 alloc_ord + patch + 累积 →
// 一次 pwrite → 逐条 OKI/keydir/组提交计数。队列序 == ord 序 == 文件序
// (恢复硬不变量)。失败的请求补 Skip(ord 必须被 Add 或 Skip 覆盖,防
// reorder stall——与旧 OrdSkipGuard 同义,含 in-lock 提交的既有行为)。
void Cask::process_gc_batch_locked() {
    // Leader 循环 re-drain:处理一批期间新到的请求由**当前** leader 继续
    // 消化(否则批大小恒 ≈1——请求总是错过 drain 点,组提交名存实亡,
    // 首版实测仅 +10%)。批大小随争用自然增长:N 并发 → 上一批处理期间
    // 积累 ~N-1 条 → 每 pwrite 合并 ~N 条。
    for (;;) {
        process_one_gc_round_locked();
        {
            std::lock_guard<std::mutex> g(gc_mu_);
            if (!gc_queue_.empty()) continue;
        }
        // S36-4 修（S29-7 组提交引入时的漏接，S36-4 100M 探针抓获）：
        // memdelta 阈值 flush 原来只挂在 persist_record 旧路径上——组提交
        // 成为 put 主路径后阈值检查全程失联，纯 KV 长写负载（无
        // checkpoint 搭车点）memdelta 无界增长（实测 10M put 时 790MB、
        // runs=0）。leader 批间检查一次（write_mu_ 已持有，与
        // persist_record 站点同款纪律）。
        maybe_flush_oki();
        return;
    }
}

void Cask::process_one_gc_round_locked() {
    static thread_local std::vector<GcRequest*> batch;  // 稳态零分配
    batch.clear();
    {
        std::lock_guard<std::mutex> g(gc_mu_);
        std::swap(batch, gc_queue_);
        // swap 后 gc_queue_ 拿走了 batch 的旧容量——留给下轮复用亦可;
        // 但 thread_local 容量在两个容器间往返,均摊仍零分配。
    }
    if (batch.empty()) return;

    auto finish_all = [&] {
        // done 是发布点:结果字段已写毕,release 发布;自旋 follower 免锁
        // 立即可见。cv 兜底睡眠者仍需 notify。
        for (auto* r : batch) r->done.store(true, std::memory_order_release);
        gc_cv_.notify_all();
    };
    auto fail = [](GcRequest* r, CaskFault e) {
        r->ok = false;
        r->err = std::move(e);
    };
    auto skip_ord = [this](std::uint64_t ord) { complete_index_ord(ord); };

    if (is_closed()) {
        for (auto* r : batch) fail(r, err(CaskError::kClosed, "cask is closed"));
        finish_all();
        return;
    }

    // merge race:并发 merger 顶过 active_file_id_ → 先 roll(同旧 put)。
    if (active_data_ && active_file_id_ < authority_->biggest_file_id()) {
        if (auto r = roll_active(); !r) {
            for (auto* q : batch) fail(q, r.error());
            finish_all();
            return;
        }
    }

    // 累积批:combine 是本批所有 record 的连续拼接(同一文件内);跨
    // max_file_size 边界时先落当前段再 roll。
    thread_local std::vector<std::byte> combine;
    combine.clear();
    static thread_local std::vector<GcRequest*> sub;  // 与 combine 对应(队列序)
    sub.clear();
    bool io_dead = false;
    CaskFault io_err{};

    // 落当前段:一次 pwrite + 逐条 keydir/组提交。返回 false = IO 故障
    // (sub 内全部已 fail + Skip;调用方停止整批)。
    auto flush_sub = [&]() -> bool {
        if (sub.empty()) return true;
        auto w = active_data_->write_encoded(combine);
        if (!w) {
            const auto e = io_fault(w.error().errnum,
                                    std::string(active_data_->path()));
            for (auto* r : sub) {
                fail(r, e);
                skip_ord(r->rec.ord);
            }
            sub.clear();
            combine.clear();
            return false;
        }
        // 整段字节都落在此刻的 active 文件里。下面某条被拒会走 write_and_keydir
        // 换文件（active_file_id_ 随之变化），其后各条的落点仍是这个文件——必须
        // 用它登记，不能重读 active_file_id_：否则索引记成「新文件 + 旧偏移」，读
        // 到别人的记录 / CRC 不符，旧文件里的真数据还会被下次 merge 当死字节清掉。
        const std::uint32_t sub_file =
            active_file_id_.load(std::memory_order_relaxed);
        std::uint64_t off = w->offset;
        for (auto* r : sub) {
            const auto sz = static_cast<std::uint32_t>(r->record.size());
            auto pr = authority_->apply_put(bytes_to_view(r->key),
                                            sub_file, sz, off,
                                            r->tstamp, r->rec.ord);
            if (pr == oki::PutResult::kIndexUnavailable) {
                const auto e = err(
                    CaskError::kIndexCorrupt,
                    "oki unavailable while applying group-commit put");
                fail(r, e);
                skip_ord(r->rec.ord);
                off += sz;
                continue;
            }
            if (pr == oki::PutResult::kAlreadyExists) {
                // merge race(罕见):单条重写路径(内部 roll + ord2 +
                // 原 ord 的 Skip 语义;见 write_and_keydir)。
                auto p2 = write_and_keydir(r->key, r->record, r->tstamp,
                                           r->rec.ord);
                if (!p2) {
                    fail(r, p2.error());
                    skip_ord(r->rec.ord);
                } else {
                    r->rec = *p2;
                    r->ok = true;
                }
            } else {
                r->rec.offset = off;
                r->rec.total_size = sz;
                r->rec.file_id = sub_file;
                r->ok = true;
            }
            if (r->ok) {
                // 组提交计数与旧单条 put 逐一对齐(数据已持久,fsync 失败
                // 沿旧语义:Add 照提、error 照返——post_err)。
                if (auto gcr = maybe_group_commit(); !gcr) {
                    r->post_err = gcr.error();
                }
            }
            off += sz;
        }
        sub.clear();
        combine.clear();
        return true;
    };

    for (auto* r : batch) {
        if (io_dead) {
            fail(r, io_err);
            continue;  // 未分配 ord,无需 Skip
        }
        // roll 判断含未落盘的 combine 尺寸(同段字节必须进同一文件)。
        const bool would_roll =
            !active_data_ ||
            active_data_->size() + combine.size() + r->record.size() >
                opts_.max_file_size;
        if (would_roll) {
            if (!flush_sub()) {
                io_dead = true;
                io_err = err(CaskError::kIo, "group commit flush failed");
                fail(r, io_err);
                continue;
            }
            if (auto rr = roll_active_if_needed(r->record.size()); !rr) {
                io_dead = true;
                io_err = rr.error();
                fail(r, io_err);
                continue;
            }
        }
        const std::uint64_t ord = authority_->alloc_ord();
        r->rec.ord = ord;
        codec::patch_data_record_ord(r->record, ord);
        combine.insert(combine.end(), r->record.begin(), r->record.end());
        sub.push_back(r);
    }
    if (!io_dead) (void)flush_sub();

    finish_all();
}

std::expected<std::span<const float>, CaskFault>
Cask::prepare_vector(std::span<const float> input,
                     std::vector<float>& norm_buf) const {
    // S18-3：归一化领域核心下沉 VectorPlugin::normalize_for_write（V3.1
    // 「存储即归一化」与同步错误契约不变——Cask 是装配方，同步调用具体
    // 插件；错误消息逐字保留，翻译成 CaskFault）。
    if (input.empty()) return {};
    if (!vec_plugin_ || meta_config_.vector_dim == 0) {
        return std::unexpected(err(CaskError::kInvalidOption,
            "collection has no vector config"));
    }
    auto r = vec_plugin_->normalize_for_write(input, norm_buf);
    if (!r) return std::unexpected(err(CaskError::kInvalidOption, r.error()));
    return *r;
}

// ---- get / put / delete ----------------------------------------------------
// 写路径有个微妙之处：put 之前要判断 keydir.biggest_file_id() 是不是已经
// 超过自己的 active_file_id_——如果超了，说明并发 merger 抢先把 file_id
// 推进了；这时必须 roll_active() 切到一个比 biggest 更大的新 file_id，
// 不然 keydir.put 时新 entry 会被认为「比当前 entry 旧」而拒绝。

// 单 key 读：keydir 查 → DataFile 读 → 校验 → 返回 value。
// 三层过滤：
//   1. keydir 不存在 → kNotFound
//   2. 过期（tstamp + expiry_secs <= now）→ kNotFound
//      （不在这里主动删——这是写操作，留给 merge 异步 GC）
//   3. 磁盘 record 是墓碑 value → kNotFound
//      （keydir 里的墓碑已经在第 1 步被过滤；这层兜住「磁盘墓碑但 keydir
//       还没合并掉」的窗口）
//
// V6.1: 返回 zero-copy GetResultView，value/meta/vector 都是 span，借用
// df->read() 内部 ReadRecord 的 vector<byte> 缓冲。无堆分配。
//   NIF 即取即用：调用 make_binary_checked 拷到 ErlNifBinary 后即释放。
//   benchmark / 测试 / 需要持久化 → get_owned()。
std::expected<GetResultView, CaskFault>
Cask::get(std::span<const std::byte> key) {
    return read_doc(key, /*want_fields=*/false);
}

std::expected<GetResultView, CaskFault>
Cask::get_doc_view(std::span<const std::byte> key) {
    return read_doc(key, /*want_fields=*/true);
}

std::expected<GetResult, CaskFault>
Cask::get_doc_owned(std::span<const std::byte> key) {
    auto v = get_doc_view(key);
    if (!v) return std::unexpected(v.error());
    return v->to_owned();
}

std::expected<GetResultView, CaskFault>
Cask::read_doc(std::span<const std::byte> key, bool want_fields) {
    if (is_closed()) return std::unexpected(err(CaskError::kClosed, "cask is closed"));  // S11-W3
    // S13-F5：get 与并发 merge 收尾之间有窗口——本线程先查 authority 拿到旧定位，
    // merge 随即把该 key CAS 到新文件并 unlink 旧文件（O10 的同临界区 erase+
    // unlink 只保护已持缓存句柄的读者，保护不了「先查 authority、后 open」的
    // 读者），read_file lazy open 得 ENOENT。此时 authority 已指向新文件——
    // 重查 authority 重试一次必命中；重试仍失败才是真 I/O 错误。
    for (int attempt = 0; ; ++attempt) {
    // S43-4：公共读取的定位入口切到 OkiState。memdelta → runs(gen 降序)
    // 是唯一定位权威；authority 只保留写/merge/range 等尚未迁移的旧消费面，
    // 不再作为 get 的 hash-first 缓存。S13-F5 的 merge 窗口重试天然成立：
    // 重查 OKI 会看到 append_update 后的新 loc。
    // S43-1：读到 data record 后仍必须核对 key/ord；定位结果不回填
    // authority，避免错误 loc 进入热点缓存。
    // S43-1：冷侧坏块必须和普通 miss 分开。kUnavailable 表示索引无法
    // 判定；首次遇到时做一次 data 全量受控重建并重试，其他读者在重建
    // 期间拿到显式 kIndexCorrupt，绝不折叠成 NotFound。
    auto located = authority_->state().locate(bytes_to_view(key));
    if (located.status == oki::OkiState::LocateStatus::kUnavailable) {
        // 与写路径同一个受控重建闸（不等待：并发读者在重建期间拿到显式
        // kIndexCorrupt，绝不折叠成 NotFound）。
        if (!opts_.merge_only &&
            run_controlled_rebuild(/*wait=*/false, /*force=*/true) ==
                RebuildOutcome::kRebuilt) {
            continue;
        }
        return std::unexpected(err(
            CaskError::kIndexCorrupt,
            oki_rebuilding_.load(std::memory_order_acquire)
                ? "oki unavailable: controlled rebuild in progress"
                : "oki unavailable: runtime rebuild failed or unavailable"));
    }
    if (located.status != oki::OkiState::LocateStatus::kHit ||
        located.tomb || !located.has_loc) {
        return std::unexpected(err(CaskError::kNotFound));
    }
    const auto& entry = located.loc;
    const auto located_ord = located.ord;

    // S43-1（D2 §5）：OKI 定位必须自证。record 自身 CRC 只能证明该记录
    // 完好，不能证明它就是请求的 key；索引 loc 被损坏/错指向另一条完好
    // 记录时，若不核对 key，get(k1) 会静默返回 k2 的 value。这是
    // OKI-only 化的硬前置，对 mmap 与 pread 路径同一纪律。
    const auto located_key_matches =
        [&key](const auto& actual_key) {
            return actual_key.size() == key.size() &&
                   std::equal(actual_key.begin(), actual_key.end(),
                              key.begin(), key.end());
        };

    if (opts_.expiry_secs > 0) {
        const auto now = now_sec_default();
        // 64 位求和：expiry_secs 极大（> 2^32 - now）时 u32 加法会 wrap 成
        // 小值，把所有 key 误判为过期。merge_policy 的 cutoff 计算同款防御。
        if (static_cast<std::uint64_t>(entry.tstamp) + opts_.expiry_secs <= now) {
            return std::unexpected(err(CaskError::kNotFound));
        }
    }

    auto df = read_file(entry.file_id);
    if (!df) {
        if (attempt == 0) continue;  // S13-F5: merge 窗口，重查 keydir 重试
        // S59：重查后仍指向已不存在的文件 ⇒ 别的进程合并过；重建后再试一次。
        if (attempt == 1 && heal_stale_location(entry.file_id)) continue;
        return std::unexpected(err(CaskError::kIo,
            "open file_id=" + std::to_string(entry.file_id)));
    }

    // P6:sealed mmap 命中 → 零拷贝(无 syscall,直读 page cache)。GetResultView
    // 持 df 的 shared_ptr 锚定映射,view 生命内映射不撤(即便并发 merge unlink)。
    if (df->mmapped()) {
        auto rv = df->read_mmap(entry.offset, entry.total_sz);
        if (rv) {
            if (!located_key_matches(rv->key)) {
                return std::unexpected(err(
                    CaskError::kIndexCorrupt,
                    "located record key mismatch (file_id=" +
                    std::to_string(entry.file_id) + ", offset=" +
                    std::to_string(entry.offset) + ")"));
            }
            // 注入矩阵的 ord 门：OKI 行的 LSN 是定位语义的一部分。若 data
            // 记录完好但 ord 与索引不一致，说明 loc/索引元数据已被语义性
            // 改写；继续返回值会让错误 ord 进入 warm fill 与 merge 裁决。
            if (rv->ord != located_ord) {
                return std::unexpected(err(
                    CaskError::kIndexCorrupt,
                    "located record ord mismatch (file_id=" +
                    std::to_string(entry.file_id) + ", offset=" +
                    std::to_string(entry.offset) + ")"));
            }
            if (rv->type == format::RecordType::kTombstone) {
                return std::unexpected(err(CaskError::kNotFound));
            }
            GetResultView view(std::move(df), rv->value, rv->type,
                               rv->tstamp, rv->ord, want_fields);
            // S13-D5：per-key TTL——过期视作不存在（空间留给 merge 回收）。
            if (view.expiry_at != 0 && view.expiry_at <= now_sec_default()) {
                return std::unexpected(err(CaskError::kNotFound));
            }
            if (want_fields && !view.attach_fields(field_schema_)) {
                return std::unexpected(err(CaskError::kIo,
                                           "dangling DocValue field id"));
            }
            if (want_fields && view.storage_decode_failed_) {
                return std::unexpected(err(CaskError::kIo,
                                           "corrupt DocValue"));
            }
            return view;
        }
        if (rv.error().kind == fileops::DataFileError::kBadCrc) {
            return std::unexpected(err(CaskError::kBadCrc));
        }
        if (rv.error().kind != fileops::DataFileError::kShortRead) {
            return std::unexpected(err(CaskError::kIo));
        }
        // S33-5：kShortRead = 条目落在映射窗口之外。S30 的前提是「只映射
        // sealed 文件」，但 read_file 无从判定封口——merge 输出在分批 CAS
        // （S13 kApplyBatch/逐输入文件 apply）期间仍在增长，读者以旧尺寸
        // mmap 后，后续批次的条目即越界。fd 保留未关（S30 既定），**跌落
        // pread** 读窗口外记录——不报错、不重查（条目本身有效）。
    }

    auto rec = df->read(entry.offset, entry.total_sz);
    if (!rec) {
        switch (rec.error().kind) {
            case fileops::DataFileError::kBadCrc:
                return std::unexpected(err(CaskError::kBadCrc));
            case fileops::DataFileError::kIo:
                return std::unexpected(io_fault(rec.error().errnum));
            default:
                return std::unexpected(err(CaskError::kIo));
        }
    }
    if (!located_key_matches(rec->key)) {
        return std::unexpected(err(
            CaskError::kIndexCorrupt,
            "located record key mismatch (file_id=" +
            std::to_string(entry.file_id) + ", offset=" +
            std::to_string(entry.offset) + ")"));
    }
    if (rec->ord != located_ord) {
        return std::unexpected(err(
            CaskError::kIndexCorrupt,
            "located record ord mismatch (file_id=" +
            std::to_string(entry.file_id) + ", offset=" +
            std::to_string(entry.offset) + ")"));
    }
    if (rec->type == format::RecordType::kTombstone) {
        return std::unexpected(err(CaskError::kNotFound));
    }

    {
        GetResultView view(std::move(*rec), want_fields);
        // S13-D5：per-key TTL——过期视作不存在。
        if (view.expiry_at != 0 && view.expiry_at <= now_sec_default()) {
            return std::unexpected(err(CaskError::kNotFound));
        }
        if (want_fields && !view.attach_fields(field_schema_)) {
            return std::unexpected(err(CaskError::kIo,
                                       "dangling DocValue field id"));
        }
        if (want_fields && view.storage_decode_failed_) {
            return std::unexpected(err(CaskError::kIo,
                                       "corrupt DocValue"));
        }
        return view;
    }
    }  // for (attempt)
}

std::expected<GetResult, CaskFault>
Cask::get_owned(std::span<const std::byte> key) {
    auto v = get(key);
    if (!v) return std::unexpected(v.error());
    return v->to_owned();
}

// S11-W4：并行全表扫描。快照 live key（串行,廉价）→ 分段 → N 个 std::thread
// 并发 get + fn（读值的 pread+decode 是被并行化的成本）。
std::expected<std::size_t, CaskFault>
Cask::parallel_scan(std::size_t n_threads, const ScanFn& fn,
                    std::span<const std::byte> key_prefix) {
    if (is_closed()) {
        return std::unexpected(err(CaskError::kClosed, "cask is closed"));
    }
    // 1) 单次快照所有 live key（调用线程串行,仅 key 拷贝,不读 value）。
    // S13-D4：key_prefix 在 proxy 层过滤（drain_live_keys 内）。
    auto it = make_iter();
    auto sr = it->start(/*maxage=*/-1, /*maxputs=*/-1, /*now_sec=*/0,
                        /*see_tombstones=*/false, key_prefix);
    if (!sr) return std::unexpected(sr.error());
    auto keys = it->drain_live_keys();
    it->release();

    const std::size_t total = keys.size();
    if (total == 0) return std::size_t{0};

    std::size_t nthr = (n_threads == 0)
                           ? std::max<std::size_t>(std::thread::hardware_concurrency(), 1)
                           : n_threads;
    nthr = std::min(nthr, total);

    // 2) 分段并发：各线程 get + fn 自己的不相交 key 段。并发删除 → kNotFound
    //    跳过（near-real-time）；其它错误记录第一例并令各线程尽快收尾。
    std::atomic<bool> ok{true};
    std::mutex err_mu;
    CaskFault first_err{};
    auto worker = [&](std::size_t begin, std::size_t end) {
        for (std::size_t i = begin; i < end; ++i) {
            if (!ok.load(std::memory_order_relaxed)) return;
            auto v = get(keys[i]);
            if (v) {
                fn(keys[i], *v);
            } else if (v.error().kind != CaskError::kNotFound) {
                std::lock_guard<std::mutex> lk(err_mu);
                if (ok.exchange(false)) first_err = v.error();
                return;
            }
        }
    };

    if (nthr <= 1) {
        worker(0, total);
    } else {
        // S25-M1:RAII join guard——emplace_back 抛异常（资源耗尽）时已创建的
        // joinable 线程会被析构自动 join（否则 std::terminate）。与 cask_recovery.cpp
        // 的 JoiningPool 同模式。
        struct JoiningPool {
            std::vector<std::thread> threads;
            ~JoiningPool() {
                for (auto& t : threads) if (t.joinable()) t.join();
            }
        } ws;
        ws.threads.reserve(nthr);
        const std::size_t chunk = (total + nthr - 1) / nthr;
        for (std::size_t t = 0; t < nthr; ++t) {
            const std::size_t b = t * chunk;
            if (b >= total) break;
            ws.threads.emplace_back(worker, b, std::min(b + chunk, total));
        }
        // 显式 join（ws 析构也兜底，但显式 join 让错误在 return 前传播）
        for (auto& w : ws.threads) w.join();
    }
    if (!ok.load()) return std::unexpected(first_err);
    return total;
}

// --- GetResultView implementation ---

void GetResultView::derive_from_storage(bool want_fields) {
    if (rec_type_ != format::RecordType::kDoc) return;  // tombstone 等不解码
    if (value_bytes_.empty()) return;
    auto dv = codec::decode_doc_value(value_bytes_);
    if (!dv) {
        // get() 的既有契约：坏 DocValue 交出空 spans，不在 KV 点查热路径上
        // 改错误模型。get_doc_view() 需要可靠 fields 语义，由 caller 查该位
        // 后显式失败。
        if (want_fields) storage_decode_failed_ = true;
        return;
    }
    value = dv->text;
    meta  = dv->meta;
    expiry_at = dv->expiry_at;  // S13-D5
    if (want_fields) {
        fields_requested_ = true;
        decoded_fields_ = std::move(dv->fields);
    }
    if (dv->vec_quantized) {
        // P3b:量化 → dequant 进拥有缓冲，span 指向它。
        vector_dequant_ = codec::doc_vector_f32(*dv);
        vector = std::span<const float>(vector_dequant_.data(),
                                        vector_dequant_.size());
    } else if (dv->has_vector && dv->dim > 0 &&
               dv->vector_raw.size() == dv->dim * sizeof(float)) {
        // S24 补：record 内的向量字节偏移不保证 4 对齐——misaligned
        // float* 解引是 UB（UBSan 实证；x86 碰巧能跑，SIMD 消费或严格
        // 平台会炸）。对齐才零拷贝 view；未对齐拷进拥有缓冲对齐化
        // （复用量化路径的 vector_dequant_）。
        const auto* p = dv->vector_raw.data();
        if (reinterpret_cast<std::uintptr_t>(p) % alignof(float) == 0) {
            vector = std::span<const float>(
                reinterpret_cast<const float*>(p), dv->dim);
        } else {
            vector_dequant_.resize(dv->dim);
            std::memcpy(vector_dequant_.data(), p,
                        static_cast<std::size_t>(dv->dim) * sizeof(float));
            vector = std::span<const float>(vector_dequant_.data(), dv->dim);
        }
    }
}

bool GetResultView::attach_fields(const FieldSchema& schema) {
    if (!fields_requested_) return true;
    fields.clear();
    fields.reserve(decoded_fields_.size());
    for (const auto& f : decoded_fields_) {
        auto name = schema.name_of(f.id);
        if (!name) return false;
        fields.push_back({std::move(*name), f.value});
    }
    return true;
}

GetResultView::GetResultView(fileops::ReadRecord&& rec, bool want_fields)
    : storage_(std::move(rec))       // move first (declaration order)
    , rec_type_(storage_.type)
    , tstamp(storage_.tstamp)
    , ord(storage_.ord)
{
    value_bytes_ = std::span<const std::byte>(storage_.value);
    derive_from_storage(want_fields);
}

// P6:mmap 命中——map_holder_ 锚定映射,value_bytes 指向映射内 DocValue 字节。
GetResultView::GetResultView(std::shared_ptr<fileops::DataFile> holder,
                             std::span<const std::byte> value_bytes,
                             format::RecordType type,
                             std::uint64_t ts, std::uint64_t o,
                             bool want_fields)
    : map_holder_(std::move(holder))
    , value_bytes_(value_bytes)
    , rec_type_(type)
    , tstamp(ts)
    , ord(o)
{
    derive_from_storage(want_fields);
}

GetResultView::GetResultView(GetResultView&& other) noexcept
    : storage_(std::move(other.storage_))
    , map_holder_(std::move(other.map_holder_))
    , rec_type_(other.rec_type_)
    , tstamp(other.tstamp)
    , ord(other.ord)
{
    fields_requested_ = other.fields_requested_;
    storage_decode_failed_ = other.storage_decode_failed_;
    decoded_fields_ = std::move(other.decoded_fields_);
    fields = std::move(other.fields);
    // owned 路径:value_bytes_ 重指向自己的 storage_(other 的已悬垂);
    // mmap 路径:映射地址稳定,沿用 other 的字节区(map_holder_ 已移交本对象)。
    value_bytes_ = map_holder_ ? other.value_bytes_
                               : std::span<const std::byte>(storage_.value);
    // fields/decoded_fields 已随 move 转移；span 目标字节也随 storage_/mmap
    // 转移。这里只需重建 value/meta/vector 基础视图，不要重放 fields。
    derive_from_storage(false);
}

GetResult GetResultView::to_owned() const {
    GetResult out;
    out.value.assign(value.begin(), value.end());
    out.meta.assign(meta.begin(), meta.end());
    out.tstamp = tstamp;
    out.ord = ord;
    out.fields.reserve(this->fields.size());
    for (const auto& f : this->fields) {
        out.fields.push_back({
            f.name,
            std::vector<std::byte>(f.value.begin(), f.value.end()),
        });
    }
    if (!vector.empty()) {
        out.vector.assign(vector.begin(), vector.end());
    }
    return out;
}

// put 流程：
//   1. 校验权限 + key/value 大小
//   2. 必要时 roll active 文件（写满 / 没建过 / 被 merger 抢 file_id）
//   3. 写 data
//   4. 更新 keydir
//   5. keydir 拒绝（merge race）→ 再 roll 一次重试一次；二次失败上报
    std::expected<void, CaskFault>
Cask::put(std::span<const std::byte> key,
          std::span<const std::byte> value,
          std::uint64_t tstamp, std::uint64_t expiry_at) {
    WriteOpGate gate(this);  // H1：close() 等锁外索引提交完成后才拆资源
    // S29-7 铺垫：校验/tstamp/DocValue 编码/record 预编码全部**锁外**完成
    // （纯函数或 const 配置读，均不依赖 write_mu_ 保护的状态）。ord 必须锁
    // 内分配（恢复按 fold 序回放 + add_doc 水位自门 ⇒ 文件序 == ord 序是
    // 硬不变量），故 record 先用占位 ord=0 编码，锁内 patch。
    if (is_closed()) return std::unexpected(err(CaskError::kClosed, "cask is closed"));
    if (!opts_.read_write || opts_.merge_only) {
        return std::unexpected(err(CaskError::kReadOnly));
    }
    if (!ensure_oki_for_write()) {
        return std::unexpected(err(
            CaskError::kIndexCorrupt,
            "oki unavailable for put: controlled rebuild failed"));
    }
    if (key.size()   > format::kMaxKeySize)   return std::unexpected(err(CaskError::kKeyTooLarge));
    if (value.size() > format::kMaxValueSize) return std::unexpected(err(CaskError::kValueTooLarge));

    if (tstamp == 0) tstamp = now_sec_default();

    // ⑩ thread_local 复用：encode_doc_value 是 append 语义，clear 后重填；
    // 并发 put 各线程独占一份，消除每次 put 的 encoded 堆分配。
    thread_local std::vector<std::byte> encoded;
    encoded.clear();
    encoded.reserve(value.size() + 16);
    codec::DocValueParts parts;
    parts.text = value;
    parts.expiry_at = expiry_at;  // S13-D5
    codec::encode_doc_value(encoded, parts);
    // record 预编码（占位 ord；锁内 write_and_keydir 补真实 ord + CRC）。
    thread_local std::vector<std::byte> record_buf;
    record_buf.clear();
    codec::encode_data_record(record_buf, format::RecordType::kDoc, tstamp,
                              /*ord 占位*/ 0, key, encoded);

    // S29-7:组提交——入队 + leader/follower(闭锁检查/roll/merge-race/
    // alloc_ord/pwrite/OKI/keydir/组提交计数全部 leader 侧,见
    // process_gc_batch_locked)。字节仍在返回前持久(仅合并 syscall)。
    GcRequest req;
    req.key = key;
    req.record = record_buf;
    req.tstamp = tstamp;
    auto persisted = submit_group_commit(req);
    if (!persisted) return std::unexpected(persisted.error());

    // H1(不变):索引提交在锁外——leader 已释放 write_mu_,队列背压只
    // 阻塞本写者。ord 已由 Add 覆盖(失败路径 leader 补 Skip)。
    const PersistedRecord rec = *persisted;
    submit_index_task(IndexTask::make(
        IndexOp::Add, bytes_to_view(key), rec.ord,
        std::string_view(reinterpret_cast<const char*>(value.data()),
                         value.size()),
        rec.file_id, rec.offset, rec.total_size, tstamp, 0));
    maybe_submit_auto_checkpoint();  // S14-1：roll 封口的异步 ckpt（锁外）
    // 旧语义:组提交 fsync 失败 → Add 照提、error 照返。
    if (req.post_err) return std::unexpected(*req.post_err);
    return {};
}

// S13-D1：批量写。流程：全批校验 → roll → 逐条 alloc_ord + encode +
// write_buffered（聚合 1MiB 块 pwrite）→ 一次 flush + fdatasync（批的持久化
// 点）→ OKI → keydir apply + 索引提交。keydir apply 在 fsync 之后 ⟹ 本进程
// 内 all-or-nothing。merge race（merge 恰在批写入期间启动、biggest_file_id
// 被推过批文件）时被拒条目走 write_and_keydir 单条重写路径（内部 roll+重试），
// 与单条 put 的 race 处理一致。
std::expected<void, CaskFault>
Cask::put_batch(std::span<const BatchItem> items, std::uint64_t tstamp) {
    WriteOpGate gate(this);  // H1：close() 等锁外索引提交完成后才拆资源
    std::unique_lock<std::mutex> wlk(write_mu_);  // S11-W1：写路径互斥
    if (is_closed()) return std::unexpected(err(CaskError::kClosed, "cask is closed"));
    if (!opts_.read_write || opts_.merge_only) {
        return std::unexpected(err(CaskError::kReadOnly));
    }
    if (!ensure_oki_for_write()) {
        return std::unexpected(err(
            CaskError::kIndexCorrupt,
            "oki unavailable for put_batch: controlled rebuild failed"));
    }
    if (items.empty()) return {};

    // ① 全批前置校验——任何写发生前完成，校验失败零副作用。
    std::size_t about = 0;
    for (const auto& it : items) {
        if (it.key.size() > format::kMaxKeySize) {
            return std::unexpected(err(CaskError::kKeyTooLarge));
        }
        if (it.value.size() > format::kMaxValueSize) {
            return std::unexpected(err(CaskError::kValueTooLarge));
        }
        about += format::kHeaderSize + it.key.size() + it.value.size();
    }
    if (tstamp == 0) tstamp = now_sec_default();

    // ② roll：整批进同一 active 文件（巨批允许超 max_file_size，软上限）。
    if (auto r = roll_active_if_needed(about); !r) return std::unexpected(r.error());
    if (active_data_ && active_file_id_ < authority_->biggest_file_id()) {
        if (auto r = roll_active(); !r) return std::unexpected(r.error());
    }
    const std::uint32_t batch_file =
        active_file_id_.load(std::memory_order_relaxed);

    // S13-F2 批量版守卫：函数退出时对所有未被真任务覆盖的 ord 补 Skip——
    // 错误路径全批 Skip；成功路径恰好补掉 merge-race 重写条目的原始 ord。
    struct BatchOrdGuard {
        Cask* cask;
        std::vector<std::uint64_t> ords;
        std::vector<char> done;
        ~BatchOrdGuard() {
            for (std::size_t i = 0; i < ords.size(); ++i) {
                if (!done[i]) {
                    cask->complete_index_ord(ords[i]);
                }
            }
        }
    } og{this, {}, {}};
    og.ords.reserve(items.size());
    og.done.reserve(items.size());

    // ③ 逐条 encode + write_buffered。offset 是确定性逻辑偏移（含未落盘缓冲）。
    struct PendingWrite {
        std::uint64_t ord;
        std::uint64_t offset;
        std::uint32_t total_size;
    };
    std::vector<PendingWrite> pw;
    pw.reserve(items.size());
    thread_local std::vector<std::byte> encoded;
    for (const auto& it : items) {
        const std::uint64_t ord = authority_->alloc_ord();
        og.ords.push_back(ord);
        og.done.push_back(0);
        encoded.clear();
        encoded.reserve(it.value.size() + 16);
        codec::DocValueParts parts;
        parts.text = it.value;
        codec::encode_doc_value(encoded, parts);
        auto w = active_data_->write_buffered(format::RecordType::kDoc,
                                              tstamp, ord, it.key, encoded);
        if (!w) {
            return std::unexpected(io_fault(w.error().errnum,
                                            std::string(active_data_->path())));
        }
        pw.push_back({ord, w->offset, w->total_size});
    }

    // ④ 批的提交点：flush 尾批（此前 keydir 未动——任何失败整批在本进程内
    //    不可见）。durability 与单条 put 的 sync 策略对齐：
    //    - o_sync：fd 是 O_DSYNC，flush 的单次 pwrite 即 durable；
    //    - sync_every_n > 0：整批视作一次组提交，立即 fdatasync；
    //    - 其余（sync_every_n==0）：与单条 put 相同，由 caller 的 sync() 控制。
    if (auto f = active_data_->flush_batch(); !f) {
        return std::unexpected(io_fault(f.error().errnum,
                                        std::string(active_data_->path())));
    }
    if (!opts_.o_sync && opts_.sync_every_n > 0) {
        if (auto s = active_data_->sync(); !s) {
            return std::unexpected(io_fault(s.error().errnum,
                                            std::string(active_data_->path())));
        }
        writes_since_sync_ = 0;  // P4 组提交计数：刚 fsync 过，归零
    }

    // ⑤ keydir apply + 索引提交。
    // H1（s13-review §P1）：Add 的实际提交延后到 write_mu_ 释放之后——锁内
    // 只收集 {item 下标, og 槽位, 定位记录}，锁外逐条构造 + 提交（IndexTask
    // 深拷贝 key/text，队列背压兜底，峰值内存与旧的即时提交一致）。中途
    // 失败路径先冲刷已收集的 Add 再返回：这些条目 keydir 已收录，必须由
    // Add 覆盖，不能落给 og 的 Skip（该路径在锁内提交，行为同旧版）。
    struct PendingAdd {
        std::size_t item;   // items 下标（key/value 借 caller 生命周期）
        std::size_t slot;   // og.ords/done 槽位（Add 提交后置 done）
        PersistedRecord rec;
    };
    std::vector<PendingAdd> adds;
    adds.reserve(items.size());
    auto flush_adds = [&]() {
        for (const auto& a : adds) {
            submit_index_task(IndexTask::make(
                IndexOp::Add, bytes_to_view(items[a.item].key), a.rec.ord,
                std::string_view(
                    reinterpret_cast<const char*>(items[a.item].value.data()),
                    items[a.item].value.size()),
                a.rec.file_id, a.rec.offset, a.rec.total_size, tstamp, 0));
            og.done[a.slot] = 1;
        }
        adds.clear();
    };
    bool retried = false;
    for (std::size_t i = 0; i < items.size(); ++i) {
        auto pr = authority_->apply_put(bytes_to_view(items[i].key), batch_file,
                               pw[i].total_size, pw[i].offset, tstamp,
                               pw[i].ord);
        if (pr == oki::PutResult::kIndexUnavailable) {
            flush_adds();
            return std::unexpected(err(
                CaskError::kIndexCorrupt,
                "oki unavailable while applying put_batch"));
        }
        PersistedRecord rec{pw[i].ord, pw[i].offset, pw[i].total_size,
                            batch_file};
        std::size_t slot = i;
        if (pr == oki::PutResult::kAlreadyExists) {
            // merge race：单条重写（write_and_keydir 内部 roll+重试）。
            // 原始 ord 保持 !done → 函数退出时由 og 补 Skip。
            encoded.clear();
            encoded.reserve(items[i].value.size() + 16);
            codec::DocValueParts parts;
            parts.text = items[i].value;
            codec::encode_doc_value(encoded, parts);
            // S29-7：write_and_keydir 改收预编码 record——罕见路径，就地编码
            // （占位 ord，函数内 patch）。
            std::vector<std::byte> record;
            codec::encode_data_record(record, format::RecordType::kDoc, tstamp,
                                      /*ord 占位*/ 0, items[i].key, encoded);
            const std::uint64_t ord2 = authority_->alloc_ord();
            OrdSkipGuard g2(this, ord2);
            auto p2 = write_and_keydir(items[i].key, record, tstamp, ord2);
            if (!p2) {
                flush_adds();  // 先前条目 keydir 已收录 → 锁内补交 Add（同旧版）
                return std::unexpected(p2.error());
            }
            // 真实落盘 ord 改由批守卫追踪至 Add 提交为止（双重试时
            // p2->ord != ord2，此时 ord2 已被 write_and_keydir 内部 Skip
            // 覆盖，og 只追踪 p2->ord，不重复提交）。
            og.done.push_back(0);
            og.ords.push_back(p2->ord);
            g2.disarm();
            slot = og.ords.size() - 1;
            rec = *p2;
            retried = true;
        }
        // done 置位延后到 Add 实际提交之后（flush_adds）——中途失败时未提交
        // 的 ord 仍由 og 补 Skip，无空洞。
        adds.push_back({i, slot, rec});
    }
    // merge-race 重写走的是非缓冲 write（write_and_keydir），不在 ④ 的提交
    // 覆盖内——按同一 sync 策略补一次组提交（罕见路径；o_sync/caller-sync
    // 模式下 maybe_group_commit 自身为 no-op，语义一致）。gc 失败不早退：
    // keydir 已收录的条目仍须 Add 覆盖，错误在锁外提交完成后返回（同 put）。
    std::expected<void, CaskFault> gc;
    if (retried) {
        ++writes_since_sync_;
        gc = maybe_group_commit(/*force*/ true);
    }
    wlk.unlock();  // H1：常规路径的 Add 全部在锁外提交
    flush_adds();
    maybe_submit_auto_checkpoint();  // S14-1（锁外）
    maybe_flush_oki_unlocked();  // S36-4/5：memdelta 阈值（锁外站点包装）
    if (!gc) return std::unexpected(gc.error());
    return {};
}

namespace {
// put_doc 与 put_batch_atomic(kPutDoc) 共用：由 DocInput 组装索引 Add 任务
// （text / fields / vector / meta）。vec_out 是 prepare_vector 的结果——
// 指向 vec_norm（cosine 归一化）时直接移交缓冲，否则拷贝。
IndexTask make_doc_add_task(std::span<const std::byte> key, const DocInput& doc,
                            std::uint64_t ord, std::uint32_t file_id,
                            std::uint64_t offset, std::uint32_t total_size,
                            std::uint64_t tstamp,
                            std::span<const float> vec_out,
                            std::vector<float>& vec_norm) {
    auto task = IndexTask::make(
        IndexOp::Add, bytes_to_view(key), ord,
        std::string_view(reinterpret_cast<const char*>(doc.text.data()),
                         doc.text.size()),
        file_id, offset, total_size, tstamp, 0);
    // S10-A5:多字段名+值打包进单个 fields_store（一次分配替代 2×num_fields
    // 次 string 分配）。fields 持 string_view 借自 fields_store；vector<char>
    // move = 指针转移 → view 跨 IndexTask 移动仍有效。
    if (!doc.fields.empty()) {
        std::size_t total = 0;
        for (const auto& [name, val] : doc.fields) total += name.size() + val.size();
        std::vector<char> store;
        store.reserve(total);
        std::vector<std::pair<std::string_view, std::string_view>> views;
        views.reserve(doc.fields.size());
        for (const auto& [name, val] : doc.fields) {
            auto name_off = store.size();
            store.insert(store.end(), name.begin(), name.end());
            auto val_off = store.size();
            store.insert(store.end(),
                         reinterpret_cast<const char*>(val.data()),
                         reinterpret_cast<const char*>(val.data()) + val.size());
            views.emplace_back(
                std::string_view(store.data() + name_off, name.size()),
                std::string_view(store.data() + val_off, val.size()));
        }
        task.fields_store = std::move(store);
        task.fields = std::move(views);
    }
    // W2:cosine 路径 vec_out 是 vec_norm 的 span，encode 已用完，可直接移交，
    // 省一次 512B（128-dim）拷贝 + 分配。其余情形（passthrough / L2）
    // vec_out 指向 doc.vector，仍需拷贝。
    if (!vec_out.empty() && vec_out.data() == vec_norm.data()) {
        task.vec = std::move(vec_norm);
    } else if (!vec_out.empty()) {
        task.vec.assign(vec_out.begin(), vec_out.end());
    }
    task.meta.assign(doc.meta.begin(), doc.meta.end());
    return task;
}
}  // namespace

// S35：跨崩溃原子批（doc/atomic-batch-design-zh.md）。流程 = put_batch 的
// 超集：全批校验 → **meta 懒升 v6**（首个批字节落盘前）→ roll → 批头
// （kBatchHeader，声明成员区间）+ 成员逐条 write_buffered → 一次 flush
// （批头+成员同一 pwrite 序列 = 提交点）→ OKI（仅成员）→ keydir
// put/remove + 索引 Add/Delete。恢复时区间不完整 ⟹ lve 停批头起点 ⟹
// 整批截断——崩溃后 all-or-nothing。
std::expected<void, CaskFault>
Cask::put_batch_atomic(std::span<const BatchOp> in_ops, std::uint64_t tstamp,
                       BatchOutcome* outcome) {
    if (outcome) {
        outcome->failed_op = BatchOutcome::kNoFailedOp;
        outcome->ords.clear();
    }
    WriteOpGate gate(this);  // H1：close() 等锁外索引提交完成后才拆资源
    std::unique_lock<std::mutex> wlk(write_mu_);  // S11-W1：写路径互斥
    if (is_closed()) return std::unexpected(err(CaskError::kClosed, "cask is closed"));
    if (!opts_.read_write || opts_.merge_only) {
        return std::unexpected(err(CaskError::kReadOnly));
    }
    if (in_ops.empty()) return {};
    if (in_ops.size() > 0xFFFF'FFFFull) {
        return std::unexpected(err(CaskError::kInvalidOption, "batch too large"));
    }

    // S46 ⓪a 前置条件的形态校验（零副作用）：expect 取值、kCheck 必带条件。
    bool has_cond = false;
    bool has_check = false;
    for (const auto& op : in_ops) {
        if (op.expect != BatchOp::Expect::kNone &&
            op.expect != BatchOp::Expect::kAbsent &&
            op.expect != BatchOp::Expect::kOrdEquals) {
            return std::unexpected(err(CaskError::kInvalidOption,
                                       "unknown batch op expect"));
        }
        if (op.type == BatchOp::Type::kCheck) {
            if (op.expect == BatchOp::Expect::kNone) {
                return std::unexpected(err(CaskError::kInvalidOption,
                                           "batch kCheck op without expect"));
            }
            if (op.key.size() > format::kMaxKeySize) {
                return std::unexpected(err(CaskError::kKeyTooLarge));
            }
            has_check = true;
        }
        has_cond = has_cond || op.expect != BatchOp::Expect::kNone;
    }

    if (!ensure_oki_for_write()) {
        return std::unexpected(err(
            CaskError::kIndexCorrupt,
            "oki unavailable for atomic batch: controlled rebuild failed"));
    }

    // S46 ⓪b 条件判定：持 write_mu_ ⇒ 判定与写入之间没有别的写者插入；
    // 全部对照批前状态（尚无任何本批字节）。判定口径 = get()：read_doc 同
    // 一条定位 + key/ord 自证 + 墓碑 / expiry_secs / expiry_at 过滤；索引
    // 不可判定（kIndexCorrupt 等）原样上抛，绝不折叠成「不存在」。
    // read_doc 不取 write_mu_（受控重建只取 oki_rebuild_mu_，与上面
    // ensure_oki_for_write 在锁内调用同理），这里调用不自锁。
    if (has_cond) {
        for (std::size_t i = 0; i < in_ops.size(); ++i) {
            const auto& op = in_ops[i];
            if (op.expect == BatchOp::Expect::kNone) continue;
            auto cur = read_doc(op.key, /*want_fields=*/false);
            bool ok = false;
            if (cur) {
                ok = op.expect == BatchOp::Expect::kOrdEquals &&
                     cur->ord == op.expect_ord;
            } else if (cur.error().kind == CaskError::kNotFound) {
                ok = op.expect == BatchOp::Expect::kAbsent;
            } else {
                return std::unexpected(cur.error());
            }
            if (!ok) {
                if (outcome) outcome->failed_op = i;
                return std::unexpected(err(
                    CaskError::kConditionFailed,
                    "atomic batch condition failed at op " + std::to_string(i)));
            }
        }
    }

    // S46 ⓪c kCheck 只校验不写：剔除后其余流程按原样处理写成员。
    // write_idx[j] = 写成员 j 在 in_ops 中的下标（供 outcome 回填）。
    std::vector<BatchOp> write_ops_storage;
    std::vector<std::size_t> write_idx;
    std::span<const BatchOp> ops = in_ops;
    if (has_check) {
        write_ops_storage.reserve(in_ops.size());
        write_idx.reserve(in_ops.size());
        for (std::size_t i = 0; i < in_ops.size(); ++i) {
            if (in_ops[i].type == BatchOp::Type::kCheck) continue;
            write_ops_storage.push_back(in_ops[i]);
            write_idx.push_back(i);
        }
        ops = write_ops_storage;
        if (ops.empty()) {
            if (outcome) outcome->ords.assign(in_ops.size(), 0);
            return {};
        }
    }

    // S43-5：物理 data 记录保留全部成员及其真实 ord；恢复按文件序重放时
    // 自然收敛到同批最终态。索引/authority/OKI/fstats 只应用每 key 的最后一
    // 个成员，避免 put→remove→put 这类重复把中间态逐次重复入账。
    auto byte_less = [](std::span<const std::byte> a,
                        std::span<const std::byte> b) {
        return std::lexicographical_compare(
            a.begin(), a.end(), b.begin(), b.end());
    };
    std::map<std::span<const std::byte>, std::size_t,
             decltype(byte_less)> final_ops(byte_less);
    for (std::size_t i = 0; i < ops.size(); ++i) {
        final_ops.insert_or_assign(ops[i].key, i);
    }
    std::vector<std::size_t> apply_order;
    apply_order.reserve(final_ops.size());
    for (const auto& [key, idx] : final_ops) {
        (void)key;
        apply_order.push_back(idx);
    }

    // ①a 全批前置校验（含 kPutDoc 的向量校验/归一化——纯计算）。校验失败
    //     零副作用：字段 intern（会追加 field.schema）推迟到 ①b，全批校验
    //     通过之后。
    // kPutDoc 向量归一化缓冲：prepare_vector 的输出可能指向其中，须活到
    // ⑦ 索引任务提交。仅批内含文档时分配。
    std::vector<std::vector<float>> vec_norms;
    std::vector<std::span<const float>> vec_outs;
    bool batch_has_array_meta = false;  // S62：决定懒升 v6 还是 v7
    for (std::size_t i = 0; i < ops.size(); ++i) {
        const auto& op = ops[i];
        if (op.key.size() > format::kMaxKeySize) {
            return std::unexpected(err(CaskError::kKeyTooLarge));
        }
        switch (op.type) {
            case BatchOp::Type::kPut:
                if (op.value.size() > format::kMaxValueSize) {
                    return std::unexpected(err(CaskError::kValueTooLarge));
                }
                break;
            case BatchOp::Type::kRemove:
                break;
            case BatchOp::Type::kPutDoc: {
                if (!op.doc) {
                    return std::unexpected(err(CaskError::kInvalidOption,
                                               "batch kPutDoc op without doc"));
                }
                if (op.doc->text.size() > format::kMaxValueSize) {
                    return std::unexpected(err(CaskError::kValueTooLarge));
                }
                if (!batch_has_array_meta && !op.doc->meta.empty() &&
                    !meta_multivalue_.load(std::memory_order_acquire) &&
                    meta::meta_has_string_array(op.doc->meta)) {
                    batch_has_array_meta = true;
                }
                if (vec_norms.empty()) {
                    vec_norms.resize(ops.size());
                    vec_outs.resize(ops.size());
                }
                auto v = prepare_vector(op.doc->vector, vec_norms[i]);
                if (!v) return std::unexpected(v.error());
                vec_outs[i] = *v;
                break;
            }
            default:
                return std::unexpected(err(CaskError::kInvalidOption,
                                           "unknown batch op type"));
        }
    }

    // ①b 成员 value 预编码（span_bytes 需要精确的编码后长度；arena 一次
    //     分配，(off,len) 索引）。kPutDoc 编码同 put_doc。
    thread_local std::vector<std::byte> arena;
    arena.clear();
    struct EncodedVal {
        std::size_t off;
        std::size_t len;
    };
    std::vector<EncodedVal> vals;
    vals.reserve(ops.size());
    std::uint64_t span_bytes = 0;
    for (std::size_t i = 0; i < ops.size(); ++i) {
        const auto& op = ops[i];
        if (op.type == BatchOp::Type::kRemove) {
            // 只有每 key 的最终 remove 需要 v2 shadow；中间 remove 只是
            // 崩溃重放里的历史行，最终态裁决不消费它的 file_id。
            std::span<const std::byte> tomb_value;
            std::array<std::uint8_t, 4> shadow{};
            if (final_ops.at(op.key) == i && opts_.tombstone_version == 2) {
                const auto prior =
                    authority_->state().probe_for_write(bytes_to_view(op.key));
                if (prior.status == oki::OkiState::LocateStatus::kUnavailable) {
                    return std::unexpected(err(
                        CaskError::kIndexCorrupt,
                        "oki unavailable while probing atomic batch remove"));
                }
                if (prior.status == oki::OkiState::LocateStatus::kHit &&
                    !prior.tomb && prior.has_loc && prior.loc.file_id != 0) {
                    const auto file_id = prior.loc.file_id;
                    for (unsigned shift = 0; shift < 4; ++shift) {
                        shadow[shift] = static_cast<std::uint8_t>(
                            (file_id >> (shift * 8)) & 0xFF);
                    }
                    tomb_value = std::span<const std::byte>(
                        reinterpret_cast<const std::byte*>(shadow.data()),
                        shadow.size());
                }
            }
            if (tomb_value.empty()) {
                vals.push_back({0, 0});
                span_bytes += format::kHeaderSize + op.key.size();
                continue;
            }
            const std::size_t off = arena.size();
            arena.insert(arena.end(), tomb_value.begin(), tomb_value.end());
            vals.push_back({off, tomb_value.size()});
            span_bytes += format::kHeaderSize + op.key.size() +
                          tomb_value.size();
            continue;
        } else {
            const std::size_t off = arena.size();
            codec::DocValueParts parts;
            if (op.type == BatchOp::Type::kPut) {
                parts.text = op.value;
            } else {
                const DocInput& doc = *op.doc;
                parts.text = doc.text;
                parts.expiry_at = doc.expiry_at;
                if (!doc.meta.empty()) parts.meta = doc.meta;
                if (!vec_outs[i].empty()) {
                    parts.vector = vec_outs[i];
                    parts.vec_quantized = meta_config_.vector_quantized;
                }
                for (const auto& [name, val] : doc.fields) {
                    parts.fields.push_back({field_schema_.intern(name), val});
                }
            }
            codec::encode_doc_value(arena, parts);
            vals.push_back({off, arena.size() - off});
        }
        span_bytes += format::kHeaderSize + op.key.size() + vals.back().len;
    }
    if (tstamp == 0) tstamp = now_sec_default();

    // ② meta 懒升 v6——必须先于任何批字节进入写缓冲（write_buffered 满
    //    1MiB 会自动 pwrite，字节可能早于 flush 落盘）。原子重写（tmp+
    //    rename+fsync 目录），中途崩溃 meta 要么旧要么新；v6 无批字节合法。
    //    S62：批内含字符串数组 meta ⇒ 直接升到 v7（纪元单调，7 蕴含 6）。
    const std::uint8_t want_epoch = batch_has_array_meta ? 7 : 6;
    if (meta_config_.version < want_epoch) {
        meta::MetaConfig mc = meta_config_;
        mc.version = want_epoch;
        if (auto wr = meta::write_meta(dirname_, mc); !wr) {
            return std::unexpected(err(CaskError::kIo,
                "meta v" + std::to_string(want_epoch) + " upgrade failed: " +
                wr.error().message));
        }
        meta_config_ = mc;
    }
    if (meta_config_.version >= 7) meta_multivalue_.store(true, std::memory_order_release);

    // ③ roll：批头 + 整批进同一 active 文件（巨批软上限，同 put_batch）。
    thread_local std::vector<std::byte> header_val;
    header_val.clear();
    codec::encode_batch_header_value(
        header_val, {.count = static_cast<std::uint32_t>(ops.size()),
                     .span_bytes = span_bytes});
    const std::size_t about =
        format::kHeaderSize + header_val.size() +
        static_cast<std::size_t>(span_bytes);
    if (auto r = roll_active_if_needed(about); !r) return std::unexpected(r.error());
    if (active_data_ && active_file_id_ < authority_->biggest_file_id()) {
        if (auto r = roll_active(); !r) return std::unexpected(r.error());
    }
    const std::uint32_t batch_file =
        active_file_id_.load(std::memory_order_relaxed);

    // S13-F2 批量版守卫（同 put_batch）：未被真任务覆盖的 ord 补 Skip——
    // 含批头 ord（永不进 keydir/索引，恒 Skip）。
    struct BatchOrdGuard {
        Cask* cask;
        std::vector<std::uint64_t> ords;
        std::vector<char> done;
        ~BatchOrdGuard() {
            for (std::size_t i = 0; i < ords.size(); ++i) {
                if (!done[i]) {
                    cask->complete_index_ord(ords[i]);
                }
            }
        }
    } og{this, {}, {}};
    og.ords.reserve(ops.size() + 1);
    og.done.reserve(ops.size() + 1);

    // ④ 批头 + 成员 write_buffered。文件序 == ord 序（批头 ord 先分配）。
    const std::uint64_t header_ord = authority_->alloc_ord();
    og.ords.push_back(header_ord);
    og.done.push_back(0);
    {
        auto w = active_data_->write_buffered(format::RecordType::kBatchHeader,
                                              tstamp, header_ord, {}, header_val);
        if (!w) {
            return std::unexpected(io_fault(w.error().errnum,
                                            std::string(active_data_->path())));
        }
    }
    struct PendingWrite {
        std::uint64_t ord;
        std::uint64_t offset;
        std::uint32_t total_size;
    };
    std::vector<PendingWrite> pw;
    pw.reserve(ops.size());
    for (std::size_t i = 0; i < ops.size(); ++i) {
        const std::uint64_t ord = authority_->alloc_ord();
        og.ords.push_back(ord);
        og.done.push_back(0);
        const bool is_put = ops[i].type != BatchOp::Type::kRemove;
        // S69：删除成员也写 ①b 准备好的值（tombstone v2 的 4 字节 shadow，或空）——
        // 写出的字节必须与批头的 span_bytes 一致。此前删除一律写空值，带 shadow 的
        // 删除让批头多算 4 字节，恢复时整批被判为不完整（12.0.3 截断文件，12.1.0
        // 跳过、多于 64 处打不开）。与单条 remove 写出的 tombstone 同形。
        const std::span<const std::byte> val =
            vals[i].len == 0 ? std::span<const std::byte>{}
                             : std::span<const std::byte>(arena.data() + vals[i].off,
                                                          vals[i].len);
        auto w = active_data_->write_buffered(
            is_put ? format::RecordType::kDoc : format::RecordType::kTombstone,
            tstamp, ord, ops[i].key, val);
        if (!w) {
            return std::unexpected(io_fault(w.error().errnum,
                                            std::string(active_data_->path())));
        }
        pw.push_back({ord, w->offset, w->total_size});
    }

    // ⑤ 提交点：flush（批头+成员）。durability 策略同 put_batch。
    if (auto f = active_data_->flush_batch(); !f) {
        return std::unexpected(io_fault(f.error().errnum,
                                        std::string(active_data_->path())));
    }
    if (!opts_.o_sync && opts_.sync_every_n > 0) {
        if (auto s = active_data_->sync(); !s) {
            return std::unexpected(io_fault(s.error().errnum,
                                            std::string(active_data_->path())));
        }
        writes_since_sync_ = 0;
    }

    // ⑥ keydir apply + 索引提交（H1：锁外提交，同 put_batch）。
    struct PendingTask {
        std::size_t op;     // ops 下标
        std::size_t slot;   // og 槽位
        PersistedRecord rec;
        bool is_remove;
    };
    std::vector<PendingTask> tasks;
    tasks.reserve(ops.size());
    auto flush_tasks = [&]() {
        for (const auto& t : tasks) {
            if (t.is_remove) {
                submit_index_task(IndexTask::make(
                    IndexOp::Delete, bytes_to_view(ops[t.op].key), t.rec.ord,
                    {}, 0, 0, 0, tstamp, 0));
            } else if (ops[t.op].type == BatchOp::Type::kPutDoc) {
                submit_index_task(make_doc_add_task(
                    ops[t.op].key, *ops[t.op].doc, t.rec.ord, t.rec.file_id,
                    t.rec.offset, t.rec.total_size, tstamp, vec_outs[t.op],
                    vec_norms[t.op]));
            } else {
                submit_index_task(IndexTask::make(
                    IndexOp::Add, bytes_to_view(ops[t.op].key), t.rec.ord,
                    std::string_view(
                        reinterpret_cast<const char*>(ops[t.op].value.data()),
                        ops[t.op].value.size()),
                    t.rec.file_id, t.rec.offset, t.rec.total_size, tstamp, 0));
            }
            og.done[t.slot] = 1;
        }
        tasks.clear();
    };
    // S63：整批在权威索引里一次性发布。items 的 key 两两不同（final_ops
    // 已保证）；merge race 时被拒 put 成员先重写到新 active 文件（不应用），
    // 再带着新落点重试整批，因此这条路径上的读者可见性同样是整批的。
    std::vector<oki::IndexAuthority::BatchApply> items;
    std::vector<std::size_t> item_ops;
    items.reserve(apply_order.size());
    item_ops.reserve(apply_order.size());
    for (const std::size_t i : apply_order) {
        item_ops.push_back(i);
        auto& item = items.emplace_back();
        item.key = bytes_to_view(ops[i].key);
        item.remove = ops[i].type == BatchOp::Type::kRemove;
        item.file_id = batch_file;
        item.total_size = pw[i].total_size;
        item.offset = pw[i].offset;
        item.tstamp = tstamp;
        item.ord = pw[i].ord;
    }

    bool retried = false;
    std::vector<std::pair<std::size_t, std::uint64_t>> final_ord_override;
    std::vector<std::pair<std::size_t, std::size_t>> retry_slots;
    std::vector<std::size_t> rejected;
    for (int attempt = 0;; ++attempt) {
        auto pr = authority_->apply_batch(items, rejected);
        if (pr == oki::PutResult::kIndexUnavailable) {
            flush_tasks();
            return std::unexpected(err(
                CaskError::kIndexCorrupt,
                "oki unavailable while applying atomic batch"));
        }
        if (pr == oki::PutResult::kOk) break;
        if (attempt >= kMergeRaceRetries) {
            flush_tasks();
            return std::unexpected(err(
                CaskError::kAlreadyExists,
                "atomic batch members rejected by concurrent merge"));
        }

        // merge race：先换文件，再把被拒 put 成员重写为「区间之外的独立
        // 完整记录」（正确，既有契约）。这里只落盘、不应用；等全部重写完
        // 成后更新落点并整批重试。重写的 ord 在成功登记进 og 之前都由
        // pending_retry_ords 兜底补 Skip，避免索引重排缓冲出现空号。
        if (auto r = roll_active(); !r) {
            flush_tasks();
            return std::unexpected(r.error());
        }
        // 重写全部 put 成员而不只是被拒的：换文件本身就领了新号，留在旧文件里的
        // 成员下一次必然被拒——只重写被拒的会让两半轮流被拒，重试多少次都不成功。
        std::vector<std::uint64_t> pending_retry_ords;
        for (std::size_t idx = 0; idx < items.size(); ++idx) {
            auto& item = items[idx];
            const std::size_t i = item_ops[idx];
            if (item.remove) continue;
            const std::span<const std::byte> val(
                arena.data() + vals[i].off, vals[i].len);
            std::vector<std::byte> record;
            codec::encode_data_record(record, format::RecordType::kDoc,
                                      tstamp, /*ord 占位*/ 0, ops[i].key,
                                      val);
            const std::uint64_t ord2 = authority_->alloc_ord();
            pending_retry_ords.push_back(ord2);
            codec::patch_data_record_ord(record, ord2);
            auto w = active_data_->write_encoded(record);
            if (!w) {
                for (const auto& pending : pending_retry_ords) {
                    complete_index_ord(pending);
                }
                flush_tasks();
                return std::unexpected(io_fault(
                    w.error().errnum, std::string(active_data_->path())));
            }
            pending_retry_ords.pop_back();
            og.ords.push_back(ord2);
            og.done.push_back(0);
            retry_slots.emplace_back(i, og.ords.size() - 1);
            item.file_id = active_file_id_.load(std::memory_order_relaxed);
            item.offset = w->offset;
            item.total_size = w->total_size;
            item.ord = ord2;
            final_ord_override.emplace_back(i, ord2);
        }
        retried = true;
    }

    for (std::size_t j = 0; j < items.size(); ++j) {
        const auto& item = items[j];
        const std::size_t i = item_ops[j];
        std::size_t slot = i + 1;  // og 槽位（0 是批头）
        for (const auto& [op, rewritten_slot] : retry_slots) {
            if (op == i) slot = rewritten_slot;
        }
        const PersistedRecord rec{item.ord, item.offset, item.total_size,
                                  item.file_id};
        tasks.push_back(
            {i, slot, rec, /*is_remove*/ item.remove});
    }
    // S46：outcome.ords——每个写成员落盘记录的 LSN；merge race 单条重写的
    // 成员以重写记录为准（那才是该 key 的当前版本）。
    if (outcome) {
        outcome->ords.assign(in_ops.size(), 0);
        for (std::size_t j = 0; j < ops.size(); ++j) {
            outcome->ords[has_check ? write_idx[j] : j] = pw[j].ord;
        }
        for (const auto& [j, o] : final_ord_override) {
            outcome->ords[has_check ? write_idx[j] : j] = o;
        }
    }
    // 最终应用按 key 排序后，成员完成序不再等于 ord 序。索引 reducer 仍按
    // 全局 ord 门消费；这里把真任务先排回 ord 序，非最终成员继续由
    // BatchOrdGuard 补 Skip。
    std::sort(tasks.begin(), tasks.end(),
              [&](const PendingTask& a, const PendingTask& b) {
                  return a.rec.ord < b.rec.ord;
              });
    std::expected<void, CaskFault> gc;
    if (retried) {
        ++writes_since_sync_;
        gc = maybe_group_commit(/*force*/ true);
    }
    wlk.unlock();
    flush_tasks();
    maybe_submit_auto_checkpoint();  // S14-1（锁外）
    maybe_flush_oki_unlocked();  // S36-4/5：memdelta 阈值（锁外站点包装）
    if (!gc) {
        if (outcome) outcome->ords.clear();
        return std::unexpected(gc.error());
    }
    return {};
}

// 软删除 = 写一条墓碑 record。
//
// 墓碑 encoding (v2 backward compat):
//   v0: empty value (RecordType::kTombstone carries the meaning)
//   v2: 4-byte little-endian shadow file_id (tells merger "I exist because of
//       an entry in file_id N; if that entry is gone, I'm meaningless").
//       If key not in authority or file_id==0, fall back to v0.
//       (P：盘格式统一小端。)
std::expected<void, CaskFault>
Cask::remove(std::span<const std::byte> key, std::uint64_t tstamp) {
    WriteOpGate gate(this);  // H1：close() 等锁外索引提交完成后才拆资源
    std::unique_lock<std::mutex> wlk(write_mu_);  // S11-W1：写路径互斥
    if (is_closed()) return std::unexpected(err(CaskError::kClosed, "cask is closed"));  // S11-W3
    if (!opts_.read_write) return std::unexpected(err(CaskError::kReadOnly));
    if (tstamp == 0) tstamp = now_sec_default();

    // S43-5：tombstone shadow file_id 只能来自 OKI 权威行。旧 Level A
    // 先做一次受控重建；不可用即显式失败，不再借旧哈希补齐元数据。
    if (!ensure_oki_for_write()) {
        return std::unexpected(err(
            CaskError::kIndexCorrupt,
            "oki unavailable for remove: controlled rebuild failed"));
    }

    std::span<const std::byte> tomb_value;
    std::uint8_t shadow_le[4] = {0};
    if (opts_.tombstone_version == 2) {
        // 组合视图 miss/tombstone 都保持 v0 墓碑；只有权威活行携带旧
        // file_id 时才写 v2 shadow。
        const auto prior = authority_->state().probe_for_write(bytes_to_view(key));
        if (prior.status == oki::OkiState::LocateStatus::kUnavailable) {
            return std::unexpected(err(
                CaskError::kIndexCorrupt,
                "oki unavailable for remove: probe failed"));
        }
        if (prior.status == oki::OkiState::LocateStatus::kHit &&
            !prior.tomb && prior.has_loc && prior.loc.file_id != 0) {
            const auto file_id = prior.loc.file_id;
            shadow_le[0] = static_cast<std::uint8_t>( file_id        & 0xFF);
            shadow_le[1] = static_cast<std::uint8_t>((file_id >>  8) & 0xFF);
            shadow_le[2] = static_cast<std::uint8_t>((file_id >> 16) & 0xFF);
            shadow_le[3] = static_cast<std::uint8_t>((file_id >> 24) & 0xFF);
            tomb_value = std::span<const std::byte>(
                reinterpret_cast<const std::byte*>(shadow_le),
                sizeof(shadow_le));
        }
    }
    if (tomb_value.empty()) {
        tomb_value = std::span<const std::byte>{};
    }

    const std::size_t about =
        format::kHeaderSize + key.size() + tomb_value.size();
    if (auto r = roll_active_if_needed(about); !r) return std::unexpected(r.error());

    const std::uint64_t ord = authority_->alloc_ord();
    OrdSkipGuard og(this, ord);  // S13-F2: 失败路径补 Skip 防 reorder stall
    auto w = active_data_->write(format::RecordType::kTombstone, tstamp,
                                  ord, key, tomb_value);
    if (!w) return std::unexpected(io_fault(w.error().errnum));
    // S33：墓碑记 ord（运行期 put 走 newest_put=true 不受复活门影响；
    // 记下 ord 使崩溃前的内存态与恢复重建态一致）。
    authority_->apply_remove(bytes_to_view(key), ord, active_file_id_,
                             w->offset + w->total_size);
    og.disarm();  // S13-F2: ord 由下面的 Delete 任务覆盖
    // H1：Delete 提交移出临界区（同 put）。S15-3：原「非池同步直调
    // on_delete」分支删除——open 强制 registry 非空（本文件 open() 首行
    // 校验），search_ 存在 ⇒ index_pool_ 恒已装配，该分支不可达。
    const bool pooled = index_pool_ != nullptr;
    auto gc = maybe_group_commit();
    wlk.unlock();
    if (pooled) {
        submit_index_task(IndexTask::make(
            IndexOp::Delete, bytes_to_view(key), ord, {}, 0, 0, 0, tstamp, 0));
    }
    maybe_submit_auto_checkpoint();  // S14-1（锁外）
    maybe_flush_oki_unlocked();  // S36-4/5：memdelta 阈值（锁外站点包装）
    if (!gc) return std::unexpected(gc.error());
    return {};
}

// S62：bitcask.meta 懒升 v7（契约见 cask.hpp）。同 v6 先例：原子重写（tmp + rename +
// fsync 目录），中途崩溃 meta 要么旧要么新；v7 下没有数组记录也合法。
std::expected<void, CaskFault> Cask::ensure_multivalue_epoch() {
    std::lock_guard<std::mutex> wlk(write_mu_);
    if (meta_config_.version < 7) {
        meta::MetaConfig mc = meta_config_;
        mc.version = 7;
        if (auto wr = meta::write_meta(dirname_, mc); !wr) {
            return std::unexpected(err(CaskError::kIo,
                "meta v7 upgrade failed: " + wr.error().message));
        }
        meta_config_ = mc;
    }
    meta_multivalue_.store(true, std::memory_order_release);
    return {};
}

// S61：文档部分更新。契约见 cask.hpp。读当前版本 → 套 patch → 条件写回（期望 LSN
// 不变），冲突重读重试。条件判定与 get 同一条读路径（S46），故「读到的那一版」与
// 「写回时仍是那一版」用的是同一把尺。
std::expected<std::uint64_t, CaskFault>
Cask::update_doc(std::span<const std::byte> key, const DocPatch& patch,
                 std::uint64_t tstamp) {
    if (is_closed()) return std::unexpected(err(CaskError::kClosed, "cask is closed"));
    if (!opts_.read_write || opts_.merge_only) {
        return std::unexpected(err(CaskError::kReadOnly));
    }
    // 补丁自洽性（不碰盘）：名字非空、无重复、set 与 remove 不相交。
    {
        std::vector<std::string_view> names;
        for (const auto& [n, _] : patch.set_fields) {
            if (n.empty()) {
                return std::unexpected(err(CaskError::kInvalidOption,
                    "update_doc: field name must not be empty (text is not patchable)"));
            }
            names.push_back(n);
        }
        std::sort(names.begin(), names.end());
        if (std::adjacent_find(names.begin(), names.end()) != names.end()) {
            return std::unexpected(err(CaskError::kInvalidOption,
                "update_doc: duplicate field in set_fields"));
        }
        for (const auto& r : patch.remove_fields) {
            if (std::binary_search(names.begin(), names.end(), std::string_view(r))) {
                return std::unexpected(err(CaskError::kInvalidOption,
                    "update_doc: field both set and removed: " + r));
            }
        }
        std::vector<std::string_view> mkeys;
        for (const auto& e : patch.set_meta) mkeys.push_back(e.key);
        std::sort(mkeys.begin(), mkeys.end());
        if (std::adjacent_find(mkeys.begin(), mkeys.end()) != mkeys.end()) {
            return std::unexpected(err(CaskError::kInvalidOption,
                "update_doc: duplicate key in set_meta"));
        }
        for (const auto& r : patch.remove_meta) {
            if (std::binary_search(mkeys.begin(), mkeys.end(), std::string_view(r))) {
                return std::unexpected(err(CaskError::kInvalidOption,
                    "update_doc: meta key both set and removed: " + r));
            }
        }
    }
    constexpr int kMaxAttempts = 16;
    for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
        auto cur = get_doc_view(key);
        if (!cur) return std::unexpected(cur.error());  // kNotFound / 读错误原样

        // fields：保持原顺序，删 / 换就地，新的追加。
        DocInput doc;
        doc.text = cur->value;
        doc.vector = cur->vector;
        doc.expiry_at = cur->expiry_at;
        auto in = [](const auto& v, std::string_view n) {
            return std::find(v.begin(), v.end(), n) != v.end();
        };
        for (const auto& f : cur->fields) {
            if (in(patch.remove_fields, f.name)) continue;
            auto it = std::find_if(patch.set_fields.begin(), patch.set_fields.end(),
                                   [&](const auto& s) { return s.first == f.name; });
            doc.fields.emplace_back(f.name, it != patch.set_fields.end() ? it->second : f.value);
        }
        for (const auto& [n, v] : patch.set_fields) {
            const bool existed = std::any_of(cur->fields.begin(), cur->fields.end(),
                                             [&](const auto& f) { return f.name == n; });
            if (!existed) doc.fields.emplace_back(n, v);
        }

        // meta：解码 → 合并 → 按 key 重排编码（格式不变式）。
        std::vector<meta::MetaEntry> entries;
        if (!cur->meta.empty()) {
            auto dec = meta::decode_meta(cur->meta);
            if (!dec) {
                return std::unexpected(err(CaskError::kIo,
                    "update_doc: stored meta undecodable: " + dec.error()));
            }
            entries = std::move(*dec);
        }
        std::erase_if(entries, [&](const meta::MetaEntry& e) {
            return in(patch.remove_meta, e.key);
        });
        for (const auto& s : patch.set_meta) {
            auto it = std::find_if(entries.begin(), entries.end(),
                                   [&](const meta::MetaEntry& e) { return e.key == s.key; });
            if (it != entries.end()) it->value = s.value;
            else entries.push_back(s);
        }
        std::sort(entries.begin(), entries.end(),
                  [](const meta::MetaEntry& a, const meta::MetaEntry& b) { return a.key < b.key; });
        std::vector<std::byte> meta_blob;
        if (!entries.empty()) meta::encode_meta(meta_blob, entries);
        doc.meta = meta_blob;

        BatchOp op;
        op.type = BatchOp::Type::kPutDoc;
        op.key = key;
        op.doc = &doc;
        op.expect = BatchOp::Expect::kOrdEquals;
        op.expect_ord = cur->ord;
        BatchOutcome outcome;
        auto r = put_batch_atomic(std::span<const BatchOp>(&op, 1), tstamp, &outcome);
        if (r) return outcome.ords.empty() ? std::uint64_t{0} : outcome.ords.front();
        if (r.error().kind != CaskError::kConditionFailed) return std::unexpected(r.error());
        // 读与写之间被并发写改过 ⇒ 重读重试。
    }
    return std::unexpected(err(CaskError::kConditionFailed,
        "update_doc: document kept changing under concurrent writes; retry"));
}

// put_doc：写入结构化文档（text + 选填 meta）。用于索引模式。
// 逻辑跟 put 类似，但 DocValue 编码包含 text 和 meta 两段。
std::expected<void, CaskFault>
Cask::put_doc(std::span<const std::byte> key, const DocInput& doc,
              std::uint64_t tstamp) {
    WriteOpGate gate(this);  // H1：close() 等锁外索引提交完成后才拆资源
    // S29-7 铺垫：校验/tstamp/向量归一化/字段 intern/DocValue 编码/record
    // 预编码全部**锁外**完成——prepare_vector 读 const 配置、intern 自带
    // shared_mutex、编码是纯函数，均不依赖 write_mu_。ord 锁内分配（文件序
    // == ord 序不变量），record 占位 ord 编码、锁内 patch（同 put）。
    if (is_closed()) return std::unexpected(err(CaskError::kClosed, "cask is closed"));
    if (!opts_.read_write || opts_.merge_only) {
        return std::unexpected(err(CaskError::kReadOnly));
    }
    if (!ensure_oki_for_write()) {
        return std::unexpected(err(
            CaskError::kIndexCorrupt,
            "oki unavailable for put_doc: controlled rebuild failed"));
    }
    if (key.size() > format::kMaxKeySize) {
        return std::unexpected(err(CaskError::kKeyTooLarge));
    }
    if (doc.text.size() > format::kMaxValueSize) {
        return std::unexpected(err(CaskError::kValueTooLarge));
    }

    if (tstamp == 0) tstamp = now_sec_default();

    // #1：把 DocInput 的多字段名 intern 成 id，填进 DocValueParts.fields。
    // 字段名只在 field.schema 存一份，DocValue 里存小整数 id（varint）。
    auto fill_parts = [&doc, this](codec::DocValueParts& p) {
        for (auto& [name, val] : doc.fields) {
            p.fields.push_back({field_schema_.intern(name), val});
        }
    };
    // V3.1:向量校验 + cosine 写入归一化(存储即归一化值,merge/恢复
    // 不再重算;hnsw-design §1)。归一化缓冲在双编码点(roll 重试)间复用。
    std::vector<float> vec_norm;
    auto vec_result = prepare_vector(doc.vector, vec_norm);
    if (!vec_result) return std::unexpected(vec_result.error());
    auto vec_out = *vec_result;

    std::vector<std::byte> encoded;
    encoded.reserve(doc.text.size() + doc.meta.size() +
                    vec_out.size() * sizeof(float) + 16);
    codec::DocValueParts parts;
    parts.text = doc.text;
    parts.expiry_at = doc.expiry_at;  // S13-D5
    if (!doc.meta.empty()) {
        parts.meta = doc.meta;
    }
    if (!vec_out.empty()) {
        parts.vector = vec_out;
        parts.vec_quantized = meta_config_.vector_quantized;  // P3b：落盘 int8
    }
    fill_parts(parts);
    codec::encode_doc_value(encoded, parts);
    // record 预编码（占位 ord；锁内 write_and_keydir 补真实 ord + CRC）。
    // 附带修正：roll 的 about 从「header+key+text+meta 估算」（低估——漏
    // vector/fields 段）变为 record 精确长度。
    thread_local std::vector<std::byte> record_buf;
    record_buf.clear();
    codec::encode_data_record(record_buf, format::RecordType::kDoc, tstamp,
                              /*ord 占位*/ 0, key, encoded);

    // S62：含字符串数组 meta ⇒ 记录进写缓冲之前把目录懒升 v7（旧二进制从此干净拒开，
    // 而不是读到未知类型标记后静默把后续 key 当「不存在」）。
    if (!doc.meta.empty() && !meta_multivalue_.load(std::memory_order_acquire) &&
        meta::meta_has_string_array(doc.meta)) {
        if (auto r = ensure_multivalue_epoch(); !r) return std::unexpected(r.error());
    }

    // S29-7:组提交(同 put——leader 侧统一处理,见 process_gc_batch_locked)。
    GcRequest req;
    req.key = key;
    req.record = record_buf;
    req.tstamp = tstamp;
    auto persisted = submit_group_commit(req);
    if (!persisted) return std::unexpected(persisted.error());

    // H1(不变):任务构造(fields 打包、vec 移交、meta 拷贝)与提交在锁外。
    const PersistedRecord rec = *persisted;
    submit_index_task(make_doc_add_task(key, doc, rec.ord, rec.file_id,
                                        rec.offset, rec.total_size, tstamp,
                                        vec_out, vec_norm));
    maybe_submit_auto_checkpoint();  // S14-1（锁外）
    maybe_flush_oki_unlocked();  // S36-4/5：memdelta 阈值（锁外站点包装）
    if (req.post_err) return std::unexpected(*req.post_err);  // 旧组提交语义
    return {};
}

std::expected<void, CaskFault> Cask::sync() {
    std::lock_guard<std::mutex> wlk(write_mu_);  // S11-W1：写路径互斥
    if (is_closed()) return std::unexpected(err(CaskError::kClosed, "cask is closed"));  // S11-W3
    if (active_data_) {
        if (auto r = active_data_->sync(); !r) {
            return std::unexpected(io_fault(r.error().errnum));
        }
        writes_since_sync_ = 0;  // P4:全量 fsync 后组提交计数清零
    }
    return {};
}

// ---- status / fold / merge 包装 --------------------------------------------
// merge 这里是同步阻塞的——上层（NIF 注册了 ERL_NIF_DIRTY_JOB_IO_BOUND）
// 把它放到 dirty 调度器，所以不会卡住 BEAM 主调度。merge 完成后：
//   1. 从 fstats 里把已合并的 file_id 删掉（trim_fstats）
//   2. 从 read_files_ 缓存淘汰对应句柄（防止 fd 泄漏）
//   3. unlink 旧 data 文件（节省磁盘）

// S13-D6：不停机备份（契约见 cask.hpp）。
std::expected<void, CaskFault> Cask::backup(std::string_view dst_dir) {
    std::lock_guard<std::mutex> wlk(write_mu_);  // 备份期间挡住写者
    if (is_closed()) return std::unexpected(err(CaskError::kClosed, "cask is closed"));

    namespace fs = std::filesystem;
    std::error_code ec;
    // 窄路径 = UTF-8（库级约定）。`fs::path(dst_dir)` 在 Windows 上按系统 ACP
    // 解码：中文目录要么被解成另一个目录（备份写错地方）、要么构造直接抛
    // std::system_error。下面的 base 同理。
    const fs::path dst_dir_path = bitcask::detail::from_utf8(dst_dir);
    fs::create_directories(dst_dir_path, ec);
    if (ec) return std::unexpected(err(CaskError::kIo,
        "backup: cannot create dst dir: " + bitcask::detail::to_utf8(dst_dir_path)));

    // 关闭 active writer：data 封口持久后成为 sealed（不可变），
    // 可安全 hardlink。read_write 且有 active 时才需要；下一次 put 经
    // ensure_active_writer 自动重建（write_lock_ 保留不释放——与
    // close_write_file 不同，备份不让出写权）。
    if (active_data_) {
        if (auto r = maybe_group_commit(/*force*/ true); !r) {
            return std::unexpected(r.error());
        }
        {
            std::unique_lock lk(read_cache_mu_);
            active_data_.reset();
        }
        active_file_id_ = 0;
    }
    // S43-9：备份的 KV 恢复面必须与 data 点一致。封口 data 后落一次 OKI
    // 提交集；flush 失败时仍可备份 data（缺失 manifest 只是首开重建），
    // 但不得把旧 keydir 快照伪装成权威。
    if (opts_.read_write) write_authority_snapshot();

    // hardlink（同设备零拷贝、天然一致）→ 跨设备回退字节拷贝。
    auto link_or_copy = [&](const fs::path& src_file_path) -> bool {
        if (!fs::exists(src_file_path, ec)) return true;  // 可选文件缺失 = 跳过
        const fs::path dst_file_path = dst_dir_path / src_file_path.filename();
        std::error_code ec2;
        fs::remove(dst_file_path, ec2);  // 幂等：目标已存在则覆盖
        fs::create_hard_link(src_file_path, dst_file_path, ec2);
        if (!ec2) return true;
        ec2.clear();
        fs::copy_file(src_file_path, dst_file_path,
                      fs::copy_options::overwrite_existing, ec2);
        return !ec2;
    };

    auto entries = fileops::scan_dir(dirname_);
    if (!entries) {
        return std::unexpected(io_fault(entries.error().errnum, dirname_));
    }
    for (const auto& e : *entries) {
        // scan_dir 产出的是 UTF-8 窄串：进 fs:: 前必须显式转 path。
        if (!link_or_copy(bitcask::detail::from_utf8(e.data_path))) {
            return std::unexpected(err(CaskError::kIo,
                "backup: copy failed: " + e.data_path));
        }
    }
    // 元数据必备；索引/checkpoint 可选（缺失只是备份目录首次 open 慢一次）。
    const fs::path base_dir = bitcask::detail::from_utf8(dirname_);
    if (!link_or_copy(base_dir / "bitcask.meta")) {
        return std::unexpected(err(CaskError::kIo, "backup: meta copy failed"));
    }
    (void)link_or_copy(base_dir / "field.schema");
    (void)link_or_copy(base_dir / oki::kManifestName);
    for (const auto& entry : fs::directory_iterator(base_dir, ec)) {
        if (ec) break;
        const auto name = bitcask::detail::to_utf8(entry.path().filename());
        if (!name.starts_with("kv.oki.seg-")) continue;
        if (!link_or_copy(entry.path())) {
            return std::unexpected(err(CaskError::kIo,
                "backup: copy failed: " + name));
        }
    }
    (void)link_or_copy(base_dir / kSearchCkptName);
    // S14-8：向量 payload 一并带上（此前漏 .vec——缺失仅降级为 fold 重建，
    // 但备份目录首次 open 会付全量重建代价）。delta 链文件不带：备份点的
    // base+快照自洽，链属运行期窗口。
    (void)link_or_copy(base_dir / "search.vec");
    (void)link_or_copy(base_dir / "search.qc8");
    return {};
}

StatusInfo Cask::status() {
    StatusInfo s;
    if (is_closed()) return s;  // S11-W3：已关闭返回零值快照（不解引用 authority_）
    auto info = authority_->info();
    s.key_count = info.key_count;
    s.key_bytes = info.key_bytes;
    s.epoch     = 0;
    auto files = authority_->fstats();
    s.files.reserve(files.size());
    for (const auto& f : files) {
        s.files.push_back(merge::summarize(dirname_, f));
    }
    s.index_errors = index_errors_.load(std::memory_order_relaxed);
    s.index_stale_dropped = dispatcher_.stale_dropped();
    // S13-D8：观测扩展（全部经线程安全访问器：HNSW 原子计数、cache 自带锁、
    // read_files_ shared_lock；不含需遍历 concurrent map 的指标，见 hpp 注）。
    if (text_) {
        s.hnsw_nodes = vec_plugin_->size();
        s.search_cache_entries = text_->cache_entries();
    }
    s.read_handles = read_handle_count();
    // OKI memdelta 体量（反馈 2026-09-18：让「range 为什么慢」可观测——
    // 未 flush 行数即下次 range 视图构建的最坏成本上界）。OKI 不可用时为 0。
    s.oki_delta_rows = authority_->state().delta_rows();
    s.oki_delta_bytes = authority_->state().delta_bytes();
    {
        const auto& oki = authority_->state();
        const auto cs = oki.compaction_stats();
        s.oki_runs = oki.run_count();
        s.oki_flushed_rows = cs.flushed_rows;
        s.oki_compactions = cs.compactions;
        s.oki_full_compactions = cs.full_compactions;
        s.oki_young_compactions = cs.young_compactions;
        s.oki_compaction_rows = cs.rows_written;
        s.oki_compaction_tomb_rows = cs.tomb_rows_written;
        s.oki_compaction_aborts = cs.aborted;
        s.oki_compaction_ns = cs.compaction_ns;
        s.oki_backpressure_waits = cs.backpressure_waits;
        s.oki_backpressure_ns = cs.backpressure_ns;
    }
    return s;
}

bool Cask::is_empty_estimate() {
    if (is_closed()) return true;  // S11-W3
    return authority_->info().key_count == 0;
}

bool Cask::is_frozen() {
    if (is_closed()) return false;  // S11-W3
    (void)authority_;
    return false;
}

// 包装 merge::decide。关键工作是「排除不该被合的 active file」：
//   - 普通 writer 模式：排除自己的 active_file_id_（不能合自己正在写的）
//   - merge_only 模式：排除 open 时从 write.lock 抠出来的「live writer 当
//     前 active id」；为了应对「writer 在我们 snapshot 之后 roll 过去」，
//     防御性地排除所有 file_id >= snapshot 的文件。代价是少并几个文件，
//     下一轮 merge 自然处理。
Cask::NeedsMerge Cask::needs_merge(std::uint64_t now_sec) {
    if (is_closed()) return {};  // S11-W3：needs=false
    // S57（下游反馈 2026-11-19 needs-merge-blind-to-dead-bytes）：候选统计
    // 用**实时**账本（与 status() 同源）。实时账本 = 打开时采信的 v4 清单 +
    // 之后每次写 / 删 / 合并的增量；此前优先取 v4 清单（上一个提交点的冻结
    // 快照，S43-7 当时实时源还是待删的 KeyDir），提交点之后产生的死字节看
    // 不见——长驻写者重开前永远不合并、status 与 needs_merge 结论相反。
    // 选文件只决定「值不值得并」，merge 的活性裁决走 OKI ReadView，与此无关。
    // 实时账本为空（尚未建立——如跨进程的 merge_only 旁车，打开时不折叠数据）
    // 才退回清单。
    auto oki_fstats = authority_->fstats();
    if (oki_fstats.empty()) oki_fstats = authority_->state().manifest_fstats();
    const std::uint32_t exclude_id =
        opts_.merge_only
            ? merger_writer_active_id_
            : active_file_id_.load(std::memory_order_relaxed);
    std::vector<merge::FileStatus> summary;
    summary.reserve(oki_fstats.size());
    const auto push_fstats = [&](const auto& f) {
        if (opts_.merge_only) {
            if (exclude_id != 0 && f.file_id >= exclude_id) return;
        } else {
            if (f.file_id == active_file_id_) return;
        }
        summary.push_back(merge::summarize(dirname_, f));
    };
    for (const auto& f : oki_fstats) push_fstats(f);
    // V4:计算索引删除率(全局信号,用于触发 merge)。
    // dead_doc_rate = (total_ords - live_docs) * 100 / total_ords
    // total_ords==0 时跳过(无任何写入,谈不上删除率)。
    int dead_doc_rate = 0;
    if (text_) {
        auto idx_info = docmap_->info();
        if (idx_info.total_ords > 0) {
            dead_doc_rate = static_cast<int>(
                (idx_info.total_ords - idx_info.live_docs) * 100
                / idx_info.total_ords);
        }
    }
    auto d = merge::decide(summary, opts_.policy, now_sec, dead_doc_rate);
    NeedsMerge n;
    n.needs = d.needs_merge;
    for (const auto& f : d.files)         n.files.push_back(f.filename);
    for (const auto& f : d.expired_files) n.expired_files.push_back(f.filename);
    return n;
}

// S45-4：独占执行 fn（维护线程，按库暂停应用）并有界等待其完成。返回
// 0=超时 / 1=fn 报成功 / 2=fn 报失败。fn 自己返回 bool；超时后 fn 仍可能
// 稍后执行——状态全在共享块里，不引用调用方栈。
int Cask::run_exclusive_and_wait(std::function<bool()> fn,
                                 std::chrono::milliseconds timeout) {
    struct State {
        std::mutex mu;
        std::condition_variable cv;
        int val = 0;
    };
    auto st = std::make_shared<State>();
    index_pool_->run_exclusive(index_lane_, [st, fn = std::move(fn)] {
        int r = 2;
        try {
            r = fn() ? 1 : 2;
        } catch (...) {
        }
        {
            std::lock_guard<std::mutex> lk(st->mu);
            st->val = r;
        }
        st->cv.notify_all();
    });
    std::unique_lock<std::mutex> lk(st->mu);
    st->cv.wait_for(lk, timeout, [&] { return st->val != 0; });
    return st->val;
}

// 手动 checkpoint（s13-review §P1 后续②）。语义与并发契约见 cask.hpp 声明。
// S45-4：① 有界等本调用之前分配的 LSN 全部应用（LSN 前缀读屏障，持续写入
// 下不饿死）；② 维护线程独占执行成对保存——执行期间本库暂停应用，覆盖水位
// = 暂停时刻的 LSN 连续完成前缀（≥ ① 的目标）。
std::expected<void, CaskFault> Cask::checkpoint() {
    WriteOpGate gate(this);  // H1：close() 等本调用（含独占保存等待）完成
    if (is_closed()) return std::unexpected(err(CaskError::kClosed, "cask is closed"));
    drain_retired_files();  // B4：周期落点排水（上一代退休文件删除）
    if (!opts_.read_write || opts_.merge_only) {
        return std::unexpected(err(CaskError::kReadOnly,
                                     "checkpoint: read-only cask"));
    }
    std::lock_guard<std::mutex> lk(ckpt_mu_);
    return checkpoint_locked({});
}

// S88：checkpoint 主体（原 checkpoint() 持 ckpt_mu_ 之后的部分原样提出）。in_exclusive 在成对
// 保存的同一独占闭包里先跑——compact 的段回收借此拿到与 flush 同一静止点（本库应用暂停）。
std::expected<void, CaskFault> Cask::checkpoint_locked(
    const std::function<void()>& in_exclusive) {
    if (!text_) {
        // 纯 KV 库：keydir 快照即全部（调用线程直写；并发调用由 ckpt_mu_ 串行）。
        write_authority_snapshot();
        return {};
    }
    const std::string search_ckpt = dirname_ + "/" + kSearchCkptName;
    if (index_pool_ && index_lane_ && !index_pool_->is_stopped()) {
        constexpr auto kCkptWait = std::chrono::seconds(30);
        // ① 覆盖到调用时刻：之前分配的 LSN 全部应用（有界）。
        if (!index_pool_->wait_lsn(index_lane_, authority_->peek_next_ord(),
                                   kCkptWait)) {
            return std::unexpected(err(CaskError::kIo,
                "checkpoint: timed out waiting for index to catch up"));
        }
        auto wms0 = collect_snapshot_watermarks();
        const int r = run_exclusive_and_wait(
            [this, search_ckpt, wms = std::move(wms0), in_exclusive] {
                if (in_exclusive) in_exclusive();
                const std::uint64_t wm = index_coverage();  // 暂停时刻前缀
                if (!save_search_ckpt_paired(search_ckpt, wm, wms, {})) {
                    return false;
                }
                last_ckpt_ord_.store(wm, std::memory_order_relaxed);
                return true;
            },
            kCkptWait);
        if (r == 0) {
            return std::unexpected(err(CaskError::kIo,
                "checkpoint: timed out waiting for exclusive save"));
        }
        if (r != 1) {
            return std::unexpected(err(CaskError::kIo,
                "checkpoint: search checkpoint save failed"));
        }
        return {};
    }
    // 池已停 / 无索引池（理论不可达）：此刻无并发应用，调用线程直跑。
    if (in_exclusive) in_exclusive();
    auto wms0 = collect_snapshot_watermarks();
    const std::uint64_t wm = index_coverage();
    if (!save_search_ckpt_paired(search_ckpt, wm, wms0, {})) {
        return std::unexpected(err(CaskError::kIo,
            "checkpoint: search checkpoint save failed (synchronous path)"));
    }
    // P5-MEM-2: 同步路径同样推进水位（防冗余自动 ckpt）。
    last_ckpt_ord_.store(wm, std::memory_order_relaxed);
    return {};
}

namespace {
// S88：库目录体量（compact 回报）。data = 顶层 `*.bitcask.data`；total = 递归全部普通文件。
struct DirBytes {
    std::uint64_t data_files = 0;
    std::uint64_t data_bytes = 0;
    std::uint64_t total_bytes = 0;
};
DirBytes measure_dir(const std::string& dirname) {
    DirBytes d;
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto root = bitcask::detail::from_utf8(dirname);
    for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end;
         it.increment(ec)) {
        std::error_code fec;
        if (!it->is_regular_file(fec) || fec) continue;
        const auto sz = it->file_size(fec);
        if (fec) continue;  // 并发删除：跳过
        d.total_bytes += sz;
        if (it.depth() == 0 &&
            fileops::parse_data_tstamp(bitcask::detail::to_utf8(it->path()))) {
            ++d.data_files;
            d.data_bytes += sz;
        }
    }
    return d;
}

// S88：向量引擎组件文件的名字前缀（库目录顶层）。HNSW：vec.ckpt[.prev|.dN] + vec.vec / vec.qc8；
// IVF：ivf.ckpt… + ivf.biv；DiskANN：diskann.ckpt… + diskann.bda（见各插件 comp_path / 侧车扩展名）。
const char* vector_file_prefix(meta::VectorEngine e) {
    switch (e) {
        case meta::VectorEngine::kIvfRq:   return "ivf.";
        case meta::VectorEngine::kDiskann: return "diskann.";
        case meta::VectorEngine::kHnsw:    break;
    }
    return "vec.";
}

std::uint64_t measure_vector_files(const std::string& dirname, meta::VectorEngine e) {
    namespace fs = std::filesystem;
    const std::string prefix = vector_file_prefix(e);
    std::uint64_t total = 0;
    std::error_code ec;
    for (fs::directory_iterator it(bitcask::detail::from_utf8(dirname), ec), end;
         !ec && it != end; it.increment(ec)) {
        std::error_code fec;
        if (!it->is_regular_file(fec) || fec) continue;
        if (!bitcask::detail::to_utf8(it->path().filename()).starts_with(prefix)) continue;
        const auto sz = it->file_size(fec);
        if (!fec) total += sz;  // 并发删除（.prev 轮转 / 链坍缩）：跳过
    }
    return total;
}

// S88：按引擎分发到具体类型的非虚 node_stats（VectorEnginePlugin 不加虚函数；工厂同一分发）。
vec::VectorNodeStats vector_node_stats(meta::VectorEngine e,
                                       const vec::VectorEnginePlugin& p) {
    switch (e) {
        case meta::VectorEngine::kIvfRq:
            return static_cast<const vec::IvfPlugin&>(p).node_stats();
        case meta::VectorEngine::kDiskann:
            return static_cast<const vec::DiskannPlugin&>(p).node_stats();
        case meta::VectorEngine::kHnsw:
            break;
    }
    return static_cast<const vec::VectorPlugin&>(p).node_stats();
}

// S88：compact 的向量回收结果（独占闭包可能在超时之后才跑——写进共享块，不引用 compact 栈帧）。
struct VectorReclaimResult {
    bool          rebuilt = false;
    std::uint64_t dropped = 0;
};
}  // namespace

std::expected<VectorStats, CaskFault> Cask::vector_stats() {
    if (is_closed()) return std::unexpected(err(CaskError::kClosed, "cask is closed"));
    if (!text_ || !vec_plugin_) {
        return std::unexpected(err(CaskError::kNoIndex,
                                   "vector_stats: cask has no search index"));
    }
    if (!vec_plugin_->enabled()) {
        return std::unexpected(err(CaskError::kInvalidOption,
                                   "vector_stats: collection has no vector config"));
    }
    VectorStats st;
    st.engine = meta_config_.vector_engine;
    st.dim = vec_plugin_->dim();
    const auto ns = vector_node_stats(st.engine, *vec_plugin_);
    st.total_nodes = ns.total_nodes;
    st.live_nodes = ns.live_nodes;
    st.bytes = measure_vector_files(dirname_, st.engine);
    return st;
}

std::expected<std::vector<text::SegmentStat>, CaskFault> Cask::segment_stats() {
    if (is_closed()) return std::unexpected(err(CaskError::kClosed, "cask is closed"));
    if (!text_) {
        return std::unexpected(err(CaskError::kNoIndex,
                                   "segment_stats: cask has no search index"));
    }
    return text_->segment_stats();
}

// S88：一次调用的压缩（语义 / 并发契约见 cask.hpp 声明）。
std::expected<CompactReport, CaskFault> Cask::compact(const CompactOptions& co) {
    WriteOpGate gate(this);  // close() 等本调用完成（同 checkpoint）
    if (is_closed()) return std::unexpected(err(CaskError::kClosed, "cask is closed"));
    if (!opts_.read_write && !opts_.merge_only) {  // merge_only 旁车可 merge（read_write 可能为假）
        return std::unexpected(err(CaskError::kReadOnly, "compact: read-only cask"));
    }
    if (!(co.segment_dead_ratio >= 0.0 && co.segment_dead_ratio <= 1.0)) {  // 含 NaN
        return std::unexpected(err(CaskError::kInvalidOption,
            "compact: segment_dead_ratio must be within [0, 1]"));
    }
    if (!(co.vector_dead_ratio >= 0.0 && co.vector_dead_ratio <= 1.0)) {  // 含 NaN
        return std::unexpected(err(CaskError::kInvalidOption,
            "compact: vector_dead_ratio must be within [0, 1]"));
    }
    if (co.files != CompactOptions::FileSelection::kPolicy &&
        co.files != CompactOptions::FileSelection::kAll) {
        return std::unexpected(err(CaskError::kInvalidOption,
            "compact: unknown file selection"));
    }
    const bool own_search = text_ && !opts_.merge_only;
    // S88 向量回收：检索库带向量、非旁车（旁车不碰向量，与段回收一致）。
    const bool own_vectors = own_search && vec_plugin_ && vec_plugin_->enabled();
    const meta::VectorEngine vengine = meta_config_.vector_engine;

    CompactReport rep;
    const auto sum_vectors = [&](std::uint64_t& nodes, std::uint64_t& live,
                                 std::uint64_t& bytes) {
        if (!own_vectors) return;
        const auto ns = vector_node_stats(vengine, *vec_plugin_);
        nodes = ns.total_nodes;
        live = ns.live_nodes;
        bytes = measure_vector_files(dirname_, vengine);
    };
    const auto sum_segments = [&](std::uint64_t& n, std::uint64_t& bytes) {
        n = 0;
        bytes = 0;
        if (!own_search) return;
        for (const auto& st : text_->segment_stats()) {
            ++n;
            bytes += st.bytes;
        }
    };
    {
        const auto d = measure_dir(dirname_);
        rep.data_files_before = d.data_files;
        rep.data_bytes_before = d.data_bytes;
        rep.total_bytes_before = d.total_bytes;
        sum_segments(rep.segments_before, rep.segment_bytes_before);
        sum_vectors(rep.vector_nodes_before, rep.vector_live_before, rep.vector_bytes_before);
    }

    // ① 封口 active：同 close_write_file 的落盘与换下，但**不放写锁**（compact 之后别的进程不该
    // 趁机拿到写者身份）。下次写入 ensure_active_writer 见 active_data_ 空、锁仍在 ⇒ 直接建新文件。
    if (co.seal_active && !opts_.merge_only) {
        std::lock_guard<std::mutex> wlk(write_mu_);
        if (is_closed()) return std::unexpected(err(CaskError::kClosed, "cask is closed"));
        if (active_data_ && active_data_->size() > 0) {
            if (auto r = maybe_group_commit(/*force*/ true); !r) {
                return std::unexpected(r.error());
            }
            if (!opts_.o_sync) {
                if (auto sr = active_data_->sync(); !sr) {
                    return std::unexpected(io_fault(sr.error().errnum,
                                                    std::string(active_data_->path())));
                }
            }
            {
                std::unique_lock lk(read_cache_mu_);
                active_data_.reset();  // 在途读者持 shared_ptr，旧对象由引用计数续命
            }
            active_file_id_ = 0;
            rep.active_sealed = true;
        }
    }

    // ② 选文件 + merge。
    std::vector<std::string> files;
    if (co.files == CompactOptions::FileSelection::kAll) {
        // 目录先扫、active 后读：扫到的文件要么是读到的 active（排除），要么已封口。
        // 等着删的退休文件不算（先取名单再扫：其间被删掉的不会出现在扫描结果里）。
        std::vector<std::pair<std::uint32_t, std::string>> on_disk;
        if (!opts_.merge_only) {
            std::vector<std::string> retired;
            {
                std::lock_guard<std::mutex> rl(retired_mu_);
                retired = retired_files_;
            }
            if (auto entries = fileops::scan_dir(dirname_)) {
                for (const auto& e : *entries) {
                    const auto fid = static_cast<std::uint32_t>(e.tstamp);
                    if (std::none_of(retired.begin(), retired.end(), [&](const auto& p) {
                            return fileops::parse_data_tstamp(p) == e.tstamp;
                        })) {
                        on_disk.emplace_back(fid, e.data_path);
                    }
                }
            }
        }
        // 与 needs_merge 同源、同一排除规则（active / merge_only 旁车排除 live writer 的文件）。
        auto fst = authority_->fstats();
        if (fst.empty()) fst = authority_->state().manifest_fstats();
        const std::uint32_t exclude_id =
            opts_.merge_only ? merger_writer_active_id_
                             : active_file_id_.load(std::memory_order_relaxed);
        for (const auto& f : fst) {
            if (opts_.merge_only) {
                if (exclude_id != 0 && f.file_id >= exclude_id) continue;
            } else if (exclude_id != 0 && f.file_id == exclude_id) {
                continue;
            }
            files.push_back(merge::summarize(dirname_, f).filename);
        }
        // 账本只登记写过文档的文件：空文件（合并领号迫使写者换文件时留下）和只有
        // 墓碑的文件不在其中，此前谁也不会选中它们，每次压缩都可能多留一个，一直
        // 积累；有它们在，合并还得一直保留墓碑。「全部」按目录补齐。
        if (!opts_.merge_only) {
            for (const auto& [fid, path] : on_disk) {
                if (exclude_id != 0 && fid == exclude_id) continue;
                if (std::none_of(fst.begin(), fst.end(),
                                 [&](const auto& f) { return f.file_id == fid; })) {
                    files.push_back(path);
                }
            }
        }
    } else {
        auto n = needs_merge();
        if (n.needs) files = std::move(n.files);
    }
    bool merged = false;
    if (!files.empty()) {
        rep.files_merged = files.size();
        // merge 收尾的向量重建（on_merge_commit）清掉的就是此刻的死节点——merge 前取一次快照记账。
        vec::VectorNodeStats pre_merge{};
        if (own_vectors) pre_merge = vector_node_stats(vengine, *vec_plugin_);
        auto mr = merge(files);
        if (!mr) return std::unexpected(mr.error());
        rep.merge = std::move(*mr);
        merged = true;
        if (own_vectors) {
            // 检索库的 merge 把向量插件登记为参与者，提交即投递重建（run_serialized，FIFO 先于下方
            // 独占闭包）——这里不再按阈值重复重建。
            rep.vector_rebuild = CompactReport::VectorRebuild::kMerge;
            rep.vector_nodes_dropped = pre_merge.total_nodes - pre_merge.live_nodes;
        }
    }

    // ③ 段回收 + checkpoint（merge_only 旁车不写 checkpoint，见 S58）。
    if (!opts_.merge_only) {
        if (is_closed()) return std::unexpected(err(CaskError::kClosed, "cask is closed"));
        std::lock_guard<std::mutex> lk(ckpt_mu_);
        auto seg = std::make_shared<text::SegmentReclaimStats>();
        auto vrc = std::make_shared<VectorReclaimResult>();
        const bool do_segments = own_search && co.reclaim_segments;
        const bool do_vectors = own_vectors && co.reclaim_vectors && !merged;
        std::function<void()> reclaim;
        if (do_segments || do_vectors) {
            // 独占闭包可能在超时之后才跑——结果写进共享块，不引用本栈帧。
            // 向量重建与 merge 收尾的重建同一安全点：维护线程独占（本库暂停应用 ⇒ 无并发 insert，
            // 单写者成立），查询经图 / 段快照并发；随后同一闭包的成对保存里，插件自身 rebase 标志
            // （rebuild 置位）让向量组件走 base——HNSW 写新图，IVF / DiskANN 只收活条目重建封口段。
            reclaim = [this, seg, vrc, do_segments, do_vectors, vengine,
                       sthr = co.segment_dead_ratio, vthr = co.vector_dead_ratio] {
                if (do_segments) *seg = text_->reclaim_segments(sthr);
                if (do_vectors) {
                    const auto ns = vector_node_stats(vengine, *vec_plugin_);
                    const std::uint64_t dead = ns.total_nodes - ns.live_nodes;
                    if (dead > 0 &&
                        static_cast<double>(dead) >=
                            vthr * static_cast<double>(ns.total_nodes)) {
                        vec_plugin_->rebuild();
                        vrc->rebuilt = true;
                        vrc->dropped = dead;
                    }
                }
            };
        }
        auto cr = checkpoint_locked(reclaim);
        if (!cr) return std::unexpected(cr.error());
        rep.segments_reclaimed = seg->segments_reclaimed;
        rep.segments_written = seg->segments_written;
        rep.segment_docs_dropped = seg->docs_dropped;
        if (vrc->rebuilt) {
            rep.vector_rebuild = CompactReport::VectorRebuild::kRatio;
            rep.vector_nodes_dropped = vrc->dropped;
        }
    }

    // ④ 退休 data 文件当场删除。与 checkpoint() 入口的排水同一处境：merge 已把定位全部搬走并
    // 提交，持旧定位的在途 get 经 S13-F5 重查重试，迭代器 pin 了 fd。
    {
        std::size_t queued = 0;
        {
            std::lock_guard<std::mutex> rl(retired_mu_);
            queued = retired_files_.size();
        }
        drain_retired_files();
        std::size_t left = 0;
        {
            std::lock_guard<std::mutex> rl(retired_mu_);
            left = retired_files_.size();
        }
        rep.files_removed = queued > left ? queued - left : 0;
    }

    {
        const auto d = measure_dir(dirname_);
        rep.data_files_after = d.data_files;
        rep.data_bytes_after = d.data_bytes;
        rep.total_bytes_after = d.total_bytes;
        sum_segments(rep.segments_after, rep.segment_bytes_after);
        sum_vectors(rep.vector_nodes_after, rep.vector_live_after, rep.vector_bytes_after);
    }
    return rep;
}

// S14-1：自动 checkpoint 的提交点。写路径释放 write_mu_ 后调用（WriteOpGate
// 持有中 → index_pool_/index_lane_ 读安全，close 等待本调用返回）。消费
// roll_active 置下的 pending 标记；ord 增量达阈值且无在途 RunFn 才真正提交。
// fire-and-forget：不等待完成，序列化在 reducer 线程进行（与手动 checkpoint
// 的 RunFn 天然串行），失败仅 log_warn——自动路径是 best-effort 加速，
// 正确性恒由 data fold 兜底。
// S14-7：成对保存统一入口（语义见 cask.hpp 声明）。所有 search 模式的
// ckpt 保存点（手动/自动 RunFn、①、close、merge）都经此，写序不变量
// （search 覆盖 ≥ keydir 水位）集中在一处维护。
bool Cask::save_search_ckpt_paired(
    const std::string& path, std::uint64_t wm,
    const std::optional<std::vector<
        std::pair<std::uint32_t, std::uint64_t>>>& wms,
    const std::vector<std::byte>& authority_delta) {
    // S17-3 P3 commit 路径：dir = dirname_。所有 ckpt 写都改走
    // save_checkpoint_paired 走 per-component + manifest 协议。
    (void)path;
    return save_checkpoint_paired(dirname_, wm, wms, authority_delta);
}

// S17-3 P3 commit 路径。先 per-component base（或 delta），再写
// index.manifest 作为 commit point，最后 base 路径下写 keydir 快照。
// delta 路径不写 keydir 快照（元数据已内联进 delta 文件的 kKeydirDelta
// 段）。
//
// 「是 base 还是 delta」由 Cask 决定：每组件的 chain 状态有效
//（chain_watermark == base_watermark 起始世代 && chain_seq < max）且
// !rebase_needed → 走 delta；否则全量 base（docmap 侧经 docmap_chain_
// 镜像、插件侧经各自 chain_state()）。混合：base 走全量，delta
// 走单文件——但本版每组件一致性优先，要么全 base 要么全 delta。
bool Cask::save_checkpoint_paired(
    const std::string& dir, std::uint64_t wm,
    const std::optional<std::vector<
        std::pair<std::uint32_t, std::uint64_t>>>& wms,
    const std::vector<std::byte>& authority_delta) {
    if (!text_) return true;  // 纯 KV 库无 search ckpt
    // S18-6：base/delta 决策下沉——宿主只决策 docmap（自己的组件）+ 全局
    // 收链提示（close/静止全量），插件在 flush() 内自决（自身 rebase 标志 +
    // 链长上限）。旧「全体 base or 全体 delta」放宽为 per-component（S17
    // manifest per-component 语义本就支持；rebase 解耦红利：rebuild_hnsw
    // 只 rebase vec 链，bm25/docmap 链不动）。
    // S19-2：脏掩码直接组装（原 shim dirty_mask()）。
    std::array<bool, bitcask::kComponentCount> dirty_mask{};
    dirty_mask[0] = docmap_->dirty();
    dirty_mask[1] = text_->dirty();
    dirty_mask[2] = vec_plugin_->dirty();
    bool any_dirty = false;
    for (bool d : dirty_mask) {
        if (d) { any_dirty = true; break; }
    }
    std::uint32_t max_delta_chain = 0;
    if (opts_.search_config.has_value()) {
        max_delta_chain = opts_.search_config->max_delta_chain;
    }
    const bool docmap_cap = max_delta_chain > 0 &&
                            docmap_chain_.chain_seq >= max_delta_chain;
    // 宿主全局判据（≈ 旧 can_delta）：无脏（静止收尾全量）或全局 rebase
    // （close/compact/rebuild/legacy）→ 全量 base；docmap 链达上限 → docmap
    // 走 base（插件自查各自上限）。
    const bool global_base = !any_dirty ||
        ckpt_rebase_needed_.load(std::memory_order_relaxed);

    bitcask::Manifest new_manifest = current_manifest_;
    bool docmap_base_taken = false;
    if (global_base || docmap_cap) {
        // docmap base（S18-2 宿主直驱）。
        if (index::save_docmap_base(*docmap_, dir, wm)) {
            docmap_chain_ = bitcask::ManifestEntry{wm, 0, wm};
            new_manifest.entries[0] = docmap_chain_;
            docmap_base_taken = true;
        }
    } else if (dirty_mask[0]) {
        const std::uint32_t seq = docmap_chain_.chain_seq + 1;
        if (index::save_docmap_delta(
                *docmap_, dir, wm, docmap_chain_.base_watermark,
                docmap_chain_.chain_watermark, seq,
                std::span<const std::byte>(authority_delta.data(),
                                            authority_delta.size()))) {
            docmap_chain_.chain_seq = seq;
            docmap_chain_.chain_watermark = wm;
            new_manifest.entries[0] = docmap_chain_;
        }
    }
    // 插件 flush（S18-6）：force_rebase 传宿主全局判据；插件内部叠加自身
    // rebase/链上限。成功（覆盖水位推进到 wm）才更新 manifest 对应项。
    plugin::FlushRequest freq;
    freq.reason = plugin::FlushRequest::Reason::kManual;
    freq.force_rebase = global_base;
    freq.watermark = wm;
    for (auto* p : plugins_) {
        const auto comp = component_of_plugin(p->name());
        if (!comp) continue;
        auto fr = p->flush(freq);
        if (fr.status == plugin::PluginStatus::kOk && fr.covered_ord == wm) {
            // S20-3 B-B2：链回执随 FlushResult 多态回传，宿主不再下探具体
            // 插件类型读 chain_state()（第三组件零 else 分支即可接入）。
            new_manifest.entries[static_cast<std::size_t>(*comp)] =
                bitcask::ManifestEntry{fr.generation, fr.chain_seq, fr.chain_wm};
        }
    }
    // base 轮落成 → 清 legacy 全局 rebase（旧 save_components_base 尾部
    // 语义；插件自身标志由各自 flush 成功时清）。
    if (global_base) {
        ckpt_rebase_needed_.store(false, std::memory_order_relaxed);
    }
    const std::string mpath = std::string(dir) + "/" +
        std::string(bitcask::kManifestName);
    if (!bitcask::write_manifest(mpath, new_manifest)) {
        log_warn("save_checkpoint_paired: write_manifest failed "
                 "(existing manifest unchanged)");
        return false;
    }
    current_manifest_ = new_manifest;
    // keydir 快照与 docmap base 成对（delta 路径下 keydir 元数据已内联进
    // docmap delta 的 kKeydirDelta 段）。
    if (docmap_base_taken && wms) {
        write_authority_snapshot(*wms);
    }
    return true;
}

void Cask::maybe_submit_auto_checkpoint() {
    if (opts_.auto_checkpoint_min_docs == 0) return;          // 未启用
    if (!text_ || !index_pool_ || !index_lane_) return;     // 仅索引模式
    // S31.5(下游反馈跟进):ord 增量**本身**即锚点。原先还要求数据文件
    // roll 置 pending 标记——roll 按 KV 字节触发,与分词算力完全脱钩:
    // 大文档语料(zhwiki 单篇数百 KB)一个 roll 周期可积累数万篇 analyze
    // 工作量,崩溃后全部重放(且 S30 后段文件在预算/阈值封口时已在盘上,
    // 只差清单提交,重放纯属浪费)。改为每写评估 ord 增量(两次 relaxed
    // load,热路径零 RMW),恢复重放窗口恒 ≤ min_docs。
    const std::uint64_t now_ord = authority_->peek_next_ord();
    if (now_ord - last_ckpt_ord_.load(std::memory_order_relaxed) <
        opts_.auto_checkpoint_min_docs) {
        return;
    }
    // 在途窗口先 relaxed 预检再 exchange——防「达阈值后每写一次 RMW」
    // 打在共享 cacheline(S29-6/7 教训:热路径共享 RMW 即弹跳)。
    if (auto_ckpt_inflight_.load(std::memory_order_relaxed)) return;
    if (auto_ckpt_inflight_.exchange(true, std::memory_order_acq_rel)) {
        return;  // 已有在途 RunFn,完成后由后续写触发重试
    }
    // S45-4：维护线程独占执行（不占 LSN）。fire-and-forget；覆盖水位取暂停
    // 时刻的 LSN 连续完成前缀。
    auto auto_wms = collect_snapshot_watermarks();
    index_pool_->run_exclusive(index_lane_, [this, wms = std::move(auto_wms)] {
        const std::uint64_t wm = index_coverage();
        try {
            if (save_search_ckpt_paired(dirname_ + "/" + kSearchCkptName,
                                        wm, wms, {})) {
                last_ckpt_ord_.store(wm, std::memory_order_relaxed);
            } else {
                log_warn("auto checkpoint: search ckpt save failed "
                         "(will retry at a later roll)");
            }
        } catch (...) {
            log_error("auto checkpoint: exception during save (swallowed; "
                      "recovery still covered by data fold)");
        }
        auto_ckpt_inflight_.store(false, std::memory_order_release);
    });
}

// 合并执行。files 为空时先 needs_merge 决定要并什么；非空就直接用
// caller 给的列表。
//
// === V4 Merge Pipeline Ordering Contract ===
// 必须严格按以下顺序执行。违反顺序会破坏快照一致性或丢失索引数据：
//
//  Phase 1 — Data compaction:
//    1. run_merge()  重写活 record 到新文件, CAS 更新 authority
//
//  Phase 2 — Index maintenance (search_ 存在时):
//    2. write_authority_snapshot()  捕获 ord 水位
//    3. flush IndexPool          排干待处理索引任务
//    4. compact()                P2:阈值压实死 posting(不重读、不重分词;
//                                定位由 run_merge 的 on_relocate 已更新)
//    5. save bm25 snapshot + index sidecar
//    6. rebuild_hnsw + flush     同步重建 HNSW 图(物理清死节点)
//    7. save hnsw snapshot       V4:持久化重建后图(下次 open 走快照路径)
//
//  Phase 3 — Cleanup:
//    8. erase read_files_ cache + unlink old data
//    9. trim_fstats
//   10. write_authority_snapshot()  最终状态快照
//
// 关键约束:
//  - Phase 2 的 flush(3)必须在 compact(4)之前,保证 Index 覆盖全部已分配 ord,
//    且 IndexPool worker 无在途任务(否则在途 task 持旧 ord 可能写错位置)
//  - Phase 2 的 bm25/sidecar/hnsw snap 落盘顺序必须与 close() 一致(A4)
//  - Phase 3 的 unlink 必须在 Phase 2 之后——否则 HNSW rebuild 读不到源数据
std::expected<merge::MergeStats, CaskFault>
Cask::merge(std::vector<std::string> files, std::uint64_t now_sec) {
    if (is_closed()) return std::unexpected(err(CaskError::kClosed, "cask is closed"));  // S11-W3
    if (!opts_.read_write && !opts_.merge_only) {
        // 只读句柄不拥有目录：合并收尾会用它的检索索引覆盖写者的 checkpoint。
        return std::unexpected(err(CaskError::kReadOnly, "merge: read-only cask"));
    }
    drain_retired_files();  // B4：上一代退休文件此刻删除（在途读者早已完成）
    if (files.empty()) {
        auto n = needs_merge(now_sec);
        if (!n.needs) {
            // 不需要 merge——返回空 stats。
            return merge::MergeStats{};
        }
        files = std::move(n.files);
    } else {
        // 6.4.0：显式文件表的两道闸（C API bitcask_merge_files 打开了这条路，
        // 宿主自己算碎片率、自己挑文件，从此拼错名字 / 挑中 active 文件都可能）：
        //   · 不是 data 文件的形状 → kInvalidOption。此前 MergeRunner 对
        //     parse 不出 tstamp 的路径是 `continue`（静默跳过）——打错字什么都不报。
        //   · 是当前 active 写文件 → kInvalidOption。并它 = 收尾时把 writer
        //     正在追加的文件 unlink 掉（POSIX 上此后写的全丢，Windows 上 unlink
        //     直接失败）；needs_merge 自动挑的从来排除它，显式表也得同一条纪律。
        //     merge_only 旁车没有自己的 active 文件，排除的是 open 时从
        //     write.lock 抠出来的 live writer id（与 needs_merge 同源）。
        const std::uint32_t exclude_id =
            opts_.merge_only ? merger_writer_active_id_
                             : active_file_id_.load(std::memory_order_relaxed);
        for (const auto& path : files) {
            const auto ts = fileops::parse_data_tstamp(path);
            if (!ts) {
                return std::unexpected(err(CaskError::kInvalidOption,
                    "merge: not a data file name: " + path));
            }
            if (exclude_id != 0 && static_cast<std::uint32_t>(*ts) == exclude_id) {
                return std::unexpected(err(CaskError::kInvalidOption,
                    "merge: " + path + " is the active write file "
                    "(close_write_file() first)"));
            }
        }
    }
    // S18-7：merge 参与插件 span——首位 DocmapRelocator（宿主 docmap 搬迁），
    // 其余按注册序。纯 KV 库空 span。生命周期：栈上，覆盖 run_merge 全程
    //（事件同步派发；插件收尾闭包经 run_serialized 已入 RunFn 队列，不引用
    // relocator）。
    //
    // S58：merge_only 旁车不带检索插件（同纯 KV）。旁车打开时不从数据折叠，
    // 手里的检索索引是空的——它不拥有索引，搬迁的检索侧归正交给写者（下次
    // 打开按 key+LSN 重放合并输出）。
    DocmapRelocator relocator(docmap_.get());
    std::vector<plugin::CaskPlugin*> merge_plugins;
    const bool own_search = text_ && !opts_.merge_only;
    if (own_search) {
        merge_plugins.reserve(plugins_.size() + 1);
        merge_plugins.push_back(&relocator);
        for (auto* p : plugins_) merge_plugins.push_back(p);
    }
    // S43-7：merge 的活性来源切换为 OKI ReadView。旧 Level A 目录在
    // 重开后可能仍是“hash 可用、OKI 未挂写挂钩”的迁移态；进入 merge
    // 前必须走与 put 相同的受控重建闸，绝不把不可判定视图当空集。
    if (!ensure_oki_for_write()) {
        return std::unexpected(err(
            oki_rebuild_failed_ ? CaskError::kIndexRebuildFailed
                                : CaskError::kIndexCorrupt,
            "oki unavailable before merge: controlled rebuild failed"));
    }
    auto r = merge::run_merge(files, dirname_, *authority_, opts_.o_sync,
                              merge_plugins,
                              now_sec ? now_sec : now_sec_default());
    if (!r) {
        return std::unexpected(io_fault(r.error().errnum, r.error().detail));
    }
    if (r->records_stale != 0) {
        // S43-7：foreground 隔离诊断。合并 pinned 的旧视图与并发写者
        // 竞争同一个 key 时不会丢数据，但失败 CAS 数是限速决策的核心
        // 信号；先以结构化日志记录，token bucket 由后续 gate 决定。
        log_warn("merge: " + std::to_string(r->records_stale) +
                 " relocation CAS request(s) lost to concurrent writes");
    }

    // S58（反馈 2026-11-20 merge-only-search-merge-hangs）：merge_only 旁车跳过
    // 检索侧收尾。此前这里 ① flush_index() 等 peek_next_ord()——旁车车道以
    // 打开时的 next_ord（未折叠数据，0）注册，合并开头的受控重建把 next_ord
    // 推到数据末尾，车道上又永远不会有任务 ⇒ 无界等待，调用线程挂死；
    // ② 即使不挂，也会用旁车的空索引成对保存 search.ckpt，覆盖写者的 ckpt
    // ⇒ 下次打开检索数据丢失（公开 checkpoint() / close 本就拒绝 merge_only 写 ckpt）。
    if (own_search) {
        // P3 顺序约定（S14-4 修订）:**捕获**较早水位（此刻文件大小），但
        // 文件**写入**延后到 search.ckpt 保存成功之后——写序反了的话，
        // 两写之间崩溃会留下「新快照+旧 ckpt」，fold 从超前水位起跳、
        // search 永久丢窗口。捕获早 + 写入晚，两个约束同时满足。
        const auto merge_snap_wms = collect_snapshot_watermarks();
        flush_index();  // S45-3：LSN 前缀读屏障

        // S18-7：倒排压实与 HNSW 重建已随 on_merge_commit 由各插件自主
        // 提交（run_serialized → 维护线程 FIFO，先于下方成对保存点执行——
        // 顺序涌现 = 旧「compact → rebuild → ckpt」硬编码序）。宿主只剩
        // docmap 侧收尾（chunk 回收）+ merge 恒 rebase + 成对保存点。

        // P14e:统一分段 search.ckpt 替代旧多文件保存。
        // best-effort:checkpoint 保存失败非致命——下次 open 回退到全量 fold 重建
        // 搜索索引（仅慢一次启动，数据不受影响），故显式忽略返回值而非让 merge 失败。
        // S45-4：序列化需要「无并发写」——经维护线程独占执行；覆盖水位取
        // 暂停时刻的 LSN 连续完成前缀。
        const std::string search_ckpt = dirname_ + "/" + kSearchCkptName;
        if (index_pool_ && index_lane_ && !index_pool_->is_stopped()) {
            // S45-4：维护线程独占执行（排在插件 on_merge_commit 投递的压实/
            // 重建之后——同队列 FIFO），并有界等待其完成再进入收尾阶段。
            const int mr = run_exclusive_and_wait(
                [this, search_ckpt, wms = merge_snap_wms] {
                    const std::uint64_t wm = index_coverage();
                    docmap_->compact_chunks();
                    force_ckpt_rebase();
                    if (!save_search_ckpt_paired(search_ckpt, wm, wms, {})) {
                        log_warn("search checkpoint save failed after merge "
                                 "(will rebuild on next open)");  // S13-D7
                        return false;
                    }
                    // P5-MEM-2: merge 后 rebase 全量 ckpt 已落盘 → 推进水位。
                    last_ckpt_ord_.store(wm, std::memory_order_relaxed);
                    return true;
                },
                std::chrono::seconds(30));
            if (mr == 0) {
                log_warn("merge: timed out waiting for post-merge index "
                         "maintenance (continuing)");
            }
        } else {
            docmap_->compact_chunks();
            force_ckpt_rebase();
            const std::uint64_t wm = index_coverage();
            if (!save_search_ckpt_paired(search_ckpt, wm, merge_snap_wms, {})) {
                log_warn("search checkpoint save failed after merge "
                         "(will rebuild on next open)");  // S13-D7
            } else {
                // P5-MEM-2: 同上（无索引池的同步 merge 收尾路径）。
                last_ckpt_ord_.store(wm, std::memory_order_relaxed);
            }
        }
        // 快照已由 paired 入口在 ckpt 成功后落盘（写序不变量集中维护）；
        // merge 末尾还有一次「最紧凑状态」快照兜底。
    }

    // After run_merge, every live record from `files` has been CAS-rewritten
    // into the new merge file, and stale records were already pointing
    // elsewhere. So nothing in the keydir references these inputs anymore —
    // safe to unlink the retired .data files and drop the fstats entries.
    //
    // S13-F1 纵深防御：run_merge 复查后仍有 keydir entry 指向的输入文件
    // （stuck，正常流程不可达）绝不能 unlink——否则这些 key 指向已删文件，
    // 重启后永久丢失。跳过其 unlink/erase/trim，留给下轮 merge 重试。
    //
    // B4（O10 退役）：临界区只做 erase + fstats 收集,不再有任何文件系统
    // 操作——unlink 改为退休队列延迟删除(见下),ENOENT 假失败窗口从源头
    // 消失。被 erase 的句柄若仍被在途读者持有,由 shared_ptr 引用计数续命
    // (UAF 修复不变)。
    //
    // Failures here are best-effort: the keydir is already consistent. A
    // residual file just wastes disk until the next process tries the same.
    if (r->relocations_stuck > 0) {  // S13-D7：防御路径触发即上报（不应发生）
        log_error("merge: " + std::to_string(r->relocations_stuck) +
                  " stuck relocation(s); input file(s) kept for retry");
    }
    // S36-5：Level B——**搬迁行先于输入 unlink 固化**（设计 §D1 顺序不变量
    // 的崩溃收口，S36-2 立的缺口）：memdelta 中的搬迁行若随崩溃丢失，run
    // 内旧 loc 指向已 unlink 的输入 = 组合视图悬空且 wm 无缺口不触发重建。
    // 固化后任何崩溃点都安全：行在 run（新 loc 可用）或输入仍在（旧 loc
    // 可读，内容相同）。flush 带持久水位（搬迁 loc 指向 merge 输出——
    // run_merge 已 fsync；水位过滤只持留并发用户写的 active 尾巴）。
    // flush 失败 → 跳过全部 unlink/trim（空间暂不回收，下轮 merge 重试）。
    if (authority_->state().point_query_enabled()) {
        const bool flushed = commit_oki_cut();
        if (!flushed) {
            log_error("merge: oki flush before unlink failed; "
                      "keeping input files for retry");
            write_authority_snapshot();
            return *r;
        }
    }
    // B4：输入文件**退休**而非当场 unlink（延迟删除队列）——文件留在原
    // 路径：持旧 keydir 快照的在途读者 lazy reopen 仍能成功（旧位置内容与
    // 新副本逐字节相同），O10 时代「erase+unlink 同临界区堵 ENOENT 窗口」
    // 的补丁账（连同 S13-F5 重试兜的那类假失败）从源头消失；临界区也不再
    // 做文件系统操作。真正删除在下一代落点（下次 merge 开始 / close /
    // checkpoint 入口）——届时上一代在途读者（单次 get 是 µs 级）早已完成。
    // 崩溃丢队列无害：退休文件就是普通 data 文件，恢复 fold 的 LWW/ord 门
    // 正确处理陈旧记录，后续 merge 会再次收编（自愈回收）。
    std::vector<std::uint32_t> trimmed_ids;
    std::vector<std::string> to_retire;
    trimmed_ids.reserve(files.size());
    to_retire.reserve(files.size());
    {
        std::scoped_lock lk(read_cache_mu_);
        for (const auto& path : files) {
            if (auto t = fileops::parse_data_tstamp(path)) {
                const auto fid = static_cast<std::uint32_t>(*t);
                if (std::binary_search(r->stuck_file_ids.begin(),
                                       r->stuck_file_ids.end(), fid)) {
                    continue;  // S13-F1: keydir 仍引用，保留文件与句柄
                }
                read_files_.erase(fid);
                trimmed_ids.push_back(fid);
            }
            to_retire.push_back(path);
        }
    }
    retire_files(std::move(to_retire));
    if (!trimmed_ids.empty()) {
        (void)authority_->trim_fstats(trimmed_ids);
    }
    write_authority_snapshot();  // A4:merge 后状态最紧凑,顺手落快照
    return *r;
}

}  // namespace bitcask
