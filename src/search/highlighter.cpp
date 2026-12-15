#include "bitcask/highlighter.hpp"

#include <algorithm>
#include <cstdlib>
#include <utility>
#include <vector>

namespace bitcask::search {

namespace {

struct OffsetRange {
    std::uint32_t start;
    std::uint32_t end;
};

// 收集查询词在正文里的全部出现，按起点排序。越出正文的区间（偏移与正文不是同一份文本时才会有）丢掉。
std::vector<OffsetRange> collect_query_ranges(
    const std::unordered_map<std::string, std::vector<text::TokenInfo>>& query_token_offsets,
    std::size_t text_size) {
    std::vector<OffsetRange> ranges;
    for (auto& [_, infos] : query_token_offsets) {
        for (auto& info : infos) {
            if (info.end_byte > info.start_byte && info.end_byte <= text_size) {
                ranges.push_back({info.start_byte, info.end_byte});
            }
        }
    }
    std::sort(ranges.begin(), ranges.end(),
              [](const auto& a, const auto& b) { return a.start < b.start; });
    return ranges;
}

// 把重叠 / 相接的命中合成「命中块」（ngram 的「着色」「色器」「着色器」是一块）。片段边界只落在块外，
// 不把一个命中切成两半。
std::vector<OffsetRange> merge_spans(const std::vector<OffsetRange>& sorted_ranges) {
    std::vector<OffsetRange> spans;
    for (const auto& r : sorted_ranges) {
        if (!spans.empty() && r.start <= spans.back().end) {
            spans.back().end = std::max(spans.back().end, r.end);
        } else {
            spans.push_back(r);
        }
    }
    return spans;
}

// ── S84：UTF-8 与断点 ────────────────────────────────────────────

bool is_cont(char c) { return (static_cast<unsigned char>(c) & 0xC0U) == 0x80U; }

// 往右挪到字符起点（片段左端只往里收）。
std::size_t ceil_char(std::string_view t, std::size_t p) {
    while (p < t.size() && is_cont(t[p])) ++p;
    return p;
}

// 往左挪到字符起点（片段右端只往里收）。
std::size_t floor_char(std::string_view t, std::size_t p) {
    while (p > 0 && p < t.size() && is_cont(t[p])) --p;
    return p;
}

std::size_t next_char(std::string_view t, std::size_t p) {
    if (p < t.size()) ++p;
    while (p < t.size() && is_cont(t[p])) ++p;
    return p;
}

std::size_t prev_char(std::string_view t, std::size_t p) {
    if (p > 0) --p;
    while (p > 0 && is_cont(t[p])) --p;
    return p;
}

// 解码 p 处（字符起点）的码点；残缺序列给 U+FFFD（只用于判断断点，不影响输出字节）。
char32_t decode_at(std::string_view t, std::size_t p) {
    if (p >= t.size()) return 0;
    const auto c = static_cast<unsigned char>(t[p]);
    if (c < 0x80U) return c;
    std::size_t n = 0;
    char32_t cp = 0;
    if ((c & 0xE0U) == 0xC0U) {
        n = 1;
        cp = c & 0x1FU;
    } else if ((c & 0xF0U) == 0xE0U) {
        n = 2;
        cp = c & 0x0FU;
    } else if ((c & 0xF8U) == 0xF0U) {
        n = 3;
        cp = c & 0x07U;
    } else {
        return 0xFFFD;
    }
    for (std::size_t i = 1; i <= n; ++i) {
        if (p + i >= t.size() || !is_cont(t[p + i])) return 0xFFFD;
        cp = (cp << 6U) | (static_cast<unsigned char>(t[p + i]) & 0x3FU);
    }
    return cp;
}

// p 之前那个字符的码点（p > 0）。
char32_t decode_before(std::string_view t, std::size_t p) { return decode_at(t, prev_char(t, p)); }

bool is_space(char32_t cp) {
    return cp == U' ' || (cp >= U'\t' && cp <= U'\r') || cp == 0xA0 ||
           (cp >= 0x2000 && cp <= 0x200B) || cp == 0x3000;
}

// 空白或标点：ASCII 标点、·、通用标点区、CJK 符号与标点（、。「」等）、全角 / 竖排 / 小写形式的标点。
bool is_break(char32_t cp) {
    if (is_space(cp)) return true;
    if (cp < 0x80) {
        return (cp >= 0x21 && cp <= 0x2F) || (cp >= 0x3A && cp <= 0x40) ||
               (cp >= 0x5B && cp <= 0x60) || (cp >= 0x7B && cp <= 0x7E);
    }
    return cp == 0xB7 || (cp >= 0x2000 && cp <= 0x206F) || (cp >= 0x3000 && cp <= 0x303F) ||
           (cp >= 0xFE30 && cp <= 0xFE6F) || (cp >= 0xFF01 && cp <= 0xFF0F) ||
           (cp >= 0xFF1A && cp <= 0xFF20) || (cp >= 0xFF3B && cp <= 0xFF40) ||
           (cp >= 0xFF5B && cp <= 0xFF65);
}

// 「词字符」：ASCII 字母数字，或 CJK 之前的非标点字符（拉丁扩展、希腊、西里尔等）。两个词字符之间是词中间；
// CJK 字与字之间本身就是可切处。
bool is_wordish(char32_t cp) {
    if (cp < 0x80) {
        return (cp >= U'0' && cp <= U'9') || (cp >= U'a' && cp <= U'z') ||
               (cp >= U'A' && cp <= U'Z') || cp == U'_';
    }
    return cp < 0x2E80 && !is_break(cp);
}

bool clean_cut(std::string_view t, std::size_t p) {
    return p == 0 || p >= t.size() || !is_wordish(decode_before(t, p)) ||
           !is_wordish(decode_at(t, p));
}

// 片段 [start, end) 已围住命中核心 [core_start, core_end)。两端只往里收，核心不受影响：
//   1. 吸附到 UTF-8 字符边界（必做，不会截出半个字）；
//   2. 在本侧上下文的一半以内找空白 / 标点处（左端：前一个字符是空白 / 标点；右端：前一个或后一个是）；
//   3. 找不到时：已经不在词中间（含 CJK 字与字之间）就不动，否则收到本侧最近的词边界（宁可这一侧不带上下文，
//      也不留半个词；一个词边界都没有才停在字符边界）；
//   4. 躲开落在上下文里的其它命中块（不把别的命中切成两半）；
//   5. 去掉两端空白。
OffsetRange snap_fragment(std::string_view text, const std::vector<OffsetRange>& spans,
                          std::size_t start, std::size_t end,
                          std::size_t core_start, std::size_t core_end) {
    start = ceil_char(text, start);
    end = floor_char(text, end);

    if (start < core_start) {
        bool found = false;
        const std::size_t limit = start + (core_start - start) / 2;
        for (std::size_t p = start; p <= limit && p < core_start; p = next_char(text, p)) {
            if (p == 0 || is_break(decode_before(text, p))) {
                start = p;
                found = true;
                break;
            }
        }
        if (!found && !clean_cut(text, start)) {
            for (std::size_t p = start; p <= core_start; p = next_char(text, p)) {
                if (clean_cut(text, p)) {
                    start = p;
                    break;
                }
            }
        }
    }
    if (end > core_end) {
        bool found = false;
        const std::size_t limit = end - (end - core_end) / 2;
        for (std::size_t p = end; p >= limit && p > core_end; p = prev_char(text, p)) {
            if (p == text.size() || is_break(decode_before(text, p)) ||
                is_break(decode_at(text, p))) {
                end = p;
                found = true;
                break;
            }
        }
        if (!found && !clean_cut(text, end)) {
            for (std::size_t p = end; p >= core_end; p = prev_char(text, p)) {
                if (clean_cut(text, p)) {
                    end = p;
                    break;
                }
            }
        }
    }

    // 上下文里若切到别的命中块中间：左端挪到块尾、右端挪到块首（块边界是 token 边界 = 字符边界）。
    const auto last_span_before = [&](std::size_t pos) {
        return std::upper_bound(spans.begin(), spans.end(), pos,
                                [](std::size_t v, const OffsetRange& s) { return v < s.start; });
    };
    if (auto it = last_span_before(start); it != spans.begin()) {
        --it;
        if (it->start < start && start < it->end) start = it->end;
    }
    if (auto it = last_span_before(end); it != spans.begin()) {
        --it;
        if (it->start < end && end < it->end) end = it->start;
    }

    while (start < core_start && is_space(decode_at(text, start))) start = next_char(text, start);
    while (end > core_end && is_space(decode_before(text, end))) end = prev_char(text, end);

    return {static_cast<std::uint32_t>(start), static_cast<std::uint32_t>(end)};
}

// 选片段。fragment_size 的单位是字节（传进来的正文的字节，不含高亮标签）。
//
// 选哪里（S9.20 + C1 的口径，S84 未改）：每轮在「尚未被已选片段覆盖」的命中里，以每个命中起点为窗口
// [start, start + fragment_size)，数窗口里起点落入的命中数，取最多的（并列取最靠前）；选定后移除片段内的命中，
// 再选下一个。片段按选中顺序返回（命中多的在前）。
//
// 切多大（S84 改）：原实现片段 = [命中起点, min(起点 + fragment_size, 剩余命中里最后一个的结尾)) ⇒ 命中前
// 没有正文、命中后的正文全丢，单命中时片段就是命中词本身。现在：
//   1. 核心 = 锚点所在命中块，再顺序并入后面能装进 fragment_size 的剩余命中块；
//   2. 余量 = fragment_size − 核心长度，前面给约 1/3、后面给其余；一侧不够（正文开头 / 结尾、
//      或撞上已选片段）就把剩下的给另一侧 ⇒ 片段不越出正文、互不重叠；
//   3. 两端只往里收（snap_fragment）：UTF-8 字符边界 → 空白 / 标点 → 词边界 → 不切进其它命中。
// 片段长度 ≤ max(fragment_size, 核心长度)：单个命中块比 fragment_size 长时整块保留、不带上下文。
std::vector<OffsetRange> select_best_fragments(
    std::string_view text,
    const std::vector<OffsetRange>& sorted_ranges,
    std::size_t fragment_size,
    std::size_t max_fragments) {
    if (sorted_ranges.empty()) return {};

    const auto spans = merge_spans(sorted_ranges);
    // pos 是某个命中的起点 ⇒ 一定落在某个块里。
    const auto span_of = [&](std::size_t pos) -> const OffsetRange& {
        auto it = std::upper_bound(spans.begin(), spans.end(), pos,
                                   [](std::size_t v, const OffsetRange& s) { return v < s.start; });
        return *(it - 1);
    };

    std::vector<OffsetRange> remaining_ranges(sorted_ranges);
    std::vector<OffsetRange> selected;
    std::size_t remaining = max_fragments;

    while (remaining > 0 && !remaining_ranges.empty()) {
        std::size_t best_idx = 0;
        std::size_t best_count = 0;

        // C1:remaining_ranges 已按 start 排序 → 用 lower/upper_bound 计数窗口内 range
        // 数（O(log R)），替代旧 O(R) 线性扫描 → 每轮 O(R log R) 替代 O(R²)。
        // fragment_size = 0 时各窗口都数到 0 ⇒ 取第一个（同原实现的兜底）。
        const auto cmp_start = [](const OffsetRange& r, std::size_t val) {
            return r.start < val;
        };
        for (std::size_t ai = 0; ai < remaining_ranges.size(); ++ai) {
            const std::size_t window_start = remaining_ranges[ai].start;
            const std::size_t window_end = window_start + fragment_size;

            auto lo = std::lower_bound(remaining_ranges.begin(),
                                       remaining_ranges.end(),
                                       window_start, cmp_start);
            auto hi = std::lower_bound(remaining_ranges.begin(),
                                       remaining_ranges.end(),
                                       window_end, cmp_start);
            const std::size_t count = static_cast<std::size_t>(hi - lo);

            if (count > best_count) {
                best_count = count;
                best_idx = ai;
            }
        }

        const OffsetRange anchor = remaining_ranges[best_idx];

        // 已选片段把正文切成几段，本片段只在锚点所在那段里扩（锚点没被覆盖 ⇒ 不在任何已选片段里；
        // 片段边界不切进命中块 ⇒ 锚点所在块也整块在外）。
        std::size_t left_limit = 0;
        std::size_t right_limit = text.size();
        for (const auto& f : selected) {
            if (f.end <= anchor.start) {
                left_limit = std::max<std::size_t>(left_limit, f.end);
            } else if (f.start > anchor.start) {
                right_limit = std::min<std::size_t>(right_limit, f.start);
            }
        }

        const OffsetRange& anchor_span = span_of(anchor.start);
        const std::size_t core_start = anchor_span.start;
        std::size_t core_end = anchor_span.end;
        for (std::size_t j = best_idx + 1; j < remaining_ranges.size(); ++j) {
            const auto& r = remaining_ranges[j];
            if (r.start < core_end) continue;
            const OffsetRange& s = span_of(r.start);
            if (s.end > right_limit || s.end - core_start > fragment_size) break;
            core_end = s.end;
        }

        const std::size_t core_len = core_end - core_start;
        const std::size_t extra = fragment_size > core_len ? fragment_size - core_len : 0;
        const std::size_t avail_left = core_start - left_limit;
        const std::size_t avail_right = right_limit - core_end;
        std::size_t left = std::min(extra / 3, avail_left);
        const std::size_t right = std::min(extra - left, avail_right);
        left = std::min(extra - right, avail_left);

        const OffsetRange frag = snap_fragment(text, spans, core_start - left, core_end + right,
                                               core_start, core_end);
        selected.push_back(frag);

        // 消费掉落在本片段内的 range，下一轮只在剩余 range 中选。
        remaining_ranges.erase(
            std::remove_if(remaining_ranges.begin(), remaining_ranges.end(),
                           [&](const OffsetRange& r) {
                               return r.start >= frag.start && r.start < frag.end;
                           }),
            remaining_ranges.end());
        --remaining;
    }

    return selected;
}

}  // anonymous namespace

HighlightResult highlight(
    std::string_view text,
    const std::unordered_map<std::string, std::vector<text::TokenInfo>>& query_token_offsets,
    const HighlightOptions& opts) {
    HighlightResult result;

    auto ranges = collect_query_ranges(query_token_offsets, text.size());
    if (ranges.empty()) return result;

    auto fragments = select_best_fragments(text, ranges, opts.fragment_size, opts.max_fragments);
    if (fragments.empty()) return result;

    for (auto& frag : fragments) {
        std::uint32_t frag_start = frag.start;
        std::uint32_t frag_end = frag.end;

        if (frag_end > text.size()) {
            frag_end = static_cast<std::uint32_t>(text.size());
        }
        if (frag_start >= frag_end) {
            continue;
        }

        // S55：片段内的命中区间先按位置排序、合并重叠 / 相接的，再插标签。原实现按
        // unordered_map 的遍历序逐词处理、只收 start >= pos 的出现 ⇒ 多个查询词时位置在前、
        // 遍历在后的词标不出；ngram 的 token 互相重叠（「着色」「色器」「着色器」）只标出一段残片。
        std::vector<OffsetRange> marks;
        for (auto& [term, infos] : query_token_offsets) {
            (void)term;
            for (auto& info : infos) {
                if (info.end_byte > info.start_byte && info.start_byte >= frag_start &&
                    info.end_byte <= frag_end) {
                    marks.push_back({info.start_byte, info.end_byte});
                }
            }
        }
        std::sort(marks.begin(), marks.end(), [](const auto& a, const auto& b) {
            return a.start != b.start ? a.start < b.start : a.end > b.end;
        });
        std::vector<OffsetRange> merged;
        for (const auto& m : marks) {
            if (!merged.empty() && m.start <= merged.back().end) {
                merged.back().end = std::max(merged.back().end, m.end);
            } else {
                merged.push_back(m);
            }
        }

        std::string highlighted;
        highlighted.reserve(frag_end - frag_start + 64);

        std::size_t pos = frag_start;
        for (const auto& m : merged) {
            highlighted.append(text.data() + pos, m.start - pos);
            highlighted.append(opts.pre_tag);
            highlighted.append(text.data() + m.start, m.end - m.start);
            highlighted.append(opts.post_tag);
            pos = m.end;
        }

        if (pos < frag_end) {
            highlighted.append(text.data() + pos, frag_end - pos);
        }

        std::size_t match_count = 0;
        for (auto& [term, infos] : query_token_offsets) {
            (void)term;
            for (auto& info : infos) {
                if (info.start_byte >= frag_start && info.end_byte <= frag_end) {
                    ++match_count;
                }
            }
        }

        result.snippets.push_back({std::move(highlighted), static_cast<double>(match_count)});
    }

    return result;
}

}  // namespace bitcask::search
