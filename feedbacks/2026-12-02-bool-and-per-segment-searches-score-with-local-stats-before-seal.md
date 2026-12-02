# 布尔 / 短语 / 近邻 / 模糊 / 通配检索在段封口前按各 building 段自己的 N / avgdl / df 打分：同一份正文分不一样，排序跟着错

**报的人**：bitcask（移植 Keelson SAG2 成 `apps/bitcask_sag`，桥接词那一路用 `(+must any…)` 布尔检索；13.2.0 `5d69cf2`）。
**严重度**：🟠 排序错，不报错；结果集合正确。

## 症状

whitespace 分析器的检索库，写几篇文档、**不 checkpoint**，直接查（经 Erlang NIF，分数即 `bitcask_search_result_t` 原值）：

**例 1：三篇正文完全相同**（`x` / `y` / `z` = `alpha beta`，另有 `w` = `gamma delta`），各检索方式的分：

| 检索 | x | y | z |
|---|---|---|---|
| `search_text("beta")` | 0.3567 | 0.3567 | 0.3567 |
| `search_fields("beta")` | 0.3567 | 0.3567 | 0.3567 |
| `bool_search("beta")` | **0.2877** | **0.1823** | **0.1823** |
| `search_phrase("alpha beta")` | **0.2877** | **0.1823** | **0.1823** |
| `search_near("alpha beta", 1)` | **0.2877** | **0.1823** | **0.1823** |
| `search_fuzzy("betx", 1)` | **0.2877** | **0.1823** | **0.1823** |
| `search_wildcard("bet*")` | **0.2877** | **0.1823** | **0.1823** |

`bitcask_checkpoint` 之后（或重开之后）七行全是 0.3567。

**例 2：可选叶子像是不加分**（`a` = `alpha beta`、`b` = `alpha`、`c` = `beta gamma`）：

```
bool_search("(+beta alpha)")  →  c 0.6100,  a 0.5754        ← c 没有 alpha，却排在 a 前面
bool_search("+beta")          →  c 0.6100,  a 0.2877        ← a、c 同长同 tf，分该相等
search_text("beta alpha")     →  a 0.8689,  b 0.5620,  c 0.4345
—— checkpoint 之后 ——
bool_search("(+beta alpha)")  →  a 0.8689,  c 0.4345        ← 正确（= search_text 的分）
```

数字对得上「每篇按自己所在 building 段的局部统计打分」：a 所在分片段只有它自己（N = 1、df = 1、dl = avgdl）⇒
`ln(1 + 0.5/1.5) = 0.2877`；c 与 b 同在另一个分片段（N = 2、Σdl = 3、df(beta) = 1）⇒ `ln 2 × 2.2 / (1 + 1.2 × (0.25 + 0.75 × 2/1.5)) = 0.6100`。
而全局（`bitcask_term_stats`）是 N = 3、Σdl = 5、df(beta) = 2。

## 位置

- `src/search/text_plugin.cpp:932` `TextPlugin::bool_search`：`collect_default_segment_views()`（含各分片 building 段）后逐段
  `s.inv->bool_search(...)` / `bool_search_tree(...)`（`:984` / `:986`），把各段的原始分并到一起 `sort_truncate`。没有传全局统计。
- 各段自己的 N / Σdl 来自段内计数：`src/bm25/inverted.cpp:771`（`bool_search_impl(..., live_doc_count_, sum_doc_len_, fetch)`），
  df 取自段内倒排；`MmapSegment::bool_search`（`src/bm25/segment_v2.cpp:1330`）同理。
- 同一形状的还有 `search_phrase`（`text_plugin.cpp:829`）、`search_near`（`:873`）、`search_fuzzy`（`:900`）、`search_wildcard`（`:1047`），
  都是逐段 `s.inv->search_*` 后合并。
- 对照：`search_text`（`:772`，`:810` 走 `search::multi_segment_search`）与 `search_fields` 用 G-on-the-fly 的全局 N / Σdl / df（S27-2 `global_df`），
  所以不受影响；S80 的 `term_stats` 也是全局口径。

## 怎么撞上的

`apps/bitcask_sag` 的桥接词扩展：每个桥接词查一次 `(+t any…)`，各列表按名次交织。测试里断言「含 any 词的候选排前面」，在 bitcask 后端上
时过时不过；单独复现时发现与 `+`、括号无关，是写入后、封口前的分片 building 段各算各的。最短复现：whitespace 库写上面例 1 的四篇，
不 checkpoint，`bool_search("beta")`。

## 影响面

- **谁会撞**：持续写入、很少 checkpoint 的库（新写入都在各分片的 building 段里，段越多越乱）；小库、刚建的库最明显。auto checkpoint
  （缺省每 65536 个文档）之后的部分恢复正常，所以大库里新写的那一截也会被排错。
- **会怎样**：结果集合正确，排序与分数错：同样的文档分不同、可选词的加分被段间差异淹没、分数不能和 `search_text` / `term_stats` 比。
  这五种检索的分页（`offset`）、带 filter 的补取也随之不稳定。查询缓存会把这样的排序缓存住，直到失效。
- **报不报错**：不报。checkpoint / 重开后自己好，所以很难在测试里稳定撞到。

## 建议

- 与 `search_text` 一样做 G-on-the-fly：一次视图收集里先累加全局 N / Σdl / 各叶子词的 df，再交给各段的 `bool_search_impl` /
  `bool_tree_impl` 与短语 / 近邻 / 模糊 / 通配的打分。`bool_search_impl` 已经把 N / sum_dl 作为参数（「N/sum_dl 由 caller 解析」），
  缺的是 caller 传全局值、以及 df 的全局口径（模糊 / 通配展开出的词也要用全局 df）。
- 回归可以直接用例 1：未 checkpoint 时五种检索对三篇相同正文给出相同的分，且等于 `search_text` / `search_fields` 的分。

## 顺带：文档里的「AND / OR / NOT」

`doc/api-c.md` §13.5 标题写「布尔 AND/OR/NOT」，但解析器（`include/bitcask/query.hpp:50-70` 的 `parse_query` / `parse_query_tree`）
只认 `+` / `-` / 括号 / 引号，`AND` / `OR` / `NOT` 是普通词：`bool_search("beta AND alpha")` 回 a、b、c 三篇（等同 `beta alpha`，
还多了一个查不到的词 `AND`）。要么改文档，要么在解析器里认这三个关键字。下游（本库的 `doc/api-*.md`）曾照标题写成支持 AND / OR / NOT，已改正。

## 回没回

✅ 已修（S82，**14.0.0 已发版**，MAJOR）：按建议做 G-on-the-fly。`ExtStats` 加按需查全局 df 的 `df_fn`，`TermIndex` 六个查询方法加尾参
`const ExtStats* ext`（C++ ABI 破坏；C API 不变），`TextPlugin` 每次查询用 `search::global_ext_stats(views)` 汇总一份传给各段；短语 / 近邻 / 模糊 /
通配一并修了。复现例 1 封口前五种检索三篇同分、等于 checkpoint 之后的分；例 2 `(+beta alpha)` 与 `search_text` 同序同分。回归
`tests/s82_segment_global_stats_test.cpp`。顺带：`api-c.md` / `api-cpp.md` / `features-zh.md` 的「AND/OR/NOT」改为实际语法（只认 `+` / `-` /
括号 / 引号），没有在解析器里加关键字。
