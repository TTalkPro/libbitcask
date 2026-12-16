// JiebaAnalyzer 实现：jieba CutForSearch + CJK 回退 n-gram。

#include "bitcask/analyzer.hpp"
#include "bitcask/cjk_detect.hpp"
#include "bitcask/detail/stop_words.hpp"
#include "bitcask/jieba_analyzer.hpp"
#include "bitcask/text_utils.hpp"

#include "bitcask/detail/file_util.hpp"  // S87：open_read_cloexec
#include "bitcask/detail/path_utf8.hpp"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <system_error>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <unicode/uchar.h>

#include <cppjieba/Jieba.hpp>

namespace bitcask::text {

// pimpl 包装：将 cppjieba::Jieba 完整定义隐藏到 .cpp 内，
// 避免头文件暴露 cppjieba 的 include 路径。
struct JiebaAnalyzer::JiebaImpl {
    cppjieba::Jieba jieba;

    explicit JiebaImpl(const std::string& dict_dir)
        : jieba(dict_dir + "/jieba.dict.utf8",
                dict_dir + "/hmm_model.utf8",
                dict_dir + "/user.dict.utf8",
                dict_dir + "/idf.utf8",
                dict_dir + "/stop_words.utf8") {}
};

namespace {

// 判断一个 codepoint 是否「无检索意义」：空白（Zs / 控制空白）或标点（P*）。
// 用于过滤 jieba CutForSearch 偶尔输出的纯空白/标点词（S9.26）。
[[nodiscard]] bool is_noise_cp(char32_t cp) noexcept {
    // S38：utf8proc_category → ICU u_charType。两套枚举都是 Unicode 通用类别，
    // 下面 11 项一一对应（Zs/Zl/Zp/Cc + P* 全族），逐码点等价。
    switch (u_charType(static_cast<UChar32>(cp))) {
        case U_SPACE_SEPARATOR:          // Zs 空格分隔符
        case U_LINE_SEPARATOR:           // Zl 行分隔符
        case U_PARAGRAPH_SEPARATOR:      // Zp 段分隔符
        case U_CONTROL_CHAR:             // Cc 控制字符
        case U_CONNECTOR_PUNCTUATION:    // Pc 标点（连接）
        case U_DASH_PUNCTUATION:         // Pd 标点（破折）
        case U_START_PUNCTUATION:        // Ps 标点（开）
        case U_END_PUNCTUATION:          // Pe 标点（闭）
        case U_INITIAL_PUNCTUATION:      // Pi 标点（首引号）
        case U_FINAL_PUNCTUATION:        // Pf 标点（尾引号）
        case U_OTHER_PUNCTUATION:        // Po 标点（其它）
            return true;
        default:
            return false;
    }
}

// word 的所有 codepoint 都是噪声（空白/标点）→ 不应进索引。
[[nodiscard]] bool is_noise_word(const std::vector<detail::CpInfo>& cps) noexcept {
    if (cps.empty()) return true;
    for (auto& c : cps) {
        if (!is_noise_cp(c.cp)) return false;
    }
    return true;
}

}  // namespace

std::string jieba_missing_dict_file(const std::string& dict_dir) {
    // 顺序同 JiebaImpl 构造（也是 cppjieba 打开它们的顺序）。
    static constexpr const char* kFiles[] = {
        "jieba.dict.utf8", "hmm_model.utf8", "user.dict.utf8",
        "idf.utf8", "stop_words.utf8"};
    for (const char* name : kFiles) {
        const std::string p = dict_dir + "/" + name;
        const auto file_path = bitcask::detail::from_utf8(p);  // *_path：守门脚本认 fs::path
        std::error_code ec;
        // 目录在 Linux 上也能被 ifstream「打开」——先确认是普通文件。
        if (!std::filesystem::is_regular_file(file_path, ec) || ec) return p;
        // S87：原为 std::ifstream 探可读（fd 无 O_CLOEXEC）；open_read_cloexec 收 UTF-8 窄串。
        if (!bitcask::detail::open_read_cloexec(p)) return p;
    }
    return {};
}

JiebaAnalyzer::~JiebaAnalyzer() = default;

JiebaAnalyzer::JiebaAnalyzer(const std::string& dict_dir,
                             std::uint32_t min_n, std::uint32_t max_n,
                             bool enable_stop_words,
                             std::vector<std::string> custom_stop_words,
                             std::uint32_t min_token_length,
                             std::uint32_t max_token_bytes)
    : min_n_(min_n), max_n_(max_n), enable_stop_words_(enable_stop_words),
      min_token_length_(min_token_length),
      max_token_bytes_(max_token_bytes) {
    jieba_ = std::make_unique<JiebaImpl>(dict_dir);

    if (enable_stop_words_) {
        const auto& defaults = bitcask::detail::default_stop_words();
        const auto& src = custom_stop_words.empty()
                              ? defaults
                              : custom_stop_words;
        stop_words_.insert(src.begin(), src.end());
    }
}

// ===========================================================================
// jieba 切词（内部）
// ===========================================================================

auto JiebaAnalyzer::jieba_cut(std::string_view text) const
    -> std::vector<std::pair<std::string, std::uint32_t>>
{
    // P5:cppjieba 接口要求 const std::string&，但缓冲可 thread_local 复用——
    // 稳态零分配（每线程独立，S3 并行 analyze 安全）。
    thread_local std::string sentence;
    sentence.assign(text.data(), text.size());
    std::vector<cppjieba::Word> words;
    jieba_->jieba.CutForSearch(sentence, words, true);

    std::vector<std::pair<std::string, std::uint32_t>> result;
    result.reserve(words.size());
    for (auto& w : words) {
        if (!w.word.empty()) {
            result.emplace_back(std::move(w.word), w.offset);
        }
    }
    return result;
}

// ===========================================================================
// collect_tokens —— analyze_with_positions / analyze_with_offsets 的共同来源
// ===========================================================================
//
// 产出有序 token 列表，每条带「归一化文本」上的字节区间。
// jieba 词的 term key 沿用原始词（与索引/查询一致），但 byte 区间是它在
// 归一化文本中匹配到的位置；jieba 未覆盖的 CJK 段回退 n-gram，term 与 byte
// 区间都直接取自归一化文本。停用词过滤在此统一完成。

auto JiebaAnalyzer::collect_tokens(std::string_view text, bool need_offsets) const
    -> std::vector<JiebaToken>
{
    std::vector<JiebaToken> tokens;
    if (text.empty()) return tokens;

    // Step 1: NFKC 归一化（n-gram 回退路径 + 高亮 offset 的统一坐标系）。
    // P6:thread_local 复用归一化缓冲。函数内不重入，cps/term 引用它期间稳定；
    // term 在末尾 copy-out，函数返回后无悬垂。每线程独立（S3 并行 analyze 安全）。
    // S29-8:融合解码——归一化校验趟直接产出 codepoint 序列（原 Step 3 的
    // to_codepoints 对同字节第二遍全量重解），CJK 快路径每码点省一次解码。
    thread_local std::string normalized;
    thread_local std::vector<detail::CpInfo> cps;
    detail::nfkc_fold_codepoints(text, normalized, cps);
    if (normalized.empty()) return tokens;

    // Step 2: jieba CutForSearch 切词。
    auto jieba_words = jieba_cut(text);

    std::uint32_t pos = 0;
    std::vector<bool> cjk_covered(cps.size(), false);

    // P7:大文本时建「首码点 → cps 下标（升序）」倒排，把逐词定位从
    // O(词数·cps长度) 的线扫降到 O(候选位置数)。小文本（≤阈值）naive 扫更省
    // （免建表分配）。倒排按 k 升序 push → 候选天然升序 → 仍取首次匹配，语义不变。
    constexpr std::size_t kIndexThreshold = 64;
    const bool use_index = cps.size() > kIndexThreshold;
    std::unordered_map<char32_t, std::vector<std::size_t>> cp_index;
    bool index_built = false;
    auto ensure_index = [&] {
        if (index_built) return;
        index_built = true;
        cp_index.reserve(cps.size());
        for (std::size_t k = 0; k < cps.size(); ++k) {
            cp_index[cps[k].cp].push_back(k);
        }
    };

    // jieba 词：在归一化 cps 序列中定位，记录 byte 区间。
    // CutForSearch 会对同一段输出重叠的子词与全词（如"北京""大学""北京大学"），
    // 其顺序与文本位置并不单调，故不能用单调游标定位——每个词独立从头查找
    // 首次匹配。同词多次出现时高亮取首次位置（高亮为尽力而为，非索引正确性）。
    // P4/P6:thread_local 复用逐词归一化 / codepoint 缓冲（与全文 cps 用不同缓冲）。
    thread_local std::string word_norm;
    thread_local std::vector<detail::CpInfo> word_cps;
    for (auto& [word, _] : jieba_words) {
        detail::nfkc_fold_codepoints(word, word_norm, word_cps);  // S29-8:融合
        if (word_cps.empty()) continue;

        // S9.26：jieba CutForSearch 偶尔把空格/标点也输出为词，过滤掉纯噪声词
        // （pos 仍递增以保持位置语义一致）。
        if (is_noise_word(word_cps)) {
            ++pos;
            continue;
        }

        bool has_cjk = false;
        for (auto& wc : word_cps) {
            if (detail::is_cjk(wc.cp) && !detail::is_cjk_punct(wc.cp)) {
                has_cjk = true;
                break;
            }
        }

        // S9.8：非 CJK 的短拉丁词按 codepoint 长度过滤（CJK 词不受限）；
        // 跳过该词但 pos 仍递增，保持位置语义一致。
        if (!has_cjk && word_cps.size() < min_token_length_) {
            ++pos;
            continue;
        }
        // S31:超长 token(长 URL/模板块——zhwiki 实测 jieba 可切出 1477B
        // 单词)是检索噪声,且曾触发 v1 段读端上限 → 整段静默报废
        // (libbitcask.md)。丢弃,pos 仍递增。
        if (max_token_bytes_ != 0 && word_norm.size() > max_token_bytes_) {
            ++pos;
            continue;
        }

        // 在整个 cps 中朴素查找该词的 codepoint 序列首次出现位置。
        // 该查找有两个用途：①填 byte offset（仅高亮需要）；②标记 cjk_covered
        // （索引必需，决定哪些 CJK 段回退 n-gram）。因此 has_cjk 词必须查；
        // 非 CJK 词只为 offset，若 !need_offsets（索引路径）则跳过——省掉纯拉丁
        // 词的 O(cps长度) 扫描（S9 复审：S9.9 把高亮开销带进了索引路径）。
        std::size_t found = cps.size();
        if (has_cjk || need_offsets) {
            auto match_at = [&](std::size_t si) -> bool {
                if (si + word_cps.size() > cps.size()) return false;
                for (std::size_t wi = 0; wi < word_cps.size(); ++wi) {
                    if (cps[si + wi].cp != word_cps[wi].cp) return false;
                }
                return true;
            };
            if (use_index) {
                ensure_index();
                if (auto it = cp_index.find(word_cps[0].cp); it != cp_index.end()) {
                    for (std::size_t si : it->second) {  // 升序候选，取首个全匹配
                        if (match_at(si)) { found = si; break; }
                    }
                }
            } else {
                for (std::size_t si = 0; si + word_cps.size() <= cps.size(); ++si) {
                    if (match_at(si)) { found = si; break; }
                }
            }
        }

        std::uint32_t sb = 0, eb = 0;
        if (found < cps.size()) {
            auto& first_cp = cps[found];
            auto& last_cp  = cps[found + word_cps.size() - 1];
            sb = static_cast<std::uint32_t>(first_cp.byte_off);
            eb = static_cast<std::uint32_t>(last_cp.byte_off + last_cp.byte_len);
            if (has_cjk) {
                for (std::size_t wi = 0; wi < word_cps.size(); ++wi) {
                    cjk_covered[found + wi] = true;
                }
            }
        }
        // 未定位到（罕见，如归一化差异）时 sb==eb==0：高亮跳过该 token，
        // 但仍保留它进索引语义（term/position 不丢）。

        tokens.push_back({word, pos, sb, eb});
        ++pos;
    }

    // jieba 未覆盖的 CJK 连续段 → bi/tri-gram 回退（term 与 byte 均取归一化文本）。
    {
        std::size_t i = 0;
        while (i < cps.size()) {
            if (detail::is_cjk(cps[i].cp) && !detail::is_cjk_punct(cps[i].cp) && !cjk_covered[i]) {
                std::size_t run_start = i;
                while (i < cps.size() &&
                       detail::is_cjk(cps[i].cp) &&
                       !detail::is_cjk_punct(cps[i].cp) &&
                       !cjk_covered[i]) {
                    ++i;
                }
                auto n = i - run_start;
                for (std::size_t gram = min_n_; gram <= max_n_; ++gram) {
                    if (gram > n) break;
                    for (std::size_t j = run_start; j + gram <= i; ++j) {
                        auto& first_cp = cps[j];
                        auto& last_cp = cps[j + gram - 1];
                        auto sb = static_cast<std::uint32_t>(first_cp.byte_off);
                        auto eb = static_cast<std::uint32_t>(last_cp.byte_off + last_cp.byte_len);
                        tokens.push_back({
                            std::string(normalized.data() + sb, eb - sb),
                            pos, sb, eb});
                    }
                }
                ++pos;
            } else {
                ++i;
            }
        }
    }

    // 停用词过滤（与原 analyze_with_positions 行为一致）。
    if (enable_stop_words_ && !stop_words_.empty()) {
        tokens.erase(
            std::remove_if(tokens.begin(), tokens.end(),
                           [&](const JiebaToken& t) { return stop_words_.count(t.term) != 0; }),
            tokens.end());
    }

    return tokens;
}

// ===========================================================================
// analyze_with_positions
// ===========================================================================

auto JiebaAnalyzer::analyze_with_positions(std::string_view text) const
    -> TermPositionsMap
{
    TermPositionsMap tpm;
    for (auto& tok : collect_tokens(text, /*need_offsets=*/false)) {
        auto& [tf, positions] = tpm[tok.term];
        ++tf;
        positions.push_back(tok.position);
    }
    return tpm;
}

// ===========================================================================
// analyze
// ===========================================================================

auto JiebaAnalyzer::analyze_with_offsets(std::string_view text) const -> TermTokenMap {
    TermTokenMap ttm;
    for (auto& tok : collect_tokens(text, /*need_offsets=*/true)) {
        ttm[tok.term].push_back(TokenInfo{tok.position, tok.start_byte, tok.end_byte});
    }
    return ttm;
}

}  // namespace bitcask::text

// 注：Jieba 工厂注册已移到 analyzer.cpp（工厂同 TU，必被链接）。bitcask_text
// 是 STATIC 库，本 TU 的自注册曾因无外部符号引用被链接器丢弃 → create(Jieba)
// 返回 nullptr → put 段错误。移走后由 analyzer.cpp 的 lambda 引用本类构造符号
// 强制拉入本 TU 并完成注册。
