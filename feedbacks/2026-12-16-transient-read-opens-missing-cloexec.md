# 短暂打开的读路径不带 CLOEXEC：宿主多线程并发 spawn 时，子进程继承 `bitcask.meta` / 同义词表 / jieba 词典 / ckpt 的 fd

**报的人**：strake（反馈 #21 修完后的 CLOEXEC 普查，2026-12-16；`designs/strake-proc-design.md` §8，strake `TASK.md` FB-12 续「deps 只列未改」；
普查对象是 strake 的 `c/deps/libbitcask` 副本，Linux x64）。
**严重度**：🟡 不报错、不崩：fd 泄漏到子进程，窗口很短，但宿主多线程 spawn 时几乎必中。
**要的**：库内建的每个 fd 都**原子**带 CLOEXEC（`O_CLOEXEC` / `"e"`），不留「打开后再 `fcntl`」的窗口。

## 症状

下游原文（strake 普查）：

> libbitcask 的 `io::File` / `fopen` 包装带 CLOEXEC / `"e"`，但 `src/cask/meta_file.cpp:81` 与 `include/bitcask/synonym_map.hpp:22`
> 用 `std::ifstream`（无 CLOEXEC，短暂打开）

strake 反馈 #21 的形态：宿主（SBCL / CCL）多线程，一条线程 spawn 子进程时，另一条线程开着的不带 CLOEXEC 的 fd 被子进程继承
（#21 里是管道写端，让父进程等 EOF 永远等不到）。libbitcask 这几处是只读文件，后果轻得多——子进程多持一个只读 fd
（拖住已删文件的空间、能读到库内容），不会挂死——但形态相同。

## 位置

（行号是 15.1.1 `dd21486`；strake 副本里 `meta_file.cpp` 的行号旧。）

- `src/cask/meta_file.cpp:160` `read_meta`：`std::ifstream f(path, std::ios::binary)`——libstdc++ 的 `basic_filebuf` 走 `fopen`，不带 `"e"`。
  每次 `Cask::open` 都读。
- `include/bitcask/synonym_map.hpp:22` `SynonymMap::load_from_file`：`std::ifstream file(path)`。C API `bitcask_open` 带 `synonym_file_path` 时走。
- **普查补出的**（下游没列）：
  - `src/text/jieba_analyzer.cpp:88` `jieba_missing_dict_file`：`std::ifstream` 探五个词典文件可读（S57）。`Cask::open` 与 jieba 分析器工厂都走。
  - `include/bitcask/detail/file_util.hpp:146` `read_file_bytes`：`io::File::open(path, kReadOnly)` **漏了 `kCloseOnExec`**（io 层要显式给这一位）。
    keydir 快照 / HNSW payload / BM25 段 / migrate 等整读都经它。
  - `include/bitcask/search_checkpoint.hpp:294` `SearchCheckpoint::open`：同上漏 `kCloseOnExec`；句柄随 `OpenedCheckpoint` 留着、按需定位读。

## 怎么撞上的

几条线程不停地走上面五个入口，主线程同时连续 posix_spawn 一个子进程，子进程 exec 后 fstat 自己的 3 以上全部 fd、
按 (dev, ino) 比对是否指向库目录里的文件（`tests/process_isolation_test.cpp` 的 `cloexec_probe`）。15.1.1 上 **40 次 spawn 40 次泄漏**。

## 影响面

- **谁会撞**：多线程宿主里一边开库 / 读 ckpt / 加载同义词，一边 fork+exec 子进程的——strake、JVM（ProcessBuilder）、BEAM（open_port）都是。
- **撞了会怎样**：子进程多持一个指向库内文件的只读 fd，直到它退出或自己关；fd 指向的文件被 merge 删掉后空间要等子进程退出才回收。
- **报不报错**：不报。单线程测试永远看不见（spawn 之前 fd 早关了）。

## 建议（下游不替 libbitcask 拍板）

1. `std::ifstream` 换成带 `"e"` / `O_CLOEXEC` 的打开（库里已有 `io::File` / `fopen_utf8`）；
2. 顺手查一遍其余建 fd 的地方。

## 下游的临时做法

无（下游改不了库内的打开；strake 自己的 spawn 在 exec 前关掉 3 以上的全部 fd，所以 strake 的子进程不受影响，别的宿主不一定这么做）。

## 回没回

✅ 已修（S87，2026-12-16，**已随 15.1.2 发版**）。下游列的两处属实，普查另找到三处一并修。

- **普查**（`src` / `include` / `c_api` / `tools`，不含 `third_party/`）：建 fd 的只有 io 后端的 `::open`（`O_CLOEXEC` 由 `OpenFlag::kCloseOnExec` 决定）、
  `fopen_utf8`（POSIX 下自动补 `"e"`）、`std::ifstream` 三处、`fs::directory_iterator`（libstdc++ → glibc `opendir`，自带 `O_CLOEXEC`）。
  没有 `pipe` / `dup` / `socket` / `mkstemp` / `eventfd` / `epoll` / `inotify` / `memfd`。`io::File::open` / `io::PosixFile::open` / `open_handle` 的 16 处调用里漏
  `kCloseOnExec` 的两处即上文 `read_file_bytes` 与 `SearchCheckpoint::open`。
- **修法**：`file_util.hpp` 新加 `detail::open_read_cloexec(path)`（`kReadOnly | kCloseOnExec`，Windows 句柄本不继承、该位为 no-op）；
  五处都改走它。`read_meta` / `load_from_file` 整读进内存再按原逻辑解析——报错分类与报文不变（打不开 ⇒ `kIo` + errno；读不满定长头 ⇒
  `kCorrupt` / `EIO`；同义词表打得开读失败 ⇒ 空表、true，同原 `ifstream`）。
- **守门**：新 `scripts/check-cloexec.sh`（CI `path-encoding` 作业加一步）：禁 `std::*fstream`、裸 `fopen`、漏 `kCloseOnExec` 的
  `io::File::open` / `open_handle`、裸建 fd 的系统调用。对 15.1.1 源码跑报出上面四处（`read_file_bytes` 在包装所在文件、放行清单里，靠运行期用例盖）。
- **回归**：`ProcessIsolationTest.TransientReadOpensAreNotInheritedUnderConcurrentSpawn`（上面的复现，修前 40 / 40 泄漏）、
  `ProcessIsolationTest.ReadOpenHelpersSetFdCloexec`（`open_read_cloexec`、`SearchCheckpoint::open` 持有的句柄、`fopen_utf8` 三种 mode 的 `F_GETFD`）。
- **没改的**：`bench/`（`/proc/self/status` 的 `ifstream`、`fopen`）与 `tests/` 不进宿主进程；`third_party/` 不改——cppjieba 在 `Cask::open`
  （jieba 分析器）里用 `std::ifstream` 读词典文件（`DictTrie.hpp` / `HMMModel.hpp` / `KeywordExtractor.hpp`），仍是短暂打开、不带 CLOEXEC；库这一侧够不着（要么给上游提，要么宿主自己在 exec 前关 fd）。
- C API / 类布局 / 盘上格式不变。
