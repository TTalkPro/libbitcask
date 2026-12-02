# 多字段检索按字段各算 BM25 再加权相加：短字段（标题）被放大，召回明显低于 BM25F（FTS5 `bm25()`）

**报的人**：bitcask（`apps/bitcask_sag` 按论文 SAG2 做 MuSiQue 评估；libbitcask 14.0.0 `f1ccb92`）。
**严重度**：🟡 不是错，是打分模型的选择：结果正确、可复现，但多字段 + 字段权重这种最常见的用法比 BM25F 差一截。
**要的**：多字段检索加一个 BM25F 合分模式（新增接口或选项，MINOR）；顺带看一下逐字段截断 top-k 再相加的近似（见文末）。

## 症状

同一份 MuSiQue 语料（HippoRAG 1000 题开发子集、11,656 段，每段 title + body），查询 = 问题词 OR，字段权重 title 2 / body 1：

| 实现 | R@1 | R@2 | R@5 | R@10 |
|---|---|---|---|---|
| SQLite FTS5 `bm25(t, 2, 1)`（unicode61、去英文停用词） | 28.43 | 37.59 | 47.50 | **55.12** |
| 论文报的 BM25 基线（同上 FTS5 设置） | 28.71 | 37.50 | 47.66 | 54.50 |
| libbitcask `search_fields("title:w^2 body:w …")` | 26.75 | 33.80 | 42.52 | **49.69** |

R@k = 前 k 个结果里支持段落的比例，按题平均。差了 5 个多点。

**排除过的原因**（都在同一数据上实测）：分析器 / 切词（whitespace 预切词、jieba 精确 / 搜索模式、拉丁连写词保留与否，±0.1）；idf 的写法
（Lucene `ln(1 + (N−df+0.5)/(df+0.5))` 与 FTS5 `ln((N−df+0.5)/(df+0.5))` 结果相同）；k1 / b（两边都是 1.2 / 0.75）；去重音（≈0.3）。

**定位到的原因**：合分公式。用同一套分词（`\w+` 小写、同一停用词表）在 Python 里只换公式：

| 公式 | R@10 |
|---|---|
| BM25F（FTS5 的做法）：tf̃ = Σ_f w_f·tf_f，整行长度做一次长度归一，按行算 df，一次饱和 | **54.79** |
| 逐字段 BM25 加权相加（libbitcask 现在的做法）：每字段各自的 df / avgdl / 饱和，乘 w_f 相加，title 2 | **50.12** |
| 同上，title 1 | 53.88 |
| 同上，但 df 改按行算 | 52.82 |

逐字段的 50.12 与 libbitcask 实测 49.69 对得上。问题在于：标题很短、出现在标题里的词很少 ⇒ 标题字段的 df 很小、idf 很大；标题又短 ⇒ 长度归一后
tf 项接近饱和上限。这两项再乘权重 2，一个标题里的普通词就压过正文里的多个关键词。权重 2 在 BM25F 里是「标题里出现一次 ≈ 正文出现两次」，放进逐字段相加里
意思就变成了「标题字段的整套 BM25 分 ×2」，下游照惯例写的权重（SAG-Wiki、FTS5 的用法都是 title 2）在这里就过头了。

## 位置

- `src/search/text_plugin.cpp:1092` `TextPlugin::search_fields_attributed`（`search_fields` / `search_fields_highlight` 都走它）：
  `field_ext` 按**字段**累加 N / sum_dl / df（S56 的 G-on-the-fly），然后逐段逐字段 `fv.inv->search(gterms, k_req, live, params_override, ext)`，
  `a.score += r.score * boost` 相加（`:1196` 附近）。即 Σ_f w_f · BM25_f(q, d)。
- C API `bitcask_search_fields`（`doc/api-c.md` §13.6）：只有 `field:term^boost` 查询串，没有合分方式的选项。

## 怎么撞上的

bitcask 把 SAG2（arXiv 2610.22588v2）移植成 `apps/bitcask_sag`，按论文的 MuSiQue 设置做 R@k 评估，BM25 初召比论文低 5 点；拿 FTS5 复现论文的数
（上表第一行），再逐项换掉差异，最后只剩合分公式。初召是整个多跳检索的入口，它低了，后面每一轮都跟着少。

## 影响面

- **谁会撞**：用 `search_fields` 给 title / heading 这类短字段加权的调用方（这正是多字段检索的主要用途）。字段越短、权重越大越明显；
  只查一个字段的不受影响。
- **会怎样**：标题偶然含一个查询词的单元排到正文高度相关的单元前面；MuSiQue 上 R@10 低约 5 点。调用方把标题权重降到 1 能回到 53.9，但那样就
  失去了「标题命中更重要」的意图，仍低于 BM25F。
- **报不报错**：不报。分数确定、可复现。

## 建议

1. **加 BM25F 合分模式**，保留现有逐字段相加（缺省不变，兼容）。经典 BM25F（Robertson / Zaragoza）：

   ```
   tf̃(t, d) = Σ_f  w_f · tf_f(t, d) / (1 − b_f + b_f · dl_f(d) / avgdl_f)
   score(d)  = Σ_t  idf(t) · tf̃ · (k1 + 1) / (k1 + tf̃)
   ```

   - b_f 缺省都取 b；FTS5 是它的一个特例（单一 b、用整行长度）。用逐字段长度归一更合理（标题短不受正文长度拖累），两种都能给出 FTS5 那一档的效果；
     我们 Python 里按 FTS5 写法得 54.79，可以作为回归的参照量级。
   - **df 口径**：BM25F 要的是「任一参与字段含 t 的文档数」。精确值要对各字段倒排取并集；G-on-the-fly 时可以在视图收集里按段做并集计数
     （各字段的倒排在同一段内 ord 对齐）。若嫌贵，可退到 max_f df_f（下界）并在文档里写明；或允许调用方指定一个「统计字段」（如全文默认字段）。
   - 有了 tf̃ 之后上界（WAND / BMW）要按合成后的 tf̃ 算：块上界 = idf · 饱和(Σ_f w_f · max_tf_f / 归一下界)。
2. **接口**（MINOR，新增）：例如
   - C：`bitcask_search_fields_bm25f(cask, const char* query, const bitcask_field_weight_t* fields, size_t n_fields, size_t k, …)`，
     `query` 是不带 `field:` 前缀的词，`fields` 给参与的字段与权重（可带 b_f）；
   - C++：`search_fields(query, k, FieldsOptions{.combine = Combine::bm25f, .weights = {...}})`；
   - 或者在现有查询串里加一个开关（不推荐，查询串语义会变复杂）。
   带 filter / highlight / attributed 的变体跟着走同一条路径。
3. **回归**：小例子手算（两篇：A 标题含 t、正文很长不含；B 正文 t 出现两次、标题不含；w_title = 2 时 BM25F 下 A ≈ B，逐字段相加下 A 远高于 B），
   外加「BM25F 模式、单字段时与 `search_text` 同分」。

## 顺带：逐字段先截 top-k 再相加是近似

同一函数里每个字段只取本字段的前 `k_req` 个（`fv.inv->search(gterms, k_req, …)`）再按文档相加。一个文档在每个字段都排在第 k_req 名之后、但加起来
应进前 k 的，会整个丢掉；只进了一个字段 top-k 的文档也只拿到部分和。BM25F 模式按文档合成 tf̃ 后一次排序就没有这个问题；现有逐字段模式如果保留，
建议在文档里写明，或把各字段的候选并起来后补齐缺的那几个字段分（按 ord 点查 tf 与 dl）再排序。

## 回没回

✅ 已做（S83，**15.0.0 已发版**，MAJOR——C++ ABI 破坏）：新增 BM25F 入口，`search_fields` 不变。C++ `Cask::search_fields_bm25f(query, fields, k, filter)`（`search::FieldWeight{field, weight, b}`），
C `bitcask_search_fields_bm25f(cask, query, fields, n_fields, k, filter, …)` + `bitcask_field_weight_t`。按建议 1 的经典 BM25F（逐字段长度归一、b_f 缺省 = b）；
df 取逐文档并集（精确）；N 取默认字段文档数；穷举打分，所以也没有逐字段先截 top-k 的问题（现有 `search_fields` 的近似写进了文档，没改）。
`TermIndex` 加纯虚 `term_postings` 取原始 posting（C++ ABI 破坏；C API 只追加）。回归 `tests/s83_search_fields_bm25f_test.cpp`（含建议 3 的手算例子：
w_title = 2 时 BM25F 下 B > A、逐字段相加下 A > B；单字段 = `search_text`）。没做：剪枝（WAND / BMW 上界）。版本：**15.0.0**（MAJOR，`SOVERSION` 14 → 15；C API 只追加 `bitcask_search_fields_bm25f` / `bitcask_field_weight_t`，盘上格式不变）。

**复核（报的人，2026-12-02，修正上文「症状」里的归因）**：用新库在同一份 MuSiQue 上直接对比两个 C 函数（同一个库、同一套查询词，title 2 / body 1，k = 10）：

| 分词 / 查询词 | `search_fields`（逐字段） | `search_fields_bm25f` |
|---|---|---|
| 同 FTS5 那组（`\w+` 小写、去英文停用词） | R@10 53.22（AE@10 15.20） | **54.82**（AE@10 18.40） |
| 下游 bitcask_sag 自己的库与查询词 | 51.07（14.20） | **52.83**（16.70） |

BM25F 比逐字段稳定高 1.6～1.8 点（AE@10 高 2.5～3.2 点），在 FTS5 同款分词下与 FTS5（55.12）、论文（54.50）持平。但上文说「5 点差距全来自
合分公式」不对：同一套词上 libbitcask 逐字段是 53.22，不是 49.69；上文表里「逐字段 50.12」的 Python 模拟与 libbitcask 的实际实现对不上（原因没查清），
不该拿来当佐证。剩下的约 2～3 点在下游（bitcask_sag 的切词 / 查询词，以及它经 `search_fields` 请求的 k），由下游另查。
