// CRC32 ARMv8 CRC32 扩展内核 —— AArch64 crc 档（S89-3）。
//
// ⚠️ 本 TU 由 bitcask_simd_tu(... crc) 施加 -march=armv8-a+crc（MSVC arm64 下 __crc32* 内建
// 无需开关，故不加）。只放门（has_arm_crc32()）后调用的内核，不得有静态初始化器——在没有
// CRC32 扩展的 v8.0 核上执行这里的任何一条 crc32x 都是 SIGILL。
//
// 为什么比 x86 那份简单得多：ARMv8 的 CRC32B/H/W/X 指令用的**正是 IEEE 802.3 反射多项式
// 0xEDB88320**（CRC32C 是另一组 CRC32C* 指令），所以不需要 PCLMULQDQ 那套折叠常量，逐 8 字节
// 喂进去就和 zlib 逐位相同。指令本身不做首尾取反——正好对应 hw_crc32.hpp 的「非取反内部
// 状态」契约，与 crc32_pclmul 可互换。
//
// 吞吐：单条依赖链受指令延迟限制（Cortex-A72 crc32x 延迟 3、吞吐 1/拍 ⇒ 约 2.7 B/拍），已比
// 查表（约 1 B/拍以下）快数倍。多路交错要用 PMULL 合并部分 CRC，而 v8.0 的 CRC 扩展不蕴含
// PMULL（树莓派 4 就没有），先不做。

#include "bitcask/hw_crc32.hpp"

#if BITCASK_AARCH64
#if defined(_MSC_VER)
#include <intrin.h>      // __crc32b / __crc32h / __crc32w / __crc32d
#else
#include <arm_acle.h>
#endif

namespace bitcask::hw::detail {

namespace {
// 未对齐读：memcpy 由编译器折成单条 ldr（AArch64 的普通 ldr 允许未对齐）。
template <typename T>
inline T load(const std::uint8_t* p) noexcept {
    T v;
    std::memcpy(&v, p, sizeof v);
    return v;
}
}  // namespace

std::uint32_t crc32_armv8(std::uint32_t crc_internal, const std::byte* buf,
                          std::size_t len) noexcept {
    std::uint32_t c = crc_internal;
    const auto* p = reinterpret_cast<const std::uint8_t*>(buf);

    // 头部对齐到 8：未对齐 ldr 跨缓存行时要多一拍，长输入值得先对齐。
    while (len != 0 && (reinterpret_cast<std::uintptr_t>(p) & 7u) != 0) {
        c = __crc32b(c, *p++);
        --len;
    }
    // 主体：每轮 32 字节、四条 crc32x。依赖链是串的，展开只为省循环开销。
    while (len >= 32) {
        c = __crc32d(c, load<std::uint64_t>(p));
        c = __crc32d(c, load<std::uint64_t>(p + 8));
        c = __crc32d(c, load<std::uint64_t>(p + 16));
        c = __crc32d(c, load<std::uint64_t>(p + 24));
        p += 32;
        len -= 32;
    }
    while (len >= 8) {
        c = __crc32d(c, load<std::uint64_t>(p));
        p += 8;
        len -= 8;
    }
    if (len >= 4) {
        c = __crc32w(c, load<std::uint32_t>(p));
        p += 4;
        len -= 4;
    }
    if (len >= 2) {
        c = __crc32h(c, load<std::uint16_t>(p));
        p += 2;
        len -= 2;
    }
    if (len != 0) c = __crc32b(c, *p);
    return c;
}

}  // namespace bitcask::hw::detail

#endif  // BITCASK_AARCH64
