# 写锁刚建好、pid 还没写时被当成陈旧锁删掉：并发打开同一个库会两边都拿到写锁

**报的人**：锦书（Clojure 桌面应用；经 Keelson 2.0.0 的 clj-bitcask，libbitcask 15.0.0 `810b9c2`）。
**严重度**：🔴 单写者保证被打破：同一个目录被并发打开时，两个打开方都可能认为自己持有 `bitcask.write.lock`，随后同时写 meta / 数据文件。
轻则一方报 `kIo "write meta failed"`，重则两个写者同时写同一个库。
**要的**：写锁（以及 merge 锁）在「锁文件已存在但内容还是空的」那一刻不能被别人当成陈旧锁回收；修法建议见文末。

## 症状

锦书有一处自己的竞态（新书首次打开时有两条路径同时 `bitcask_open` 同一个**新**目录；锦书已修，`3192a835`）。修之前做了个压力测试：
连续建 40 本空书，每本让两个线程用同一个门闩同时出发、各自打开该书的库目录（clj-bitcask `open` ⇒ `bitcask_open`，纯 KV）。每轮结果：

| 轮 | 失败数 / 40 | 失败的样子 |
|---|---|---|
| 1 | 22 | `bitcask_open：I/O 错误：write meta failed` |
| 2 | 35 | `bitcask_open：I/O 错误：write meta failed` |
| 3 | 21 | `bitcask_open：存储被另一个写者锁着：…/bitcask.write.lock`（以及 write meta failed） |

`kWriteLocked` 是预期的（单写者，后到的拒绝）。**`write meta failed` 不应该出现**：`Cask::open` 先 `acquire_open_locks()` 后 `check_or_create_meta()`，
拿不到锁的一方应该停在拿锁那一步，根本走不到写 meta。能走到，说明两方都拿到了锁。

## 位置

`src/cask/cask.cpp`：

- `acquire_writer_lock`（`:182`）：`lock::FileLock::acquire(lock_path, /*write*/ true)` 以 `O_EXCL` **建一个空文件**；成功后才在 `:197–201`
  `write_data(make_lock_payload(""))` 写 pid 行 + 进程令牌。两步之间锁文件存在、内容为空。
- 另一方此时 `O_EXCL` 得到 `EEXIST`（`:185`），调 `try_remove_stale_lock`（`:145`）：读锁文件 ⇒ 空 ⇒ `parse_leading_pid` 回 `-1` ⇒
  按注释「pid == -1 means no parseable PID … Treat as stale」判死（`:155–166` 附近）⇒ `io::remove_file(path)` **删掉第一方刚建的锁** ⇒ 回 `:187`
  再 `O_EXCL` 成功。现在两方都持有「写锁」：第一方的 fd 还开着，但它的目录项已经被删、被第二方的新文件替换。
- 之后两方都进 `check_or_create_meta()`，在同一个新目录上同时 `meta::write_meta` ⇒ 其中一方 `kIo "write meta failed"`（`:669`）；
  如果目录已有 meta（不是新库），两方就都会往下走成写者。
- merge 锁同一写法：`acquire_open_locks` 的 merge_only 分支 `:423–440`（`O_EXCL` 建空文件 → `try_remove_stale_lock` → 之后才写 pid）。

`try_remove_stale_lock` 的注释写的是「竞态窗口：从读 pid 到 unlink 之间，另一 writer 可能写了新 lock 而被误删；暴露面极小——只在 crash recovery 路径出现」。
实际不止崩溃恢复：**任何**两个打开只要撞在「建文件」与「写 pid」之间，空文件就被当成陈旧锁。进程内并发（同进程两个线程开同一目录）与
跨进程并发（两个程序同时开同一个库）都会撞上；`write_data` 走 kSyncAll（O_SYNC），这个窗口在慢盘上并不短。

## 影响面

- **谁会撞**：任何会在同一时刻对同一目录发起两次 `bitcask_open`（read_write）的使用方——进程内多线程首开（锦书就是这样撞上的），
  或两个进程同时开同一个库（桌面应用 + 外部工具 / CLI）。目录越新（要建 meta）、盘越慢（O_SYNC 写 pid），窗口越大。merge 锁同理。
- **撞了会怎样**：新目录 ⇒ 一方 `kIo "write meta failed"`（另一方成功）；已有目录 ⇒ **两方都成为写者**，单写者保证失效，
  之后两个进程 / 句柄同时写数据文件与索引，有损坏数据的风险。
- **报不报错**：前一种报（但报的是误导性的 I/O 错误，不是 `kWriteLocked`）；后一种**一个字都不报**。

## 怎么撞上的

最小用例（gtest **示意**：`Cask::open` / `CaskOptions` / `error().code` / `make_temp_dir` 是按常见写法写的，没逐个核对仓里实际接口，落地时照现有测试改；建议加进 cask 的并发打开测试）：

```cpp
// 两个线程同时打开同一个新目录（read_write）：必须恰好一个成功、另一个 kWriteLocked；
// 现状会出现两个都过锁、其中一个 kIo "write meta failed"，或两个都成功。
TEST(CaskOpen, ConcurrentOpenOfFreshDirIsSingleWriter) {
  for (int round = 0; round < 200; ++round) {
    auto dir = make_temp_dir();
    std::barrier sync(2);
    std::array<std::expected<std::unique_ptr<Cask>, CaskFault>, 2> r;
    auto go = [&](int i) { sync.arrive_and_wait(); r[i] = Cask::open(dir, CaskOptions{}); };
    std::thread a(go, 0), b(go, 1);
    a.join(); b.join();
    int ok = r[0].has_value() + r[1].has_value();
    ASSERT_EQ(ok, 1) << "round " << round;
    auto& bad = r[0] ? r[1] : r[0];
    ASSERT_EQ(bad.error().code, CaskError::kWriteLocked) << "round " << round;
  }
}
```

（两进程版：两个进程对同一新目录同时 `bitcask_open`，结论相同。）

## 建议（任选，按推荐排；下游不替 libbitcask 拍板）

1. **锁文件一出现就带着 pid**（推荐，根治）：先把 payload 写进同目录的临时文件（`bitcask.write.lock.<pid>.<随机>`，fsync），
   再原子地放到锁路径上且**不覆盖**：POSIX 用 `link(tmp, lock)`（已存在 ⇒ `EEXIST`）后 `unlink(tmp)`，或 Linux `renameat2(..., RENAME_NOREPLACE)`；
   Windows 用 `MoveFileExW(tmp, lock, 0)`（不带 `MOVEFILE_REPLACE_EXISTING`，已存在即失败）。这样就不存在「锁文件存在但还是空的」这个状态，
   `try_remove_stale_lock` 读到的永远是完整的 pid + 令牌。
2. **空 / 读不出 pid 不立刻判死**：`pid == -1` 时先看锁文件 mtime，距今小于宽限（例如 5 s）就当作「正在建」⇒ 回 `kWriteLocked`；
   或短暂重读几次（例如 10 ms × 20）再下结论。改动最小，能挡住绝大多数并发；崩溃留下的空锁过了宽限照旧回收。
3. **回收时防误删**：判死后不要直接 `remove_file(path)`，而是把它 `rename` 到唯一的墓碑名再核对内容是否仍是刚才读到的那份
   （不是就放回、回 `kWriteLocked`），避免删掉别人刚换上的新锁。可与 1 / 2 叠用。

无论哪种，`try_remove_stale_lock` 的注释（「只在 crash recovery 路径出现」）都该改掉，并把上面的并发打开用例收进回归（写锁与 merge 锁各一条）。

## 下游的临时做法

锦书已在自己这一侧保证同一进程内对同一目录只打开一次（`book_store/migrate!` 首次打开改在句柄锁里，提交 `3192a835`，回归测试
`book-store-test/empty-book-first-open-does-not-race`）。跨进程并发打开（例如锦书与外部工具同时开同一本书的库）仍依赖 libbitcask 修这一处。

## 回没回

✅ 已修（S85，2026-12-15，**15.1.0 已发版**）。病因读代码核实，与本文一致；另找到两处同类窗口一并修：
`FileLock::write_data` 先 `ftruncate(0)` 再写（换活跃文件时锁又会变空），以及两方同时撞上同一把真陈旧锁时后一方把前一方新放的锁删掉。

- **建议 1（采纳）**：`FileLock::acquire_published` —— 先写同目录临时文件 `bitcask.write.lock.tmp.<pid>.<序号>`（`O_EXCL | O_SYNC`），再
  `io::rename_no_replace` 不覆盖地挪到锁路径（POSIX `link` + `unlink`，不支持硬链接的文件系统上 Linux 退 `renameat2(RENAME_NOREPLACE)`；
  Windows `MoveFileExW` 不带 `MOVEFILE_REPLACE_EXISTING`）。两种都不支持时退回旧做法。`write_data` 改先写后截，任何时刻锁文件都不空。
- **建议 2（叠加）**：读不出 pid 的锁（空 / 残缺）mtime 在 5 s 内当作「正在建」⇒ `kWriteLocked`；崩溃留下的空锁过了宽限照旧回收。
  挡的是 ≤ 15.0.0 的旧版本进程写出的空锁窗口。
- **建议 3（叠加）**：回收时先 `rename` 到唯一墓碑名 `bitcask.write.lock.stale.<pid>.<序号>`，核对墓碑与判死时打开的是同一个文件
  （设备号 + inode / 文件索引），不是就不覆盖地挪回去、报 `kWriteLocked`。另外 `release_quiet` 只删仍是自己的那把锁。
- 写锁与 merge 锁走同一条路径（`acquire_lock_file`）；`try_remove_stale_lock` 的注释已改。
- 回归 `tests/s85_writer_lock_race_test.cpp`：本文的并发用例按仓里接口改写（`std::barrier` 两线程，新目录 / 已有目录 / merge_only /
  同撞一把陈旧锁，各 200 轮，恰好一个成功、另一个 `kWriteLocked`），加陈旧锁 / 空锁宽限的回收用例。修前 5 / 7 红（新目录第 0～2 轮即
  `write meta failed`，已有目录与 merge_only 第 0～30 轮出现双持有），修后全绿、重复 10 次无失败。
- 没处理的边角：三方在微秒级窗口里同时撞同一把陈旧锁仍可能短暂双持有；旧版本（≤ 15.0.0）进程与新版本并发打开时，旧版本那一方
  仍可能删新版本的锁（它不认宽限）；Windows 路径没有实机验证。详见 `TASK.md` S85。
- 锦书侧：同进程内的绕法（`3192a835`）可以保留；跨进程并发打开要等 libbitcask 发版、Keelson 升级后才有保证。
