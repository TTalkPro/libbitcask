# k = 0 时 `bitcask_search_fields_highlight` / 不带过滤的 `bitcask_search_fields_ex` 段错误，宿主进程直接退出

**报的人**：keelson（clj-bitcask D-68 补 `search-fields-highlighted` 绑定时撞上；Keelson 2.2.2 开发分支 `feat/bitcask-doc-bindings`，libbitcask 15.1.0 `a4bffbf`，Linux x64）。
**严重度**：🔴 进程直接崩溃（SIGSEGV），不是可捕获的错误：JVM 宿主整个退出，`bitcask_fault_t` 一个字都拿不到。
**要的**：k = 0 一律回空结果、`BITCASK_OK`，与已经正常的 `bitcask_search_text` / `bitcask_search_text_highlight` / 带过滤的 `*_filtered` 一致。

## 症状

clj-bitcask 的用例里把 `:k 0` 当成「只要校验、不要结果」的边界值传下去：

| 调用（k = 0） | 结果 |
|---|---|
| `bitcask_search_fields_highlight(c, "title:rust memory", 0, NULL, NULL, &r, &f)` | **SIGSEGV**（`libbitcask.so+0x1eac78`），JVM 打出 hs_err 后退出 |
| `bitcask_search_fields_ex(c, "title:rust memory", 0, &r, &f)` | **SIGSEGV** |
| `bitcask_search_fields_ex_filtered(c, …, 0, &filter, &r, &f)` | `BITCASK_OK`，`r->count == 0` |
| `bitcask_search_text(c, "memory", 0, &r, &f)` | `BITCASK_OK`，`r->count == 0` |
| `bitcask_search_text_highlight(c, "memory", 0, NULL, &r, &f)` | `BITCASK_OK`，`r->count == 0` |

同一个库、同一批文档，k ≥ 1 时上面每一行都正常。崩溃与「带不带过滤」有关，与 highlight 与否无关（highlight 内部就是先走 `search_fields_attributed`）。

## 位置

（下游只读了代码、没下断点；ASan / UBSan 构建上复现，栈见下。）

- `src/bm25/bm25_search_impl.hpp:107–115` `topk_offer`：`heap.size() < k` 在 k = 0 时恒假，直接走 `else if (score > heap.top().first)`——
  **空堆取 `top()`**（UBSan：`reference binding to null pointer of type 'const std::pair<float, unsigned long>'`，`stl_vector.h:1226 front()`）。
  内核各条路径（`score_bow_topk` / `search_wand_impl` / `phrase_search_impl` / `bool_search_impl` / `bool_tree_impl` / `search_maxscore_impl`）
  进来都没有 k = 0 早退。
- `src/search/text_plugin.cpp:47` `initial_k_req`：无过滤时首轮候选数就是 k ⇒ k = 0 原样传给内核；
  `search_fields_attributed`（`:1191` `fv.inv->search(gterms, k_req, …)`）因此带着 k_req = 0 调进上面那条路。
  带过滤时首轮是 `max(k × 4, 64)`，内核拿到 64，不崩——这就是「带过滤的不崩」。
- `bitcask_search_text` 不崩是因为它走 `search::multi_segment_search`（`include/bitcask/segment_query.hpp:55` 有 `k == 0` 早退），没进 `topk_offer`。

UBSan 栈（`search_fields_ex`，k = 0）：

```
#0 std::vector<std::pair<float,unsigned long>>::front() const        stl_vector.h:1226
#1 std::priority_queue<…, TopKBetter>::top() const                    stl_queue.h:724
#2 bitcask::bm25::detail::topk_offer(…)                               src/bm25/bm25_search_impl.hpp:111
#3 bitcask::bm25::detail::score_bow_topk(…)                           src/bm25/bm25_search_impl.hpp:270
#4 bitcask::bm25::InvertedIndex::search(…)                            src/bm25/inverted.cpp:507
#5 TextPlugin::search_fields_attributed(…)::$_1::operator()(k_req=0)  src/search/text_plugin.cpp:1191
#6 TextPlugin::search_fields_attributed(…)                            src/search/text_plugin.cpp:1245
```

## 怎么撞上的

纯 C，最小复现（照 `tests/c_api_test.c` 的写法；调用 ⛔ 写进 `assert(...)`——Release 带 `-DNDEBUG` 会整个编掉）：

```c
#include "bitcask_c.h"
#include <stdio.h>
#include <string.h>

int main(void) {
    bitcask_options_t o;
    bitcask_options_init(&o);
    o.read_write = 1;
    o.enable_search = 1;
    o.analyzer_type = BITCASK_ANALYZER_WHITESPACE;
    bitcask_t* c = NULL;
    bitcask_fault_t f;
    if (bitcask_open("/tmp/k0_repro", &o, &c, &f) != BITCASK_OK) return 2;

    bitcask_doc_field_t fld = {{"title", 5}, {"rust ownership", 14}};
    bitcask_doc_input_ex_t doc;
    memset(&doc, 0, sizeof(doc));
    doc.text = (bitcask_slice_t){"memory without collector", 24};
    doc.fields = &fld;
    doc.fields_count = 1;
    if (bitcask_put_doc_ex(c, (bitcask_slice_t){"c1", 2}, &doc, 0, &f) != BITCASK_OK) return 2;

    bitcask_search_fields_result_t* r = NULL;
    bitcask_error_t e = bitcask_search_fields_ex(c, "title:rust memory", 0, &r, &f);  /* ← 15.1.0：SIGSEGV */
    printf("rc=%d count=%zu\n", (int)e, r ? r->count : (size_t)0);
    bitcask_search_fields_result_free(r);

    bitcask_search_fields_hl_result_t* h = NULL;
    e = bitcask_search_fields_highlight(c, "title:rust memory", 0, NULL, NULL, &h, &f);  /* ← 同上 */
    printf("rc=%d count=%zu\n", (int)e, h ? h->count : (size_t)0);
    bitcask_search_fields_hl_result_free(h);

    bitcask_close(c);
    return 0;
}
```

期望两行都是 `rc=0 count=0`；15.1.0 在第一处调用就收 SIGSEGV（Release 是段错误，ASan 构建是 UBSan 报错）。

## 影响面

- **谁会撞**：任何把 k 从上层直接透传下来的绑定——分页「这一页要 0 条」、「只想校验查询」、配置项填了 0、或者上层用有符号整数、
  负数转 `size_t` 后溢出回 0。clj-bitcask、bitcask（Erlang NIF）、锦书都是透传 k 的。
- **撞了会怎样**：宿主进程被信号杀掉。JVM / BEAM 宿主没有机会把它变成异常，也没有日志能说明是哪个调用。
- **报不报错**：不报，直接崩。
- 只按代码推断、没逐个试过的：同一个 `topk_offer` 也是短语 / 布尔 / 近邻 / 模糊 / 通配内核的入堆口，它们无过滤时同样把 k 原样传下去，大概率同病。

## 建议（下游不替 libbitcask 拍板）

1. 在检索入口（`TextPlugin` 各 `search_*` / `Cask` 门面）统一 `k == 0 ⇒ 回空`，口径同 `search_text`；
2. 内核各条 top-k 路径进门处也加 `k == 0` 早退（`topk_offer` 本身在热循环里，不建议加分支），免得以后的新调用点再踩；
3. 把 k = 0 加进各检索入口（含 `_filtered` / `_ex` / highlight 变体）的回归，C++ 与 C API 两层各一份。

## 下游的临时做法

clj-bitcask 在 `search-fields` / `search-fields-highlighted` 里加了守卫：k = 0 ⇒ 先校验句柄、直接回 `[]`，不进原生库；用例 `doc-patch-test` 钉住。
其它检索函数没加（没撞到），等 libbitcask 修了以后决定去留。

## 回没回

✅ 已修（S86，2026-12-16，**已随 15.1.1 发版**）。病因与上文一致（UBSan 栈实测）；按建议 1、2、3 全做，排查同族入口时另找到三处边界问题一并修。

- **病因**：`topk_offer` 在 k = 0 时对空堆取 `top()`；六个 top-k 内核（词袋 WAND / MaxScore、`score_bow_topk`（模糊 / 通配）、短语 / 近邻、扁平布尔、
  树形布尔）进门都没有 k = 0 早退；`TextPlugin` 无过滤时把 k 原样当首轮候选数。报文猜的「短语 / 布尔 / 近邻 / 模糊 / 通配同病」实测属实：
  不带过滤时 k = 0 全部 SIGSEGV。
- **建议 1（采纳）**：`TextPlugin` 各公开检索入口进门 `k == 0 ⇒ 空`；`Cask` 分页入口 k = 0 ⇒ 空（不论 offset）。
- **建议 2（采纳）**：六个 top-k 内核进门 `if (k == 0) return {};`，`topk_offer` 本身不加分支（注释写明）。
- **建议 3（采纳）**：回归 C++ `tests/s86_search_k_bounds_test.cpp` + `IvfPlugin.S86KBoundsOnSealedAndWindow`、C API `test_search_k_bounds`，
  覆盖全部检索入口（含 `_filtered` / `_ex` / highlight / 批量 / 向量 / 混合 / `rank_by_vector`）× 带不带过滤 × 封口前 / 后。修前 release 段错误
  （exit 139），修后全绿。
- **顺带修的**（同一轮排查）：
  1. 带过滤的文本 / 短语 / 布尔 / 近邻 / 模糊 / 通配在 k = 0 时**回全部命中**（`materialize_hits` 把 0 当不截断）——现在回空；
  2. `_ex` 分页 `k + offset` 回绕（k = `SIZE_MAX`、offset = 1 ⇒ 0：词袋回空、短语 / 布尔段错误）——现在饱和；
  3. 向量 / 混合 k 极大报 `BITCASK_ERR_IO "unexpected exception: vector::reserve"`，混合检索 K' 在 k ≥ 2^62 时回绕成 64——现在 k / ef 夹到索引规模、
     K' 饱和；HNSW / IVF-RQ / DiskANN 同修。
- **统一口径**（写进 `doc/api-c.md` §13.1）：全部检索入口 k = 0 ⇒ `BITCASK_OK` + 空结果，参数错误（已关闭、维度不符、BM25F 字段表不合法）照旧报；
  k 极大（含上层有符号负数转 `size_t`）⇒ 与「k 足够大」同一结果、不报错。入口 × k 的修前 / 修后对照表见 `TASK.md` S86。
- C API / 类布局 / 盘上格式不变。可见行为变化：带过滤的 k = 0 由「全部命中」变为空。
- keelson 侧：发版、Keelson 升级后 clj-bitcask 的 k = 0 守卫可以去掉（原生侧已是同一口径）；留着也无害（省一次 FFI 调用），但要支持
  ≤ 15.1.0 的原生件就得留。
