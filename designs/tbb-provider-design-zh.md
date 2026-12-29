# S90 · oneTBB 来源可选 + TBB 所有权约定（与宿主共用一份 TBB）

> 状态：已实现，随 **15.4.0** 发版（2026-12-29，283c16a）。基线 15.3.0（a09c149）。建议版本语义 **MINOR**（缺省行为不变，C API 只追加）。
> 来源：Keelson 计划 P-23e（`keelson/designs/native-runtime.md` §6、【问 3】，`tasks/P-23.md` 第 9 条）——Keelson 把 oneTBB 收进
> 共享运行时包 `runtime`（`libtbb.so.12` / `tbb12.dll` / `libtbb.12.dylib` + `libkrt`，钉 2022.1.0），imaging / doc / media 已在 Linux 迁完；
> 2026-12-28 仓主定案 bitcask **也迁、放最后**，改动在 libbitcask 仓里做、仓主发版后 Keelson 挪子模块指针。
> 目标（用户原话）：「保证我们能在 keelson 中和 keelson 其它项目共用 oneTBB，也能独立包含 oneTBB 或者使用系统的 oneTBB」。
>
> 本稿经过三轮调查修订（§3），**结论**：
> 1. 编译期：`BITCASK_TBB_PROVIDER` 决定 TBB **从哪来**（§2）；运行期：`bitcask_runtime_configure` 的 `tbb_owner` 决定 TBB **归谁管**（§4.1）。两者正交。
> 2. **不**把查询内并行收进共享 arena（实测会把单查询卡在批量后面近千倍）；只给它们加 `this_task_arena::isolate`（§4.2）。
> 3. **`bundled` 只出静态、由本库自动藏符号**的版本 = 「本库自带一份私有 TBB、自己管」，所有权只认 `LIBRARY`；
>    `system` / `prefix` / `parent` = 「用一份共享 TBB、可与别人共用」，`LIBRARY` / `HOST` 都可以（§2.1、§4.1、§4.3）。
>    不藏符号的静态 TBB 在 ELF 平台上会顶替或劫持进程里别的 TBB（§3.3）。

---

## 1. 现状

| 面 | 今天 |
|---|---|
| CMake | 布尔开关 `BITCASK_BUNDLED_TBB`：ON = `add_subdirectory(third_party/oneTBB EXCLUDE_FROM_ALL)` 现编 v2022.0.0（**静态 / 共享随 `BUILD_SHARED_LIBS`，不设时 oneTBB 缺省编共享 `libtbb.so.12`**）；OFF = `find_package(TBB REQUIRED)`。缺省：Windows / TSan 为 ON，其余 OFF。**没有任何符号隐藏设置**（无 visibility 预设、版本脚本、`--exclude-libs`）。 |
| Keelson | `native.clj` 的 `bitcask-flags`：`-DBITCASK_BUNDLED_TBB=ON -DBUILD_SHARED_LIBS=OFF -DCMAKE_CXX_VISIBILITY_PRESET=hidden …` ⇒ oneTBB 2022.0 **静态**链进 `libbitcask.so`；`bitcask-finish!` 核导出面只有 `bitcask_*`（+ `std::` 模板实例）。同进程还有运行时包那份 2022.1 ⇒ **2 份调度器**。 |
| Erlang 封装（`~/workspace/bitcask`） | NIF 直接链第一方静态库，`on_unload` 照 `bitcask_shutdown` 的步骤拆 Search 池 + `tbb::finalize`。不走 C API。 |

### 1.1 本库用 TBB 的地方（只有 5 处 + 两处进程级操作）

| 位置 | 性质 |
|---|---|
| `parallel_for_queries`（`search_arena.cpp`，`cask_search.cpp` 调） | 批量查询之间的并发；显式 Search 池 `task_arena(search_slots)`；n == 1 时不进池直接在调用线程跑 |
| 短语候选评分 `parallel_for`（`bm25_search_impl.hpp`，`kPhraseParallelThreshold`） | 查询内，毫秒级，各写各的下标，并行 / 串行逐字节同果 |
| HNSW 精排 `parallel_for`（`hnsw.cpp`，`kRerankParallelThreshold`） | 同上 |
| 通配 / 模糊词表扫描 `parallel_reduce` ×2（`inverted.cpp`，按 64 分片） | 查询内，偏重（模糊要全词表 Myers，可达几十毫秒） |
| `parallel_scan`、索引池 IndexPool | `std::thread`，不经 TBB |
| `set_thread_limits` → `tbb::global_control(max_allowed_parallelism, search_slots)` | **进程级**：限 TBB 全部 worker |
| `bitcask_shutdown` / `TbbLifetime::release` → `tbb::finalize(handle, nothrow)` | **进程级**：拆整个 TBB 运行时 |

---

## 2. 编译期：TBB 从哪来

### 2.1 `BITCASK_TBB_PROVIDER = auto | system | bundled | prefix`

| 取值 | 行为 | 谁用 |
|---|---|---|
| `auto`（缺省） | 与今天逐项相同：Windows / TSan ⇒ `bundled`，其余 ⇒ `system` | 独立构建、Erlang 封装、其他下游 |
| `system` | `find_package(TBB <最低版本> CONFIG REQUIRED)`，CMake 缺省搜索路径 | Linux 发行版、BSD（含 S89 验过的 OpenBSD / FreeBSD） |
| `bundled` | `third_party/oneTBB` 现编，**恒为静态**（不随 `BUILD_SHARED_LIBS`，强制 `BUILD_SHARED_LIBS=OFF` 只作用于 oneTBB 子工程）+ PIC；头标 SYSTEM；**符号由本库自动藏掉（§4.3）**；所有权只认 `LIBRARY`（§4.1） | 想自带一份私有 TBB 的；Windows / TSan 缺省；Keelson 的回滚档（对应 `KEELSON_TBB_PROVIDER=static`） |
| `prefix` | 只在 `BITCASK_TBB_PREFIX` 下找：`find_package(TBB CONFIG REQUIRED PATHS ${BITCASK_TBB_PREFIX} NO_DEFAULT_PATH)`；找不到直接 FATAL_ERROR，**绝不退回系统那份** | **Keelson**，指向 `artifacts/native-build/[container-trixie/]runtime-<rid>/install` |

- **上层已定义 `TBB::tbb` 目标 ⇒ 直接用**（超级构建 / `add_subdirectory(libbitcask)` 的宿主先 `find_package` 过），报告来源为 `parent`。
- **兼容**：旧开关 `BITCASK_BUNDLED_TBB` 保留一个大版本；`BITCASK_TBB_PROVIDER=auto` 时才采纳它 ⇒ ON 映射 `bundled`、OFF 映射 `system`；
  显式来源与它矛盾 ⇒ **WARNING、以来源为准**（编码时由 FATAL 改：老构建目录的 CMakeCache 里普遍留着 `BITCASK_BUNDLED_TBB=OFF`，
  FATAL 会让每个老目录换来源都得先删缓存）。
  configure 输出一行 `libbitcask: oneTBB = <来源> <版本> (<static, private|shared>)`；**只给 `src/keydir/thread_limits.cpp` 一个 TU**
  加编译定义 `BITCASK_TBB_PROVIDER_NAME` 与 `BITCASK_TBB_PRIVATE`（编码时由「生成配置头」改：只有这一个 TU 读它，生成头会让
  换来源时全量重编；该 TU 同时关 PCH）
  （= `bundled`；`system` / `prefix` / `parent` 找到的 `TBB::tbb` 若是 `STATIC_LIBRARY` 导入目标——少见——也记为私有、按 `bundled` 同样处理：藏符号、只认 `LIBRARY`）。
  §4.1 的校验、§4.3 的隐藏、`bitcask_runtime_info()` 都按它。
- **版本**：`third_party/oneTBB` 升到 **v2022.1.0**（与 Keelson `KeelsonRuntime.cmake` 钉死版本一致 ⇒ `bundled` 与 `prefix` 编出的代码只差链接方式）。
  `system` / `prefix` 的最低版本 `BITCASK_TBB_MIN_VERSION`：**缺省为空（不限）**——编码时核定：发行版的 oneTBB 2021.x
  起 `task_scheduler_handle` / `finalize` 均已可用（OpenBSD / FreeBSD ports 分别是 2022.x / 2023.0），而真正要防的是
  「运行时比编译时旧」，由 §4.4 的运行期自检兜住；需要的打包者可自行设。
  Keelson 侧另有「运行时包版本 == 钉死版本」的校验，libbitcask 不重复钉死。
- **为什么 `bundled` 不再出共享版**：今天不设 `BUILD_SHARED_LIBS=OFF` 时编出的是共享 `libtbb.so.12` / `tbb12.dll`，与 Keelson 运行时包 / 发行版的**同名**；
  同一进程只会装一份（先装的赢），用到的是 2022.0 还是 2022.1 全凭运气。恒静态后这种撞名不再存在；想自带**共享** TBB 的用 `prefix` 指向自己装的 TBB 或用 `system`。
- **`bundled` 恒静态带来的变化**（编码时逐项处理，S90-1）：
  - **Windows**：不再产出 `tbb12.dll`，S37-5 里把 oneTBB 的 DLL 逐目标拉回 `bin/` 的那段删掉；oneTBB 官方不推荐静态，但 Keelson 的 win-x64 引擎在 P-23 前就是静态 TBB、真机验过；`/MD` 不受影响。属 Windows 缺省行为变化，写进 CHANGELOG。
  - **TSan**：用 bundled 是为了带插桩的 TBB，静态同样插桩，不受影响。
  - **`bitcask_static`（libbitcask.a / bitcask_static.lib）**：藏符号只在最终链成 `.so` 时生效；下游拿 `.a` 链自己的 `.so`（如 Erlang NIF）时，藏符号是下游最终链接的事（文档写明）。
    编码时核定 TBB 的目标文件是并进 `.a` 还是另装 `libtbb.a` 给下游，并保证下游拿到的就是这一份。
  - **测试**：`c_api_shutdown_test` 同时链 `bitcask_shared` 与 `TBB::tbb`，自己进一次并行段模拟「宿主常驻线程持 TBB 状态」并期望 BUSY；
    bundled 下测试程序里那份 TBB 与 libbitcask.so 里藏起来的那份是**两份**，模拟不成立 ⇒ 期望按来源分支（bundled 下该场景不存在，改断言「宿主的 TBB 不影响本库 shutdown」）。其余链 `bitcask_shared` 的测试逐个核是否也依赖同一份 TBB。

### 2.2 `prefix` 只是编译期参数；运行时怎么找到 TBB

`BITCASK_TBB_PREFIX` 只告诉 CMake 去哪找头文件 / `TBBConfig.cmake` / 链接用的库，产物里**不记这个路径**，运行时不需要任何配置或环境变量。
**原则：发布件里不出现任何绝对路径；装到哪里都能用。**

| 平台 | 机制 |
|---|---|
| Linux | 产物只记 `DT_NEEDED libtbb.so.12`（soname，无路径）。① 同目录（Keelson 平铺布局 `runtimes/<rid>/native/`）：`RUNPATH $ORIGIN`，加载时展开为 `libbitcask.so` 自己所在目录；② 不同目录（jar 缓存布局，每包各解到自己的缓存目录）：宿主先按全路径预装 `libtbb.so.12`（Keelson `NativeRuntime.ensureLoaded()`），glibc 解析 `DT_NEEDED` 时按 soname 命中已加载对象。 |
| macOS | 依赖记 `@rpath/libtbb.12.dylib`，`LC_RPATH @loader_path`；预装后 dyld 是否按 install name 复用**待核**（同 Keelson 现状，未在该平台跑过）。 |
| Windows | **没有 RPATH 概念**。导入表只记模块名 `tbb12.dll`；搜索顺序第 4 步是「已加载模块表（不论从哪个目录装的）」，应用目录是 `java.exe` 的目录而不是 `bitcask.dll` 的目录 ⇒ ① Keelson：先按全路径装 `tbb12.dll` 再装 `bitcask.dll`（imaging / doc 已是此法）；② 独立程序：`tbb12.dll` 放 exe 旁（S37-5 的 `bin/` 布局）或宿主预装。 |

### 2.3 构建目录里的绝对 RPATH 不许进发布件

CMake 缺省给构建树里的库写指向 TBB 前缀的绝对 RPATH，`cmake --install` 时才换成 `INSTALL_RPATH`。
而 Keelson 的 `bitcask-finish!` **直接从构建目录拷产物**、不走 install ⇒ 绝对路径会原样进发布件（编译机上恰好存在所以看不出来；
别的机器上先去探一个不存在的路径，最坏情况那个路径恰好有一份别的 TBB）。⇒

1. `prefix` / `parent` 来源下，`bitcask_shared` 设 `SKIP_BUILD_RPATH ON` + `INSTALL_RPATH $ORIGIN`（macOS `@loader_path`）+ `BUILD_WITH_INSTALL_RPATH ON`：
   构建树里的产物与装好的一致，不含任何绝对路径。`system` / `bundled` 保持 CMake 缺省（不改今天的行为）。
2. **测试可执行文件不受影响**：它们自己也直接链 `TBB::tbb`（`bitcask_cask` 对 TBB 是 PUBLIC），带构建期 RPATH 先装上 `libtbb.so.12`，
   之后加载 `libbitcask.so` 时按 soname 复用。测试程序不发布，带绝对路径无妨。
3. libbitcask 自测：`prefix` 构建的 ctest 加一条，`readelf -d libbitcask.so` 的 RUNPATH 只许 `$ORIGIN`（macOS `otool -l` 查 `LC_RPATH`）。
4. Keelson 侧兜底：`bitcask-finish!` 同样检查，出现绝对路径即拒出包（§5）。

---

## 3. 调查（2026-12-29，三轮）

环境：.13，8 核，系统 oneTBB 2022.1（与 Keelson 运行时包同版本）；第三轮另用本库 `third_party/oneTBB`（2022.0）现编静态库。
探针程序均在会话临时目录，跑完已删；以下数字每个场景重复 3 次以上，结论一致。

### 3.1 finalize：别人还在用时自己先释放，会怎样

**读源码**（oneTBB 2022.1 `src/tbb/governor.cpp` `finalize_impl`、`threading_control.cpp`、`global_control.cpp` 的 `lifetime_control`）：
- 每个 `task_scheduler_handle` 是 `lifetime_control` 列表里的一项；列表从空变非空时登记**一个**公开引用。
- `finalize`：① 调用线程若是外部线程且不在并行区里，先 `auto_terminate` 清掉**它自己**的线程局部状态；② 把本 handle 从列表摘掉；
  列表仍非空（还有别的 handle）⇒ 立即返回 false；③ 否则带 `blocking_terminate` 释放那个公开引用：仍有别的公开引用
  （已初始化的 `task_arena`、活着且用过 TBB 的外部线程）⇒ 返回 false；都没有 ⇒ 等 worker 全部退出、销毁运行时，返回 true。
- 源码里有 TODO：「it is unsafe when finalize is called concurrently and further library unload」。

**实测**：

| 场景 | finalize 结果 | 对别人的影响 |
|---|---|---|
| A. 别人（相当于 krt）也持 handle，另一引擎在别的线程满载 | **false，0.01 ms** | 照常跑；之后最后一个持 handle 方 finalize ⇒ true，线程数回到 1 |
| B. 无别的 handle，另一引擎的 arena 在忙 | false，0.01 ms | 照常跑；**但之后没人能收 worker**：另一引擎用完后进程里还剩 8 条线程 |
| C. 另一线程用过 TBB（隐式 arena），线程还活着 | false | 无 |
| D. 自己是最后一个 | true，约 1 ms，worker 全收 | 之后别人再用 ⇒ 自动重建运行时；之前设的 `global_control` 上限仍生效 |
| E. 调用线程自己用过 TBB | true | 调用线程自身的线程局部状态被 finalize 顺手清掉 |
| F2. 两个 handle 在不同线程同时 finalize | 恰好一 true 一 false，worker 全收 | 正常 |
| **G. 外部线程只经显式 `task_arena::execute` 用过 TBB，arena 已 terminate，线程仍活着** | **false** | 无。**这正是 Keelson 里调 bitcask 的 JVM 线程** |
| G 续：那线程退出后再拿新 handle finalize | **true，但线程数 2–3 而非 1** | 运行时已在后台被非阻塞地拆掉，新 handle 看到「运行时不存在」就直接返回 true——**返回 true 不等于 worker 已收回** |

**结论**：
- finalize 对其他使用方**没有伤害**：只撤自己的引用，别人还在用就 0.01 ms 返回 false。
- 共用一份 TBB 时 false 是常态（宿主的 handle、别的引擎的 arena、常驻 JVM 线程都挡住）。
- 漏洞在「没有一个固定的最终负责人」：B / G 续里最后一个引用是非阻塞释放的，worker 没人 join；之后的 finalize 还会误报 true。
  ⇒ 必须由**一个**从头到尾持 handle 的一方在最后阻塞 finalize（Keelson = krt，§5）。
- G 在今天就存在、与是否共用无关：只要还有活着的宿主线程进过本库并行段，`bitcask_shutdown` 就 BUSY（C API 注释已写明「.NET / JVM 线程池里的常驻线程是典型违例」）。
  `CApiShutdownTest` 能过是因为只有调用线程碰过 TBB（场景 E）。

### 3.2 arena 还是「global」：会不会更安全、会不会浪费

**前提纠正**：进程里只有**一个** TBB worker 池（上限由 `global_control(max_allowed_parallelism)` 定，缺省核数 − 1）。
arena 不持有线程，只是调度单位（槽位 + 任务队列），worker 按需求在各 arena 间流动。
所谓「用 global」其实是用**调用线程自己的隐式 arena**（每个外部线程各一个，并发上限 = 核数）。

| | 显式 arena（本库自建） | 隐式 arena（「global」） |
|---|---|---|
| 并发上限 | N，**所有调用方合计** | 每个调用线程各自到核数；k 个线程同时调 ⇒ 要 k × 核数 个槽 |
| 优先级 | 可设 `priority::low` | 固定 normal |
| 满了 | **调用方阻塞排队** | 不会满，调用线程总能自己干活 |
| 与 finalize | `terminate()` 前一直挡 finalize | 随线程寿命挡 finalize（G） |

**实测**：

| 开销 | 每次 |
|---|---|
| 进入空 arena（`arena.execute`） | 0.024 µs |
| `this_task_arena::isolate` | 0.005 µs |
| 64 个轻任务 `parallel_for`：隐式 / 显式 arena | 3.47 / 3.32 µs |
| 一批重任务：隐式 / 显式 arena | 2216 / 2224 µs |

| 线程数 | 进程线程数 |
|---|---|
| 只用过一个 `arena(4)` | 4 |
| 先后用过两个 `arena(4)` | **7**（前一个 arena 的 worker 还没离开，后一个的需求又拉起新线程；建出来的线程常驻） |
| 再跑一次隐式 arena 的 `parallel_for` | 8（核数） |

| 排队 | 耗时 |
|---|---|
| 单查询 `execute` 进一个正被批量占满的 `arena(2)` | **682 / 687 ms** |
| 同样的活在调用方当前 arena 里 `isolate` 跑 | **0.7 / 0.6 ms** |

**结论**：
- arena 本身开销可忽略，不额外建线程；但**线程峰值按各 arena 需求累加**，本库每多一个 arena 峰值可能再加 N。arena 只限并发（CPU），**硬性限线程数只有 `global_control`**。
- 「一律走显式 arena」**不更安全**：arena 满时调用方排队，单查询会被卡在批量后面近千倍。现有 n == 1 不进 Search 池的快路径正是避开了它。
- 查询内的三处并行（短语、HNSW 精排、通配 / 模糊）**可以用「global」，被别人抢了也无所谓**：调用线程总会自己干活 ⇒ 一定推进，最坏退化成串行；
  注释写明并行 / 串行逐字节同果；都有规模阈值；塞进共享 arena 反而排队。
- 但要加 `this_task_arena::isolate`（5 ns）：等待 `parallel_for` 的线程会偷**同一 arena** 的别的任务做。宿主若在**自己的 TBB 任务里**调本库，
  本库线程可能偷到宿主的长任务（延迟尖刺），偷到的任务若要同一把锁还会死锁。今天 Keelson 从 JVM 线程调，碰不到；便宜，当保险。
- 原设计「计算 arena + 去掉 `global_control`」**撤回**：会排队、会让线程峰值翻倍，且在本库独占 TBB 时根本不必去掉 `global_control`。

### 3.3 libbitcask 静态链 TBB、进程里别的都是动态 TBB

模拟：本库 `third_party/oneTBB` 2022.0 编静态库链进一个模拟 libbitcask 的 `.so`，分「藏符号」（`-fvisibility=hidden` + `--exclude-libs,ALL`，同 Keelson）
与「不藏」（同 libbitcask 自己的 CMake 编出来的样子：**导出了 630 个 `tbb::detail::r1` 符号**）；宿主与另一个模拟引擎链系统共享 TBB 2022.1。

| 场景 | 模拟 libbitcask 实际用的 TBB | 宿主设上限 2 后它看到的上限 | 线程数 | `TBB_VERSION=1` 版本块 |
|---|---|---|---|---|
| 藏符号，`RTLD_LOCAL` | 自己的 2022.0 | **8（看不到）** | **15**（两池各 7 worker） | **2** |
| 不藏，`RTLD_LOCAL` | **被宿主的 2022.1 顶替** | 2 | 8 | 1 |
| 不藏，`RTLD_GLOBAL` | 被宿主的 2022.1 顶替 | 2 | 8 | 1 |
| 藏符号，先装它、后装动态链 TBB 的其它引擎 | 2022.0；其它引擎 2022.1，各用各的 | — | 16 | 2 |
| **不藏，先以 `RTLD_GLOBAL` 装它、后装其它引擎** | 2022.0；**其它引擎被劫持到它里面的 2022.0**（明明按 2022.1 编、链的 `libtbb.so.12`） | — | 8 | 1 |

吞吐：两边各跑等量纯 CPU 任务，两池 212–257 ms vs 一个共享池 211–254 ms（差 0–7%）。

**结论**：
- **藏好了 = 两套独立 TBB，能用，代价**：① 线程翻倍、同时满载超订（worker 空闲先自旋，抢对方 CPU ⇒ 吞吐只差几个百分点，延迟会抖）；
  ② 宿主的统一上限管不到本库（看到的是 8），本库的 `global_control` 也只管自己那份 ⇒ `HOST` 所有权无意义；
  ③ 宿主的 finalize 拆不到本库那份；本库 worker 跑的是本库 `.so` 里的代码 ⇒ 卸载前必须本库自己 finalize（`LIBRARY` 模式），G 的问题照旧；
  ④ **TBB 对象绝不能跨边界**：C API 不传，没问题；但 C++ 公开头里有 TBB 类型（`inverted.hpp` 的 `concurrent_hash_map`、`cask.hpp` 经 `thread_pool.hpp` 的 `concurrent_queue`），
  跨 `.so` 用 C++ 接口的宿主按共享 TBB 编、对象在本库那份里分配 ⇒ 两份运行时的内存 / 状态混用 ⇒ 堆损坏（整体静态链进同一个二进制，如 Erlang NIF，不受影响）；
  ⑤ 两份版本可不同（2022.0 + 2022.1 实测共存正常），但单实例守卫会看到 2 块；
  ⑥ 静态那份没 finalize 就退出进程，worker 可能还在跑而静态对象已析构——oneTBB 官方文档列为静态链接风险；60+ 次未复现，但风险存在。
- **没藏 = 互相顶替（真正的隐患）**：ELF 上 `.so` 里缺省可见的函数参与全局符号解析，「谁先进全局符号表谁赢」：
  被顶替时本库按 2022.0 头编、跑在 2022.1 上（这次碰巧能跑：头文件调的入口全是导出函数，全被绑到宿主那份）；版本反过来就可能缺函数 / 行为不一致。
  劫持别人时，别的引擎跑在本库的旧 TBB 上，Keelson 的 `krt_check_tbb` 会报「TBB 太旧」，错误出在一个看似与 bitcask 无关的地方。
  触发不一定要 `RTLD_GLOBAL`：C/C++ 程序**链接时**直接依赖 libbitcask.so，它的符号本来就在全局符号表里。JVM `System.load` / FFM、Python ctypes、Erlang 缺省 `RTLD_LOCAL`，相对安全。
- **平台**：Windows 的 DLL 按模块名绑导入、macOS 缺省两级命名空间，都不会顶替（静态那份恒独立，等同「藏好了」）；问题只在 Linux / BSD 等 ELF 平台。

---

## 4. 方案

### 4.1 运行期：TBB 归谁管（约定式，初始化时声明一次）

```c
typedef enum {
    BITCASK_TBB_OWNER_LIBRARY = 0,   /* 缺省：本库管（今天的行为） */
    BITCASK_TBB_OWNER_HOST    = 1    /* 宿主管：本库不碰进程级设置、不 finalize */
} bitcask_tbb_owner_t;

typedef struct {
    uint32_t            struct_size;     /* 扩展用；bitcask_runtime_options_init 填 */
    bitcask_tbb_owner_t tbb_owner;
    size_t              index_workers;   /* 并入现有 set_thread_limits 的两个值 */
    size_t              search_slots;
} bitcask_runtime_options_t;

BITCASK_API void            bitcask_runtime_options_init(bitcask_runtime_options_t* opts);
BITCASK_API bitcask_error_t bitcask_runtime_configure(const bitcask_runtime_options_t* opts, bitcask_fault_t* fault);

typedef struct {
    uint32_t struct_size;
    int      index_pool_joined;   /* 索引池 / 维护线程已 join */
    int      arenas_released;     /* Search 池已 terminate */
    int      tbb_state;           /* BITCASK_TBB_FINALIZED / BITCASK_TBB_STILL_REFERENCED / BITCASK_TBB_HOST_OWNED */
} bitcask_shutdown_report_t;

BITCASK_API bitcask_error_t bitcask_shutdown_ex(bitcask_shutdown_report_t* report, bitcask_fault_t* fault);
/* bitcask_shutdown(fault) == bitcask_shutdown_ex(NULL, fault)，语义不变 */
```

```c
typedef struct {
    uint32_t            struct_size;
    const char*         tbb_provider;    /* "bundled" / "system" / "prefix" / "parent"（静态字符串） */
    int                 tbb_private;     /* 1 = 私有静态 TBB（bundled 或找到的是静态库）：所有权只认 LIBRARY */
    int                 tbb_interface_compiled;  /* TBB_INTERFACE_VERSION */
    int                 tbb_interface_runtime;   /* TBB_runtime_interface_version() */
    bitcask_tbb_owner_t tbb_owner;       /* 当前生效的所有权 */
    int                 frozen;          /* 1 = 已冻结 */
} bitcask_runtime_info_t;

BITCASK_API void bitcask_runtime_info(bitcask_runtime_info_t* info);   /* 宿主据此决定传什么，Keelson 出包检查也可核 */
```

- **冻结**：同 `set_thread_limits`，「第一个用到 TBB 的人定终身」；冻结后再改所有权 ⇒ `BITCASK_ERR_INVALID_OPTION`（fault 注明生效值）。
  `bitcask_set_thread_limits` 保留，等价于只改两个线程值的 `configure`。
- **shutdown 不加模式参数**：所有权已在初始化声明，shutdown 再传一次就有两个来源、可能矛盾；`_ex` 只**报告**做了什么。
- **按来源允许的所有权**：

  | 编译期来源 | TBB 形态 | 允许的所有权 | 缺省 |
  |---|---|---|---|
  | `bundled` | 静态，本库自动藏符号 | 只有 `LIBRARY` | `LIBRARY` |
  | `system` / `prefix` / `parent` | 共享（找到的是静态库 ⇒ 按 `bundled`） | `LIBRARY` 或 `HOST` | `LIBRARY` |

- **私有 TBB 下 configure 的行为**：本库必然自己管 TBB，所有权这一项实际不起作用，但 **configure 不是空函数**：
  `index_workers` / `search_slots` 照常生效（configure 合并了 `set_thread_limits`）；`tbb_owner = LIBRARY` 接受（= 不调）；
  `tbb_owner = HOST` ⇒ **`INVALID_OPTION`**，fault 写明「本构建自带私有 TBB，宿主的上限和 finalize 管不到它」。
  **不静默忽略**：否则 Keelson 回滚 static 档却忘了改传 `LIBRARY` 时，会以为 krt 的上限管着 bitcask、krt 的 finalize 能收 bitcask 的线程，两样都不成立且无任何报错；
  与 `bitcask_set_thread_limits`「不静默忽略」的既有约定一致。宿主可先 `bitcask_runtime_info()` 看 `tbb_private` 再决定传什么。
- C++ 侧同形：`bitcask::RuntimeOptions` / `bitcask::configure_runtime()` / `bitcask::runtime_info()`；`TbbLifetime` 在 `HOST` 下为空操作。

**缺省与典型用法**：宿主不调 configure ⇒ `LIBRARY`，与今天逐字相同。`LIBRARY` 的意思是「由本库负责」，**不要求进程里只有本库在用 TBB**：
宿主什么都不调时本库**不会主动碰进程级 TBB 设置**——`global_control` 只在 `search_slots` 非 0 时才建（缺省 0）；`finalize` 只在 `bitcask_shutdown` 里调，
宿主也在用同一份时按 §3.1 只是立即返回 false ⇒ shutdown 报 BUSY（「不能卸载」的提示，库仍可用），不伤宿主。不自动判断宿主是否在用 TBB：
oneTBB 没有公开接口查「进程里还有谁在用」，且宿主可能在本库初始化之后才开始用 ⇒ 由宿主明说。

| 宿主 | 编译期来源 | 所有权 |
|---|---|---|
| 普通程序、Erlang 封装（不用 TBB 或不在意） | `auto` | 不调 configure（`LIBRARY`） |
| 自己也用系统 TBB、想统一管理的 C++ 程序 | `system` | `HOST` |
| Keelson 正式使用 | `prefix`（运行时包） | `HOST` |
| Keelson 回滚档 | `bundled` | `LIBRARY`（传 `HOST` 报错） |

| | `LIBRARY`（缺省，同今天） | `HOST` |
|---|---|---|
| `search_slots` | 定 Search 池大小，**并用 `global_control` 硬限线程数**（本库独占 TBB，硬限合理，也是兑现「压到 4 条」唯一办法） | 只定 Search 池大小（本库批量查询的并发）；**不建 `global_control`**，总上限由宿主设（Keelson `krt_set_max_threads`），同样作用到本库所有 arena |
| 查询内并行 | 调用方当前 arena + `isolate`（§4.2），受全局上限约束 | 同左，受宿主上限约束 |
| `bitcask_shutdown` | 停索引池 → terminate Search 池 → `finalize`；false ⇒ BUSY（同今天） | 停索引池 → terminate Search 池 → **不拿 handle、不 finalize** → OK（`tbb_state = HOST_OWNED`） |
| 能否安全卸载 libbitcask | finalize 成功后 | 返回 OK 即可：TBB worker 里已无本库代码，线程局部状态属于 libtbb，libtbb 由宿主持有、不随之卸载 |
| 运行时版本自检（§4.4） | 有 | 有 |

### 4.2 并行策略：只加 `isolate`，不新增 arena

- 批量查询 `parallel_for_queries`：保留显式 Search 池（限流排队是本意），n == 1 快路径保留。
- 查询内三处（短语评分、HNSW 精排、通配 / 模糊 `parallel_reduce`）：留在调用方当前所在的 arena（隐式 arena，或在 Search 池任务内时即 Search 池），
  外面包 `tbb::this_task_arena::isolate`。不进共享 arena（§3.2 排队实测）。
- 不新增「计算 arena」、不去掉 `LIBRARY` 下的 `global_control`（§3.2 结论）。
- 新测：「单查询不被批量卡住」——Search 池被批量占满时，一条单查询（含查询内并行）的延迟与空闲时同量级，防止以后有人把它改回共享 arena。

### 4.3 私有静态 TBB：本库自己藏符号

- 条件：`BITCASK_TBB_IS_PRIVATE`（`bundled`，或 `system` / `prefix` / `parent` 找到的是静态库）。不再依赖下游像 Keelson 那样记得自己加参数。
- 概念：Linux 上没加 `static` 的 C/C++ 函数缺省全部导出到动态符号表，动态链接器按名字找实现、同名时「谁先进全局符号表用谁的」；
  静态链进来的 TBB 几百个内部函数（实测 630 个 `tbb::detail::r1::*`）也跟着导出 ⇒ 与进程里的 `libtbb.so.12` 同名串用（§3.3）。
  「藏」= 把它们改成局部符号，只留 `bitcask_*`：本库调 TBB 在链接时就绑死自己那份，别人也看不到、拿不走。
- ELF（Linux / BSD）：`bitcask_shared` 加版本脚本（`global: bitcask_*; local: *;`）+ `-Wl,--exclude-libs,ALL`；
  macOS：`-exported_symbols_list`（只列 `_bitcask_*`）；Windows：本来只导出 `BITCASK_API`，不改。
- libbitcask.so 只对外提供 C API；按 Keelson 出包检查，导出面今天就只有 `bitcask_*` 与少量 `std::` 模板实例 ⇒ 加版本脚本不影响现有用户
  （编码时先 `nm -D` 核 `std::` 实例是否有人依赖；一律收成局部最干净）。
- ctest：`nm -D --defined-only libbitcask.so` 不得含 `tbb::detail::r1` 符号（ELF）；macOS 同理用 `nm -gU`。
- 文档写明：**跨 `.so` 用 C++ 接口，必须与本库共用同一份共享 TBB**；私有静态 TBB（`bundled`）下只能用 C API；
  下游拿 `bitcask_static`（`.a`）链自己的 `.so` 时，藏符号由下游最终链接负责。

### 4.4 运行时版本自检

- 首次用到 TBB 的入口（建 Search 池、首个带 search 的 `bitcask_open`、`configure` 冻结时）比较 `TBB_runtime_interface_version()` 与编译时 `TBB_INTERFACE_VERSION`：
  运行时更旧 ⇒ 开库失败，fault 码新增 `BITCASK_ERR_TBB_TOO_OLD`（C API 只追加），detail 带两边版本号。
- 场景：预装失败、动态链接器退到系统路径抓到发行版的旧 `libtbb.so.12`；Windows 宿主先装了别人的 `tbb12.dll`；`bundled` 共享与别的同名 `libtbb.so.12` 撞名。
  与 Keelson `krt_check_tbb` 同口径，但对 `system` / `prefix` 都有用、不依赖 Keelson。

### 4.5 CRT（Windows，待真机）

libbitcask 在 Windows 上是 `/MD`，Keelson 运行时包的 `tbb12.dll` 是 `/MT`。跨 DLL 只走 TBB 自己的 ABI，分配 / 释放都在 `tbb12.dll` 内部成对完成
（`r1::allocate_memory` / `deallocate_memory`），按理可以混用；任务体里的异常不让逃进 TBB（编码时逐处核）。**Windows 真机未验**，归入 Keelson P-24 一并跑。

编码时按 oneTBB v2022.1.0 源码核过（2026-12-28，无 Windows 真机）：bundled 静态 tbb 是本项目的子工程，继承 `CMAKE_MSVC_RUNTIME_LIBRARY`，
与 bitcask.dll 同一 CRT；`_export.h` 在 Windows 下 `TBB_EXPORT` 为空（导出走 .def），静态消费无 `dllimport` 问题；静态构建不编 `DllMain`，
但 `governor::init_external_thread` 在 `!__TBB_DYNAMIC_LOAD_ENABLED` 下注册 `thread_local` 析构器，外部线程退出时照样释放线程局部状态。
MSVC 实编 / ctest 交给 CI `windows-msvc` 门控 job。

### 4.6 调研结论（S90-10，2026-12-28）：`enqueue` 也登记调用线程 ⇒ 不立项

设想：让宿主线程完全不进 TBB——查询内并行改成 `enqueue` 给本库、宿主线程只等结果 ⇒ 宿主线程不留线程局部状态，常驻线程池也不挡 finalize。

探针（.13，系统 oneTBB 2022.1；主线程持 handle、建并 initialize 一个 `arena(2)`；外部线程做一件事后挂起不退出；主线程等任务完成、
`arena.terminate()`，再 `finalize(nothrow)`）：

| 外部线程做的事 | 线程仍存活时 finalize | 线程退出后新 handle finalize |
|---|---|---|
| `arena.enqueue(f)` | **false** | true |
| `arena.enqueue(f)`，f 里再 `parallel_for` | false | true |
| `arena.execute(f)`（对照） | false | true |
| 只调 `this_task_arena::max_concurrency()` | true | — |
| 什么都不碰；由**主线程** enqueue（对照：排除 arena 残留） | true | — |

⇒ `task_arena::enqueue` 与 `execute` 一样会给调用线程登记 TBB 线程局部状态（提交任务就要进 arena 的任务池）。想让宿主线程
「不碰 TBB」只能在 TBB 之外再加一层自有线程（`std::thread` + 队列）转手，每次查询多两次线程切换，且只是把 G 的问题从宿主线程
挪到本库线程（本库线程可控、shutdown 能 join——但 `HOST` 约定已经覆盖了需要 finalize 的宿主）。**不立项**；`LIBRARY` 下的 G 仍按
§3.1 处理：文档写明前置条件，finalize 失败返回 `BUSY`、不卸载。

---

## 5. Keelson 侧配套（P-23e，libbitcask 发版之后，不在本仓）

- 构建：`native.clj` 的 `bitcask-flags` 把 `-DBITCASK_BUNDLED_TBB=ON` 换成 `-DBITCASK_TBB_PROVIDER=prefix -DBITCASK_TBB_PREFIX=<runtime 安装前缀>`；点名 bitcask 时先编 `runtime`。
  回滚档 `KEELSON_TBB_PROVIDER=static` ⇒ `-DBITCASK_TBB_PROVIDER=bundled`。
- 守卫：`bitcask-finish!` 反过来——**必须** NEEDED `libtbb.so.12`、自身**不许**定义 TBB 符号；RUNPATH 只许 `$ORIGIN`（macOS `LC_RPATH` 只许 `@loader_path`）；
  Windows `dumpbin /dependents` 白名单加 `tbb12.dll`。
- 装载：`BitcaskNative` 静态初始化里先 `NativeRuntime.ensureLoaded()`；`modules/clj-bitcask` 的 `deps.edn` 加 `im.ttalk/clj-native-runtime`。
- 所有权：开库前调 `bitcask_runtime_configure(tbb_owner = HOST)`（回滚 static 档时传 `LIBRARY`）；`search_slots` 只代表 bitcask 批量查询并发，进程总上限走 `krt_set_max_threads`。
- **krt 当唯一的最终负责人**（§3.1 结论）：`ensureLoaded()` 时就持一个 `task_scheduler_handle`；新增 `krt_shutdown()` 在最后阻塞 finalize，并报告 worker 是否真收回。
  krt 一直持着 handle ⇒ 各引擎的 finalize 永远是场景 A（立即返回、无副作用），B / G 续的「没人收 worker」「误报 true」都堵上。
- **关闭顺序**：先停会调用各引擎的执行器（让碰过 TBB 的线程退出）→ 各引擎 shutdown（`bitcask_shutdown` 在 `HOST` 下返回 OK）→ 最后 `krt_shutdown`。
  退不掉的线程（如 JVM 公共池）会让 `krt_shutdown` 如实报「未拆」；到 JVM 退出也无妨（libtbb 不会在进程退出前被卸载）。拆除按此串行，不并发（oneTBB 源码 TODO）。
- 单实例守卫：扩到「bitcask + imaging 同进程」，`TBB_VERSION=1` 下恰好 1 块；回滚 static 档时期望值改成 2。
- 构建记录 `bitcask-build.txt` 加 `tbb runtime 2022.1.0 (shared)` 行，`bb native-jar` 核与 runtime 版本一致。

---

## 6. 任务拆分（TASK.md S90）

| 项 | 内容 |
|---|---|
| S90-1 | CMake `BITCASK_TBB_PROVIDER`（auto / system / bundled / prefix + parent）、`BITCASK_TBB_PREFIX`、`BITCASK_TBB_MIN_VERSION`；旧开关映射；configure 报来源；单 TU 编译定义 `BITCASK_TBB_PROVIDER_NAME` / `BITCASK_TBB_PRIVATE`；**`bundled` 恒静态**（删 Windows `tbb12.dll` 拉回 `bin/` 的逻辑；核 `bitcask_static` 怎么带 TBB） |
| S90-2 | `third_party/oneTBB` 升 v2022.1.0；三种来源各编一遍 |
| S90-3 | 查询内三类并行（四个调用点：短语 parallel_for、HNSW 精排 parallel_for、通配 / 模糊各一个 parallel_reduce）经 `detail::intra_query_parallel` 包 `this_task_arena::isolate`；「单查询不被批量卡住」延迟测试 |
| S90-4 | 所有权约定：`bitcask_runtime_options_t` / `bitcask_runtime_configure` / `bitcask_shutdown_ex`（+ C++ 同形）；`HOST` 下不建 `global_control`、不 finalize、`TbbLifetime` 空操作；私有 TBB + `HOST` ⇒ `INVALID_OPTION`（不静默忽略）；`bitcask_runtime_info()`（来源 / 是否私有 / 两边接口版本 / 生效所有权 / 是否冻结） |
| S90-5 | 运行时版本自检 + `BITCASK_ERR_TBB_TOO_OLD` |
| S90-6 | `prefix` / `parent` 下 `bitcask_shared` 只带 `$ORIGIN` / `@loader_path`；ctest 查 RUNPATH 无绝对路径 |
| S90-7 | 私有 TBB（`bundled` 或找到静态库）时 `bitcask_shared` 自动藏符号（版本脚本 + `--exclude-libs,ALL` / macOS 导出表）；ctest 查无 `tbb::detail::r1` 导出 |
| S90-8 | 回归矩阵：`prefix`（把 `third_party/oneTBB` 按共享库装进临时前缀模拟 Keelson 运行时包）全量 ctest + `TBB_VERSION=1` 单实例；`HOST` 测试（宿主持 handle 与 arena、bitcask shutdown 返回 OK、宿主之后 finalize 成功）；`LIBRARY` 下现有线程数 / shutdown 测试；`c_api_shutdown_test` 按来源分支（bundled 下测试程序与 libbitcask.so 各一份 TBB）；bundled 下 configure 传 `HOST` 报错的测试；`system` / `bundled` 照跑；OpenBSD / FreeBSD `system` 编译不回归；Windows（bundled 不回归、`/MD` 链 `/MT` 的 `tbb12.dll`）待真机 |
| S90-9 | 文档：README 构建选项与所有权约定（来源 × 所有权表、缺省与典型用法）、Windows 不再带 `tbb12.dll`、`bitcask_static` 下游自行藏符号、C API 注释（`set_thread_limits` / `shutdown` / 新接口）、C++ 接口跨 `.so` 的 TBB 边界、CHANGELOG |
| S90-10（调研） | `LIBRARY` 下避开 G：探针核 `task_arena::enqueue` 是否给调用线程登记线程局部状态——**会**，不立项（§4.6） |

**次序**：S90-1 / 2 / 6 / 7 是纯构建、低风险，先做；S90-3 改动小；S90-4 / 5 依赖 S90-1 的编译定义；S90-8 收尾。全部缺省行为不变 ⇒ 可先于 Keelson 发版，Erlang 封装与其他下游零改动。

## 7. 不做

- 不改 oneTBB 的输出名（Keelson【问 2】结论：v1 用上游原名，改名留作构建开关）。
- 不带 tbbmalloc（Keelson【问 7】：v1 不带）。本库代码不用 `scalable_allocator`；`bundled` 是 `EXCLUDE_FROM_ALL`，只编被链到的 `tbb` 目标，tbbmalloc 不会被编出。
- 不在 libbitcask 里钉 TBB 的 SHA / 下载（Keelson 自己钉；本仓用子模块）。
- 不新增「计算 arena」、不在 `LIBRARY` 下去掉 `global_control`（§3.2）。
- 不在 shutdown 上加所有权参数（§4.1）。
- `bundled` 不再出共享版（同名 `libtbb.so.12` / `tbb12.dll` 撞名，§2.1）；要自带共享 TBB 用 `prefix` / `system`。
- 私有 TBB 下 configure 不做成空函数、`HOST` 不静默忽略（§4.1）。
