# S89 · arm64 移植与 ARM SIMD 内核（设计稿）

2026-12-28 起草。来源：strake 在 OpenBSD 7.8 arm64 上编不过 libstrake-kv，原因是 libbitcask
在非 x86 上根本编不过。本稿分两段：

- **S89-A**：arm64 能编、能过全量 ctest。只走 scalar 路径，不改任何算法。
- **S89-B**：给 ARM 补上与 x86 对等的 SIMD 内核。

## 1. 现状

源码层的架构守卫早在 S37-3.b 就做齐了：

- 所有 x86 内核、`cpu_features.cpp`、`hw_crc32.hpp` 的派发都包在 `#if BITCASK_X86_64` 里；
- 非 x86 时派发点落到 scalar。

挡路的只有构建层，S89-A 已经改掉：

| 问题 | 现象（OpenBSD 7.8 arm64，clang 19.1.7） | 改法 |
|---|---|---|
| `bitcask_simd_tu()` 不分架构，加 `-msse4.2 -mpclmul` / `-mavx2` … | `unsupported option '-mpclmul' for target 'aarch64-…'` | 用与 `BITCASK_X86_64` 逐字相同的判据（`check_cxx_source_compiles` 测 `__x86_64__` / `_M_X64`）。非 x86 不加选项，那些 TU 编成空对象 |
| clang + AArch64 + PCH | 内建 `std::__va_list` 经 PCH 载入后成了两个声明，任何 `<stdarg.h>` 都报 `reference to '__builtin_va_list' is ambiguous`。同一 TU 去掉 PCH 即零错误 | clang 编非 x86 目标时 `BITCASK_PCH` 缺省 OFF（仍可强开） |
| 子模块 oneTBB v2022.0.0 用 `syscall(SYS_futex)` | OpenBSD 7.5 起不让走 syscall(2) | 不改。OpenBSD 用系统包 `tbb-2022.1.0`（ports 带补丁），走缺省的 `find_package(TBB)` |

## 2. x86 加速点清单与 ARM 对应物

| 加速点 | x86 实现 | 调用频度 | ARM 对应物 | 要不要运行时探测 |
|---|---|---|---|---|
| CRC32（zlib 口径，IEEE 多项式） | SSE4.2 + PCLMULQDQ 折叠（`crc32_sse42.cpp`） | 每条记录读写各一次，最热 | **ARMv8 CRC32 扩展** `__crc32d` / `__crc32b`：多项式正好是 IEEE 那条，不用折叠，三路交错即可 | 要（v8.0 可选，v8.1 起必备）：`HWCAP_CRC32` |
| HNSW f32 点积 / L2 | AVX2+FMA / AVX-512（`hnsw_kernels_*.cpp`） | 向量检索内层 | NEON `vfmaq_f32`，4 路累加器 | 不要：AArch64 基线必带 NEON |
| 向量归一化 sum_sq（double 累加）/ scale | AVX2 / AVX-512（`vector_plugin_kernels_*.cpp`） | 写入向量时 | NEON：`vcvt_f64_f32` 展宽后 `vfmaq_f64`，scale 用 `vmulq_n_f32` | 不要 |
| BM25 打分（tf/dl u32 → float） | AVX2+FMA / AVX-512（`bm25_kernels_*.cpp`） | 文本检索每个命中块 | NEON `vcvtq_f32_u32` + `vfmaq_f32` + `vdivq_f32` | 不要 |
| int8 点积（量化粗筛） | AVX2 / AVX-VNNI / AVX512-VNNI | int8 HNSW 粗筛内层 | ① 基线 NEON：`vmull_s8` + `vpadalq_s16`<br>② **SDOT**（`vdotq_s32`，ARMv8.2 dotprod） | ① 不要 ② 要：`HWCAP_ASIMDDP` |
| u64 有序表求交（Inoue 块过滤） | AVX2 / AVX-512（`intersect_kernels_*.cpp`） | 多词 AND 查询 | NEON 每条只比 2 个 u64，收益存疑 | —— 先测再定（§6） |
| 自旋等待 | `_mm_pause` | 组提交 follower、HNSW 节点锁 | `yield`（`__yield()` / `asm("yield")`）。现在非 x86 是**空循环**，SMT / 省电都吃亏 | 不要 |
| 预取 | `_mm_prefetch` | HNSW 邻居 | `__builtin_prefetch`（GCC/Clang 通用）。现在非 x86 是空操作 | 不要 |

## 3. 运行时探测

`Features` 末尾追加 `neon`、`crc32`、`dotprod` 三个 bool。只追加，不动已有成员的偏移：

- `features()` 返回 const 引用；
- 老调用方只读前面那些字段，不受影响。

各平台探测接口：

| 平台 | 接口 |
|---|---|
| Linux / Android | `getauxval(AT_HWCAP)`：`HWCAP_CRC32`（1<<7）、`HWCAP_ASIMDDP`（1<<20） |
| FreeBSD / OpenBSD | `elf_aux_info(AT_HWCAP, &v, sizeof v)`，位值与 Linux 相同（OpenBSD 7.8 `<arm64/elf.h>` 已核对） |
| macOS | `sysctlbyname("hw.optional.armv8_crc32")` / `"hw.optional.arm.FEAT_DotProd"` |
| Windows on ARM | `IsProcessorFeaturePresent(PF_ARM_V8_CRC32_INSTRUCTIONS_AVAILABLE / PF_ARM_V82_DP_INSTRUCTIONS_AVAILABLE)` |

`neon` 在 AArch64 上恒为真，只在 `BITCASK_SIMD_MAX=scalar` 时清零。有了这个位，scalar 路径在 ARM 上也能被 CI 覆盖到。

## 4. 档位与 `BITCASK_SIMD_MAX`

现在的 `IsaTier` 是 x86 一条单调梯子（scalar < sse42 < avx2 < …）。ARM 另起一条梯子，不和 x86 混排：

```
ARM：scalar < neon（NEON + CRC32，如有） < dotprod
```

- **枚举值**：`IsaTier` 追加 `kNeon = 6`、`kDotprod = 7`，只追加。
- **钳制**：按所在架构解释。x86 上只认 x86 名字，ARM 上只认 `scalar|neon|dotprod`，认不出照旧 abort，理由同 §read_clamp 注释。
- **`active_tier()` / `tier_name()`**：照此扩展。

## 5. 构建

`bitcask_simd_tu(<源> <档位>)` 加三个 ARM 档：

| 档位 | GCC / Clang 选项 | MSVC（arm64） |
|---|---|---|
| `neon` | 无（基线） | 无 |
| `crc` | `-march=armv8-a+crc` | 无 |
| `dotprod` | `-march=armv8.2-a+dotprod` | 无 |

- **档位与目标架构不符时**（x86 档遇 ARM 目标，或反过来）：不加选项，TU 内容由源码宏守卫成空。这与 S89-A 一致。
- **新增 TU**：`crc32_armv8.cpp`、`hnsw_kernels_neon.cpp`、`vector_plugin_kernels_neon.cpp`、`bm25_kernels_neon.cpp`、`int8_kernels_neon.cpp`、`int8_kernels_dotprod.cpp`。
- **新宏**：`BITCASK_AARCH64`（`__aarch64__` / `_M_ARM64`）放在 `cpu_features.hpp` 里，与 `BITCASK_X86_64` 并列。

S37-3.b 的三条约束对新 TU 同样成立：

- 只放过了门才调用的内核；
- 不放静态初始化；
- 不放 scalar 回退。

## 6. 正确性与性能验收

- **正确性**：每个 NEON 内核对拍 scalar。
  - float 类：误差限与现有 AVX2 对拍同口径，不要求逐位相等，求和顺序不同。
  - CRC32 / int8：逐位相等。
  - 用 `BITCASK_SIMD_MAX=scalar` 再跑一遍全量 ctest，两档都绿。
- **性能**：在 bench 里加 NEON 档，对比 scalar。
  - 求交那一项只有 NEON 比 scalar 快 ≥ 15% 才保留，否则不做（§2 说的「收益存疑」）。
- **测试机**：树莓派 4（Cortex-A72，ARMv8.0-A，OpenBSD 7.8），有 CRC32，**没有 PMULL、没有 dotprod**。
  - 能实测：NEON 全部、CRC32。
  - SDOT 内核只能编译，过不了真机。要么等有 v8.2+ 的机器（Graviton2+ / Apple M / RK3588 等）再验，要么这一项先不进缺省派发。
    （2026-12-29 更新：已在 Apple M4 上对拍通过并进缺省派发，见 TASK.md S91-5。）

## 7. 分步

| 步 | 内容 | 验收 |
|---|---|---|
| S89-A | 构建层三处（§1） | arm64 全量 ctest 绿；x86 构建不变 |
| S89-1 | `BITCASK_AARCH64`、`Features` 三位、四平台探测、ARM 档位与钳制、`cpu_features_test` | ARM 上 `active_tier()` = neon，`BITCASK_SIMD_MAX=scalar` 能钳到 scalar |
| S89-2 | `cpu_pause` → `yield`、`prefetch` → `__builtin_prefetch` | 全量 ctest |
| S89-3 | CRC32：`crc32_armv8.cpp` + `hw_crc32.hpp` 派发 | 逐位对拍 zlib；crc32_bench |
| S89-4 | HNSW 点积 / L2 + 向量归一化 NEON | 对拍 + hnsw_bench |
| S89-5 | BM25 打分 NEON | 对拍 + inverted_bench |
| S89-6 | int8：基线 NEON + SDOT | 基线 NEON 真机对拍；SDOT 见 §6 |
| S89-7 | 求交 NEON：先原型测收益，过门槛才做 | intersect_u64_proto_bench |
| S89-8 | x86 回归：.13 gcc-release 全量 + ASan；FreeBSD .14 编译 | 全绿 |

## 8. 版本

- **S89-A 和 S89-2～7**：纯内部，C API / C++ 公开类型都不动，属 PATCH / MINOR。
- **S89-1**：`Features` 末尾追加成员，`IsaTier` 追加枚举值，两者都在 `include/bitcask/detail/`。按仓库「只追加不破坏」的先例可以算 MINOR。版本由用户定。
