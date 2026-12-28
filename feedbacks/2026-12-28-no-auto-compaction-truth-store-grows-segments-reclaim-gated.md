# 没有自动压缩：纯 KV 库 84% 是死数据，空间一直不回收；bm25 段要等 checkpoint 静止点、单段死文档 ≥ 1/2 才回收，`merge` 不碰段

**报的人**：锦书（经 Keelson 2.6.1 / clj-bitcask 2.6.1，libbitcask 15.1.2 `99ef3d1`；Linux x64）。
**严重度**：🟠 盘上体积只增不减，不报错。作者发现「一本书的数据增长很快」才查到这里。

## 症状

锦书一本书有两个库：真相库（纯 KV，`bc/open`，正文 / 对话 / 设定图都在这里，频繁覆盖写）和派生检索库（`bc/open-index`，ngram + 1024 维 HNSW）。
开发机上一本写了一个月的书，**在副本上**实测：

```text
真相库 data/store       盘上 142.2 MiB（31 个 data 文件）  活数据 22.9 MiB（2434 个 key）  needs_merge ⇒ true（31 个文件全在候选里）
  close_write_file + merge + checkpoint 之后                23.1 MiB
检索库 data/index       盘上 664.2 MiB，其中 bm25_segments 476.2 MiB、data 文件 107.5 MiB
  needs_merge ⇒ false
  强制 merge 全部 10 个 data 文件 + checkpoint 之后          631.5 MiB（data 107 → 75 MiB；bm25_segments 476.2 → 476.2 MiB，一个字节没少）
```

bm25 段逐段的文档数（`SegmentSet::open` + `doc_count` / `live_doc_count`，同一份副本）：

```text
seg-0   docs  1406  live   793  dead 43%     ← 61.7 MB，11-30 写的，一直没回收
seg-1   docs 13914  live 11748  dead 15%     ← 215.2 MB
seg-9   docs  1066  live  1006  dead  5%
seg-11  docs   998  live   866  dead 13%
其余 9 段  合计 509 篇，dead 0～18%
合计     docs 17893  live 14914  dead 17%
```

还有一处放大：锦书升级前整书备份（留 3 份），每份都把真相库的死数据原样拷了一遍——三份共 459 MiB，真相库压过之后每份约 25 MiB。

## 位置

- `doc/merge-policy-zh.md` §1：「merge **不会自动触发**——没有后台定时器，没有写入量阈值自动启动」。每个下游都得自己编排
  `close_write_file` → `needs_merge` → `merge` → `checkpoint`；缺一步就不回收（active 文件不进候选；退休文件到 checkpoint / 下次 merge / 关库才删，见 clj-bitcask `merge!` 文档串）。
  锦书真相库这条从来没编排过，于是一个月攒了 6 倍。
- `src/search/text_plugin.cpp:1810` `TextPlugin::maybe_merge_segments`：段回收只在 checkpoint 静止点（`flush_building` 之后）跑，
  每次至多一组，判据是单段 `live * 2 <= doc_count`。
  - 写得少的库（书写完了、只读）不再 flush ⇒ 段回收永远不跑；
  - 死文档 43% 的段（seg-0）永远不够格，按现在的判据它要死到 50% 才动；
  - 段数据是 mmap、不可原地压实，所以这些死文档的 posting 一直占着盘。
- `src/cask/cask.cpp:3889` `Cask::merge`：合并 KV data 文件，**不碰 bm25 段**——下游按文档「需要就 merge」做完，以为检索库也压过了，其实段原封不动。文档里没写这一点。

## 怎么撞上的

```clojure
;; 纯 KV：反复覆盖写同一批 key，进程常驻不调 merge
(def h (bc/open dir))
(dotimes [rev 20] (doseq [i (range 2000)] (bc/put! h (str "k" i) (apply str rev (repeat 500 "x")))))
;; 盘上约 20 倍活数据，什么都不报；needs-merge 说 true，但没人问它就不会并
(bc/close-write-file! h) (bc/needs-merge h) (bc/merge! h) (bc/checkpoint! h)   ;; 四步都做才回收

;; 检索库：覆盖写约 45% 的文档后 checkpoint 并停写
;; ⇒ 该段 dead 45%，maybe_merge_segments 不选它；bc/merge! 不动段；之后不写 ⇒ 永不回收
```

## 影响面

- 所有长期覆盖写的下游：锦书真相库（对话、设定图每轮都覆盖写）、bosun、Keelson 的会话库……不自己编排就只增不减，**不报错**。
  编排了也容易漏一步（漏 `close_write_file` 小库永远答「不需要」；漏 `checkpoint` 退休文件要到关库才删）。
- 检索库：死文档的段级回收被两个条件卡住（要有写入触发 checkpoint、单段死到一半）。本例可回收的约 17%（按文档数估约 80 MiB）；
  其余 476 MiB 里大部分是活文档的 ngram posting，不在本条要求内。
- 整书备份 / 同步 / 导出都按盘上体积付钱。

## 建议（下游不拍板）

1. **一次调用的压缩入口**（C API 纯追加，比如 `bitcask_compact(cask, flags, out_report)` / `Cask::compact()`）：内部做完
   封口 active → 按策略选文件 → merge → 立刻回收退休文件（不等下一次 checkpoint / 关库）；检索库连带做下面第 2 条。
   回报前后字节数、并了几个文件、回收了几个段，下游好打日志。锦书会在**应用启动加载时**对每本书调一次。
2. **段回收不只挂在 checkpoint 静止点**：`compact`（或 `merge`）也跑一遍段回收，没写入的库也能回收；
   死文档阈值可配（现在写死 1/2），缺省值你们定。
3. **段统计可见**：`status` 或新接口给出每段 `doc_count / live / 字节数`，下游能判断「检索库里多少是死的」，不用像本例这样自己编探针链静态库。
4. 文档：`merge-policy-zh.md` 与 `api-c.md` 写明 KV `merge` 不碰 bm25 段、段回收的触发条件。

## 下游的临时做法

锦书在应用启动加载时对每本书的真相库依次 `close-write-file!` → `needs-merge` → `merge!` → `checkpoint!`（持这本书的句柄锁，后台线程逐本做）。
检索库照旧（锦书已有的空闲压缩只调 `merge!`，段回收它够不着）。libbitcask 有了第 1 条之后，锦书改调新入口。

## 回没回

✅ 已修（S88，2026-12-27 编码完成，**随 15.2.0 发版**）。四条建议都做了，接口形状如下。

- **① 一次调用的压缩**：C++ `Cask::compact(const CompactOptions&) → std::expected<CompactReport, CaskFault>`；
  C `bitcask_compact(cask, const bitcask_compact_options_t* /*NULL = 缺省*/, bitcask_compact_report_t* /*可 NULL*/, fault)`
  （选项 / 回报先 `bitcask_compact_options_init` / `bitcask_compact_report_init`，`struct_size` 前缀纪律同 `bitcask_open_tuning_t`）。
  内部依次：封口 active（同步落盘后换下，**写锁不放**；active 空则不动）→ 选文件（缺省与 `needs_merge` 同一策略；
  `BITCASK_COMPACT_ALL_FILES` / `kAll` 并全部已封口文件）并 merge → 检索库段回收 + checkpoint → **当场删除退休 data 文件**。
  回报前后 data 文件数 / 字节、库目录总字节、并了几个文件、删了几个退休文件、merge 保留记录数 / 输出字节；检索库另有前后段数 / 段字节、
  回收段数、新写段数、清掉的死文档数。merge-only 旁车只做「选文件 merge + 删退休文件」。
  锦书的「启动加载时对每本书调一次」直接调 `bitcask_compact(cask, NULL, &report, &fault)` 即可（真相库与检索库同一个入口）。
- **② 段回收不只挂在 checkpoint**：`compact` 里按段内死文档占比回收（`segment_dead_ratio`，缺省 **0.2**，[0, 1] 可配；1 = 只摘全死段；
  `BITCASK_COMPACT_SKIP_SEGMENTS` 关掉），一次做完全部够格段（每组 `merge_fan_in` 个），**不需要写入**。本例 seg-0（死 43%）、seg-1（15%，阈值调到 0.15 时）都够得着。
  安全点：段回收跑在 checkpoint 成对保存的**同一个独占闭包**里、保存之前——就是 checkpoint 封口 / 原段合并所在的维护线程独占上下文（本库暂停应用，
  无并发写 / 删），换入复用原 `maybe_merge_segments` 的路径；清单随同一次保存提交、被回收段的文件随之删除；查询经 snapshot + pin 并发。
  与并发写者 / 查询同时跑的用例在 TSan 下干净。checkpoint 静止点的原判据（live ≤ 1/2、每次一组）**不动**（缺省行为不变）——阈值做在 compact 选项里，
  没进 `TextPluginConfig` / `CaskOptions`（那两个是公开结构，加字段 = C++ ABI 破坏）。
- **③ 段统计**：C++ `Cask::segment_stats() → std::expected<std::vector<text::SegmentStat>>`；C `bitcask_segment_stats(cask, &out, fault)` /
  `bitcask_segment_stats_free`：每段 `seg_id / doc_count / live_docs / bytes`（段文件 + live 旁车）+ 合计。只含已封口段（building 段在内存里，不在内）。
- **④ 文档**：`doc/merge-policy-zh.md` §1.1（compact）/ §1.2（**KV merge 不碰 bm25 段**；两处段回收的判据、频度、触发条件对照表）；
  `doc/api-c.md` §12.5d / §13.14b / §15；`doc/api-cpp.md` §5.7 / §11.2。
- **回归**：`tests/s88_compact_test.cpp` 7 例（纯 KV 覆盖写 20 轮后一次 compact 回到 ≈ 活数据、被并文件当场不在盘上；策略 / 全选；检索库死 45% 的段
  checkpoint 不回收、重开不写 compact 回收、检索结果不变、回收后覆盖写 / 删除定位正确、重开一致、段文件数 = 清单段数；阈值 0.5 / 1 不动、0.4 回收、
  越界 / NaN 报错；段统计与盘上文件逐段一致；只读 / 纯 KV / 已关错误码；merge-only 旁车；2 写者 + 2 查询线程与 ≥ 8 次 compact 重叠）+ C `test_compact`。
- **没做的**：库仍不在后台自动压缩（触发时机交给下游，入口一个调用即可）；活文档的 ngram posting 体量（本例 476 MiB 的大头）不在本条范围。
  compact 与 merge 同一条并发契约：同一目录同时只许一次 merge / compact（含 merge-only 旁车）。
- **⑤ 向量死节点回收（同日追加）**：此前向量索引（HNSW 图 / IVF、DiskANN 封口段）的死节点只在 KV merge 提交时重建清掉——compact 第 ② 步的
  KV 策略选不中文件就不 merge，向量就不重建（HNSW 的 base 原样存整张图，`vec.vec` / `vec.qc8` 一直按全部节点算）。现在第 ② 步没 merge 时，compact
  在同一个 checkpoint 独占闭包里按死节点占比重建（`vector_dead_ratio`，缺省 **0.2**，[0, 1]；`BITCASK_COMPACT_SKIP_VECTORS` 关掉），同一次保存写 base，
  盘上向量文件随之缩小；② 已 merge 过则不重复。HNSW / IVF / DiskANN 三引擎都覆盖。回报加 `vector_rebuild`（NONE / MERGE / RATIO）、前后节点 / 存活 /
  字节、清掉的死节点数；向量统计 `Cask::vector_stats()` / C `bitcask_vector_stats`（总条目 / 存活 / 盘上字节）。锦书检索库若带向量，同一个
  `bitcask_compact(cask, NULL, &report, &fault)` 调用即连带回收。回归 `tests/s88_vector_reclaim_test.cpp`（7 例，含并发写 / 向量查询 TSan）+ C `test_compact_vectors`；
  文档 `doc/merge-policy-zh.md` §1.3、`doc/hnsw-lifecycle-zh.md` §2.4.1、`doc/api-c.md` §14.8。盘上字节含 `.prev`（上一代 base），重建当次旧图还在 `.prev` 里，
  下一次 base 才轮转掉。
- C API 只追加；C++ 只新增结构与非虚成员函数，类布局不变；盘上格式不变。
