// bitcask_torture — 压力 + 强杀测试程序（Windows / Linux / macOS 同一份源码）。
//
//   bitcask_torture <工作目录> [all|stress|crash] [--seconds N] [--rounds N] [--seed N]
//
//   stress：多线程写 / 删 / 批量 / 原子批，同时读、遍历、合并、压缩；停写后逐键核对，
//           再经「重开 → 全部压缩 → 再重开」各核对一遍。
//   crash ：子进程边写边压缩，随机时刻强制结束（Windows = TerminateProcess，
//           其他 = SIGKILL），另起进程重开逐键核对：已确认的写不得丢，已删的键不得复活。
//   all   ：两种都跑（缺省），各两组参数，依次执行。
//
// 只通过 C API 使用库。手工运行，不注册进 ctest。
// 退出码：0 = 全部通过；1 = 发现问题（现场保留在工作目录里）；2 = 用法 / 环境错误。
//
// 工作目录必须不存在、为空，或是本程序以前用过的（内有标记文件）；程序只删自己建的子目录。

#include "argv_utf8.hpp"  // 须在最前：它按需要的宏引入 windows.h

#include <bitcask_c.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <psapi.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace fs = std::filesystem;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

namespace {

// ---------------------------------------------------------------------------
// 小工具
// ---------------------------------------------------------------------------
std::mutex g_print_mu;

template <class... A>
void say(std::format_string<A...> f, A&&... a) {
    const std::string s = std::format(f, std::forward<A>(a)...) + "\n";
    const std::lock_guard lock(g_print_mu);
    std::fwrite(s.data(), 1, s.size(), stdout);
    std::fflush(stdout);
}

double now() {
    return std::chrono::duration<double>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
void sleep_us(u64 us) {
    std::this_thread::sleep_for(std::chrono::microseconds(us));
}

// 本程序内部路径一律 UTF-8 窄串（与库的约定一致）。
fs::path to_path(const std::string& utf8) {
    return fs::path(std::u8string(utf8.begin(), utf8.end()));
}
std::string to_utf8(const fs::path& p) {
    const auto s = p.u8string();
    return std::string(s.begin(), s.end());
}

u64 mix(u64 x) {
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}
struct Rng {
    u64 s;
    u64 next() { return mix(s += 0x9e3779b97f4a7c15ull); }
    u32 below(u32 n) { return static_cast<u32>(next() % n); }
};

bitcask_slice_t slice(const std::string& s) { return {s.data(), s.size()}; }
bitcask_slice_t slice(const u64& v) { return {&v, sizeof v}; }

// ---------------------------------------------------------------------------
// 自描述的值：头 + 由 (id, seq) 决定的内容，读出来任何字节错位都能发现。
// 某个 (id, seq) 是「写」还是「删」也由它们决定，核对时不需要额外记录。
// ---------------------------------------------------------------------------
constexpr u32 kMagic = 0x0B17CA5Cu;
struct ValueHeader {
    u32 magic;
    u32 id;
    u64 seq;
    u64 len;
};

u32 value_len(u32 id, u64 seq) {
    const u64 h = mix(id * 1000003ull + seq);
    const u64 r = h % 1000;
    const u64 v = h / 1000;
    if (r < 600) return static_cast<u32>(v % 200);
    if (r < 950) return static_cast<u32>(v % 4000);
    if (r < 998) return static_cast<u32>(v % 40000);
    return static_cast<u32>(v % 400000);
}

void make_value(std::string& out, u32 id, u64 seq) {
    const u32 n = value_len(id, seq);
    const ValueHeader h{kMagic, id, seq, n};
    out.resize(sizeof h + n);
    std::memcpy(out.data(), &h, sizeof h);
    const u64 base = mix((static_cast<u64>(id) << 32) ^ seq);
    for (u32 i = 0; i < n; i += 8) {
        const u64 w = base + i;
        std::memcpy(out.data() + sizeof h + i, &w, std::min<u32>(8, n - i));
    }
}

// 返回值里的 seq；0 = 内容不对。
u64 check_value(const bitcask_slice_t& v, u32 id) {
    ValueHeader h;
    if (v.size < sizeof h) return 0;
    std::memcpy(&h, v.data, sizeof h);
    if (h.magic != kMagic || h.id != id || h.len != value_len(id, h.seq) ||
        h.len + sizeof h != v.size) {
        return 0;
    }
    const char* p = static_cast<const char*>(v.data) + sizeof h;
    const u64 base = mix((static_cast<u64>(id) << 32) ^ h.seq);
    for (u32 i = 0; i < h.len; i += 8) {
        const u64 w = base + i;
        const auto n = static_cast<std::size_t>(std::min<u64>(8, h.len - i));
        if (std::memcmp(p + i, &w, n) != 0) return 0;
    }
    return h.seq;
}

bool is_delete(u32 id, u64 seq) {
    return seq == 0 || mix(seq * 7919 + id) % 10 == 0;
}
bool any_delete(u32 id, u64 lo, u64 hi) {
    for (u64 s = lo; s <= hi; ++s) {
        if (is_delete(id, s)) return true;
    }
    return false;
}
std::string key_of(u32 id) { return std::format("k{:08}", id); }
std::string group_key(u32 i) { return std::format("g{:04}", i); }

bitcask_options_t make_options(u64 max_file_size, u32 keydir_cache) {
    bitcask_options_t o;
    bitcask_options_init(&o);
    o.read_write = 1;
    o.max_file_size = max_file_size;
    o.keydir_cache_entries = keydir_cache;
    return o;
}

bitcask_error_t compact(bitcask_t* h, bool all_files,
                        bitcask_compact_report_t* report, bitcask_fault_t* f) {
    bitcask_compact_options_t co;
    bitcask_compact_options_init(&co);
    co.flags = all_files ? BITCASK_COMPACT_ALL_FILES : 0;
    return bitcask_compact(h, &co, report, f);
}

// 写一个版本（按 (id, seq) 决定写还是删）。
bitcask_error_t apply_one(bitcask_t* h, u32 id, u64 seq, std::string& buf,
                          bitcask_fault_t* f) {
    const std::string key = key_of(id);
    if (is_delete(id, seq)) {
        const auto e = bitcask_delete(h, slice(key), 0, f);
        return e == BITCASK_ERR_NOT_FOUND ? BITCASK_OK : e;
    }
    make_value(buf, id, seq);
    return bitcask_put(h, slice(key), slice(buf), 0, f);
}

bitcask_error_t put_group(bitcask_t* h, u32 n, const u64& seq,
                          bitcask_fault_t* f) {
    std::vector<std::string> keys;
    for (u32 i = 0; i < n; ++i) keys.push_back(group_key(i));
    std::vector<bitcask_txn_op_t> ops;
    for (const auto& k : keys) ops.push_back({0, slice(k), slice(seq)});
    return bitcask_put_batch_atomic(h, ops.data(), ops.size(), f);
}

// 数据目录里的 .data 文件数（出错返回 -1）。
long count_data_files(const std::string& dir) {
    std::error_code ec;
    long n = 0;
    for (fs::directory_iterator it(to_path(dir), ec), end; !ec && it != end;
         it.increment(ec)) {
        if (to_utf8(it->path().filename()).ends_with(".data")) ++n;
    }
    return ec ? -1 : n;
}

// ---------------------------------------------------------------------------
// 平台层：进程、共享内存、资源用量
// ---------------------------------------------------------------------------
#if defined(_WIN32)
std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    const int len = static_cast<int>(s.size());
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), len, nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.data(), len, w.data(), n);
    return w;
}

// 按 CommandLineToArgvW 的规则加引号（结尾的反斜杠要成倍写）。
std::wstring quote(const std::string& arg) {
    std::wstring out = L"\"";
    std::size_t slashes = 0;
    for (const wchar_t c : widen(arg)) {
        if (c == L'\\') {
            ++slashes;
            continue;
        }
        out.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        slashes = 0;
        out += c;
    }
    out.append(slashes * 2, L'\\');
    return out + L"\"";
}

class Process {
public:
    explicit Process(const std::vector<std::string>& args) {
        std::wstring exe(32768, L'\0');
        exe.resize(::GetModuleFileNameW(nullptr, exe.data(),
                                        static_cast<DWORD>(exe.size())));
        std::wstring cmd = L"\"" + exe + L"\"";
        for (const auto& a : args) cmd += L" " + quote(a);
        STARTUPINFOW si{};
        si.cb = sizeof si;
        PROCESS_INFORMATION pi{};
        if (::CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0,
                             nullptr, nullptr, &si, &pi)) {
            ::CloseHandle(pi.hThread);
            process_ = pi.hProcess;
        }
    }
    Process(const Process&) = delete;
    Process& operator=(const Process&) = delete;
    ~Process() {
        if (process_ != nullptr) {
            kill();
            wait();
            ::CloseHandle(process_);
        }
    }

    [[nodiscard]] bool started() const { return process_ != nullptr; }
    [[nodiscard]] bool running() {
        return ::WaitForSingleObject(process_, 0) == WAIT_TIMEOUT;
    }
    void kill() { ::TerminateProcess(process_, kKilled); }
    // 返回退出码；被 kill() 结束的返回 kKilled。
    u32 wait() {
        ::WaitForSingleObject(process_, INFINITE);
        DWORD code = 0;
        ::GetExitCodeProcess(process_, &code);
        return code;
    }
    static constexpr u32 kKilled = 0xDEAD0009u;

private:
    HANDLE process_ = nullptr;
};

// 不经析构 / DLL 卸载直接结束本进程。
[[noreturn]] void hard_exit(int code) {
    std::fflush(stdout);
    ::TerminateProcess(::GetCurrentProcess(), static_cast<UINT>(code));
    std::abort();
}

// 文件映射：进程被强制结束后，它写进去的内容仍对父进程可见。
class SharedMemory {
public:
    SharedMemory(const std::string& path, std::size_t size) {
        file_ = ::CreateFileW(to_path(path).c_str(), GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file_ == INVALID_HANDLE_VALUE) return;
        const u64 n = size;
        mapping_ = ::CreateFileMappingW(file_, nullptr, PAGE_READWRITE,
                                        static_cast<DWORD>(n >> 32),
                                        static_cast<DWORD>(n), nullptr);
        if (mapping_ != nullptr) {
            data_ = ::MapViewOfFile(mapping_, FILE_MAP_ALL_ACCESS, 0, 0, size);
        }
    }
    SharedMemory(const SharedMemory&) = delete;
    SharedMemory& operator=(const SharedMemory&) = delete;
    ~SharedMemory() {
        if (data_ != nullptr) ::UnmapViewOfFile(data_);
        if (mapping_ != nullptr) ::CloseHandle(mapping_);
        if (file_ != INVALID_HANDLE_VALUE) ::CloseHandle(file_);
    }
    [[nodiscard]] void* data() const { return data_; }

private:
    HANDLE file_ = INVALID_HANDLE_VALUE;
    HANDLE mapping_ = nullptr;
    void* data_ = nullptr;
};

std::string resource_usage() {
    DWORD handles = 0;
    ::GetProcessHandleCount(::GetCurrentProcess(), &handles);
    PROCESS_MEMORY_COUNTERS pmc{};
    pmc.cb = sizeof pmc;
    ::K32GetProcessMemoryInfo(::GetCurrentProcess(), &pmc, sizeof pmc);
    return std::format("句柄 {}，内存 {} MB", handles, pmc.WorkingSetSize >> 20);
}

void platform_init() {
    ::SetConsoleOutputCP(CP_UTF8);
    // 子进程崩溃时不弹对话框，否则父进程会一直等。
    ::SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX |
                   SEM_NOOPENFILEERRORBOX);
}
#else
std::string g_self;

class Process {
public:
    explicit Process(const std::vector<std::string>& args) {
        std::vector<char*> av{g_self.data()};
        std::vector<std::string> copy = args;
        for (auto& a : copy) av.push_back(a.data());
        av.push_back(nullptr);
        if (::posix_spawn(&pid_, g_self.c_str(), nullptr, nullptr, av.data(),
                          environ) != 0) {
            pid_ = -1;
        }
    }
    Process(const Process&) = delete;
    Process& operator=(const Process&) = delete;
    ~Process() {
        if (pid_ > 0) {
            kill();
            wait();
        }
    }
    [[nodiscard]] bool started() const { return pid_ > 0; }
    [[nodiscard]] bool running() {
        if (!done_ && ::waitpid(pid_, &status_, WNOHANG) == pid_) done_ = true;
        return !done_;
    }
    void kill() {
        if (!done_) ::kill(pid_, SIGKILL);
    }
    u32 wait() {
        if (!done_) ::waitpid(pid_, &status_, 0);
        done_ = true;
        if (WIFEXITED(status_)) return static_cast<u32>(WEXITSTATUS(status_));
        return WTERMSIG(status_) == SIGKILL
                   ? kKilled
                   : 1000u + static_cast<u32>(WTERMSIG(status_));
    }
    static constexpr u32 kKilled = 0xDEAD0009u;

private:
    pid_t pid_ = -1;
    int status_ = 0;
    bool done_ = false;
};

[[noreturn]] void hard_exit(int code) {
    std::fflush(stdout);
    ::_exit(code);
}

class SharedMemory {
public:
    SharedMemory(const std::string& path, std::size_t size) : size_(size) {
        const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
        if (fd < 0) return;
        if (::ftruncate(fd, static_cast<off_t>(size)) == 0) {
            void* p = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED,
                             fd, 0);
            if (p != MAP_FAILED) data_ = p;
        }
        ::close(fd);
    }
    SharedMemory(const SharedMemory&) = delete;
    SharedMemory& operator=(const SharedMemory&) = delete;
    ~SharedMemory() {
        if (data_ != nullptr) ::munmap(data_, size_);
    }
    [[nodiscard]] void* data() const { return data_; }

private:
    std::size_t size_;
    void* data_ = nullptr;
};

std::string resource_usage() {
    std::error_code ec;
    long n = 0;
    for (fs::directory_iterator it("/dev/fd", ec), end; !ec && it != end;
         it.increment(ec)) {
        ++n;
    }
    return std::format("fd {}", n);
}
void platform_init() {}
#endif

struct Config {
    const char* name;
    u64 max_file_size;
    u32 keydir_cache;
    int writers;
    bool only_compact;  // 维护线程只做压缩（把压缩频率拉满）
};

// ---------------------------------------------------------------------------
// stress
// ---------------------------------------------------------------------------
class Stress {
public:
    Stress(std::string dir, const Config& cfg, double seconds, u64 seed)
        : dir_(std::move(dir)), cfg_(cfg), seconds_(seconds), seed_(seed),
          cells_(std::make_unique<Cell[]>(kKeys)) {}

    bool run() {
        const auto opts = make_options(cfg_.max_file_size, cfg_.keydir_cache);
        if (!open(opts, "打开")) return false;
        const std::string before = resource_usage();
        const double t0 = now();
        std::vector<std::thread> ts;
        for (int w = 0; w < cfg_.writers; ++w) {
            ts.emplace_back([this, w] { writer(static_cast<u32>(w)); });
        }
        ts.emplace_back([this] { group_writer(); });
        for (u32 r = 0; r < 3; ++r) ts.emplace_back([this, r] { reader(r); });
        ts.emplace_back([this] { maintainer(); });
        ts.emplace_back([this] { scanner(); });
        while (now() - t0 < seconds_) sleep_us(50000);
        stop_ = true;
        for (auto& t : ts) t.join();
        const double elapsed = now() - t0;
        const std::string running = resource_usage();

        verify_all("停写后");
        bitcask_close(h_);
        double a = now();
        if (!open(opts, "重开")) return false;
        const double reopen = now() - a;
        verify_all("重开后");

        bitcask_compact_report_t rep;
        bitcask_compact_report_init(&rep);
        bitcask_fault_t f{};
        a = now();
        if (const auto e = compact(h_, true, &rep, &f)) error("全部压缩", e, f);
        const double compact_s = now() - a;
        verify_all("压缩后");
        bitcask_close(h_);
        // Windows 上删除被占用的文件会失败：库都关了，旧文件应当已清干净。
        const long left = count_data_files(dir_);
        if (left < 0 || static_cast<u64>(left) > rep.data_files_after + 1) {
            bad("压缩并关闭后剩 {} 个 .data 文件，报告说应剩 {}（旧文件没删掉）",
                left, rep.data_files_after);
        }
        if (!open(opts, "压缩后重开")) return false;
        verify_all("压缩后重开");
        bitcask_close(h_);

        for (const auto& [k, n] : error_kinds_) say("  出错统计 {} = {}", k, n);
        say("  写 {}（{:.0f}/s） 读 {} 维护 {} 遍历 {}，最慢一次写 {:.1f} ms",
            writes_.load(), static_cast<double>(writes_) / elapsed,
            reads_.load(), maint_.load(), scans_.load(),
            static_cast<double>(max_us_) / 1e3);
        say("  重开 {:.0f} ms，全部压缩 {:.0f} ms，文件 {}→{}，{:.1f}→{:.1f} MB",
            reopen * 1e3, compact_s * 1e3, rep.data_files_before,
            rep.data_files_after, static_cast<double>(rep.data_bytes_before) / 1e6,
            static_cast<double>(rep.data_bytes_after) / 1e6);
        say("  资源：开始 {}；停写时 {}；关闭后 {}", before, running,
            resource_usage());
        say("  错值 {}，出错 {}", bad_.load(), errors_.load());
        return bad_ == 0 && errors_ == 0;
    }

private:
    static constexpr u32 kKeys = 20000;
    static constexpr u32 kGroup = 64;
    // 每个 key 只有一个写线程；intended 在写之前推进，acked 在返回成功后推进。
    struct Cell {
        std::atomic<u64> acked{0};
        std::atomic<u64> intended{0};
    };

    template <class... A>
    void bad(std::format_string<A...> f, A&&... a) {
        if (++bad_ <= 12) say("  !! {}", std::format(f, std::forward<A>(a)...));
    }
    void error(const char* what, bitcask_error_t e, const bitcask_fault_t& f) {
        {
            const std::lock_guard lock(kinds_mu_);
            ++error_kinds_[std::format("{} code={}", what, static_cast<int>(e))];
        }
        if (++errors_ <= 12) {
            say("  !! {} 出错 code={} errno={} {}", what, static_cast<int>(e),
                f.errnum, f.detail);
        }
    }
    bool open(const bitcask_options_t& o, const char* what) {
        bitcask_fault_t f{};
        const auto e = bitcask_open(dir_.c_str(), &o, &h_, &f);
        if (e) error(what, e, f);
        return e == BITCASK_OK;
    }

    void writer(u32 w) {
        const auto stride = static_cast<u32>(cfg_.writers);
        const u32 per = kKeys / stride;
        Rng r{seed_ * 1000003 + w * 77 + 5};
        std::string buf;
        bitcask_fault_t f{};
        while (!stop_) {
            const double a = now();
            const u32 mode = r.below(20);
            if (mode < 14) {
                const u32 id = r.below(per) * stride + w;
                const u64 s = cells_[id].intended + 1;
                cells_[id].intended = s;
                if (const auto e = apply_one(h_, id, s, buf, &f)) {
                    error("写 / 删", e, f);
                } else {
                    cells_[id].acked = s;
                }
                ++writes_;
            } else {
                write_batch(r, w, stride, per, mode >= 17);
            }
            const auto us = static_cast<u64>((now() - a) * 1e6);
            u64 cur = max_us_;
            while (us > cur && !max_us_.compare_exchange_weak(cur, us)) {
            }
        }
    }

    void write_batch(Rng& r, u32 w, u32 stride, u32 per, bool atomic) {
        std::vector<u32> ids;
        const u32 base = r.below(per);
        for (u32 i = 0; i < 12; ++i) {
            ids.push_back(((base + i * 17) % per) * stride + w);
        }
        std::vector<u64> seqs;
        std::vector<std::string> keys;
        std::vector<std::string> vals(ids.size());
        for (std::size_t i = 0; i < ids.size(); ++i) {
            u64 s = cells_[ids[i]].intended + 1;
            if (!atomic) {  // 普通批只有写，没有删
                while (is_delete(ids[i], s)) ++s;
            }
            cells_[ids[i]].intended = s;
            seqs.push_back(s);
            keys.push_back(key_of(ids[i]));
            make_value(vals[i], ids[i], s);
        }
        bitcask_fault_t f{};
        bitcask_error_t e = BITCASK_OK;
        if (atomic) {
            std::vector<bitcask_txn_op_t> ops;
            for (std::size_t i = 0; i < ids.size(); ++i) {
                const std::uint8_t op = is_delete(ids[i], seqs[i]) ? 1 : 0;
                ops.push_back({op, slice(keys[i]), slice(vals[i])});
            }
            e = bitcask_put_batch_atomic(h_, ops.data(), ops.size(), &f);
        } else {
            std::vector<bitcask_kv_pair_t> kv;
            for (std::size_t i = 0; i < ids.size(); ++i) {
                kv.push_back({slice(keys[i]), slice(vals[i])});
            }
            e = bitcask_put_batch(h_, kv.data(), kv.size(), 0, &f);
        }
        if (e) {
            error(atomic ? "原子批" : "批量写", e, f);
        } else {
            for (std::size_t i = 0; i < ids.size(); ++i) {
                cells_[ids[i]].acked = seqs[i];
            }
        }
        writes_ += static_cast<long>(ids.size());
    }

    // 一组键每次整体换成同一个 seq；遍历时看到两个不同的 seq 即原子性被破坏。
    void group_writer() {
        bitcask_fault_t f{};
        for (u64 s = 1; !stop_; ++s) {
            if (const auto e = put_group(h_, kGroup, s, &f)) error("原子组", e, f);
            group_written_ = true;
            sleep_us(200);
        }
    }

    void check_get(u32 id, u64 lo, bool settled) {
        const std::string key = key_of(id);
        bitcask_get_result_t* g = nullptr;
        bitcask_fault_t f{};
        const auto e = bitcask_get(h_, slice(key), &g, &f);
        const u64 hi = settled ? lo : cells_[id].intended.load();
        if (e == BITCASK_OK) {
            const u64 s = check_value(g->value, id);
            if (s == 0) {
                bad("key {} 值损坏，长 {}", id, g->value.size);
            } else if (s < lo || s > hi) {
                bad("key {} 读到第 {} 版，应在 [{}, {}]", id, s, lo, hi);
            } else if (is_delete(id, s)) {
                bad("key {} 读到已删除的版本 {}", id, s);
            }
            bitcask_get_result_free(g);
        } else if (e == BITCASK_ERR_NOT_FOUND) {
            if (!any_delete(id, lo, hi)) {
                bad("key {} 丢失，应在 [{}, {}]", id, lo, hi);
            }
        } else {
            error("读", e, f);
        }
    }

    void reader(u32 n) {
        Rng r{seed_ * 7 + n + 991};
        while (!stop_) {
            const u32 id = r.below(kKeys);
            check_get(id, cells_[id].acked, false);
            ++reads_;
        }
    }

    // 合并 / 压缩都在这一个线程里：库要求由调用方串行。
    void maintainer() {
        Rng r{seed_ + 4242};
        bitcask_fault_t f{};
        while (!stop_) {
            const char* what = "压缩";
            bitcask_error_t e = BITCASK_OK;
            switch (r.below(cfg_.only_compact ? 2 : 6)) {
                case 0: e = compact(h_, false, nullptr, &f); break;
                case 1: e = compact(h_, true, nullptr, &f); break;
                case 2: what = "合并"; e = bitcask_merge(h_, &f); break;
                case 3: what = "检查点"; e = bitcask_checkpoint(h_, &f); break;
                case 4:
                    what = "换写文件";
                    e = bitcask_close_write_file(h_, &f);
                    break;
                default: what = "落盘"; e = bitcask_sync(h_, &f); break;
            }
            if (e) error(what, e, f);
            ++maint_;
            sleep_us(r.below(60000));
        }
    }

    void scanner() {
        while (!stop_) {
            scan_once();
            ++scans_;
        }
    }
    void scan_once() {
        std::vector<u64> lo(kKeys);
        for (u32 i = 0; i < kKeys; ++i) lo[i] = cells_[i].acked;
        const bool group_expected = group_written_;
        bitcask_range_options_t ro;
        bitcask_range_options_init(&ro);
        ro.prefetch = 64;
        bitcask_range_iter_t* it = nullptr;
        bitcask_fault_t f{};
        if (const auto e = bitcask_range_iter_start(h_, &ro, &it, &f)) {
            error("遍历开始", e, f);
            return;
        }
        std::string prev;
        u64 group_seq = 0;
        u32 group_n = 0;
        bitcask_range_entry_t en;
        int rc = 0;
        while ((rc = bitcask_range_iter_next(it, &en, &f)) == 1) {
            std::string k(static_cast<const char*>(en.key.data), en.key.size);
            if (!prev.empty() && k <= prev) bad("遍历乱序：{} 在 {} 之后", k, prev);
            if (k[0] == 'g') {
                u64 s = 0;
                if (en.value.size == sizeof s) {
                    std::memcpy(&s, en.value.data, sizeof s);
                }
                if (group_n++ != 0 && s != group_seq) {
                    bad("原子批只看到一半：{} / {}", s, group_seq);
                }
                group_seq = s;
            } else {
                const auto id = static_cast<u32>(std::strtoul(k.c_str() + 1, nullptr, 10));
                const u64 s = check_value(en.value, id);
                if (s == 0) {
                    bad("遍历：key {} 值损坏", id);
                } else if (s < lo[id]) {
                    bad("遍历：key {} 是旧值 {}，至少应为 {}", id, s, lo[id]);
                }
            }
            prev = std::move(k);
            bitcask_range_entry_free(&en);
        }
        if (rc < 0) error("遍历", f.code, f);
        if ((group_expected || group_n != 0) && group_n != kGroup && rc >= 0) {
            bad("遍历：原子组只有 {} 个键", group_n);
        }
        bitcask_range_iter_release(it);
    }

    void verify_all(const char* when) {
        const long b0 = bad_;
        const long e0 = errors_;
        for (u32 id = 0; id < kKeys; ++id) check_get(id, cells_[id].acked, true);
        scan_once();
        if (bad_ != b0 || errors_ != e0) say("  !! 以上问题出现在「{}」的核对中", when);
    }

    std::string dir_;
    Config cfg_;
    double seconds_;
    u64 seed_;
    std::unique_ptr<Cell[]> cells_;
    bitcask_t* h_ = nullptr;
    std::atomic<bool> stop_{false};
    std::atomic<bool> group_written_{false};
    std::atomic<long> bad_{0}, errors_{0};
    std::atomic<long> writes_{0}, reads_{0}, maint_{0}, scans_{0};
    std::atomic<u64> max_us_{0};
    std::mutex kinds_mu_;
    std::map<std::string, long> error_kinds_;
};

// ---------------------------------------------------------------------------
// crash
// ---------------------------------------------------------------------------
constexpr u32 kCrashKeys = 4000;
constexpr u32 kCrashGroup = 32;
constexpr u32 kCrashWriters = 4;

// 放在文件映射里，父子进程共用。全零即初始状态。
struct CrashState {
    struct Cell {
        std::atomic<u64> acked;
        std::atomic<u64> intended;
    };
    Cell cells[kCrashKeys];
    std::atomic<u64> group_acked, group_intended;
    std::atomic<u64> writes, compactions, lock_waits;
    std::atomic<u64> ready;  // 写进程已打开库的轮次 + 1
};
static_assert(std::atomic<u64>::is_always_lock_free);

// 上一个进程刚被强制结束时，系统可能还没放开它的锁文件：等一会儿再试，并计数。
bitcask_error_t open_after_kill(const std::string& db, const bitcask_options_t& o,
                                CrashState& st, bitcask_t** h, bitcask_fault_t* f) {
    const double deadline = now() + 5;
    for (;;) {
        const auto e = bitcask_open(db.c_str(), &o, h, f);
        if (e != BITCASK_ERR_WRITE_LOCKED || now() > deadline) return e;
        ++st.lock_waits;
        sleep_us(20000);
    }
}

int crash_writer(const std::string& db, CrashState& st, const bitcask_options_t& o,
                 u64 round, u64 seed) {
    bitcask_t* h = nullptr;
    bitcask_fault_t f0{};
    if (const auto e = open_after_kill(db, o, st, &h, &f0)) {
        say("  !! 第 {} 轮写进程打不开库：code={} errno={} {}", round,
            static_cast<int>(e), f0.errnum, f0.detail);
        return 9;
    }
    st.ready = round + 1;
    const auto die = [round](const char* what, bitcask_error_t e,
                             const bitcask_fault_t& f) {
        say("  !! 第 {} 轮{}出错：code={} errno={} {}", round, what,
            static_cast<int>(e), f.errnum, f.detail);
        hard_exit(8);
    };
    std::vector<std::thread> ts;
    for (u32 w = 0; w < kCrashWriters; ++w) {
        ts.emplace_back([&, w] {
            Rng r{seed * 1000003 + round * 131 + w};
            std::string buf;
            bitcask_fault_t f{};
            for (;;) {
                const u32 id = r.below(kCrashKeys / kCrashWriters) * kCrashWriters + w;
                auto& c = st.cells[id];
                const u64 s = c.intended + 1;
                c.intended = s;
                if (const auto e = apply_one(h, id, s, buf, &f)) die("写 / 删", e, f);
                c.acked = s;
                ++st.writes;
            }
        });
    }
    ts.emplace_back([&] {
        bitcask_fault_t f{};
        for (;;) {
            const u64 s = st.group_intended + 1;
            st.group_intended = s;
            if (const auto e = put_group(h, kCrashGroup, s, &f)) die("原子批", e, f);
            st.group_acked = s;
        }
    });
    ts.emplace_back([&] {
        Rng r{seed * 31 + round};
        bitcask_fault_t f{};
        for (;;) {
            if (const auto e = compact(h, r.below(2) == 1, nullptr, &f)) die("压缩", e, f);
            ++st.compactions;
            if (r.below(2) == 1) {
                if (const auto e = bitcask_checkpoint(h, &f)) die("检查点", e, f);
            }
            sleep_us(r.below(20000));
        }
    });
    for (auto& t : ts) t.join();
    return 0;
}

int crash_check(const std::string& db, CrashState& st, const bitcask_options_t& o,
                u64 round) {
    bitcask_t* h = nullptr;
    bitcask_fault_t f{};
    const double a = now();
    if (const auto e = open_after_kill(db, o, st, &h, &f)) {
        say("  !! 第 {} 轮强杀后库打不开：code={} errno={} {}", round,
            static_cast<int>(e), f.errnum, f.detail);
        return 9;
    }
    if (const double t = now() - a; t > 2) say("  第 {} 轮重开用了 {:.1f} s", round, t);
    int bad = 0;
    const auto report = [&](const std::string& what) {
        if (++bad <= 6) say("  !! 第 {} 轮：{}", round, what);
    };
    for (u32 id = 0; id < kCrashKeys; ++id) {
        auto& c = st.cells[id];
        const u64 lo = c.acked;
        const u64 hi = c.intended;
        u64 got = lo;
        const std::string key = key_of(id);
        bitcask_get_result_t* g = nullptr;
        const auto e = bitcask_get(h, slice(key), &g, &f);
        if (e == BITCASK_OK) {
            got = check_value(g->value, id);
            bitcask_get_result_free(g);
            if (got == 0) {
                report(std::format("key {} 值损坏", id));
            } else if (got < lo && is_delete(id, lo)) {
                report(std::format("key {} 已删除却复活：读到第 {} 版，删除是第 {} 版",
                                   id, got, lo));
            } else if (got < lo || got > hi) {
                report(std::format("key {} 读到第 {} 版，应在 [{}, {}]", id, got, lo, hi));
            }
        } else if (e == BITCASK_ERR_NOT_FOUND) {
            got = lo;
            while (got <= hi && !is_delete(id, got)) ++got;
            if (got > hi) report(std::format("key {} 丢失，应在 [{}, {}]", id, lo, hi));
        } else {
            report(std::format("key {} 读出错 code={} {}", id, static_cast<int>(e),
                               f.detail));
        }
        // 以盘上实际版本为下一轮的起点。
        c.acked = got;
        c.intended = got;
    }
    u64 first = 0;
    for (u32 i = 0; i < kCrashGroup; ++i) {
        const std::string key = group_key(i);
        bitcask_get_result_t* g = nullptr;
        u64 s = 0;
        const auto e = bitcask_get(h, slice(key), &g, &f);
        if (e == BITCASK_OK) {
            if (g->value.size == sizeof s) std::memcpy(&s, g->value.data, sizeof s);
            bitcask_get_result_free(g);
        } else if (e != BITCASK_ERR_NOT_FOUND) {
            report(std::format("原子组读出错 code={} {}", static_cast<int>(e), f.detail));
        }
        if (i == 0) first = s;
        if (s != first) report(std::format("原子批只留下一半：{} / {}", s, first));
    }
    if (first < st.group_acked || first > st.group_intended) {
        report(std::format("原子组是第 {} 版，应在 [{}, {}]", first,
                           st.group_acked.load(), st.group_intended.load()));
    }
    st.group_acked = first;
    st.group_intended = first;
    if (round % 5 == 4) {
        if (const auto e = compact(h, true, nullptr, &f)) {
            report(std::format("压缩出错 code={} errno={} {}", static_cast<int>(e),
                               f.errnum, f.detail));
        }
    }
    if (round % 2 == 1) bitcask_close(h);  // 另一半轮次不关库直接退出
    return bad != 0 ? 1 : 0;
}

bool run_crash(const std::string& dir, const Config& cfg, u32 rounds, u64 seed) {
    const std::string db = dir + "/db";
    const std::string state = dir + "/state.bin";
    SharedMemory mem(state, sizeof(CrashState));
    if (mem.data() == nullptr) {
        say("  !! 建不了共享状态文件 {}", state);
        return false;
    }
    auto& st = *static_cast<CrashState*>(mem.data());
    Rng r{seed * 7919 + cfg.max_file_size};
    const auto args = [&](const char* role, u32 round) {
        return std::vector<std::string>{role, db, state,
                                        std::to_string(cfg.max_file_size),
                                        std::to_string(cfg.keydir_cache),
                                        std::to_string(round), std::to_string(seed)};
    };
    u32 killed = 0;
    u32 killed_opening = 0;
    for (u32 round = 0; round < rounds; ++round) {
        {
            Process w(args("--child-writer", round));
            if (!w.started()) {
                say("  !! 起不了子进程");
                return false;
            }
            if (round % 5 == 3) {
                // 不等它打开完就杀：覆盖「恢复到一半又被杀」。
                sleep_us(r.below(60000));
            } else {
                const double deadline = now() + 60;
                while (st.ready != round + 1 && w.running() && now() < deadline) {
                    sleep_us(1000);
                }
                sleep_us(20000 + r.below(500000));
            }
            const bool opened = st.ready == round + 1;
            w.kill();
            if (const u32 code = w.wait(); code != Process::kKilled) {
                say("  !! 第 {} 轮写进程自己退出了，退出码 {:#x}", round, code);
                return false;
            }
            ++killed;
            if (!opened) ++killed_opening;
        }
        // 核对前留一份现场：核对会打开库，打开时的恢复会改动文件。
        const std::string snap = dir + "/before-check";
        std::error_code ec;
        fs::remove_all(to_path(snap), ec);
        ec.clear();
        if (fs::exists(to_path(db), ec)) {
            fs::copy(to_path(db), to_path(snap), fs::copy_options::recursive, ec);
        }
        if (ec) say("  （第 {} 轮现场副本没复制全：{}）", round, ec.value());
        Process c(args("--child-check", round));
        if (!c.started()) {
            say("  !! 起不了子进程");
            return false;
        }
        if (const u32 code = c.wait(); code != 0) {
            say("  !! 第 {} 轮核对失败，退出码 {:#x}；强杀后、核对前的现场在 {}", round,
                code, snap);
            return false;
        }
    }
    say("  强杀 {} 轮（其中打开途中 {} 轮），共写 {} 条、压缩 {} 次，全部核对通过",
        killed, killed_opening, st.writes.load(), st.compactions.load());
    if (st.lock_waits != 0) {
        say("  （重开时等旧进程放锁，重试 {} 次）", st.lock_waits.load());
    }
    return true;
}

// ---------------------------------------------------------------------------
// 入口
// ---------------------------------------------------------------------------
constexpr const char* kMarker = "bitcask_torture.marker";

bool prepare_root(const fs::path& root) {
    std::error_code ec;
    if (fs::exists(root, ec) && !fs::exists(root / kMarker, ec) &&
        !fs::is_empty(root, ec)) {
        say("{} 不是空目录，也不是本程序用过的目录；请换一个。", to_utf8(root));
        return false;
    }
    fs::create_directories(root, ec);
    std::ofstream(root / kMarker) << "created by bitcask_torture\n";
    if (!fs::exists(root / kMarker, ec)) {
        say("写不了工作目录 {}", to_utf8(root));
        return false;
    }
    return true;
}

int usage() {
    say("用法：bitcask_torture <工作目录> [all|stress|crash] [--seconds N] "
        "[--rounds N] [--seed N]\n"
        "  --seconds  每组压力测试的写入时长，缺省 20\n"
        "  --rounds   每组强杀的轮数，缺省 30\n"
        "  --seed     随机种子，缺省 1");
    return 2;
}

int child_main(const std::vector<std::string>& a) {
    // <role> <db> <state> <max_file_size> <keydir_cache> <round> <seed>
    if (a.size() != 8) return 2;
    SharedMemory mem(a[3], sizeof(CrashState));
    if (mem.data() == nullptr) return 7;
    auto& st = *static_cast<CrashState*>(mem.data());
    const auto o = make_options(std::stoull(a[4]), static_cast<u32>(std::stoul(a[5])));
    const u64 round = std::stoull(a[6]);
    hard_exit(a[1] == "--child-writer"
                  ? crash_writer(a[2], st, o, round, std::stoull(a[7]))
                  : crash_check(a[2], st, o, round));
}

int real_main(const std::vector<std::string>& a) {
    if (a.size() > 1 && a[1].starts_with("--child-")) return child_main(a);
    if (a.size() < 2 || a[1].starts_with("-")) return usage();
    std::string mode = "all";
    double seconds = 20;
    u32 rounds = 30;
    u64 seed = 1;
    for (std::size_t i = 2; i < a.size(); ++i) {
        const bool has_value = i + 1 < a.size();
        if (a[i] == "all" || a[i] == "stress" || a[i] == "crash") {
            mode = a[i];
        } else if (a[i] == "--seconds" && has_value) {
            seconds = std::stod(a[++i]);
        } else if (a[i] == "--rounds" && has_value) {
            rounds = static_cast<u32>(std::stoul(a[++i]));
        } else if (a[i] == "--seed" && has_value) {
            seed = std::stoull(a[++i]);
        } else {
            return usage();
        }
    }
    const fs::path root = fs::absolute(to_path(a[1]));
    if (!prepare_root(root)) return 2;

    const Config stress_cfgs[] = {
        {"stress-1", 4u << 20, 0, 4, false},
        {"stress-2", 1u << 20, 5000, 6, true},
    };
    const Config crash_cfgs[] = {
        {"crash-1", 2u << 20, 0, 0, false},
        {"crash-2", 1u << 20, 1000, 0, false},
    };
    say("libbitcask {}，工作目录 {}，种子 {}", bitcask_version_string(),
        to_utf8(root), seed);
    int failed = 0;
    const auto one = [&](const Config& cfg, auto&& body) {
        const fs::path dir = root / cfg.name;
        std::error_code ec;
        fs::remove_all(dir, ec);
        fs::create_directories(dir, ec);
        say("== {}：max_file_size={} keydir_cache={}", cfg.name, cfg.max_file_size,
            cfg.keydir_cache);
        if (body(to_utf8(dir))) {
            say("   通过");
            fs::remove_all(dir, ec);
            if (ec) say("  （{} 没删干净：{}）", to_utf8(dir), ec.value());
        } else {
            ++failed;
            say("   失败，现场保留在 {}", to_utf8(dir));
        }
    };
    if (mode != "crash") {
        for (const auto& cfg : stress_cfgs) {
            one(cfg, [&](const std::string& dir) {
                return Stress(dir + "/db", cfg, seconds, seed).run();
            });
        }
    }
    if (mode != "stress") {
        for (const auto& cfg : crash_cfgs) {
            one(cfg, [&](const std::string& dir) {
                return run_crash(dir, cfg, rounds, seed);
            });
        }
    }
    if (failed == 0) {
        say("全部通过");
    } else {
        say("有 {} 组失败", failed);
    }
    return failed == 0 ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    platform_init();
#if !defined(_WIN32)
    std::error_code ec;
    g_self = fs::exists("/proc/self/exe", ec)
                 ? fs::read_symlink("/proc/self/exe", ec).string()
                 : fs::absolute(argv[0], ec).string();
#endif
    try {
        return real_main(bitcask_tools::args_as_utf8(argc, argv));
    } catch (const std::exception& e) {
        std::fprintf(stderr, "bitcask_torture: %s\n", e.what());
        return 2;
    }
}
