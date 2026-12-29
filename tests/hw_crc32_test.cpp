// hw_crc32 单测（S89-3）：每条硬件路径都和 zlib::crc32() 逐位对拍。
//
// 契约是「与 zlib 逐位相同」——已落盘的每条记录都按这个校验，任何一位不同都是读不回数据。
// 此前只有 crc32_bench 启动时的自检，ctest 里没有覆盖；ARM 内核加进来之后补上：
//   ① 公开入口 crc32_update：0..1100 每个长度 × 0..15 起始偏移，一次喂完；
//   ② 流式：同一段数据随机切成多片逐片喂，与一次喂完相同；
//   ③ 直接调本机可用的内核（x86 PCLMULQDQ / AArch64 CRC32 扩展），绕开派发，免得派发
//      在本机恰好走了 zlib 而内核从未被执行。本机没有的内核 GTEST_SKIP。
// BITCASK_SIMD_MAX=scalar 下 ① ② 走 zlib，仍然要绿。

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <random>
#include <span>
#include <vector>

#include <zlib.h>

#include "bitcask/hw_crc32.hpp"

namespace {

std::vector<std::byte> random_bytes(std::size_t n, std::uint32_t seed) {
    std::mt19937 rng(seed);
    std::vector<std::byte> v(n);
    for (auto& b : v) b = static_cast<std::byte>(rng() & 0xFFu);
    return v;
}

std::uint32_t zlib_crc(std::uint32_t seed, const std::byte* p, std::size_t n) {
    return static_cast<std::uint32_t>(
        ::crc32(static_cast<uLong>(seed), reinterpret_cast<const Bytef*>(p),
                static_cast<uInt>(n)));
}

constexpr std::size_t kMaxLen = 1100;  // 跨过 x86 的 16 / 64 字节分界与 ARM 的 32 字节主循环
constexpr std::size_t kMaxOffset = 16;

}  // namespace

TEST(HwCrc32, MatchesZlibEveryLengthAndAlignment) {
    const auto buf = random_bytes(kMaxLen + kMaxOffset, 0xC5C5u);
    for (std::size_t off = 0; off < kMaxOffset; ++off) {
        for (std::size_t len = 0; len <= kMaxLen; ++len) {
            const std::span<const std::byte> s(buf.data() + off, len);
            ASSERT_EQ(bitcask::hw::crc32(s), zlib_crc(0, s.data(), len))
                << "off=" << off << " len=" << len;
        }
    }
}

TEST(HwCrc32, StreamingEqualsOneShot) {
    const auto buf = random_bytes(64 * 1024 + 7, 0x5EEDu);
    const std::uint32_t whole = zlib_crc(0, buf.data(), buf.size());
    std::mt19937 rng(42);
    for (int round = 0; round < 50; ++round) {
        std::uint32_t c = 0;
        std::size_t pos = 0;
        while (pos < buf.size()) {
            const std::size_t take = std::min<std::size_t>(rng() % 300, buf.size() - pos);
            c = bitcask::hw::crc32_update(c, std::span<const std::byte>(buf.data() + pos, take));
            pos += take;
        }
        ASSERT_EQ(c, whole) << "round=" << round;
    }
}

#if BITCASK_X86_64
TEST(HwCrc32, PclmulKernelMatchesZlib) {
    if (!bitcask::hw::detail::has_pclmul_crc32()) GTEST_SKIP() << "本机没有 SSE4.2+PCLMULQDQ";
    const auto buf = random_bytes(4096 + 16, 0xA11Cu);
    // 大内核要求 ≥ 64 字节且是 16 的倍数；小内核按 16 字节块数。
    for (std::size_t len = 64; len <= 4096; len += 16) {
        const std::uint32_t got = ~bitcask::hw::detail::crc32_pclmul(~0u, buf.data(), len);
        ASSERT_EQ(got, zlib_crc(0, buf.data(), len)) << "len=" << len;
    }
    for (std::size_t nblk = 1; nblk < 4; ++nblk) {
        const std::uint32_t got =
            ~bitcask::hw::detail::crc32_pclmul_small(~0u, buf.data(), nblk);
        ASSERT_EQ(got, zlib_crc(0, buf.data(), nblk * 16)) << "nblk=" << nblk;
    }
}
#endif

#if BITCASK_AARCH64
TEST(HwCrc32, Armv8KernelMatchesZlib) {
    if (!bitcask::hw::detail::has_arm_crc32()) GTEST_SKIP() << "本机没有 ARMv8 CRC32 扩展";
    const auto buf = random_bytes(kMaxLen + kMaxOffset, 0xA64u);
    for (std::size_t off = 0; off < kMaxOffset; ++off) {
        for (std::size_t len = 0; len <= kMaxLen; ++len) {
            // 带非零种子：内核契约是非取反内部状态，种子要先取反、结果再取反。
            const std::uint32_t seed = 0x12345678u;
            const std::uint32_t got =
                ~bitcask::hw::detail::crc32_armv8(~seed, buf.data() + off, len);
            ASSERT_EQ(got, zlib_crc(seed, buf.data() + off, len))
                << "off=" << off << " len=" << len;
        }
    }
}
#endif
