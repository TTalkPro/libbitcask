# S37-4：3.20 → 3.21。合并静态库改用 `$<TARGET_OBJECTS:>` 取 STATIC 目标的对象
# 文件（替代原 bash+ar 脚本），该用法自 3.21 起才不限于 OBJECT 库。
cmake_minimum_required(VERSION 3.21)
# 版本单一真源（S12-7）：project(VERSION ...) 是唯一手写版本处。
# 库 SOVERSION 与 C API bitcask_version_* 均从此派生，杜绝三处手工同步漂移。
project(libbitcask VERSION 15.4.5 LANGUAGES CXX)

# ---------------------------------------------------------------------------
# ⚠️ 本文件（连同 tests/ 与 bench/ 的两份）一律用 `PROJECT_SOURCE_DIR` /
#    `PROJECT_BINARY_DIR` 定位自己的东西，**不用 `CMAKE_SOURCE_DIR` /
#    `CMAKE_BINARY_DIR`**。
#
# 两者在**独立构建时完全等价**，所以这不是风格问题，是「能不能被别人
# add_subdirectory」的问题：被嵌入时 `CMAKE_SOURCE_DIR` 指的是**下游的仓库根**，
# 于是 `${CMAKE_SOURCE_DIR}/third_party/zlib` 找去了下游的树里，configure 期报
#
#     third_party/zlib 未初始化。请运行: git submodule update --init third_party/zlib
#
# —— 而子模块明明检出了，错的是找它的路径。这条错误消息**指向了错的原因**，
# 是最贵的那一类。
#
# ⚠️ 下游**不能**在自己那边绕过去：CMake 进入子目录作用域时会重新设
#    `CMAKE_SOURCE_DIR`，父作用域覆盖它无效；而唯一能在子目录里改它的注入点
#    （`CMAKE_PROJECT_<name>_INCLUDE`）会连带让本项目的 `PROJECT_IS_TOP_LEVEL`
#    判成真，进而污染下游的构建目录（实测：下游的 CMakeCache.txt 被换成了本项目
#    的）。所以这件事**只有在这里能修**。
#
# 加新路径时照抄这条：`PROJECT_SOURCE_DIR`，不是 `CMAKE_SOURCE_DIR`。
# ---------------------------------------------------------------------------

# 由 project 版本生成 C API 版本头（configure 时展开 @PROJECT_VERSION*@）。
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/c_api/bitcask_version.h.in"
    "${CMAKE_CURRENT_BINARY_DIR}/generated/bitcask_version.h"
    @ONLY)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")
include(BitcaskSanitizers)

enable_testing()

# ---------------------------------------------------------------------------
# S37-4：MSVC 全局必需项。**目录作用域，且必须在任何 add_library /
# add_subdirectory 之前**——目录级编译选项在 target 创建时固化，放晚了
# third_party（ICU / googletest / benchmark）拿不到。
#
# 这三项是设计稿 §1.1「编译第一天必炸」的全部：
#
# ① /utf-8 —— 187 个源文件中 181 个含中文注释/字符串。不给此项，MSVC 按系统
#    ANSI 代码页（本机 936/GBK）解析源码：中文注释末字节若落在 0x5C（'\'），
#    会把下一行**续接进注释**吃掉真实代码，报出 C2001/C4819 且行号指向别处。
#    等价于 /source-charset:utf-8 /execution-charset:utf-8。
# ② NOMINMAX + WIN32_LEAN_AND_MEAN —— windows.h 的 min/max 函数式宏 vs 全库
#    94 处 std::min/std::max。**全局定义而非只在移植层给**：windows.h 只准进
#    移植层 TU，但第三方头（TBB / googletest）也可能间接引入，全局定义才封死。
# ③ /EHsc —— 全库异常安全契约依赖 RAII 跨异常析构（SeqGate 写窗口、C API
#    try_call、各类锁/句柄守卫）。无展开时 MSVC 不析构异常跨过的局部对象，
#    SeqGate 会把序号留在奇数、读者永久自旋；同时 _CPPUNWIND 未定义会连带
#    让 oneTBB 进入 TBB_USE_EXCEPTIONS=0，单参 finalize 消失（S47）。不能
#    依赖 CMake 默认 flags——下游嵌入或显式清空 flags 时必须仍然成立。
# ④ /bigobj —— C++23 重模板 + segment.hpp 一类大 TU 会超过 COFF 的 65279 段上限。
#
# 附带的一致性开关（设计稿 §1.2 末行）：
# - /permissive- —— 关闭 MSVC 的宽松模式，两阶段名字查找与 GCC/Clang 对齐，
#   否则模板里的错误要到 Windows 实例化时才暴露。
# - /Zc:preprocessor —— 传统 MSVC 预处理器对 __VA_ARGS__ 的展开与标准不符
#   （整包当一个参数），库内可变参宏在其下行为会漂。
# - /Zc:__cplusplus —— 不给此项 MSVC 恒报 __cplusplus == 199711L，任何按该宏
#   分支的代码（含标准库探测）会走错分支。
# ---------------------------------------------------------------------------
if(MSVC)
    add_compile_options(/utf-8 /bigobj /EHsc /permissive- /Zc:preprocessor /Zc:__cplusplus)
    add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN)
    # MSVC 对 std::fopen / strdup 报 C4996「不安全，请改用 fopen_s」。这两个
    # 都是**标准/POSIX 明文规定**的函数，弃用是微软单方面的；改用 _s 变体会
    # 让代码只能在 MSVC 上编。故按其自己的文档关掉这两类噪音，而不是改代码。
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_WARNINGS)
endif()

if(MSVC)
    # ---------------------------------------------------------------------
    # S37-6：CRT 模型检查。**要求全进程共用一份 CRT（/MD），这是默认值。**
    #
    # `/MT` 下每个模块各带一份静态 CRT、**各有一份自己的堆与 fd 表**。而本库的
    # **C++ API 本就不是模块边界**——只有 C API 是。W5 之后仍跨界的是：
    #   - io::File::pread 返回 std::vector（库这侧分配、调用方析构）→ 跨堆 free。
    # （两处 FILE* 跨界已在 W5 消除：io.hpp 现在只交换内核句柄，FILE* 的生成与
    #  拆解由 detail/file_util.hpp 的 inline adopt_stream / stream_handle 在调用方
    #  模块内完成。）
    # 在 /MT + 多模块（尤其是 bitcask.dll）下，跨堆释放会触发 CRT 的
    # invalid-parameter handler → __fastfail：**进程无声消失、
    # 退出码 0xC0000409、terminate/abort 钩子都不触发**，现场只剩一个退出码。
    # （该状态码名为 STACK_BUFFER_OVERRUN，与栈无关，只是 CRT 致命退出的统一出口。）
    #
    # 给的是**告警而非硬错**：纯静态、单模块的 /MT 构建（整个进程一份 CRT），
    # 以及「跨模块但只经 C API」都成立；会出事的是「/MT + 跨模块传 C++/CRT 对象」。
    # ---------------------------------------------------------------------
    if(CMAKE_MSVC_RUNTIME_LIBRARY AND
       NOT CMAKE_MSVC_RUNTIME_LIBRARY MATCHES "DLL")
        message(WARNING
            "libbitcask: CMAKE_MSVC_RUNTIME_LIBRARY=${CMAKE_MSVC_RUNTIME_LIBRARY} "
            "选的是静态 CRT(/MT)。本库的 C++ API 会按值返回 STL 容器"
            "（io::File::pread 等），库这侧分配、调用方析构；若同时使用 "
            "bitcask.dll 或把本库与宿主分在不同模块，就是跨堆释放，"
            "会以 __fastfail(0xC0000409) 无声退出。仅当整个进程是单模块静态链接、"
            "或只经 C API 使用时才安全。详见 doc/api-c.md §2.1。")
    endif()
endif()

if(WIN32)
    # Windows 没有 RPATH：DLL 只按「exe 所在目录 → PATH」搜索。把所有可执行
    # 文件与 DLL（bitcask.dll / tbb12.dll / zlib1.dll）收进同一个 bin/，
    # ctest 直接跑 exe 全路径即可加载到依赖，不必给每个测试改 PATH。
    # 变量会被子目录继承，故 third_party 的 DLL 也落在这里。
    #
    # ⚠️ per-config 的四个变体必须**一并设**：多配置生成器（Visual Studio /
    # Xcode）只认它们，光设无后缀的那个，exe 会落进 bin/<Config>/ 而 DLL 仍在
    # bin/ —— 「收进同一个 bin/」这条就地失效。失败点在**构建期**：
    # gen_inert_table 是链 ICU 的代码生成器，构建中途要被执行，icuuc*.dll 不在
    # 它旁边就是 0xC0000135（MSB8066，退出代码 -1073741515），而那条报错里
    # 一个字都不提 DLL。实测：VS 生成器 + vendored ICU 的发行构建必炸。
    # 代价是 Debug 与 Release 在同一棵树里会互相覆盖 bin/ —— 与下面 oneTBB 那
    # 段逐目标拉回 bin/ 的既成取舍一致（那里同样把四个 per-config 都指向 bin/）。
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY                "${PROJECT_BINARY_DIR}/bin")
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_DEBUG          "${PROJECT_BINARY_DIR}/bin")
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_RELEASE        "${PROJECT_BINARY_DIR}/bin")
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${PROJECT_BINARY_DIR}/bin")
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL     "${PROJECT_BINARY_DIR}/bin")
endif()

# ---------------------------------------------------------------------------
# Common warning flags for all bitcask C++ targets.
# ---------------------------------------------------------------------------
add_library(bitcask_warnings INTERFACE)
if(MSVC)
    # S37-4：设计稿 §1.2 映射表。/Wall 不可用——它把整套 STL 头的告警也算进来，
    # 噪音量级远超可清理范围；/W4 是 MSVC 侧实际能收敛的最高档。
    # -fvisibility=hidden 无等价物：Windows 默认就不导出，靠 BITCASK_API 显式
    # dllexport（已就位），故映射表此行为空。
    target_compile_options(bitcask_warnings INTERFACE /W4)
else()
    target_compile_options(bitcask_warnings INTERFACE
        -Wall -Wextra -Wpedantic
        -Wshadow -Wconversion -Wsign-conversion
        -Wnon-virtual-dtor -Wold-style-cast
        -Wcast-align -Woverloaded-virtual
        -fvisibility=hidden -fvisibility-inlines-hidden
    )
endif()
# S12-7：把告警升为错误。**默认关**——避免新编译器版本的新告警破坏下游/本地构建；
# CI 的库构建（BUILD_TESTING=OFF，只建 first-party）开启作回归护栏。third_party
# 头已标 SYSTEM，-Werror 不作用于它们。
#
# S37-4：MSVC 侧首轮**刻意不开** /WX。C4267（size_t→窄整型）/ C4244 / C4100
# （未引用形参）是 MSVC 独有告警，首轮必然刷屏；开 /WX 会让整个移植卡在
# 清告警上。收口挪到 S37-7。
option(BITCASK_WERROR "Treat first-party warnings as errors（CI 库构建开启）" OFF)
if(BITCASK_WERROR)
    if(MSVC)
        target_compile_options(bitcask_warnings INTERFACE /WX)
    else()
        target_compile_options(bitcask_warnings INTERFACE -Werror)
    endif()
endif()

# ---------------------------------------------------------------------------
# zlib。两种来源，分流规则与上面的 oneTBB 一致：
#
# ① 系统/包管理器安装的 zlib（find_package）—— **Linux / BSD / macOS 默认**。
#    这些平台上 zlib 是基础系统库，`find_package(ZLIB)` 一直就能用；而且发行版
#    打包明确反对 vendored 副本——安全补丁由发行版统一推，钉死一个子模块版本
#    反而会把自己排除在补丁之外。此前的行为就是这条，保持不变。
# ② third_party/zlib 子模块现编（v1.3.1）—— **Windows 默认**，因为那里根本没有
#    「系统 zlib」这一说。这正是 vcpkg 此前存在的唯一理由：vcpkg.json 只列了
#    zlib 一个依赖，却要求装 vcpkg、设 VCPKG_ROOT、拉 x64-windows 三元组。
#    改走子模块后 Windows 的依赖来源与其余平台的其余依赖统一：
#    `git submodule update --init`，版本钉在本仓库的提交里。
#
# 为什么不 add_subdirectory(third_party/zlib) —— 那才是本仓库其余子模块的做法：
# zlib 自带的 CMakeLists 在 out-of-source 构建时会**把源码树里的 zconf.h 改名成
# zconf.h.included**（无条件，见其 CMakeLists 第 67-77 行），子模块的工作区从此
# 永远是 dirty，`git status` 与 `git submodule update` 都要跟着受影响。顺带还会
# 建共享库、examples、install/pkg-config 规则，我们一个都不要。
# 自建目标是十几行的事，换掉这些副作用划算。
#
# 代价：源文件清单得自己维护。zlib 的文件集多年未变，且下面对每个文件都做了
# 存在性检查——版本一升导致清单对不上，是**配置期报错**而不是静默漏编。
# zconf.h 直接用 zlib 仓库自带的那份（无 ./configure 的消费方本来就用它）。
# ---------------------------------------------------------------------------
if(WIN32)
    set(_bitcask_bundled_zlib_default ON)
else()
    set(_bitcask_bundled_zlib_default OFF)
endif()
option(BITCASK_BUNDLED_ZLIB
    "从 third_party/zlib 子模块编 zlib，而非 find_package（Windows 默认 ON）"
    ${_bitcask_bundled_zlib_default})

if(BITCASK_BUNDLED_ZLIB)
    # 顶层 project() 只启用了 CXX，而 zlib 是 C。别的 C 依赖要么走
    # add_subdirectory（由它自己的 project() 启用 C，顶层无感），要么像 ICU
    # 那样自带构建系统由 ExternalProject 驱动；只有这里是顶层直接
    # add_library(.c)，必须显式启用，否则配置期就报「未知源文件扩展名」。
    # 只在这一支启用：Linux/BSD 走系统 zlib 时不必平白多探测一个编译器。
    enable_language(C)
    set(_bitcask_zlib_dir "${PROJECT_SOURCE_DIR}/third_party/zlib")
    if(NOT EXISTS "${_bitcask_zlib_dir}/zlib.h")
        message(FATAL_ERROR
            "third_party/zlib 未初始化。请运行:\n"
            "  git submodule update --init third_party/zlib")
    endif()
    set(_bitcask_zlib_srcs
        adler32.c compress.c crc32.c deflate.c gzclose.c gzlib.c gzread.c
        gzwrite.c infback.c inffast.c inflate.c inftrees.c trees.c uncompr.c
        zutil.c)
    set(_bitcask_zlib_abs "")
    foreach(_f IN LISTS _bitcask_zlib_srcs)
        if(NOT EXISTS "${_bitcask_zlib_dir}/${_f}")
            message(FATAL_ERROR
                "third_party/zlib 里没有 ${_f}——子模块版本与本清单不符。"
                "核对 zlib 的文件集后更新 CMakeLists 里的 _bitcask_zlib_srcs。")
        endif()
        list(APPEND _bitcask_zlib_abs "${_bitcask_zlib_dir}/${_f}")
    endforeach()

    add_library(bitcask_zlib STATIC ${_bitcask_zlib_abs})
    add_library(ZLIB::ZLIB ALIAS bitcask_zlib)
    target_include_directories(bitcask_zlib PUBLIC "${_bitcask_zlib_dir}")
    # bitcask_shared（bitcask.dll / libbitcask.so）要链它，故必须 PIC。
    set_target_properties(bitcask_zlib PROPERTIES POSITION_INDEPENDENT_CODE ON)
    # 第三方代码不受本项目的告警纪律约束（同 ICU/googletest 的处置）：
    # 它按自己的标准写就行，不该因为我们开了 /W4 -Werror 而编不过。
    if(MSVC)
        target_compile_definitions(bitcask_zlib
            PRIVATE _CRT_SECURE_NO_DEPRECATE _CRT_NONSTDC_NO_DEPRECATE)
        target_compile_options(bitcask_zlib PRIVATE /W0)
    else()
        target_compile_options(bitcask_zlib PRIVATE -w)
    endif()
else()
    find_package(ZLIB REQUIRED)
endif()

# ---------------------------------------------------------------------------
# oneTBB（S90：来源可选，设计见 designs/tbb-provider-design-zh.md §2）。
#
#   BITCASK_TBB_PROVIDER = auto | system | bundled | prefix
#     auto    （缺省）TSan / Windows / macOS ⇒ bundled，其余 ⇒ system（除 macOS 外与 S90 之前相同）。
#     system  find_package(TBB)，CMake 缺省搜索路径（Linux 发行版 / BSD 的系统包）。
#     bundled third_party/oneTBB 子模块现编，**恒为静态**，链进 libbitcask 后由本库
#             自动藏掉它的符号（见 bitcask_shared 处）= 一份私有 TBB，所有权只认
#             LIBRARY（bitcask_runtime_configure）。两种情况下必须走这条：
#             - **TSan 构建**：系统 libtbb 未插桩，必须自己带 -fsanitize=thread 编。
#             - **Windows/MSVC**（S37-4）：Windows 上没有「系统 TBB」这一说；而 vcpkg
#               的 tbb 端口经 hwloc 依赖拖进 msys2（m4/perl/autotools）工具链，与本项目
#               「纯 MSVC」的构建约束冲突。oneTBB 自身用 MSVC + CMake 直接可编。
#             S90 之前 bundled 不设 BUILD_SHARED_LIBS=OFF 时编的是**共享** libtbb.so.12 /
#             tbb12.dll——与 Keelson 运行时包 / 发行版的同名，同进程只装一份、先装的赢，
#             用到哪一版全凭运气；故不再出共享版。要自带共享 TBB 用 prefix / system。
#     prefix  只在 BITCASK_TBB_PREFIX 下找（NO_DEFAULT_PATH），找不到即报错、**绝不退回
#             系统那份**；产物不带构建期绝对 RPATH，只带 $ORIGIN / @loader_path（宿主
#             从构建目录直接拷产物也安全）。给 Keelson 链它的共享运行时包用。
#   上层（add_subdirectory 本项目的超级构建）已定义 TBB::tbb ⇒ 直接用，来源记为 parent，
#   不再另找一份（另找很可能找到第二份 TBB）。
#
#   旧开关 BITCASK_BUNDLED_TBB（S90 前的布尔）：BITCASK_TBB_PROVIDER 为 auto 时照旧生效
#   （ON ⇒ bundled，OFF ⇒ system）；显式给了 BITCASK_TBB_PROVIDER 则以它为准（旧构建目录
#   缓存里常留着旧值，矛盾时只告警）。
#
#   产出（供下文与 tests/ 用）：
#     BITCASK_TBB_PROVIDER_EFFECTIVE   bundled / system / prefix / parent
#     BITCASK_TBB_PRIVATE              ON = 私有静态 TBB（bundled，或找到的 TBB::tbb 是静态库）
#     BITCASK_TBB_VERSION_STRING       x.y.z（读自 TBB 头）
# ---------------------------------------------------------------------------
set(BITCASK_TBB_PROVIDER "auto" CACHE STRING
    "oneTBB 来源：auto | system | bundled（静态私有）| prefix（只在 BITCASK_TBB_PREFIX 下找）")
set_property(CACHE BITCASK_TBB_PROVIDER PROPERTY STRINGS auto system bundled prefix)
set(BITCASK_TBB_PREFIX "" CACHE PATH
    "BITCASK_TBB_PROVIDER=prefix 时 oneTBB 的安装前缀（含 lib/cmake/TBB/TBBConfig.cmake）")
set(BITCASK_TBB_MIN_VERSION "" CACHE STRING
    "system / prefix 的最低 oneTBB 版本（空 = 不限；本库用到 task_scheduler_handle / finalize）")

set(_bitcask_tbb_why "")
if(TARGET TBB::tbb)
    if(NOT BITCASK_TBB_PROVIDER STREQUAL "auto")
        message(FATAL_ERROR
            "libbitcask: 上层已定义 TBB::tbb，但 BITCASK_TBB_PROVIDER=${BITCASK_TBB_PROVIDER}。"
            "超级构建里本库直接用上层那份（来源 parent），不要再指定来源——否则进程里会有两份 TBB。")
    endif()
    set(BITCASK_TBB_PROVIDER_EFFECTIVE parent)
elseif(BITCASK_TBB_PROVIDER STREQUAL "auto")
    if(DEFINED BITCASK_BUNDLED_TBB)
        if(BITCASK_BUNDLED_TBB)
            set(BITCASK_TBB_PROVIDER_EFFECTIVE bundled)
            set(_bitcask_tbb_why "BITCASK_BUNDLED_TBB=ON（旧开关）")
        else()
            set(BITCASK_TBB_PROVIDER_EFFECTIVE system)
        endif()
    elseif(BITCASK_SANITIZE MATCHES "thread")
        set(BITCASK_TBB_PROVIDER_EFFECTIVE bundled)
        set(_bitcask_tbb_why "TSan 需要插桩版")
    elseif(WIN32)
        set(BITCASK_TBB_PROVIDER_EFFECTIVE bundled)
        set(_bitcask_tbb_why "Windows 无系统 TBB，且不引 vcpkg tbb→hwloc→msys2")
    elseif(APPLE)
        # 不去探测 Homebrew 的 TBB：链上它，dylib 里就是 /opt/homebrew/... 的绝对路径，换台机器装不上；
        # 而且同一份源码的产物会随编译机装没装 TBB 而变。要用共享 TBB 就显式给 system / prefix。
        set(BITCASK_TBB_PROVIDER_EFFECTIVE bundled)
        set(_bitcask_tbb_why "macOS 无系统 TBB，缺省自带以便产物能换机器用")
    else()
        set(BITCASK_TBB_PROVIDER_EFFECTIVE system)
    endif()
elseif(BITCASK_TBB_PROVIDER MATCHES "^(system|bundled|prefix)$")
    set(BITCASK_TBB_PROVIDER_EFFECTIVE ${BITCASK_TBB_PROVIDER})
    if(DEFINED BITCASK_BUNDLED_TBB)
        if((BITCASK_BUNDLED_TBB AND NOT BITCASK_TBB_PROVIDER STREQUAL "bundled") OR
           (NOT BITCASK_BUNDLED_TBB AND BITCASK_TBB_PROVIDER STREQUAL "bundled"))
            message(WARNING
                "libbitcask: 旧开关 BITCASK_BUNDLED_TBB=${BITCASK_BUNDLED_TBB} 与 "
                "BITCASK_TBB_PROVIDER=${BITCASK_TBB_PROVIDER} 矛盾，以后者为准"
                "（旧开关多半是构建目录缓存里的旧值；可 -UBITCASK_BUNDLED_TBB 清掉）。")
        endif()
    endif()
    if(BITCASK_TBB_PROVIDER STREQUAL "bundled")
        set(_bitcask_tbb_why "BITCASK_TBB_PROVIDER=bundled")
    endif()
else()
    message(FATAL_ERROR
        "libbitcask: BITCASK_TBB_PROVIDER 只认 auto / system / bundled / prefix（收到 ${BITCASK_TBB_PROVIDER}）")
endif()

if(BITCASK_TBB_PROVIDER_EFFECTIVE STREQUAL "bundled")
    if(NOT EXISTS "${PROJECT_SOURCE_DIR}/third_party/oneTBB/CMakeLists.txt")
        message(FATAL_ERROR
            "third_party/oneTBB 未初始化（本构建需要现编 TBB：${_bitcask_tbb_why}）。请运行:\n"
            "  git submodule update --init third_party/oneTBB")
    endif()
    set(TBB_TEST OFF CACHE BOOL "" FORCE)
    set(TBB_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(TBB_STRICT OFF CACHE BOOL "" FORCE)
    set(TBBMALLOC_BUILD OFF CACHE BOOL "" FORCE)
    set(TBBMALLOC_PROXY_BUILD OFF CACHE BOOL "" FORCE)
    # 不找 hwloc ⇒ 不编 tbbbind（运行期按名字找的可选组件，私有静态 TBB 用不上）。
    set(TBB_DISABLE_HWLOC_AUTOMATIC_SEARCH ON CACHE BOOL "" FORCE)
    # oneTBB 自己的 install 规则会装 TBBConfig / 头 / 一份「看起来能单独用」的 libtbb.a，
    # 误导下游去链第二份。私有副本只在 libbitcask.a 的静态下游需要时由我们装（见安装段）。
    set(TBB_INSTALL OFF CACHE BOOL "" FORCE)
    # 恒静态：oneTBB 的 CMakeLists 只在「BUILD_SHARED_LIBS 未定义」时才缺省编共享
    # （v2022.1.0 第 137 行），这里用普通变量压成 OFF，只作用于这次 add_subdirectory，
    # 下面立刻还原——不影响本项目其它目标与上层。静态下 oneTBB 自己会关 IPO。
    if(DEFINED BUILD_SHARED_LIBS)
        set(_bitcask_saved_bsl "${BUILD_SHARED_LIBS}")
    else()
        unset(_bitcask_saved_bsl)
    endif()
    set(BUILD_SHARED_LIBS OFF)
    set(_bitcask_saved_cxx_flags "${CMAKE_CXX_FLAGS}")
    if(BITCASK_SANITIZE MATCHES "thread")
        # 只有 TSan 这条需要给 TBB 自身加插桩开关；Windows 那条不加任何东西。
        set(CMAKE_CXX_FLAGS
            "${CMAKE_CXX_FLAGS} -fsanitize=thread -fno-omit-frame-pointer")
    endif()
    add_subdirectory(third_party/oneTBB EXCLUDE_FROM_ALL)
    set(CMAKE_CXX_FLAGS "${_bitcask_saved_cxx_flags}")
    if(DEFINED _bitcask_saved_bsl)
        set(BUILD_SHARED_LIBS "${_bitcask_saved_bsl}")
    else()
        unset(BUILD_SHARED_LIBS)
    endif()
    # 静态 tbb 要链进 libbitcask.so ⇒ 必须 PIC（全局 CMAKE_POSITION_INDEPENDENT_CODE
    # 已开，这里对子工程再钉一次，防它自己的作用域改掉）。
    set_target_properties(tbb PROPERTIES POSITION_INDEPENDENT_CODE ON)
    # GCC 14 -O3 在 oneTBB 自己的源码上报 -Wstringop-overflow 误报（threading_control /
    # concurrent_monitor 里 unique_ptr<…, cache_aligned_deleter> 析构内联后的原子写，11 条）。
    # 第三方实现文件、不受 -Werror（TBB_STRICT OFF），只为构建日志干净，仅对 tbb 目标关这一条。
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        target_compile_options(tbb PRIVATE -Wno-stringop-overflow)
    endif()
    # oneTBB 头在 MSVC 下会 #pragma comment(lib, "tbb12[_debug].lib") 自动链接：我们经
    # CMake 目标显式链，关掉它（同 Keelson KeelsonRuntime.cmake 的处置）。
    target_compile_definitions(tbb INTERFACE __TBB_NO_IMPLICIT_LINKAGE=1)
    # 把 oneTBB 的公开头改标 SYSTEM。
    # 上面 BITCASK_WERROR 处写着「third_party 头已标 SYSTEM，-Werror 不作用于
    # 它们」——对 find_package(TBB) 这条为真（导入目标带 SYSTEM 语义），对
    # add_subdirectory 这条**为假**：源码构建的 tbb 目标只有普通
    # INTERFACE_INCLUDE_DIRECTORIES，于是 oneapi/tbb/*.h 里的 old-style cast 与
    # 隐式符号转换全算进我们的 -Wold-style-cast / -Wsign-conversion，
    # 开 BITCASK_WERROR 就直接编不过。
    get_target_property(_tbb_inc tbb INTERFACE_INCLUDE_DIRECTORIES)
    if(_tbb_inc)
        set_target_properties(tbb PROPERTIES INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${_tbb_inc}")
    endif()
    if(NOT TARGET TBB::tbb)
        add_library(TBB::tbb ALIAS tbb)
    endif()
    set(_bitcask_tbb_header "${PROJECT_SOURCE_DIR}/third_party/oneTBB/include/oneapi/tbb/version.h")
elseif(BITCASK_TBB_PROVIDER_EFFECTIVE STREQUAL "system")
    find_package(TBB ${BITCASK_TBB_MIN_VERSION} REQUIRED)
elseif(BITCASK_TBB_PROVIDER_EFFECTIVE STREQUAL "prefix")
    if(NOT BITCASK_TBB_PREFIX)
        message(FATAL_ERROR
            "libbitcask: BITCASK_TBB_PROVIDER=prefix 需要 -DBITCASK_TBB_PREFIX=<oneTBB 安装前缀>")
    endif()
    find_package(TBB ${BITCASK_TBB_MIN_VERSION} CONFIG REQUIRED
        PATHS "${BITCASK_TBB_PREFIX}" NO_DEFAULT_PATH)
endif()
if(NOT TARGET TBB::tbb)
    message(FATAL_ERROR "libbitcask: 没有得到 TBB::tbb 目标（来源 ${BITCASK_TBB_PROVIDER_EFFECTIVE}）")
endif()

# 是否私有：bundled 恒私有；其余看 TBB::tbb 实际是不是静态库（少见：某些前缀里只装了 .a）。
get_target_property(_bitcask_tbb_type TBB::tbb TYPE)
if(BITCASK_TBB_PROVIDER_EFFECTIVE STREQUAL "bundled" OR _bitcask_tbb_type STREQUAL "STATIC_LIBRARY")
    set(BITCASK_TBB_PRIVATE ON)
else()
    set(BITCASK_TBB_PRIVATE OFF)
endif()

# 版本串：bundled 读子模块的头；其余读 TBB::tbb 的头目录。
if(NOT _bitcask_tbb_header)
    get_target_property(_tbb_inc TBB::tbb INTERFACE_INCLUDE_DIRECTORIES)
    foreach(_d IN LISTS _tbb_inc)
        if(EXISTS "${_d}/oneapi/tbb/version.h")
            set(_bitcask_tbb_header "${_d}/oneapi/tbb/version.h")
            break()
        endif()
    endforeach()
endif()
set(BITCASK_TBB_VERSION_STRING "unknown")
if(_bitcask_tbb_header AND EXISTS "${_bitcask_tbb_header}")
    file(STRINGS "${_bitcask_tbb_header}" _tbb_ver_lines
        REGEX "^#define TBB_VERSION_(MAJOR|MINOR|PATCH) ")
    foreach(_l IN LISTS _tbb_ver_lines)
        if(_l MATCHES "TBB_VERSION_MAJOR ([0-9]+)")
            set(_tbb_maj ${CMAKE_MATCH_1})
        elseif(_l MATCHES "TBB_VERSION_MINOR ([0-9]+)")
            set(_tbb_min ${CMAKE_MATCH_1})
        elseif(_l MATCHES "TBB_VERSION_PATCH ([0-9]+)")
            set(_tbb_pat ${CMAKE_MATCH_1})
        endif()
    endforeach()
    if(DEFINED _tbb_maj AND DEFINED _tbb_min)
        set(BITCASK_TBB_VERSION_STRING "${_tbb_maj}.${_tbb_min}.${_tbb_pat}")
    endif()
endif()
if(BITCASK_TBB_PRIVATE)
    set(_bitcask_tbb_kind "static, private")
else()
    set(_bitcask_tbb_kind "shared")
endif()
if(_bitcask_tbb_why)
    set(_bitcask_tbb_why " — ${_bitcask_tbb_why}")
endif()
message(STATUS "libbitcask: oneTBB = ${BITCASK_TBB_PROVIDER_EFFECTIVE} ${BITCASK_TBB_VERSION_STRING} (${_bitcask_tbb_kind})${_bitcask_tbb_why}")

# ---------------------------------------------------------------------------
# Release 性能选项（-falign-functions=64 + LTO/IPO）。
# 需在所有 add_library 之前设置（目录属性在 target 创建时固化）。
# ---------------------------------------------------------------------------
# S37-4 补 `AND NOT MSVC`：clang-cl 下 CMAKE_CXX_COMPILER_ID 是 "Clang" 而
# CMake 的 MSVC 变量**同时为真**，两个分支会一起生效 —— 下面 GNU 语法的
# -f/-Wl 选项就会跟着 /W4 一起发出去（-Wl,-z,relro 到 lld-link 直接报错）。
# Linux 上 MSVC 恒假，此条件不改变任何既有行为。
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang" AND NOT MSVC)
    add_compile_options($<$<CONFIG:Release>:-falign-functions=64>)
endif()

# ---------------------------------------------------------------------------
# H1-H4 构建加固（栈保护 / FORTIFY / Full RELRO / PIE）。目录作用域——必须在
# 任何 add_library/add_executable 之前设置（目录级编译/链接选项在 target 创建
# 时固化）。sanitizer 构建按需排除 FORTIFY（与运行时 interceptor 冲突）。
# ---------------------------------------------------------------------------
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang" AND NOT MSVC)   # NOT MSVC：见上（clang-cl）
    # H1:栈溢出探测——strong 覆盖含数组/大局部对象/取址局部变量的函数
    # （比默认 -fstack-protector 覆盖面大，开销可忽略）。全配置启用。
    add_compile_options(-fstack-protector-strong)

    # H3:Full RELRO——GOT 启动时全解析后置只读。默认链接仅 partial RELRO
    # （有 GNU_RELRO 段但无 BIND_NOW）；-z,now 补齐 BIND_NOW。覆盖 .so + 可执行。
    # macOS 的 ld 不认 -z（Mach-O 没有 RELRO 段；dyld 链式修正后自己把 __DATA_CONST 置只读）。
    if(NOT APPLE)
        add_link_options(-Wl,-z,relro,-z,now)
    endif()

    # H2:_FORTIFY_SOURCE=2——glibc 对 memcpy/strcpy 等加边界检查。需 -O1+
    # （Debug -O0 仅触发无效告警），且与 ASAN/TSan 运行时 interceptor 冲突，
    # 故仅在优化的非 sanitizer 构建启用。先 -U 防发行版预定义导致重定义告警。
    if("${BITCASK_SANITIZE}" STREQUAL "")
        add_compile_options(
            $<$<NOT:$<CONFIG:Debug>>:-U_FORTIFY_SOURCE>
            $<$<NOT:$<CONFIG:Debug>>:-D_FORTIFY_SOURCE=2>)
    endif()

    # H4:可执行文件 PIE 已由顶部 CMAKE_POSITION_INDEPENDENT_CODE ON +
    # CMP0083=NEW（cmake≥3.14，本项目要求 3.20）保证——migrate_le/gen_inert_table
    # 实测为 DYN/PIE，无需额外 -pie。
endif()

# ⑰ 可选 -march=native（默认 OFF）。SIMD 内核本就运行时按 CPUID 派发，故
# 通用构建故意不带 -march；此开关仅给「在部署机上现编」场景榨取 scalar glue
# 的 ~3-8%（让非 SIMD 代码也用本机 ISA）。勿与 -ffast-math 混用：HNSW/int8
# 依赖精确可复现浮点（int8 kernel self-test 校验 ULP）。
option(BITCASK_NATIVE "为本机现编启用 -march=native（默认 OFF，破坏二进制可移植性）" OFF)
if(BITCASK_NATIVE)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang" AND NOT MSVC)   # NOT MSVC：见上（clang-cl）
        add_compile_options(-march=native)
        message(STATUS "libbitcask: BITCASK_NATIVE -> -march=native（二进制仅限本机 ISA）")
    else()
        # S37-4：MSVC 驱动器无 -march=native 等价物（/arch: 只有固定档位，
        # 且不探测本机）。**报错退出而非静默忽略**——本开关的语义是「我明确
        # 要为本机榨性能」，静默忽略会让人以为拿到了本机码而实际没有，
        # 且无从察觉。
        message(FATAL_ERROR
            "BITCASK_NATIVE 在当前编译器驱动下无等价物"
            "（ID=${CMAKE_CXX_COMPILER_ID}，MSVC 兼容驱动器）：/arch: 是固定档位，"
            "不按本机 CPU 探测。请关闭该选项；SIMD 内核本就运行时按 CPUID 派发，"
            "通用构建不受影响。")
    endif()
endif()

option(BITCASK_LTO "Release 构建启用 LTO/IPO（sanitizer 构建自动关闭）" ON)
if(BITCASK_LTO AND "${BITCASK_SANITIZE}" STREQUAL "")
    include(CheckIPOSupported)
    check_ipo_supported(RESULT _bitcask_ipo_ok OUTPUT _bitcask_ipo_msg)
    if(_bitcask_ipo_ok)
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
    else()
        message(STATUS "libbitcask: LTO unavailable (${_bitcask_ipo_msg}), proceeding without")
    endif()
endif()

# sanitizer 空壳 target（当顶层未注入时提供）
if(NOT TARGET bitcask_sanitizers)
    add_library(bitcask_sanitizers INTERFACE)
endif()

# ---------------------------------------------------------------------------
# bitcask_simd — 运行时 ISA 探测（CPUID/XGETBV）+ BITCASK_SIMD_MAX 档位钳制。
#
# S37-3：替代 __builtin_cpu_supports（MSVC 不支持）。刻意**不带任何 -m/-arch
# 开关**——本 TU 只做探测，绝不能让编译器有权在此生成宽指令。
# ---------------------------------------------------------------------------
add_library(bitcask_simd STATIC
    src/simd/cpu_features.cpp
    src/simd/crc32_sse42.cpp     # S37-3.b：分 ISA TU（见下 bitcask_simd_tu）
    src/simd/crc32_armv8.cpp     # S89-3：AArch64 CRC32 扩展（非 AArch64 编成空对象）
)
target_include_directories(bitcask_simd PUBLIC include)
# S37-4：ZLIB PUBLIC —— 公开头 hw_crc32.hpp 里 `#include <zlib.h>`（scalar CRC32
# 与 zlib::crc32 逐位一致，需要它的原型），crc32_sse42.cpp 就是包含者之一。
# 此前无人显式声明该依赖：Linux 上 zlib.h 躺在 /usr/include，编译器**无需任何
# -I 就能找到**，缺失的依赖声明因此永远不报错。Windows 上没有这种全局头目录，
# 一编即炸——本届暴露的第一类「被系统路径掩盖的依赖缺失」。
target_link_libraries(bitcask_simd
    PUBLIC  ZLIB::ZLIB
    PRIVATE bitcask_warnings bitcask_sanitizers)

# ---------------------------------------------------------------------------
# bitcask_simd_tu(<源文件> <档位>) — 给单个 TU 施加该 ISA 档的编译选项。
# 档位取值：avx2 | avx512 | vnni | vnni512 | sse42
#
# S37-3.b：SIMD 内核按 ISA 分 TU 的落点。
#
# **为什么必须分 TU 而不是继续用 __attribute__((target))**：
#   MSVC 既无该属性也无 __builtin_cpu_supports，`/arch:` 是**每 TU** 生效的
#   唯一手段。GCC/Clang 侧同样改用 -m 开关，两边一套结构，免得维护两份。
#
# ⚠️ **被施加了 -m/-arch 的 TU 里，编译器有权在任何函数中生成该 ISA 的指令**
# （不止 intrinsic，还包括自动向量化的胶水代码）。因此这类 TU 必须满足：
#   ① 只放运行时门后才会被调用的内核；
#   ② **不得有静态初始化器 / 全局构造** —— 它们在 main 之前无条件执行，
#      在不支持该 ISA 的 CPU 上直接 SIGILL，且崩在库加载期极难定位；
#   ③ 不得放 scalar 回退实现（那是要在任何 CPU 上都能跑的）。
#
# MSVC 无 /arch:SSE4.2——x64 基线已含 SSE2，SSE4.2/PCLMUL intrinsic 在 MSVC 下
# 无需开关即可用，故 sse42 档在 MSVC 侧不加任何选项。
#
# S89（arm64 移植）：非 x86-64 目标一律**不加任何选项**。这些 TU 的内容整个包在
# `#if BITCASK_X86_64` 里（cpu_features.hpp），在 arm64 上编出空对象，派发点同一个
# 宏守卫、走 scalar；而 -msse4.2 / -mavx2 这类开关在 aarch64 的驱动器上是硬错误
# （"unsupported option '-mpclmul' for target 'aarch64-…'"）。判据与源码那个宏
# 逐字相同（编译器是否预定义 __x86_64__ / _M_X64），不看 CMAKE_SYSTEM_PROCESSOR
# —— 后者各家写法不一（x86_64 / amd64 / AMD64），交叉编译时还是宿主的。
# ---------------------------------------------------------------------------
include(CheckCXXSourceCompiles)
check_cxx_source_compiles("
#if !(defined(__x86_64__) || defined(_M_X64))
#  error not x86-64
#endif
int main() { return 0; }" BITCASK_TARGET_X86_64)
# S89-1：AArch64 同理，判据与源码的 BITCASK_AARCH64 宏逐字相同。
check_cxx_source_compiles("
#if !(defined(__aarch64__) || defined(_M_ARM64))
#  error not aarch64
#endif
int main() { return 0; }" BITCASK_TARGET_AARCH64)
if(BITCASK_TARGET_AARCH64)
    message(STATUS "libbitcask: 目标 AArch64 —— NEON / CRC32 / dotprod 内核，x86 内核 TU 编成空对象")
elseif(NOT BITCASK_TARGET_X86_64)
    message(STATUS "libbitcask: 目标既非 x86-64 也非 AArch64 —— SIMD 内核 TU 全部编成空对象，走 scalar")
endif()

# 档位分两组。档位与目标架构不符时（x86 档遇 ARM 目标，或反过来）不加任何选项：TU 内容
# 由源码的架构宏守卫成空。
#   x86-64 ：sse42 | avx2 | vnni | avx512 | vnni512
#   AArch64：neon（基线，不加选项）| crc（ARMv8 CRC32 扩展）| dotprod（ARMv8.2 SDOT）
# MSVC arm64 的 <arm_neon.h> / <arm_acle.h> 内建函数不需要开关，ARM 档在 MSVC 上一律不加。
function(bitcask_simd_tu src tier)
    set(_arm_tiers neon crc dotprod)
    if(tier IN_LIST _arm_tiers)
        if(NOT BITCASK_TARGET_AARCH64 OR MSVC OR tier STREQUAL "neon")
            set(_opts "")
        elseif(tier STREQUAL "crc")
            set(_opts -march=armv8-a+crc)
        else()
            set(_opts -march=armv8.2-a+dotprod)
        endif()
    elseif(NOT BITCASK_TARGET_X86_64)
        set(_opts "")
    elseif(MSVC)
        if(tier STREQUAL "avx2" OR tier STREQUAL "vnni")
            set(_opts "/arch:AVX2")
        elseif(tier STREQUAL "avx512" OR tier STREQUAL "vnni512")
            set(_opts "/arch:AVX512")
        else()
            set(_opts "")          # sse42：见上
        endif()
    else()
        if(tier STREQUAL "avx2")
            set(_opts -mavx2 -mfma)
        elseif(tier STREQUAL "vnni")
            set(_opts -mavx2 -mfma -mavxvnni)
        elseif(tier STREQUAL "avx512")
            # 与 MSVC /arch:AVX512 的隐含集合对齐（F+CD+BW+DQ+VL）——运行时门
            # 也按此整集放行（见 detail/cpu_features.hpp）。两边一致才不会出现
            # 「一侧编出了另一侧门不放行的指令」。
            set(_opts -mavx512f -mavx512cd -mavx512bw -mavx512dq -mavx512vl)
        elseif(tier STREQUAL "vnni512")
            set(_opts -mavx512f -mavx512cd -mavx512bw -mavx512dq -mavx512vl
                      -mavx512vnni)
        elseif(tier STREQUAL "sse42")
            set(_opts -msse4.2 -mpclmul)
        else()
            message(FATAL_ERROR "bitcask_simd_tu: 未知档位 '${tier}'")
        endif()
    endif()
    # SKIP_PRECOMPILE_HEADERS 必开：PCH 在**目标级**用统一选项预编译，而本函数
    # 给单个 TU 追加 -m/-arch。GCC 会报
    #   "cmake_pch.hxx.gch: created and used with differing settings of '-mavx'"
    # 并退化/失效；更糟的是这类不一致属于「警告而非错误」，极易被忽略后
    # 演变成难以定位的行为差异。分 ISA TU 本就很小，不用 PCH 无性能顾虑。
    set_source_files_properties("${src}" PROPERTIES
        COMPILE_OPTIONS "${_opts}"
        SKIP_PRECOMPILE_HEADERS ON)
endfunction()

bitcask_simd_tu(src/simd/crc32_sse42.cpp sse42)
bitcask_simd_tu(src/simd/crc32_armv8.cpp crc)

# ---------------------------------------------------------------------------
# bitcask_format — codec for data file records.
# ---------------------------------------------------------------------------
add_library(bitcask_format STATIC
    src/fileops/codec.cpp
)
target_include_directories(bitcask_format PUBLIC include)
# S37-1：detail/file_util.hpp 的宿主原语（atomic_rename / sync_directory /
# flush_and_sync_stream）下沉到 io seam 后，任何包含该头的 target 都需要 io
# 符号——而它经 index_manifest.hpp / field_schema.hpp / oki_run.hpp /
# search_checkpoint.hpp 等公共头传播到几乎所有下游。由最低公共层 PUBLIC
# 传递，避免逐个 target 补链接的打地鼠。无环：bitcask_io 不依赖 format。
# S37-3：codec.cpp 同时包含 hw_crc32.hpp 与 int8_kernels.hpp，两者的派发都要
# 用 bitcask_simd；与 bitcask_io 同理由 PUBLIC 向下游传播。
target_link_libraries(bitcask_format
    PUBLIC ZLIB::ZLIB bitcask_io bitcask_simd
    PRIVATE bitcask_warnings bitcask_sanitizers
)

# ---------------------------------------------------------------------------
# bitcask_io — 平台 seam 的实现侧。S37-1 起，**全库唯一允许直接调用宿主原语的
# 地方就是这里的后端 TU**（第一方 src/ include/ c_api/ tools/ 的裸 POSIX 头已
# 归零，唯一命中是本目录）。换平台 = 换一个后端文件，而不是改 20 个文件。
# ---------------------------------------------------------------------------
if(WIN32)
    set(_bitcask_io_backend src/io/win32_file.cpp)
else()
    set(_bitcask_io_backend src/io/posix_file.cpp)
endif()
if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${_bitcask_io_backend}")
    # S37-4 阶段性状态：Windows 后端（S37-5）尚未落地。
    # 静态库目标不做符号解析，故去掉后端后**其余全部第一方 TU 照样编译**——
    # 这正是 S37-4 用来量清 MSVC 编译面的形态。链接期目标
    # （bitcask_shared / 各测试 exe）会缺 io 符号，属预期，不是回归。
    message(WARNING
        "libbitcask: 平台 I/O 后端 '${_bitcask_io_backend}' 不存在——本次构建"
        "不含 io seam 实现。库目标可编译，链接期目标会缺符号（S37-5 待落地）。")
    set(_bitcask_io_backend "")
endif()

add_library(bitcask_io STATIC
    ${_bitcask_io_backend}
    src/lock/file_lock.cpp
)
target_include_directories(bitcask_io PUBLIC include)
target_link_libraries(bitcask_io PRIVATE bitcask_warnings bitcask_sanitizers)

# ---------------------------------------------------------------------------
# bitcask_fileops — DataFile + HintFile abstractions over PosixFile + codec.
# ---------------------------------------------------------------------------
add_library(bitcask_fileops STATIC
    src/fileops/data_file.cpp
    src/fileops/oki_run.cpp
    src/fileops/oki_state.cpp
    src/fileops/oki_merge_cursor.cpp
    src/fileops/oki_compaction_policy.cpp
    src/fileops/committed_fold.cpp
    src/fileops/scanner.cpp
    src/fileops/migrate.cpp
)
target_include_directories(bitcask_fileops PUBLIC include)
target_link_libraries(bitcask_fileops
    PUBLIC bitcask_format bitcask_io
    PRIVATE bitcask_warnings bitcask_sanitizers
)

# ---------------------------------------------------------------------------
# bitcask_index_authority — in-memory index authority (OKI runtime).
# ---------------------------------------------------------------------------
# ankerl::unordered_dense（单头 INTERFACE 库）：索引权威分片表用它替代
# std::unordered_map（开放寻址 + 稠密存储，消除每键节点 malloc + 指针追逐）。
# header-only，EXCLUDE_FROM_ALL 不会引入测试/benchmark 目标。
if(NOT EXISTS "${PROJECT_SOURCE_DIR}/third_party/unordered_dense/include/ankerl/unordered_dense.h")
    message(FATAL_ERROR
        "third_party/unordered_dense 未初始化。请运行:\n"
        "  git submodule update --init third_party/unordered_dense")
endif()
add_subdirectory(third_party/unordered_dense EXCLUDE_FROM_ALL)
# S42：index.hpp 是公开头，其私有成员直接使用 ankerl 容器（live_/meta_/
# delta_live_）。仅 include index.hpp 而不链 bitcask_docmap 的目标
# （bitcask_bm25、segment_v2 测试等）也需要头路径——目录级 include 全局可见；
# 链接语义仍由上面的 INTERFACE 目标（bitcask_docmap PUBLIC）承担。
include_directories("${PROJECT_SOURCE_DIR}/third_party/unordered_dense/include")

add_library(bitcask_index_authority STATIC
    src/fileops/index_authority.cpp
    src/fileops/index_registry.cpp
    src/keydir/thread_limits.cpp   # 6.6.0：进程级线程数上限（registry 与 search_arena 共用）
)
target_include_directories(bitcask_index_authority PUBLIC include)
target_link_libraries(bitcask_index_authority
    PUBLIC  bitcask_fileops bitcask_io unordered_dense::unordered_dense
    # S37-4：index_registry.cpp 包含 thread_pool.hpp（→ oneapi/tbb/*）。
    # PRIVATE 即可——索引权威自身的公开头不暴露 TBB。同为「被 /usr/include 掩盖」类。
    PRIVATE bitcask_warnings bitcask_sanitizers TBB::tbb
)
# S90：thread_limits.cpp 的 runtime_info() / configure_runtime() 要知道 TBB 的来源与是否私有
# （私有静态 TBB 下 tbb_owner = HOST 报错，designs/tbb-provider-design-zh.md §4.1）。
if(BITCASK_TBB_PRIVATE)
    set(_bitcask_tbb_private_def 1)
else()
    set(_bitcask_tbb_private_def 0)
endif()
# 只给这一个 TU 加宏 ⇒ 跳过 PCH（clang 对 PCH 与命令行宏不一致较严）。
set_source_files_properties(src/keydir/thread_limits.cpp PROPERTIES
    COMPILE_DEFINITIONS
        "BITCASK_TBB_PRIVATE=${_bitcask_tbb_private_def};BITCASK_TBB_PROVIDER_NAME=\"${BITCASK_TBB_PROVIDER_EFFECTIVE}\""
    SKIP_PRECOMPILE_HEADERS ON)
unset(_bitcask_tbb_private_def)

# ---------------------------------------------------------------------------
# bitcask_docmap — DocMap 宿主服务（ord↔ext/live/meta 身份表 + 组件 ckpt）。
# S18-10：自 bitcask_index 改名（设计 §8/§10-4 终态名）；旧名 ALIAS 兼容
# 一个版本期，下游链接名平滑迁移。
# ---------------------------------------------------------------------------
add_library(bitcask_docmap STATIC
    src/keydir/index.cpp
    src/keydir/docmap_ckpt.cpp   # S18-2：docmap 组件 ckpt（宿主侧持久化）
)
target_include_directories(bitcask_docmap PUBLIC include)
target_link_libraries(bitcask_docmap
    # S42：index.hpp 暴露 ankerl 成员（live_ / meta_ / delta_live_）→ PUBLIC。
    PUBLIC  bitcask_text bitcask_format unordered_dense::unordered_dense
            # format：sidecar/组件容器 CRC（S18-2）
    PRIVATE bitcask_warnings bitcask_sanitizers
)
add_library(bitcask_index ALIAS bitcask_docmap)  # 兼容别名（P5 撤）

# ---------------------------------------------------------------------------
# bitcask_plugin_api — KV 存储层插件回调接口（S15 P1，纯头文件、自包含：
# 只依赖标准库）。Cask/merge/thread_pool 经它与索引插件解耦。
# ---------------------------------------------------------------------------
add_library(bitcask_plugin_api INTERFACE)
target_include_directories(bitcask_plugin_api INTERFACE include)

# ---------------------------------------------------------------------------
# bitcask_bm25 — BM25 倒排索引（InvertedIndex + DAAT 评分）。
# ---------------------------------------------------------------------------
add_library(bitcask_bm25 STATIC
    src/bm25/intersect.cpp
    src/bm25/bm25_kernels_avx2.cpp        # S37-3.b：分 ISA TU
    src/bm25/bm25_kernels_avx512.cpp
    src/bm25/bm25_kernels_neon.cpp        # S89-5：AArch64 NEON
    src/bm25/intersect_kernels_avx2.cpp
    src/bm25/intersect_kernels_avx512.cpp
    src/bm25/inverted.cpp
    src/bm25/query_parser.cpp
    src/bm25/segment_v2.cpp
)
bitcask_simd_tu(src/bm25/bm25_kernels_avx2.cpp        avx2)
bitcask_simd_tu(src/bm25/bm25_kernels_avx512.cpp      avx512)
bitcask_simd_tu(src/bm25/bm25_kernels_neon.cpp        neon)
bitcask_simd_tu(src/bm25/intersect_kernels_avx2.cpp   avx2)
bitcask_simd_tu(src/bm25/intersect_kernels_avx512.cpp avx512)
target_include_directories(bitcask_bm25 PUBLIC include)
# S37-4：TBB 由 PRIVATE 改 PUBLIC —— 公开头 inverted.hpp 直接
# `#include <oneapi/tbb/concurrent_hash_map.h>`，而它经 segment.hpp /
# text_plugin.hpp / search_cache.hpp / segment_query.hpp 传播到大量下游。
# 同 zlib 那条：Linux 上系统 TBB 头在 /usr/include，缺声明也能编，
# Windows 上 bitcask_hybrid 首先炸出来。
target_link_libraries(bitcask_bm25
    PUBLIC bitcask_format bitcask_io   # B3：MmapSegment 用 io::MappedFile
           TBB::tbb
    PRIVATE bitcask_warnings bitcask_sanitizers)

# ---------------------------------------------------------------------------
# bitcask_vector — 向量索引（HNSW + IVF 段，S32-M3）。
# ---------------------------------------------------------------------------
add_library(bitcask_vector STATIC
    src/vector/hnsw.cpp
    src/vector/hnsw_kernels_avx2.cpp     # S37-3.b：分 ISA TU（见下 bitcask_simd_tu）
    src/vector/hnsw_kernels_avx512.cpp
    src/vector/int8_kernels_avx2.cpp
    src/vector/int8_kernels_vnni.cpp
    src/vector/int8_kernels_vnni512.cpp
    src/vector/hnsw_kernels_neon.cpp     # S89-4：AArch64 NEON
    src/vector/int8_kernels_neon.cpp     # S89-6：AArch64 NEON（基线）
    src/vector/int8_kernels_dotprod.cpp  # S89-6：AArch64 dotprod（SDOT）
    src/vector/ivf_rq.cpp
    src/vector/diskann.cpp
)
bitcask_simd_tu(src/vector/hnsw_kernels_avx2.cpp   avx2)
bitcask_simd_tu(src/vector/hnsw_kernels_avx512.cpp avx512)
bitcask_simd_tu(src/vector/int8_kernels_avx2.cpp    avx2)
bitcask_simd_tu(src/vector/int8_kernels_vnni.cpp    vnni)
bitcask_simd_tu(src/vector/int8_kernels_vnni512.cpp vnni512)
bitcask_simd_tu(src/vector/hnsw_kernels_neon.cpp    neon)
bitcask_simd_tu(src/vector/int8_kernels_neon.cpp    neon)
bitcask_simd_tu(src/vector/int8_kernels_dotprod.cpp dotprod)
target_include_directories(bitcask_vector
    PUBLIC  include
    PRIVATE src/vector
)
target_link_libraries(bitcask_vector
    PUBLIC  bitcask_format bitcask_io  # B3：payload mmap 用 io::MappedFile
    PRIVATE bitcask_warnings bitcask_sanitizers TBB::tbb
)

# ---------------------------------------------------------------------------
# bitcask_search — SearchLayer (Index + InvertedIndex + Analyzer wrapper).
# ---------------------------------------------------------------------------
# S18-10（设计 §8 终态）：搜索域拆三目标——TextPlugin（BM25 全家）、
# VectorPlugin（HNSW）、HybridSearcher（可选融合器）；bitcask_search 退化
# 为 SearchLayer shim 过渡目标（P5 随 shim 删除）。解锁独立装配：
# KV+BM25（链 text_plugin，无向量依赖）/ KV+HNSW（链 vector_plugin，
# 无 jieba/ICU——经 bm25 的 DocTable 头只读消费，不链 bitcask_text）。
add_library(bitcask_text_plugin STATIC
    src/search/text_plugin.cpp
    src/search/search_arena.cpp    # S19-1：inter-query Search 池（生产件）
    src/search/search_cache.cpp
    src/search/highlighter.cpp
)
target_include_directories(bitcask_text_plugin PUBLIC include)
target_link_libraries(bitcask_text_plugin
    PUBLIC  bitcask_docmap bitcask_bm25 bitcask_text bitcask_plugin_api
    PRIVATE bitcask_warnings bitcask_sanitizers TBB::tbb  # TBB：search_arena
            bitcask_index_authority  # 6.6.0：search_arena 读 thread_limits（在 keydir 库里）
)

add_library(bitcask_vector_plugin STATIC
    src/search/vector_plugin.cpp
    src/search/vector_plugin_kernels_avx2.cpp    # S37-3.b：分 ISA TU
    src/search/vector_plugin_kernels_avx512.cpp
    src/search/vector_plugin_kernels_neon.cpp    # S89-4：AArch64 NEON
    src/search/ivf_plugin.cpp
    src/search/diskann_plugin.cpp
)
bitcask_simd_tu(src/search/vector_plugin_kernels_avx2.cpp   avx2)
bitcask_simd_tu(src/search/vector_plugin_kernels_avx512.cpp avx512)
bitcask_simd_tu(src/search/vector_plugin_kernels_neon.cpp   neon)
target_include_directories(bitcask_vector_plugin PUBLIC include)
target_link_libraries(bitcask_vector_plugin
    PUBLIC  bitcask_vector bitcask_format bitcask_plugin_api
    PRIVATE bitcask_warnings bitcask_sanitizers
)

add_library(bitcask_hybrid STATIC
    src/search/hybrid_searcher.cpp
)
target_include_directories(bitcask_hybrid PUBLIC include)
target_link_libraries(bitcask_hybrid
    PUBLIC  bitcask_text_plugin bitcask_vector_plugin
    PRIVATE bitcask_warnings bitcask_sanitizers
)

# S19-3：bitcask_search（SearchLayer shim）已降级为测试夹具——源码移
# tests/support/，目标定义在 tests/CMakeLists.txt（bitcask_search_shim）。

# ---------------------------------------------------------------------------
# bitcask_merge — merge 策略 + 执行。
# ---------------------------------------------------------------------------
add_library(bitcask_merge STATIC
    src/merge/merger.cpp
    src/merge/merge_policy.cpp
)
target_include_directories(bitcask_merge PUBLIC include)
target_link_libraries(bitcask_merge
    PUBLIC  bitcask_index_authority bitcask_fileops bitcask_io bitcask_format bitcask_plugin_api   # S18-7：merge 去搜索化（设计 §8）
    PRIVATE bitcask_warnings bitcask_sanitizers
)

# ---------------------------------------------------------------------------
# bitcask_cask — Cask KV store (CRUD + merge + iterators).
# ---------------------------------------------------------------------------
add_library(bitcask_cask STATIC
    src/cask/cask.cpp
    src/cask/cask_iter.cpp     # S21-3 B1：CaskIter（fold 迭代器）拆分 TU
    src/cask/cask_range_iter.cpp  # S33-5：OKI 有序 Range 迭代器
    src/cask/cask_search.cpp   # S21-3 B1：搜索门面拆分 TU
    src/cask/cask_recovery.cpp # S21-3 B1：恢复域拆分 TU
    src/cask/txn.cpp           # S34：TxnCask 多键事务 helper
    src/cask/meta_file.cpp
    src/cask/legacy_ckpt.cpp   # S19-2：pre-S17 统一 ckpt 迁移读取器
)
target_include_directories(bitcask_cask PUBLIC include)
# S37-4：TBB 由 PRIVATE 改 PUBLIC —— **公开头** cask.hpp 包含 thread_pool.hpp，
# 后者直接 `#include <oneapi/tbb/concurrent_queue.h>`。任何 include 了 cask.hpp
# 的下游（近乎全部测试与 c_api）都需要 TBB 的头路径。
target_link_libraries(bitcask_cask
    PUBLIC  bitcask_index_authority bitcask_fileops bitcask_io bitcask_format bitcask_merge bitcask_hybrid  # S19-2：去 shim 依赖
            TBB::tbb
    PRIVATE bitcask_warnings bitcask_sanitizers
)

# ---------------------------------------------------------------------------
# ICU — Unicode NFKC_Casefold + 字符属性 + 编码转换（S38：取代 utf8proc）。
# 系统装了就用系统的，没有则用 third_party/icu 子模块现编。详见
# cmake/BitcaskICU.cmake。
# ---------------------------------------------------------------------------
include(BitcaskICU)

# ---------------------------------------------------------------------------
# gen_inert_table — build-time code generator for the NFKC inert range table.
# ---------------------------------------------------------------------------
add_executable(gen_inert_table tools/gen_inert_table.cpp)
target_include_directories(gen_inert_table PRIVATE include)  # detail/icu_util.hpp
# bitcask_io：输出路径可能是非 ASCII（仓库放在中文目录下），文件操作走
# detail::fopen_utf8 / remove_utf8（2026-11-23）。
target_link_libraries(gen_inert_table PRIVATE ${BITCASK_ICU_TARGETS} bitcask_io)
# 构建期工具也要带插桩开关——它链的 bitcask_io 是插桩的（S74）。不带的话：
#   GCC / Clang：bitcask_io 的目标文件引用 __asan_* / __tsan_*，可执行文件链接时缺运行时
#         （读代码推的，未实测）。
#   MSVC 上另有 LNK2038 annotate_* 容器标注不匹配，已在 BitcaskSanitizers.cmake 统一关掉；
#   这里带上是为了与它链的库一致。
# （gen_inert_table 链 bitcask_io 是 2026-11-23 的事，此前两边互不相干。）
if(NOT "${BITCASK_SANITIZE}" STREQUAL "")
    target_link_libraries(gen_inert_table PRIVATE bitcask_sanitizers)
endif()

# ---------------------------------------------------------------------------
# migrate_le — v1 大端 → 当前纪元离线迁移工具（旧入口,保留兼容;新增迁移
# 请走统一入口 bitcask_migrate）。
# ---------------------------------------------------------------------------
add_executable(migrate_le tools/migrate_le.cpp)
target_link_libraries(migrate_le
    PRIVATE bitcask_fileops bitcask_format bitcask_io
            bitcask_warnings bitcask_sanitizers)

# ---------------------------------------------------------------------------
# bitcask_migrate — 格式纪元统一迁移入口（detect / be2le / tstamp64）。
# ---------------------------------------------------------------------------
add_executable(bitcask_migrate tools/bitcask_migrate.cpp)
target_link_libraries(bitcask_migrate
    PRIVATE bitcask_fileops bitcask_format bitcask_io
            bitcask_warnings bitcask_sanitizers)

# vec_engine_migrate — 向量引擎离线切换（S32-M4;设计 §6.4）。只改 meta,
# 目标引擎索引由首次 open 全量 fold 重建（属性测试守护）。
add_executable(vec_engine_migrate tools/vec_engine_migrate.cpp)
target_link_libraries(vec_engine_migrate
    PRIVATE bitcask_cask bitcask_io
            bitcask_warnings bitcask_sanitizers)

# 生成物放**构建树**，不进源码树：每棵构建树各有一份，表跟着本树链接的 ICU 走。
# 目录布局 generated/include/bitcask/detail/ 与源码树 include/ 同构，消费者照旧写
# `#include "bitcask/detail/inert_table.hpp"`；BITCASK_GENERATED_INCLUDE_DIR 经
# bitcask_text / bitcask_static 的 BUILD_INTERFACE 传给所有 include text_utils.hpp
# 的目标，安装时从这里装进 include/bitcask/detail/（见下方 Install 规则）。
# 被 add_subdirectory 时 CMAKE_CURRENT_BINARY_DIR 是下游给的那棵子构建目录，
# 同样落在构建树里——源码树可以只读（下游把本库源码只读挂进容器编也成立）。
set(BITCASK_GENERATED_INCLUDE_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated/include")
set(INERT_TABLE_HPP "${BITCASK_GENERATED_INCLUDE_DIR}/bitcask/detail/inert_table.hpp")
file(MAKE_DIRECTORY "${BITCASK_GENERATED_INCLUDE_DIR}/bitcask/detail")

# 15.4.3 及以前把这份表生成在**源码树** include/bitcask/detail/ 下（已 gitignore）。
# 旧检出里多半还留着一份：它与 include/ 同名同路径，凡是 include 路径里源码树
# include/ 排在 generated/include 前面的 TU（下游自己加 -I 的情形无从保证次序）
# 都会静默拿到它——那是**别的构建、可能是别的 ICU 版本**的表。不替用户删源码树
# 里的文件，直接停下并给出删除命令；它是纯构建产物，删掉总是安全的。
set(_bitcask_stale_inert "${CMAKE_CURRENT_SOURCE_DIR}/include/bitcask/detail/inert_table.hpp")
if(EXISTS "${_bitcask_stale_inert}")
    message(FATAL_ERROR
        "libbitcask: 源码树里有旧版构建留下的生成头:\n"
        "  ${_bitcask_stale_inert}\n"
        "该表现在生成在构建树（${INERT_TABLE_HPP}），源码树里这份会遮住它、"
        "让部分 TU 拿错 ICU 版本的表。它是构建产物（已 gitignore），请删除后重新配置:\n"
        "  cmake -E rm -f \"${_bitcask_stale_inert}\"")
endif()

# 正常的增量规则：OUTPUT 只 DEPENDS 生成器可执行文件（DEPENDS 写目标名，CMake
# 同时加目标级与文件级依赖）。ICU 换了（换 system / vendored 来源、升级系统库）
# 生成器就会重链、比表新，于是重新生成。
#
# 15.4.3 及以前是 add_custom_target(ALL) 每次构建都重跑，理由是那份表在**源码树**
# 里被所有构建树共享：另一棵树（不同 ICU 版本，实测 system 76.1 / vendored 78.3）
# 刚写过它，本树的 exe 比它旧，OUTPUT 规则就判为最新、沿用别人的表。表挪进各自的
# 构建树后，共享不存在了，这个理由随之消失。
#
# 生成器「内容不变不落盘」的行为保留：生成器因无关改动重链（它链 bitcask_io）
# 时，表的 mtime 不动，下游 TU 不重编（Ninja 对 custom command 开 restat；
# Makefile / VS 下只是每次多跑一遍生成器，不重编）。
# 兜底仍是 tests/analyzer_test.cpp 的 NfkcInert.TableOracleExhaustive——把表与
# **当前链接的 ICU** 双向逐码点比对，版本错配即红。
#
# 多配置生成器（VS / Ninja Multi-Config）：输出路径不分配置。表只取决于 ICU 版本，
# 与 Debug / Release 无关；命令里的生成器按当前配置解析（$<TARGET_FILE>），
# Windows 下它与 ICU DLL 同在 bin/（见文件开头 CMAKE_RUNTIME_OUTPUT_DIRECTORY 段）。
if(NOT WIN32 AND NOT "${BITCASK_SANITIZE}" STREQUAL "")
    # 生成器被插桩后会在构建期跑一次：关掉它退出时的泄漏检测——它是构建工具，
    # ICU 的静态缓存若被判泄漏不该打断构建（测试进程的检测不受影响；Windows 无 LSan）。
    set(_inert_gen_cmd "${CMAKE_COMMAND}" -E env ASAN_OPTIONS=detect_leaks=0 "$<TARGET_FILE:gen_inert_table>")
else()
    set(_inert_gen_cmd gen_inert_table)
endif()
add_custom_command(
    OUTPUT "${INERT_TABLE_HPP}"
    COMMAND ${_inert_gen_cmd} "${INERT_TABLE_HPP}"
    DEPENDS gen_inert_table
    COMMENT "Generating NFKC inert range table"
    VERBATIM
)
# 目标名保留：bitcask_text / tests 的 add_dependencies 与 CI clang-tidy 那步
# （--target generate_inert_table）都按名字引用它。
add_custom_target(generate_inert_table ALL DEPENDS "${INERT_TABLE_HPP}")

# ---------------------------------------------------------------------------
# cppjieba — jieba 中文分词（header-only，依赖 limonp）。
# 两者均以 submodule 形式置于 third_party/。
# ---------------------------------------------------------------------------
if(NOT EXISTS "${PROJECT_SOURCE_DIR}/third_party/cppjieba/include/cppjieba/Jieba.hpp" OR
   NOT EXISTS "${PROJECT_SOURCE_DIR}/third_party/limonp/include/limonp/StringUtil.hpp")
    message(FATAL_ERROR
        "third_party/cppjieba 或 third_party/limonp 未初始化。请运行:\n"
        "  git submodule update --init third_party/cppjieba third_party/limonp")
endif()

if(NOT TARGET cppjieba)
    add_library(cppjieba INTERFACE)
    # SYSTEM：cppjieba/limonp 是 vendored 第三方头，含大量 -Wold-style-cast/
    # -Wsign-conversion 等告警；标 SYSTEM 让编译器视为系统头、不对其告警，
    # 使 BITCASK_WERROR（-Werror）只作用于 first-party 代码。
    target_include_directories(cppjieba SYSTEM INTERFACE
        "${PROJECT_SOURCE_DIR}/third_party/cppjieba/include"
        "${PROJECT_SOURCE_DIR}/third_party/limonp/include"
    )
endif()

set(BITCASK_JIEBA_DICT_DIR "${PROJECT_SOURCE_DIR}/third_party/cppjieba/dict"
    CACHE INTERNAL "cppjieba 词典目录")

# ---------------------------------------------------------------------------
# bitcask_text — 文本分词器（Analyzer 抽象基类 + NgramAnalyzer + 工厂）。
# ---------------------------------------------------------------------------
add_library(bitcask_text STATIC
    src/text/analyzer.cpp
    src/text/jieba_analyzer.cpp
    src/text/text_encoding.cpp   # S38：ICU ucnv 编码转换（GB18030 等 → UTF-8）
)
target_include_directories(bitcask_text PUBLIC include
    "$<BUILD_INTERFACE:${BITCASK_GENERATED_INCLUDE_DIR}>")  # 生成的 detail/inert_table.hpp
target_link_libraries(bitcask_text
    PUBLIC  ${BITCASK_ICU_TARGETS}
    PRIVATE bitcask_warnings bitcask_sanitizers cppjieba
            bitcask_io  # S87：jieba 词典探测走 detail::open_read_cloexec（io::File）
)
add_dependencies(bitcask_text generate_inert_table)

# ---------------------------------------------------------------------------
# H5:预编译头（PCH）——预编译重型 STL 公共头，编译时间 −20~30%。重型 TU
# （cask/search/keydir/bm25/text）各自 PCH 同一组头（均共享 warnings/sanitizers
# 选项 → flags 一致）。仅 STL 头入 PCH（恒可用、与各 TU 无冲突）。排查 PCH 相关
# 编译异常时可 -DBITCASK_PCH=OFF 关闭。
#
# S89：clang 编非 x86-64 目标时缺省关。实录（OpenBSD 7.8 arm64，clang 19.1.7）：AArch64
# 的 va_list 是内建的 std::__va_list，经 PCH 载入后与 TU 里再见到的那份成了两个声明，
# 之后任何一处 <stdarg.h>（系统头经 <locale> / <thread> 就会带进来）都报
# 「reference to '__builtin_va_list' is ambiguous」——同一 TU 去掉 PCH 即零错误。
# 是否撞上取决于 TU 里头文件的先后（bm25 / text / index_authority 撞了，cask 没撞），
# 所以整体关，不逐个挑。仍可 -DBITCASK_PCH=ON 强开。
# ---------------------------------------------------------------------------
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND NOT BITCASK_TARGET_X86_64)
    set(_bitcask_pch_default OFF)
else()
    set(_bitcask_pch_default ON)
endif()
option(BITCASK_PCH "预编译头加速编译（x86-64 或非 clang 时默认 ON）" ${_bitcask_pch_default})
if(BITCASK_PCH)
    set(_bitcask_pch_headers
        <algorithm> <cstdint> <expected> <memory> <optional>
        <span> <string> <string_view> <unordered_map> <vector>)
    foreach(_t bitcask_cask bitcask_text_plugin bitcask_index_authority bitcask_bm25 bitcask_text)
        target_precompile_headers(${_t} PRIVATE ${_bitcask_pch_headers})
    endforeach()
endif()

# ---------------------------------------------------------------------------
# libbitcask 聚合 target（libbitcask.a + libbitcask.so）
# ---------------------------------------------------------------------------

# libbitcask.so — 共享库, C API (extern "C") 跨 ABI 稳定
add_library(bitcask_shared SHARED
    c_api/bitcask_kv.cpp     # S19-5：C API 分文件（KV/生命周期/迭代/管理）
    c_api/bitcask_text.cpp   # S19-5：BM25 文本搜索
    c_api/bitcask_vec.cpp    # S19-5：向量/混合检索
)
target_include_directories(bitcask_shared
    PUBLIC include c_api
    PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")  # 生成的 bitcask_version.h
# S74：bitcask_cask 是插桩的，本目标自己也要带 bitcask_sanitizers（其余第一方目标都带，
# 只漏了这里）。MSVC 下不带就是 LNK2038 annotate_* 不匹配；Linux 下 .so 的未定义
# `__asan_*` 靠加载它的进程兜住，所以那边从没现形。
target_link_libraries(bitcask_shared PRIVATE bitcask_cask bitcask_sanitizers)
target_compile_definitions(bitcask_shared PRIVATE BITCASK_DLL_EXPORTS)
set_target_properties(bitcask_shared PROPERTIES
    OUTPUT_NAME "bitcask"
    VERSION "${PROJECT_VERSION}"
    SOVERSION "${PROJECT_VERSION_MAJOR}"
)
add_library(Bitcask::shared ALIAS bitcask_shared)

# S90-7：私有静态 TBB（bundled，或找到的 TBB::tbb 是静态库）⇒ 本库自己藏掉它的符号，不靠下游
# 记得加参数。只留 bitcask_*（C API）；Windows 本来只导出 BITCASK_API，不用改。
# 共享 TBB（system / prefix / parent）时导出面保持 S90 之前的样子。
# 下游拿 bitcask_static（.a）链自己的 .so 时，藏符号是下游最终链接那一步的事。
if(BITCASK_TBB_PRIVATE AND NOT WIN32)
    if(APPLE)
        target_link_options(bitcask_shared PRIVATE
            "LINKER:-exported_symbols_list,${PROJECT_SOURCE_DIR}/cmake/bitcask_shared.exp")
    else()
        target_link_options(bitcask_shared PRIVATE
            "LINKER:--version-script=${PROJECT_SOURCE_DIR}/cmake/bitcask_shared.map"
            "LINKER:--exclude-libs,ALL")
        set_property(TARGET bitcask_shared APPEND PROPERTY
            LINK_DEPENDS "${PROJECT_SOURCE_DIR}/cmake/bitcask_shared.map")
    endif()
endif()

# S90-6：prefix / parent（共享 TBB 来自别人给的前缀或上层）⇒ 产物不带构建期绝对 RPATH。
# CMake 缺省给构建树里的库写指向 TBB 前缀的绝对 RPATH，install 时才换掉；而 Keelson 直接从
# 构建目录拷产物、不走 install ⇒ 编译机的路径会进发布件。这里构建树即用安装形态：只带
# $ORIGIN / @loader_path（同目录的 libtbb；不同目录靠宿主按全路径预装，§2.2）。
# 构建树里的测试要能装上 libbitcask.so 的 DT_NEEDED libtbb：把 TBB 的共享库拷到 libbitcask.so
# 旁边——恰好就是 Keelson 平铺布局的样子。
if(BITCASK_TBB_PROVIDER_EFFECTIVE MATCHES "^(prefix|parent)$" AND NOT BITCASK_TBB_PRIVATE)
    if(APPLE)
        set(_bitcask_origin "@loader_path")
    else()
        set(_bitcask_origin "$ORIGIN")
    endif()
    set_target_properties(bitcask_shared PROPERTIES
        BUILD_WITH_INSTALL_RPATH ON
        INSTALL_RPATH "${_bitcask_origin}"
        INSTALL_RPATH_USE_LINK_PATH OFF)
    if(UNIX)
        add_custom_command(TARGET bitcask_shared POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:TBB::tbb>"
                "$<TARGET_FILE_DIR:bitcask_shared>/$<TARGET_SONAME_FILE_NAME:TBB::tbb>"
            COMMENT "S90-6：把 $<TARGET_SONAME_FILE_NAME:TBB::tbb> 放到 libbitcask 旁（构建树按平铺布局）"
            VERBATIM)
    endif()
    unset(_bitcask_origin)
endif()

# ---------------------------------------------------------------------------
# libbitcask.a / bitcask_static.lib — 合并全部第一方归档为单一静态库。
#
# S37-4：原实现**在配置期生成 bash 脚本**跑 `ar x` 解包 13 个归档到同一临时
# 目录再 `ar rcs` 重打包。Windows 既无 bash 也无 ar，必须重写。
#
# 现改为 CMake 原生：把各库的**对象文件**直接喂给一个真正的 STATIC target。
# `$<TARGET_OBJECTS:>` 自 CMake 3.21 起对 STATIC/SHARED 目标同样可用（不再限于
# OBJECT 库），故**无需把 13 个库改成 OBJECT 库**——链接图与 Linux 侧现有行为
# 逐字不变，只有「怎么产出这一个归档」变了。
#
# 顺带修掉的既有隐患：`ar x` 把 13 个归档解到**同一个**临时目录，不同库中的
# **同名 .o 会静默相互覆盖**（后解包的赢），产物里少一份实现且不报错。当前 43
# 个源文件基名恰好互不相同，故尚未发生——属于「加一个重名文件就中招」的定时
# 炸弹。对象文件按目标各自成路径喂进来后，结构上不再可能。
#
# 顺带修掉的一个现行缺失：**bitcask_simd 原本不在合并列表里**（S37-3 新增该库
# 时漏补）。即当前发布的 libbitcask.a 缺 cpu_features / crc32_sse42 两个 TU，
# 静态链接的下游会撞未定义符号。已补入。
# ---------------------------------------------------------------------------
add_library(bitcask_static STATIC
    $<TARGET_OBJECTS:bitcask_simd>          # S37-4 补：原漏
    $<TARGET_OBJECTS:bitcask_format>
    $<TARGET_OBJECTS:bitcask_io>
    $<TARGET_OBJECTS:bitcask_fileops>
    $<TARGET_OBJECTS:bitcask_index_authority>
    $<TARGET_OBJECTS:bitcask_docmap>
    $<TARGET_OBJECTS:bitcask_bm25>
    $<TARGET_OBJECTS:bitcask_vector>
    $<TARGET_OBJECTS:bitcask_text>
    $<TARGET_OBJECTS:bitcask_text_plugin>
    $<TARGET_OBJECTS:bitcask_vector_plugin>
    $<TARGET_OBJECTS:bitcask_hybrid>
    $<TARGET_OBJECTS:bitcask_merge>
    $<TARGET_OBJECTS:bitcask_cask>
)
# Windows：bitcask_shared 的**导入库**已叫 bitcask.lib，同目录不能再有同名的
# 合并静态库。Unix 侧 libbitcask.so 与 libbitcask.a 后缀不同，可沿用原名。
if(WIN32)
    set_target_properties(bitcask_static PROPERTIES OUTPUT_NAME "bitcask_static")
else()
    set_target_properties(bitcask_static PROPERTIES OUTPUT_NAME "bitcask")
endif()
# 归档不含第三方对象（ICU / zlib / TBB 各自成库），故静态链接的下游必须
# 一并链上它们。原 custom-target 版没有任何 usage requirement，下游只能手工
# 猜；这里补成 INTERFACE 依赖（纯增量，不改任何既有目标的链接）。
target_include_directories(bitcask_static INTERFACE include
    "$<BUILD_INTERFACE:${BITCASK_GENERATED_INCLUDE_DIR}>")  # text_utils.hpp 要生成的 inert_table.hpp
target_link_libraries(bitcask_static INTERFACE
    ZLIB::ZLIB TBB::tbb ${BITCASK_ICU_TARGETS} unordered_dense::unordered_dense)

# ---------------------------------------------------------------------------
# Install 规则
# ---------------------------------------------------------------------------
include(GNUInstallDirs)
# S37-4：Windows 的 DLL 走 RUNTIME（→ bin/，须与 exe 同目录才能被加载器找到），
# 而**导入库** bitcask.lib 走 ARCHIVE（→ lib/）。Unix 侧 .so 走 LIBRARY，
# ARCHIVE/RUNTIME 两条对它无效——故三条并存即可两平台通吃。
# 原规则已有这三条且方向正确；真正缺的是合并静态库那条（下方），
# 它此前是 install(FILES <硬编码 .a 路径>)，在 Windows 上指向不存在的文件。
install(TARGETS bitcask_shared
    EXPORT BitcaskTargets
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(TARGETS bitcask_static
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
)
# Windows 上 zlib 由子模块现编，于是它成了**我们的产物**。合并静态库不含第三方
# 对象（见 bitcask_static 上方注释），所以静态链接的下游还得拿到这一份，否则装出来
# 的包缺 crc32 等符号。Linux/BSD 走系统 zlib（BITCASK_BUNDLED_ZLIB=OFF），
# ZLIB::ZLIB 是外部 imported target，不该也无法由我们安装。
if(BITCASK_BUNDLED_ZLIB)
    install(TARGETS bitcask_zlib
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    )
endif()
# S90：bundled 的 oneTBB 恒为静态，已整份链进 libbitcask.so / bitcask.dll（藏了符号，运行
# 时不再需要 tbb12.dll / libtbb.so）。但合并静态库 libbitcask.a 同样不含它，静态链接的
# 下游还得拿到这一份——与 bitcask_zlib 同理装进 libdir。
if(BITCASK_TBB_PROVIDER_EFFECTIVE STREQUAL "bundled")
    install(TARGETS tbb
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    )
endif()

# 同理，vendored ICU 也是**我们的产物**，装出来的包必须带上它，否则静态链接的
# 下游缺 ICU 符号（合并归档不含第三方对象，见 bitcask_static 上方注释）。
# 走 install(FILES) 而非 install(TARGETS)：bitcask_icu_uc/_data 是 IMPORTED
# 目标，install(TARGETS) 不接受。BITCASK_ICU_VENDORED=OFF（系统 ICU）时什么
# 也不装——那是外部依赖，不该由我们分发。
if(BITCASK_ICU_VENDORED)
    install(FILES ${BITCASK_ICU_VENDORED_LIBS}
        DESTINATION ${CMAKE_INSTALL_LIBDIR}
    )
    # Windows 上 ICU 只有 DLL 一种形态（allinone.sln 全是 DynamicLibrary，
    # 见 cmake/BitcaskICU.cmake §2a）。上面装进 lib/ 的是**导入库**，真正的
    # icuuc<major>.dll / icudt<major>.dll 必须与 exe 同目录才加载得到，故走
    # BINDIR。Unix 的 vendored ICU 是静态库，这个变量为空，整条不生成。
    if(BITCASK_ICU_VENDORED_DLLS)
        install(FILES ${BITCASK_ICU_VENDORED_DLLS}
            DESTINATION ${CMAKE_INSTALL_BINDIR}
        )
    endif()
    install(DIRECTORY "${BITCASK_ICU_VENDORED_INCLUDE}/unicode"
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
        FILES_MATCHING PATTERN "*.h"
    )
endif()
install(DIRECTORY include/bitcask
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    FILES_MATCHING PATTERN "*.hpp"
    PATTERN "inert_table.hpp" EXCLUDE   # 源码树里不该有；有也是旧构建的残留，不装
)
# 公开头 text_utils.hpp include 了生成的 detail/inert_table.hpp：装本构建树那份
# （与本次链接的 ICU 一致），落到与源码树同构的 include/bitcask/detail/。
install(FILES "${INERT_TABLE_HPP}"
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/bitcask/detail
)
# bitcask_c.h 是伞头，包含另外三个，须一起装。
install(FILES c_api/bitcask_c.h c_api/bitcask_kv.h c_api/bitcask_text.h c_api/bitcask_vec.h
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)

# ---------------------------------------------------------------------------
# Tests (GoogleTest via submodule: third_party/googletest)
# ---------------------------------------------------------------------------
if(BUILD_TESTING)
    add_subdirectory(tests)

    # 离线工具在**非 ASCII 目录**下的入口（2026-11-23 反馈）。Windows 上窄 argv
    # 是系统 ACP（简中 936/GBK），工具必须先转成库约定的 UTF-8 再交给库——
    # 否则 vec_engine_migrate 连 write.lock 都拿不到，却报「store in use」。
    # 两个用例都拿一个只放着坏 meta 的目录：期望工具**越过锁 / 编码这关**、停在
    # 校验 meta 那一步（退出码非 0，靠 PASS_REGULAR_EXPRESSION 判定）。修前
    # vec_engine_migrate 的输出是 `cannot acquire`，FAIL_REGULAR_EXPRESSION 把它
    # 钉死为失败。
    set(_bitcask_cjk_tool_dir "${CMAKE_CURRENT_BINARY_DIR}/工具-目录-vé")
    file(MAKE_DIRECTORY "${_bitcask_cjk_tool_dir}")
    file(WRITE "${_bitcask_cjk_tool_dir}/bitcask.meta" "not-a-bitcask-meta")
    add_test(NAME Tools.VecEngineMigrateNonAsciiDir
        COMMAND vec_engine_migrate --dir "${_bitcask_cjk_tool_dir}" --to ivfrq --dry-run)
    set_tests_properties(Tools.VecEngineMigrateNonAsciiDir PROPERTIES
        PASS_REGULAR_EXPRESSION "read meta failed"
        FAIL_REGULAR_EXPRESSION "cannot acquire")
    add_test(NAME Tools.MigrateDetectNonAsciiDir
        COMMAND bitcask_migrate detect "${_bitcask_cjk_tool_dir}")
    set_tests_properties(Tools.MigrateDetectNonAsciiDir PROPERTIES
        PASS_REGULAR_EXPRESSION "has no valid BCME magic"
        FAIL_REGULAR_EXPRESSION "cannot open")
    unset(_bitcask_cjk_tool_dir)

    # `cmake --build . --target check` = 并行 ctest。test preset 里配不了 jobs
    # （CMakePresets 是 version 3，execution.jobs 要 version 6 / CMake ≥ 3.29），
    # 串行跑 966 个用例 437 s、-j 8 只要 91 s，成本几乎全是进程启动。
    include(ProcessorCount)
    ProcessorCount(_bitcask_check_jobs)
    if(_bitcask_check_jobs LESS 1)
        set(_bitcask_check_jobs 1)
    endif()
    # 照核数开，不封顶。13.0.0 曾封顶 8：14 核满载（-j 14）时两个用例对调度时序的假设
    # 偏紧会假红（AtomicBatchVisibilityTest.HeadThenTailNeverShowsHalfBatch、
    # OkiCompactionModelTest.ConcurrentLoaderNeverFallsBackToUnloaded）；S77 把读写交叠
    # 改成由同步点 / 条件循环保证后去掉（feedbacks/2026-11-23-two-timing-sensitive-tests-fail-under-full-load.md）。
    add_custom_target(check
        COMMAND ${CMAKE_CTEST_COMMAND} --output-on-failure -j ${_bitcask_check_jobs}
        WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
        USES_TERMINAL
        COMMENT "Running tests (parallel ctest, -j ${_bitcask_check_jobs})"
        VERBATIM)
    unset(_bitcask_check_jobs)
endif()

# ---------------------------------------------------------------------------
# Benchmarks (Google Benchmark via submodule: third_party/benchmark). Off by default.
# ---------------------------------------------------------------------------
option(BITCASK_BUILD_BENCHMARKS "Build C++ micro-benchmarks" OFF)
if(BITCASK_BUILD_BENCHMARKS)
    add_subdirectory(bench)
endif()

message(STATUS "libbitcask: C++${CMAKE_CXX_STANDARD}, build type ${CMAKE_BUILD_TYPE}")
