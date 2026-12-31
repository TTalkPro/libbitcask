# 预算封口后 BM25 段数随写入一直涨：段合并只在 checkpoint 静止点、每次一组，不写的库永远收敛不了

**报的人**：Astrolabe CL 版（经 strake `strake/kv`，libbitcask 15.4.3 `2d3a96a`；Linux x64），CL-31「检索内存修复后复测」。
**严重度**：🟡 不报错、不丢数据、检索结果正确；盘上与内存多占，段数随写入线性涨。

## 症状

15.4.3（S92，在建段 RAM 预算缺省 16 MiB）修好了句柄占内存，但首轮同步 5 万封邮件后：

```text
                       15.4.2 及以前   15.4.3
BM25 段数                         1        62
search 目录                    83 MB    108 MB
有数据启动后空闲 PSS            216 MB    248 MB
翻页峰值 PSS                   251 MB    306 MB
```

段数随写入一直涨，不 close 就不降；关了再开、反复 checkpoint 也只是每次少 7 个。

## 位置

- `src/search/text_plugin.cpp` `TextPlugin::flush`（`maybe_merge_segments` 只在这里调）——checkpoint / close 路径。
- `TextPlugin::maybe_merge_segments`：每次至多合并**一组**（`merge_fan_in = 8` 个），层 = `bit_width(doc_count)`（2 倍一层）。
- `TextPlugin::flush` 的 `!dirty()` 分支：没有新写入时什么都不做。
- `building_needs_seal`：每个分片的封口线 = 预算 / 分片数，4 分片时每段约 4 MiB 近似记账（下游邮件约 800 篇）。

## 怎么撞上的

`bitcask_open`（`enable_search = 1`），逐篇 `bitcask_put_doc_ex`，每 500 篇 `bitcask_flush_index`，**不** checkpoint——
自动 checkpoint 要 65536 篇才触发。预算每约 800 篇（× 分片数）封一个段，写入期间没有任何地方合并。
strake 侧复现脚本 `tests/kv/seg-merge-repro.lisp`（5 万篇、120 词正文）：写完 68 段、bm25 79 MB；checkpoint 后 62、close 55、
重开 48、空闲 checkpoint 41……每次只减 7。

## 影响面

- 只 `flush_index`、不常 checkpoint 的写入方（同步 / 导入类负载）都会撞；预算越小、分片越多，段越碎。
- 每个段一份词典（n-gram 下各段词典高度重叠）、一组映射与元数据：段多 ⇒ 盘上、打开后的常驻、查询扇出都多。
- 15.4.3 留下的碎段库：不再写入就一直是碎的（`!dirty()` 的 flush 是空操作）。

## 建议

- 段合并不要只挂在 checkpoint 上；封口后在独占维护上下文里收敛。
- 一次合并到收敛，而不是每次一组；层宽与 fan_in 对齐，收敛态才有段数上界。
- 不写的库 checkpoint 时也要收敛。

## 修复（S93）

见 CHANGELOG [Unreleased]、`doc/merge-policy-zh.md` §1.2。
