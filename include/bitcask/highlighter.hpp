// 搜索结果高亮/摘要生成器。

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "bitcask/analyzer.hpp"

namespace bitcask::search {

// 高亮片段。
struct Snippet {
    std::string text;
    double      score;
};

// 高亮配置。
//
// fragment_size：片段的目标长度，单位是**字节**（被切的正文的字节，即 NFKC 归一化后的文本；不含 pre_tag /
// post_tag）。S84 起片段以命中为中心：核心（命中及能一起装下的后续命中）前面留约 1/3 余量、后面留其余，
// 一侧不够就让给另一侧；两端吸附到 UTF-8 字符边界（不会截出半个字），并尽量吸附到空白 / 标点，所以实际长度
// 通常略短于 fragment_size。正文比 fragment_size 短 ⇒ 片段就是整段正文；单个命中本身比 fragment_size 长
// ⇒ 片段就是这个命中、不带上下文。0 ⇒ 只给命中本身。
// max_fragments：每条结果最多几个片段；片段互不重叠，命中多的在前。
struct HighlightOptions {
    std::string pre_tag  = "<em>";
    std::string post_tag = "</em>";
    std::size_t fragment_size = 120;
    std::size_t max_fragments = 3;
};

// S53：高亮时原文 LRU 未命中（「冷」文档：本进程没写过它——新开进程 / 只读快照 / 重启后 /
// 超过 doc_text_cache_max）怎么办。kSkip = 原行为：该条命中照常返回、片段为空；
// kLoad = 宿主从存储读回正文再切片段（每条冷命中一次点查；见 Cask::search_text_highlight）。
enum class ColdText : std::uint8_t {
    kSkip = 0,
    kLoad = 1,
};

// 高亮结果。
struct HighlightResult {
    std::vector<Snippet> snippets;
};

// 生成高亮片段。
HighlightResult highlight(
    std::string_view text,
    const std::unordered_map<std::string, std::vector<text::TokenInfo>>& query_token_offsets,
    const HighlightOptions& opts = {});

}  // namespace bitcask::search