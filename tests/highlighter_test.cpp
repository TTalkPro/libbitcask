#include <gtest/gtest.h>

#include "bitcask/index.hpp"
#include "bitcask/text_plugin.hpp"
#include "bitcask/highlighter.hpp"

#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

using namespace bitcask;
using namespace bitcask::search;

namespace {

text::TextPluginConfig whitespace_config() {
    text::TextPluginConfig c;
    c.analyzer_config = text::AnalyzerConfig{
        .type = text::AnalyzerType::Whitespace};
    c.bm25_params = bm25::Bm25Params{1.2F, 0.75F};
    return c;
}

// S24-B4：docmap（宿主行）+ TextPlugin 直连组合，替代原 shim SearchLayer
// ——on_write(key, ord, text, file_id, offset, total_sz, tstamp) 等价体：
// 先落 docmap 行（doc_len 由 apply_text 分析后回填），再跑单文本核心。
struct TextHost {
    index::Index idx;
    text::TextPlugin plugin;

    explicit TextHost(const text::TextPluginConfig& cfg)
        : plugin(cfg, idx, idx, idx) {}

    void on_write(std::string_view key, std::uint64_t ord,
                  std::string_view text, std::uint32_t file_id,
                  std::uint64_t offset, std::uint32_t total_sz,
                  std::uint32_t tstamp) {
        idx.put_doc(key, ord,
                    index::DocSlot{index::DocLoc{.offset   = offset,
                                                 .file_id  = file_id,
                                                 .total_sz = total_sz},
                                   tstamp, /*doc_len=*/0});
        plugin.apply_text(key, ord, text);
    }

    auto search_text_highlight(std::string_view query, std::size_t k,
                               const HighlightOptions& opts = {}) const {
        return plugin.search_text_highlight(query, k, opts);
    }
};

}  // namespace

TEST(Highlighter, BasicEnglish) {
    TextHost layer(whitespace_config());
    layer.on_write("key1", 0, "hello world foo bar", 1, 100, 50, 1000);

    auto result = layer.search_text_highlight("foo", 10);
    ASSERT_TRUE(result.has_value());
    ASSERT_EQ(result->size(), 1u);

    auto& hit = result->at(0);
    EXPECT_EQ(hit.key, "key1");
    EXPECT_FALSE(hit.highlights.empty());
    EXPECT_TRUE(hit.highlights[0].text.find("<em>foo</em>") != std::string::npos);
}

TEST(Highlighter, MultipleTerms) {
    TextHost layer(whitespace_config());
    layer.on_write("key1", 0, "the quick brown fox jumps over the lazy dog", 1, 100, 50, 1000);

    auto result = layer.search_text_highlight("quick fox", 10);
    ASSERT_TRUE(result.has_value());
    ASSERT_EQ(result->size(), 1u);

    auto& hit = result->at(0);
    ASSERT_FALSE(hit.highlights.empty());
    bool has_quick = hit.highlights[0].text.find("<em>quick</em>") != std::string::npos;
    bool has_fox = hit.highlights[0].text.find("<em>fox</em>") != std::string::npos;
    EXPECT_TRUE(has_quick || has_fox) << "text: " << hit.highlights[0].text;
}

TEST(Highlighter, NoMatch) {
    TextHost layer(whitespace_config());
    layer.on_write("key1", 0, "hello world", 1, 100, 50, 1000);

    auto result = layer.search_text_highlight("xyz", 10);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->empty());
}

TEST(Highlighter, FragmentSize) {
    TextHost layer(whitespace_config());
    std::string long_text = "hello world foo bar baz qux quux corge grault garply waldo "
                           "fred plugh xyzzy thud hoge fuga piyo";
    layer.on_write("key1", 0, long_text, 1, 100, 50, 1000);

    HighlightOptions opts;
    opts.fragment_size = 30;
    opts.max_fragments = 1;

    auto result = layer.search_text_highlight("foo", 10, opts);
    ASSERT_TRUE(result.has_value());
    ASSERT_FALSE(result->empty());

    EXPECT_LE(result->at(0).highlights[0].text.size(), opts.fragment_size + 64);
}

TEST(Highlighter, MultipleFragments) {
    TextHost layer(whitespace_config());
    layer.on_write("key1", 0, "foo bar foo baz foo qux", 1, 100, 50, 1000);

    HighlightOptions opts;
    opts.fragment_size = 15;
    opts.max_fragments = 3;

    auto result = layer.search_text_highlight("foo", 10, opts);
    ASSERT_TRUE(result.has_value());

    EXPECT_GE(result->at(0).highlights.size(), 1u);
}

TEST(Highlighter, SearchTextHighlightIntegration) {
    TextHost layer(whitespace_config());

    layer.on_write("doc1", 0, "hello world", 1, 100, 50, 1000);
    layer.on_write("doc2", 1, "hello bitcask search", 1, 200, 50, 1001);
    layer.on_write("doc3", 2, "world of search", 1, 300, 50, 1002);

    auto result = layer.search_text_highlight("hello search", 10);
    ASSERT_TRUE(result.has_value());

    bool found_doc1 = false;
    bool found_doc2 = false;
    for (auto& hit : *result) {
        if (hit.key == "doc1") {
            found_doc1 = true;
            EXPECT_FALSE(hit.highlights.empty());
        }
        if (hit.key == "doc2") {
            found_doc2 = true;
            EXPECT_FALSE(hit.highlights.empty());
        }
    }
    EXPECT_TRUE(found_doc1 || found_doc2);
}

// 回归 S9.20：单次出现的词不应产出多个相同片段。
// 修复前 select_best_fragments 每轮在不变的 range 集上选同一窗口，
// 产出 max_fragments(默认3) 个完全相同的片段。
TEST(Highlighter, NoDuplicateFragmentsForSingleOccurrence) {
    TextHost layer(whitespace_config());
    layer.on_write("key1", 0, "hello world foo bar", 1, 100, 50, 1000);

    auto result = layer.search_text_highlight("world", 10);
    ASSERT_TRUE(result.has_value());
    ASSERT_EQ(result->size(), 1u);
    EXPECT_EQ(result->at(0).highlights.size(), 1u);  // 只 1 个片段，不重复
}

// 远距两次出现应产出 2 个不同片段（确认去重未退化成永远只 1 个）。
TEST(Highlighter, TwoFarApartOccurrencesGiveTwoFragments) {
    TextHost layer(whitespace_config());
    std::string text = "world ";
    for (int i = 0; i < 40; ++i) text += "xpad ";  // ~200 字节填充 > fragment_size(120)
    text += "world tail";
    layer.on_write("key1", 0, text, 1, 100, 50, 1000);

    auto result = layer.search_text_highlight("world", 10);
    ASSERT_TRUE(result.has_value());
    ASSERT_EQ(result->size(), 1u);
    const auto& hl = result->at(0).highlights;
    ASSERT_EQ(hl.size(), 2u);
    EXPECT_NE(hl[0].text, hl[1].text);  // 两个片段必须不同
}

// ── S84：片段以命中为中心、前后带正文 ─────────────────────────
// 下游反馈 keelson feedbacks/2026-12-14-highlight-fragment-no-context.md（bitcask-viewer 经 keelson 报）：
// 原 select_best_fragments 片段 = [命中起点, min(起点 + fragment_size, 最后一个命中的结尾)) ⇒ 单命中时片段就是
// 命中词本身、fragment_size 不起作用。下面直接喂 highlight()（偏移由 hits_of 在正文里找），断言片段原样。

namespace {

using QueryOffsets = std::unordered_map<std::string, std::vector<text::TokenInfo>>;

// 正文里 term 的每处出现都当命中。
QueryOffsets hits_of(std::string_view text, std::initializer_list<std::string_view> terms) {
    QueryOffsets q;
    for (auto term : terms) {
        auto& v = q[std::string(term)];
        std::uint32_t n = 0;
        for (auto p = text.find(term); p != std::string_view::npos;
             p = text.find(term, p + term.size())) {
            v.push_back(text::TokenInfo{n++, static_cast<std::uint32_t>(p),
                                        static_cast<std::uint32_t>(p + term.size())});
        }
    }
    return q;
}

std::vector<std::string> snippets_of(std::string_view text, const QueryOffsets& q,
                                     std::size_t fragment_size, std::size_t max_fragments = 3) {
    HighlightOptions opts;
    opts.fragment_size = fragment_size;
    opts.max_fragments = max_fragments;
    std::vector<std::string> out;
    for (auto& s : highlight(text, q, opts).snippets) out.push_back(s.text);
    return out;
}

std::string strip_tags(std::string s) {
    for (std::string_view tag : {"<em>", "</em>"}) {
        for (auto p = s.find(tag); p != std::string::npos; p = s.find(tag)) s.erase(p, tag.size());
    }
    return s;
}

std::size_t count_of(std::string_view s, std::string_view needle) {
    std::size_t n = 0;
    for (auto p = s.find(needle); p != std::string_view::npos; p = s.find(needle, p + 1)) ++n;
    return n;
}

bool valid_utf8(std::string_view s) {
    std::size_t i = 0;
    while (i < s.size()) {
        const auto c = static_cast<unsigned char>(s[i]);
        std::size_t n = 0;
        if (c < 0x80) n = 0;
        else if ((c & 0xE0) == 0xC0) n = 1;
        else if ((c & 0xF0) == 0xE0) n = 2;
        else if ((c & 0xF8) == 0xF0) n = 3;
        else return false;
        if (n > 0 && i + n >= s.size()) return false;
        for (std::size_t k = 1; k <= n; ++k) {
            if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) return false;
        }
        i += n + 1;
    }
    return true;
}

// 每词 3 字母 + 1 空格 = 4 字节，共 24 词 95 字节：box 在 44，elk 在 92。
constexpr std::string_view kWords =
    "one two six ten red big cat dog sun map key box pen cup hat fox jar egg ice owl ant bee yak elk";

// 20 个汉字 + 着色器 + 20 个汉字，无标点：每字 3 字节，着色器在 [60, 69)。
constexpr std::string_view kHan =
    "春眠不觉晓处处闻啼鸟夜来风雨声花落知多少着色器床前明月光疑是地上霜举头望明月低头思故乡";

}  // namespace

TEST(HighlighterContext, SingleHitEndToEndHasWholeShortText) {
    TextHost layer(whitespace_config());
    layer.on_write("key1", 0, "hello world foo bar", 1, 100, 50, 1000);
    auto result = layer.search_text_highlight("foo", 10);
    ASSERT_TRUE(result.has_value());
    ASSERT_EQ(result->size(), 1u);
    ASSERT_EQ(result->at(0).highlights.size(), 1u);
    // 修复前是 "<em>foo</em>"。
    EXPECT_EQ(result->at(0).highlights[0].text, "hello world <em>foo</em> bar");
}

TEST(HighlighterContext, SingleHitGetsAboutOneThirdBeforeAndRestAfter) {
    // fragment_size 40、核心 3 ⇒ 余量 37：前 12、后 25，两端落在空格处、去掉空格。
    const auto s = snippets_of(kWords, hits_of(kWords, {"box"}), 40);
    ASSERT_EQ(s.size(), 1u);
    EXPECT_EQ(s[0], "sun map key <em>box</em> pen cup hat fox jar egg");
    EXPECT_LE(strip_tags(s[0]).size(), 40u);
}

TEST(HighlighterContext, HitAtStartGivesBudgetToTheRight) {
    const auto s = snippets_of(kWords, hits_of(kWords, {"one"}), 40);
    ASSERT_EQ(s.size(), 1u);
    EXPECT_EQ(s[0], "<em>one</em> two six ten red big cat dog sun map");
}

TEST(HighlighterContext, HitAtEndGivesBudgetToTheLeft) {
    // 左端算出来落在 cup 尾（55），往里吸附到下一个空格之后（hat）。
    const auto s = snippets_of(kWords, hits_of(kWords, {"elk"}), 40);
    ASSERT_EQ(s.size(), 1u);
    EXPECT_EQ(s[0], "hat fox jar egg ice owl ant bee yak <em>elk</em>");
}

TEST(HighlighterContext, CutMidWordSnapsToWordBoundary) {
    // 长词：窗口两端切在词中间 ⇒ 往里收到空格。
    constexpr std::string_view t =
        "alphabetical bookkeeping catastrophe dandelion elephant fox gargantuan hippopotamus "
        "inconceivable juxtaposition";
    const auto s = snippets_of(t, hits_of(t, {"fox"}), 50);
    ASSERT_EQ(s.size(), 1u);
    const auto plain = strip_tags(s[0]);
    ASSERT_NE(s[0].find("<em>fox</em>"), std::string::npos) << s[0];
    const auto at = t.find(plain);
    ASSERT_NE(at, std::string_view::npos) << s[0];
    EXPECT_TRUE(at == 0 || t[at - 1] == ' ') << s[0];
    EXPECT_TRUE(at + plain.size() == t.size() || t[at + plain.size()] == ' ') << s[0];
    EXPECT_NE(plain.front(), ' ');
    EXPECT_NE(plain.back(), ' ');
    EXPECT_LT(plain.find("fox"), plain.size() - 3) << "命中后面要有正文：" << s[0];
    EXPECT_GT(plain.find("fox"), 0u) << "命中前面要有正文：" << s[0];
    EXPECT_LE(plain.size(), 50u);
}

TEST(HighlighterContext, HitsSpreadWiderThanFragmentKeepBestFirstAndDoNotOverlap) {
    // 开头一个孤立 fox，中间三个 fox 挤在一起，跨度远大于 fragment_size。
    std::string t = "fox";
    for (int i = 0; i < 30; ++i) t += " pad";
    t += " fox one fox two fox";
    for (int i = 0; i < 30; ++i) t += " end";
    HighlightOptions opts;
    opts.fragment_size = 40;
    const auto r = highlight(t, hits_of(t, {"fox"}), opts);
    ASSERT_EQ(r.snippets.size(), 2u);
    // 选片段的排序不变：三连的那段先出。
    EXPECT_EQ(r.snippets[0].score, 3.0);
    EXPECT_EQ(count_of(r.snippets[0].text, "<em>fox</em>"), 3u) << r.snippets[0].text;
    EXPECT_EQ(r.snippets[1].score, 1.0);
    EXPECT_EQ(r.snippets[1].text.rfind("<em>fox</em>", 0), 0u) << "开头的命中前面没有正文可带";
    // 每个命中恰好出现一次（片段不重叠），且都带了上下文、不超长。
    EXPECT_EQ(count_of(r.snippets[0].text + r.snippets[1].text, "<em>fox</em>"), 4u);
    for (const auto& s : r.snippets) {
        const auto plain = strip_tags(s.text);
        EXPECT_LE(plain.size(), 40u) << s.text;
        EXPECT_GT(plain.size(), 20u) << s.text;
        EXPECT_NE(t.find(plain), std::string::npos) << s.text;
    }
    EXPECT_NE(r.snippets[0].text.find("pad <em>fox</em>"), std::string::npos) << r.snippets[0].text;
    EXPECT_NE(r.snippets[0].text.find("<em>fox</em> end"), std::string::npos) << r.snippets[0].text;
}

TEST(HighlighterContext, ChineseFragmentHasContextAndWholeCharacters) {
    // 余量 22：前 7 字节 ⇒ 吸附到字符边界后 6 字节（2 字），后 15 字节（5 字）。
    const auto s = snippets_of(kHan, hits_of(kHan, {"着色器"}), 31);
    ASSERT_EQ(s.size(), 1u);
    EXPECT_EQ(s[0], "多少<em>着色器</em>床前明月光");
}

TEST(HighlighterContext, ChineseNeverSplitsACharacterAtAnyFragmentSize) {
    const auto q = hits_of(kHan, {"着色器"});
    for (std::size_t fs = 0; fs <= kHan.size() + 4; ++fs) {
        const auto s = snippets_of(kHan, q, fs);
        ASSERT_EQ(s.size(), 1u) << "fs=" << fs;
        const auto plain = strip_tags(s[0]);
        EXPECT_TRUE(valid_utf8(s[0])) << "fs=" << fs << " " << s[0];
        EXPECT_EQ(plain.size() % 3, 0u) << "fs=" << fs << " " << s[0];
        EXPECT_LE(plain.size(), std::max<std::size_t>(fs, 9)) << "fs=" << fs;
        EXPECT_NE(s[0].find("<em>着色器</em>"), std::string::npos) << "fs=" << fs;
        EXPECT_NE(kHan.find(plain), std::string_view::npos) << "fs=" << fs;
        if (fs >= 9 + 6 + 6) {  // 余量够两边各至少一个字
            EXPECT_NE(s[0].rfind("<em>", 0), 0u) << "fs=" << fs << " 命中前要有正文：" << s[0];
            EXPECT_GT(s[0].size(), s[0].find("</em>") + 5) << "fs=" << fs << " 命中后要有正文";
        }
    }
}

TEST(HighlighterContext, ChineseSnapsToPunctuation) {
    // 左端算在「，」上 ⇒ 收到「，」之后；右端算在「午」后 ⇒ 收到「。」之后。
    constexpr std::string_view t = "甲乙丙丁戊己庚，辛壬癸着色器子丑寅卯辰。巳午未申酉戌亥";
    const auto s = snippets_of(t, hits_of(t, {"着色器"}), 45);
    ASSERT_EQ(s.size(), 1u);
    EXPECT_EQ(s[0], "辛壬癸<em>着色器</em>子丑寅卯辰。");
}

TEST(HighlighterContext, FeedbackTextWithDefaultSize) {
    // 反馈原文（未经 NFKC，直接切）：缺省 120 字节。
    constexpr std::string_view t =
        "第 2 篇 · 图形：光栅化 着色器 纹理 抗锯齿 合成。rasterization shaders textures anti aliasing (doc 2)";
    for (std::string_view term : {std::string_view("着色器"), std::string_view("shaders")}) {
        const auto s = snippets_of(t, hits_of(t, {term}), 120);
        ASSERT_EQ(s.size(), 1u);
        EXPECT_TRUE(valid_utf8(s[0])) << s[0];
        EXPECT_LE(strip_tags(s[0]).size(), 120u) << s[0];
        EXPECT_NE(s[0].find("光栅化"), std::string::npos) << s[0];
        EXPECT_NE(s[0].find("textures"), std::string::npos) << s[0];
    }
}

TEST(HighlighterContext, TinyAndHugeFragmentSize) {
    const auto q = hits_of(kWords, {"box"});
    for (std::size_t fs : {0u, 1u, 3u, 4u}) {
        const auto s = snippets_of(kWords, q, fs);
        ASSERT_EQ(s.size(), 1u) << "fs=" << fs;
        EXPECT_EQ(s[0], "<em>box</em>") << "fs=" << fs;
    }
    const auto all = snippets_of(kWords, q, 10000);
    ASSERT_EQ(all.size(), 1u);
    EXPECT_EQ(strip_tags(all[0]), kWords);
    EXPECT_NE(all[0].find("key <em>box</em> pen"), std::string::npos);
    // 正文刚好等于 fragment_size 也是整段。
    EXPECT_EQ(strip_tags(snippets_of(kWords, q, kWords.size())[0]), kWords);
}

TEST(HighlighterContext, ContextDoesNotCutIntoAnotherHit) {
    // 两个命中挤不进同一片段（跨 24 字节 > 23）；右端算在「明月光」的「明」之后（字与字之间，本可切），
    // 但那会把第二个命中切成半个、还不标——收到它前面。
    const auto s = snippets_of(kHan, hits_of(kHan, {"着色器", "明月光"}), 23, 1);
    ASSERT_EQ(s.size(), 1u);
    EXPECT_EQ(s[0], "少<em>着色器</em>床前");
}

TEST(HighlighterContext, HalfWordContextIsDroppedNotKept) {
    // 左侧余量 5 字节落在 delta 的 d 之后、半个词以内找不到空格 ⇒ 宁可左边不带，也不留「elta」。
    constexpr std::string_view t = "alpha beta gamma delta fox epsilon zeta eta";
    const auto s = snippets_of(t, hits_of(t, {"fox"}), 20);
    ASSERT_EQ(s.size(), 1u);
    EXPECT_EQ(s[0], "<em>fox</em> epsilon");
    // 余量多一点就带上整个 delta。
    EXPECT_EQ(snippets_of(t, hits_of(t, {"fox"}), 24)[0], "delta <em>fox</em> epsilon zeta");
}
