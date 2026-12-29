// 本进程当前 OS 线程数——测试共用（S89-10 从 thread_pool_test / thread_limits_test /
// c_api_shutdown_test 三份各写各的实现收拢而来）。
//
// 平台：
//   - Linux：数 /proc/self/task 的目录项；
//   - Windows：TH32CS_SNAPTHREAD 全系统快照按 owner pid 过滤（ERROR_BAD_LENGTH 必须重试，见下）；
//   - FreeBSD：/proc 是 procfs 不是 linprocfs，没有 task/——sysctl(KERN_PROC_PID) 的 ki_numthreads；
//   - OpenBSD：根本没有 /proc——sysctl(KERN_PROC_PID | KERN_PROC_SHOW_THREADS) 每线程一条 kinfo_proc，
//     另加一条代表进程本身（p_tid == −1），数 p_tid != −1 的条目；
//   - macOS：proc_pidinfo(PROC_PIDTASKINFO) 的 pti_threadnum。
// 其他平台或取不到 → nullopt（调用方据此跳过数量断言，语义断言照跑）。
//
// 此前三份实现只有 thread_pool_test 补过 Windows / FreeBSD，另两份在 BSD 上恒 nullopt，数量断言
// 在 BSD 上从没真跑过；thread_pool_test 在 OpenBSD 上恒返回 0，差值断言 0 − 0 直接失败。
#pragma once

#include <cstddef>
#include <optional>

#if defined(_WIN32)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <tlhelp32.h>
#elif defined(__FreeBSD__) || defined(__OpenBSD__)
#  include <sys/types.h>
#  include <sys/sysctl.h>
#  if defined(__FreeBSD__)
#    include <sys/user.h>
#  endif
#  include <unistd.h>
#  include <vector>
#elif defined(__APPLE__)
#  include <libproc.h>
#  include <unistd.h>
#elif defined(__linux__)
#  include <filesystem>
#  include <system_error>
#endif

namespace bitcask::test {

inline std::optional<std::size_t> os_thread_count() {
#if defined(_WIN32)
    // ⚠️ 必须重试：TH32CS_SNAPTHREAD 拍的是全系统线程表，系统繁忙时以 ERROR_BAD_LENGTH 失败（微软文档
    // 明确要求重试）；不重试的版本在 ctest -j 8 下偶发失败、单跑全过。
    const DWORD me = ::GetCurrentProcessId();
    HANDLE snap = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 8; ++attempt) {
        snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snap != INVALID_HANDLE_VALUE) break;
        if (::GetLastError() != ERROR_BAD_LENGTH) break;
    }
    if (snap == INVALID_HANDLE_VALUE) return std::nullopt;
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    std::size_t n = 0;
    if (::Thread32First(snap, &te)) {
        do {
            // dwSize 大到覆盖 th32OwnerProcessID 时该字段才有效（文档明载的坑）。
            if (te.dwSize >= FIELD_OFFSET(THREADENTRY32, th32OwnerProcessID) +
                                 sizeof(te.th32OwnerProcessID) &&
                te.th32OwnerProcessID == me) {
                ++n;
            }
            te.dwSize = sizeof(te);  // Thread32Next 每次都要重置
        } while (::Thread32Next(snap, &te));
    }
    ::CloseHandle(snap);
    return n;
#elif defined(__FreeBSD__)
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, ::getpid()};
    struct kinfo_proc kp{};
    std::size_t len = sizeof(kp);
    if (::sysctl(mib, 4, &kp, &len, nullptr, 0) != 0 || len != sizeof(kp)) return std::nullopt;
    return static_cast<std::size_t>(kp.ki_numthreads);
#elif defined(__OpenBSD__)
    int mib[6] = {CTL_KERN, KERN_PROC, KERN_PROC_PID | KERN_PROC_SHOW_THREADS, ::getpid(),
                  static_cast<int>(sizeof(struct kinfo_proc)), 0};
    std::size_t len = 0;
    if (::sysctl(mib, 6, nullptr, &len, nullptr, 0) != 0) return std::nullopt;
    len += 8 * sizeof(struct kinfo_proc);  // 两次调用之间线程数可能变，留余量
    std::vector<struct kinfo_proc> kp(len / sizeof(struct kinfo_proc));
    mib[5] = static_cast<int>(kp.size());
    if (::sysctl(mib, 6, kp.data(), &len, nullptr, 0) != 0) return std::nullopt;
    std::size_t n = 0;
    for (std::size_t i = 0; i < len / sizeof(struct kinfo_proc); ++i) {
        n += kp[i].p_tid != -1 ? 1 : 0;
    }
    return n;
#elif defined(__APPLE__)
    struct proc_taskinfo ti{};
    const int n = ::proc_pidinfo(::getpid(), PROC_PIDTASKINFO, 0, &ti, static_cast<int>(sizeof ti));
    if (n != static_cast<int>(sizeof ti)) return std::nullopt;
    return static_cast<std::size_t>(ti.pti_threadnum);
#elif defined(__linux__)
    std::error_code ec;
    std::size_t n = 0;
    for (auto it = std::filesystem::directory_iterator("/proc/self/task", ec);
         !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
        ++n;
    }
    if (ec) return std::nullopt;
    return n;
#else
    return std::nullopt;
#endif
}

}  // namespace bitcask::test
