// Rules derived from ipa-uk (MIT); see LICENSE-ipa-uk.txt.
#include "frontend.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <fstream>
#include <memory>
#include <stdexcept>

#include <unicode/locid.h>
#include <unicode/normalizer2.h>
#include <unicode/regex.h>
#include <unicode/stringpiece.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>

namespace holos::frontend {
namespace {

using icu::RegexMatcher;
using icu::RegexPattern;
using icu::UnicodeString;
using std::string_view;

#include "ipa_rules.inc"

constexpr std::size_t max_input_bytes = 64 * 1024;
constexpr std::uintmax_t max_dictionary = 160 * 1024 * 1024;
constexpr UChar32 acute = 0x0301;
constexpr UChar32 grave = 0x0300;
constexpr std::u32string_view uk_vowels = U"аеєиіїоуюяАЕЄИІЇОУЮЯ";

void check_icu(UErrorCode status) {
    if (U_FAILURE(status)) {
        // Do not format request data, even when a production regex fails.
        throw std::runtime_error("Ukrainian frontend Unicode operation failed");
    }
}

UnicodeString from_utf8(string_view text) {
    if (text.size() > max_input_bytes) {
        throw std::invalid_argument("Ukrainian frontend input is too long");
    }
    return UnicodeString::fromUTF8(icu::StringPiece(text.data(), static_cast<int32_t>(text.size())));
}

std::string to_utf8(const UnicodeString& text) {
    std::string out;
    text.toUTF8String(out);
    return out;
}

std::unique_ptr<RegexPattern> compile(string_view pattern) {
    UErrorCode status = U_ZERO_ERROR;
    auto out = std::unique_ptr<RegexPattern>(RegexPattern::compile(from_utf8(pattern), 0, status));
    check_icu(status);
    return out;
}

std::unique_ptr<RegexMatcher> matcher(const RegexPattern& pattern, const UnicodeString& text) {
    UErrorCode status = U_ZERO_ERROR;
    auto out = std::unique_ptr<RegexMatcher>(pattern.matcher(text, status));
    check_icu(status);
    out->setTimeLimit(30, status);
    out->setStackLimit(256 * 1024, status);
    check_icu(status);
    return out;
}

struct StageRule {
    std::unique_ptr<RegexPattern> pattern;
    UnicodeString replacement;
};

const auto& stages() {
    static const auto rules = [] {
        std::array<std::vector<StageRule>, 6> out;
        const auto init = [&out](size_t i, const auto& table) {
            for (const auto& [pattern, replacement] : table) {
                out[i].push_back({compile(pattern), from_utf8(replacement)});
            }
        };
        init(0, ORTHOGRAPHY);
        init(1, LETTERS);
        init(2, BEFORE_VOICING);
        init(3, VOICING);
        init(4, AFTER_VOICING);
        init(5, AFTER_ONSET);
        return out;
    }();
    return rules;
}

UnicodeString substituted(const RegexPattern& pattern, const UnicodeString& src,
                          const UnicodeString& replacement) {
    auto re = matcher(pattern, src);
    UErrorCode status = U_ZERO_ERROR;
    UnicodeString out = re->replaceAll(replacement, status);
    check_icu(status);
    return out;
}

template <typename Fn>
UnicodeString each_match(const RegexPattern& pattern, const UnicodeString& src, Fn fn) {
    auto re = matcher(pattern, src);
    UnicodeString result;
    UErrorCode status = U_ZERO_ERROR;
    int32_t end = 0;
    while (re->find(status)) {
        const auto start = re->start(status);
        result.append(src, end, start - end);
        result.append(fn(*re, status));
        end = re->end(status);
    }
    check_icu(status);
    return result.append(src, end, src.length() - end);
}

void apply_stage(UnicodeString& value, size_t stage) {
    for (const auto& rule : stages()[stage]) {
        value = substituted(*rule.pattern, value, rule.replacement);
    }
}

bool onset(string_view value) {
    return std::ranges::find(PERMANENT_ONSETS, value) != std::end(PERMANENT_ONSETS);
}

const RegexPattern& word_pattern() {
    static const auto value = compile(
        "[А-ЩЬЮЯЄІЇҐа-щьюяєіїґ][А-ЩЬЮЯЄІЇҐа-щьюяєіїґ'’ʼ\u0301\u0300-]*"
        "(?:`[А-ЩЬЮЯЄІЇҐа-щьюяєіїґ][А-ЩЬЮЯЄІЇҐа-щьюяєіїґ'’ʼ\u0301\u0300-]*)*");
    return *value;
}

UnicodeString phonemize_word(const UnicodeString& word) {
    static const auto stress = compile("([aɛiɪuɔ])([ˈˌ])");
    static const auto cluster = compile(ONSET);
    UnicodeString value(u"#");
    value.append(word).append(u'#');
    apply_stage(value, 0);
    // Remap all Ukrainian apostrophe variants to '%' for parity with Reader UkrainianIpa.kt (#228 / Server #37)
    value.findAndReplace(UnicodeString(u"'"), UnicodeString(u"%"));
    value.findAndReplace(UnicodeString(u"’"), UnicodeString(u"%"));
    value.findAndReplace(UnicodeString(u"ʼ"), UnicodeString(u"%"));
    value.findAndReplace(UnicodeString(u"`"), UnicodeString(u"%"));
    apply_stage(value, 1);
    value = substituted(*stress, value, UnicodeString(u"$2$1"));
    for (size_t stage : {2, 3, 4}) {
        apply_stage(value, stage);
    }
    value = each_match(*cluster, value, [](RegexMatcher& m, UErrorCode& status) {
        const auto a = m.group(1, status), aj = m.group(2, status);
        const auto b = m.group(3, status), bj = m.group(4, status);
        const auto stress = m.group(5, status), c = m.group(6, status);
        if (onset(to_utf8(a + b + c))) {
            return stress + a + aj + b + bj + c;
        }
        if (onset(to_utf8(b + c)) || c == u"j") {
            return a + aj + stress + b + bj + c;
        }
        return a + aj + b + bj + stress + c;
    });
    apply_stage(value, 5);
    return value.findAndReplace(UnicodeString(u"#"), UnicodeString());
}

bool whitespace(UChar32 cp) {
    // Python str.isspace adds these controls to Unicode White_Space. HTTP
    // body validation already rejects the controls, but keep parity here.
    return u_isUWhiteSpace(cp) || (cp >= 0x1c && cp <= 0x1f);
}

bool end_sentence(UChar32 cp) {
    return cp == U'.' || cp == U'!' || cp == U'?' || cp == U'…';
}

[[noreturn]] void invalid_dictionary() {
    throw std::runtime_error("invalid native Ukrainian stress dictionary");
}

std::uint32_t parse_position(string_view value) {
    std::uint32_t k = 0;
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), k);
    if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() || k == 0) {
        invalid_dictionary();
    }
    return k;
}

std::vector<std::uint32_t> parse_positions(string_view values) {
    std::vector<std::uint32_t> found;
    for (;;) {
        const size_t comma = values.find(',');
        auto position = parse_position(values.substr(0, comma));
        if (!found.empty() && position <= found.back()) {
            invalid_dictionary();
        }
        found.push_back(position);
        if (comma == string_view::npos) {
            return found;
        }
        values.remove_prefix(comma + 1);
    }
}

void validate_stress_positions(string_view word, string_view values) {
    if (values == "-") {
        return;
    }
    const auto length = static_cast<int32_t>(word.size());
    int32_t idx = 0;
    std::uint32_t char_pos = 0;
    for (const auto p : parse_positions(values)) {
        UChar32 cp = -1;
        while (char_pos < p && idx < length) {
            U8_NEXT(reinterpret_cast<const std::uint8_t*>(word.data()), idx, length, cp);
            if (cp < 0) {
                invalid_dictionary();
            }
            ++char_pos;
        }
        if (char_pos != p || uk_vowels.find(cp) == std::u32string_view::npos) {
            invalid_dictionary();
        }
    }
}

}  // namespace

bool has_literal_digits(string_view text) {
    const auto source = from_utf8(text);
    for (int32_t i = 0; i < source.length();) {
        const auto cp = source.char32At(i);
        if (u_charDigitValue(cp) >= 0) return true;
        i += U16_LENGTH(cp);
    }
    return false;
}

std::string spell_literal_digits(string_view text) {
    static constexpr const char16_t* names[] = {
        u"нуль", u"оди́н", u"два", u"три", u"чоти́ри",
        u"п’ять", u"шість", u"сім", u"ві́сім", u"де́в’ять"
    };
    const auto source = from_utf8(text);
    UnicodeString result;
    bool after_digit = false;
    for (int32_t i = 0; i < source.length();) {
        const auto cp = source.char32At(i);
        i += U16_LENGTH(cp);
        const auto digit = u_charDigitValue(cp);
        if (digit >= 0) {
            if (!result.isEmpty() && (after_digit || u_isalpha(result.char32At(result.moveIndex32(result.length(), -1)))))
                result.append(u' ');
            result.append(names[digit]);
        } else {
            if (after_digit && u_isalpha(cp)) result.append(u' ');
            result.append(cp);
        }
        after_digit = digit >= 0;
    }
    return to_utf8(result);
}

static bool is_word_core_cp(UChar32 cp) {
    return u_isalpha(cp) || cp == acute || cp == 0x0300 || cp == U'\'' || cp == 0x2019 || cp == 0x02BC || cp == U'`';
}

static UnicodeString phonemize_token_preserving_punct(const UnicodeString& token) {
    if (token.isEmpty()) return {};
    int32_t start = 0;
    while (start < token.length()) {
        const auto cp = token.char32At(start);
        if (is_word_core_cp(cp)) break;
        start += U16_LENGTH(cp);
    }
    int32_t end = token.length();
    while (end > start) {
        const auto prev = token.moveIndex32(end, -1);
        const auto cp = token.char32At(prev);
        if (is_word_core_cp(cp)) break;
        end = prev;
    }
    if (start >= end) {
        UnicodeString out(token);
        return out.findAndReplace(UnicodeString(u"#"), UnicodeString());
    }
    UnicodeString out;
    if (start > 0) out.append(token, 0, start);
    out.append(phonemize_word(token.tempSubStringBetween(start, end)));
    if (end < token.length()) out.append(token, end, token.length() - end);
    return out.findAndReplace(UnicodeString(u"#"), UnicodeString());
}

std::string ipa(string_view text) {
    auto unicode = from_utf8(text);
    for (const auto& [from, to] : {std::pair{u"ѐ", u"ѐ"}, {u"Ѐ", u"Ѐ"}, {u"ѝ", u"ѝ"},
                                   {u"Ѝ", u"Ѝ"}}) {
        unicode.findAndReplace(UnicodeString(from), UnicodeString(to));
    }
    unicode.toLower(icu::Locale::getRoot());
    const auto separator = [](UChar32 cp) { return cp == U'-' || whitespace(cp); };
    UnicodeString result;
    int32_t start = 0;
    for (int32_t idx = 0; idx < unicode.length();) {
        const auto cp = unicode.char32At(idx);
        if (!separator(cp)) {
            idx += U16_LENGTH(cp);
            continue;
        }
        result.append(phonemize_token_preserving_punct(unicode.tempSubStringBetween(start, idx))).append(u' ');
        do {
            idx += U16_LENGTH(unicode.char32At(idx));
        } while (idx < unicode.length() && separator(unicode.char32At(idx)));
        start = idx;
    }
    return to_utf8(result.append(phonemize_token_preserving_punct(unicode.tempSubString(start))));
}

bool contains_ukrainian(string_view text) {
    const auto unicode = from_utf8(text);
    auto re = matcher(word_pattern(), unicode);
    UErrorCode status = U_ZERO_ERROR;
    const auto found = re->find(status);
    check_icu(status);
    return found;
}

namespace {
bool is_combining_stress(UChar32 cp) { return cp == acute || cp == 0x0300; }

std::size_t soft_len(const UnicodeString& s) {
    std::size_t n = 0;
    for (int32_t i = 0; i < s.length();) {
        const auto cp = s.char32At(i);
        if (!is_combining_stress(cp)) ++n;
        i += U16_LENGTH(cp);
    }
    return n;
}

bool is_uk_abbrev(const UnicodeString& lower_no_dot) {
    static constexpr std::array<string_view, 26> abbrevs = {
        "р", "рр", "ст", "м", "с", "смт", "обл", "вул", "просп", "пл",
        "проф", "доц", "акад", "ім", "тис", "млн", "млрд", "див", "пор",
        "т", "д", "п", "н", "е", "др", "рис"
    };
    if (lower_no_dot.countChar32() == 1) return true;
    const auto utf8 = to_utf8(lower_no_dot);
    return std::ranges::find(abbrevs, utf8) != abbrevs.end();
}

bool is_dangling_connector(const UnicodeString& word) {
    UnicodeString stripped;
    for (int32_t i = 0; i < word.length();) {
        const auto cp = word.char32At(i);
        if (u_isalpha(cp)) stripped.append(cp);
        i += U16_LENGTH(cp);
    }
    stripped.toLower(icu::Locale::getRoot());
    static constexpr std::array<string_view, 30> connectors = {
        "в", "у", "на", "до", "від", "під", "над", "при", "про", "без",
        "для", "через", "після", "і", "й", "та", "а", "але", "що", "як",
        "бо", "чи", "не", "ні", "з", "із", "зі", "за", "по", "об"
    };
    const auto utf8 = to_utf8(stripped);
    return std::ranges::find(connectors, utf8) != connectors.end();
}

bool is_clause_end(const UnicodeString& word) {
    if (word.isEmpty()) return false;
    int32_t t = word.length();
    while (t > 0) {
        const auto p = word.moveIndex32(t, -1);
        const auto cp = word.char32At(p);
        if (cp != U'»' && cp != U'”' && cp != U')' && cp != U']' && cp != U'"') break;
        t = p;
    }
    if (t <= 0) return false;
    const auto last = word.char32At(word.moveIndex32(t, -1));
    return last == U',' || last == U';' || last == U':';
}

bool is_dash_token(const UnicodeString& word) {
    return word == UnicodeString(u"—") || word == UnicodeString(u"–") || word == UnicodeString(u"-");
}

UnicodeString join_words(const std::vector<UnicodeString>& ws, size_t a, size_t b) {
    UnicodeString out;
    for (size_t i = a; i < b; ++i) {
        if (i > a) out.append(u' ');
        out.append(ws[i]);
    }
    return out;
}

struct RangedWord {
    UnicodeString text;
    std::size_t utf16_start{0};
    std::size_t utf16_end{0};
};

std::vector<RangedWord> split_overlong_token(const RangedWord& tok, std::size_t limit) {
    std::vector<RangedWord> out;
    int32_t i = 0;
    while (i < tok.text.length()) {
        int32_t start = i;
        std::size_t count = 0;
        while (i < tok.text.length()) {
            const auto cp = tok.text.char32At(i);
            const bool mark = is_combining_stress(cp);
            if (!mark && count >= limit) break;
            if (!mark) ++count;
            i += U16_LENGTH(cp);
        }
        if (i == start) i += U16_LENGTH(tok.text.char32At(i));
        out.push_back({tok.text.tempSubStringBetween(start, i),
                       tok.utf16_start + static_cast<std::size_t>(start),
                       tok.utf16_start + static_cast<std::size_t>(i)});
    }
    return out;
}

UnicodeString join_ranged_words(const std::vector<RangedWord>& ws, size_t a, size_t b) {
    UnicodeString out;
    for (size_t i = a; i < b; ++i) {
        if (i > a) out.append(u' ');
        out.append(ws[i].text);
    }
    return out;
}

void emit_sentence_words(const std::vector<RangedWord>& words, std::size_t limit,
                         SpanBreak initial_break, std::vector<SpeechSpan>& out) {
    if (words.empty()) return;
    std::vector<RangedWord> flat;
    for (const auto& w : words) {
        if (soft_len(w.text) > limit) {
            for (auto& part : split_overlong_token(w, limit)) flat.push_back(std::move(part));
        } else {
            flat.push_back(w);
        }
    }
    std::vector<std::size_t> lens(flat.size());
    for (size_t i = 0; i < flat.size(); ++i) lens[i] = soft_len(flat[i].text);
    auto range_len = [&](size_t a, size_t b) -> std::size_t {
        std::size_t total = 0;
        for (size_t i = a; i < b; ++i) total += (i > a ? 1 : 0) + lens[i];
        return total;
    };

    size_t pos = 0;
    SpanBreak next_brk = initial_break;
    while (pos < flat.size()) {
        if (range_len(pos, flat.size()) <= limit) {
            out.push_back({to_utf8(join_ranged_words(flat, pos, flat.size())),
                           out.empty() ? SpanBreak::None : next_brk,
                           flat[pos].utf16_start, flat.back().utf16_end});
            break;
        }
        size_t end = pos;
        std::size_t cur = 0;
        size_t best_clause = 0;
        while (end < flat.size()) {
            const std::size_t add = (end > pos ? 1 : 0) + lens[end];
            if (cur + add > limit && end > pos) break;
            cur += add;
            ++end;
            if (end < flat.size() && (is_clause_end(flat[end - 1].text) || is_dash_token(flat[end - 1].text))) {
                if (cur >= limit / 3) best_clause = end;
            }
        }
        size_t split = end;
        SpanBreak split_kind = SpanBreak::Forced;
        if (best_clause > pos) {
            split = best_clause;
            split_kind = SpanBreak::Clause;
        } else {
            // Avoid stranding a dangling preposition/conjunction at the end of a forced split.
            while (split > pos + 1 && is_dangling_connector(flat[split - 1].text)) {
                --split;
            }
            // If remaining tail is tiny (< 24 soft points) and fits within modest slack (limit + 12 when limit >= 100), keep intact.
            const auto rem = range_len(split, flat.size());
            if (rem < 24 && limit >= 100 && range_len(pos, flat.size()) <= limit + 12) {
                out.push_back({to_utf8(join_ranged_words(flat, pos, flat.size())),
                               out.empty() ? SpanBreak::None : next_brk,
                               flat[pos].utf16_start, flat.back().utf16_end});
                break;
            }
        }
        out.push_back({to_utf8(join_ranged_words(flat, pos, split)),
                       out.empty() ? SpanBreak::None : next_brk,
                       flat[pos].utf16_start, flat[split - 1].utf16_end});
        pos = split;
        next_brk = split_kind;
    }
}
}  // namespace

std::vector<SpeechSpan> plan_speech_spans(string_view text, std::size_t limit, bool prepared) {
    auto unicode = from_utf8(text);
    // Track original UTF-16 positions when normalizing CRLF -> LF so utf16_start/end stay exact.
    std::vector<std::size_t> orig_u16;
    orig_u16.reserve(static_cast<std::size_t>(unicode.length()) + 1);
    UnicodeString normalized;
    for (int32_t i = 0; i < unicode.length(); ++i) {
        if (unicode.charAt(i) == u'\r') {
            if (i + 1 < unicode.length() && unicode.charAt(i + 1) == u'\n') {
                orig_u16.push_back(static_cast<std::size_t>(i));
                normalized.append(u'\n');
                ++i;
            } else {
                orig_u16.push_back(static_cast<std::size_t>(i));
                normalized.append(u'\n');
            }
        } else {
            orig_u16.push_back(static_cast<std::size_t>(i));
            normalized.append(unicode.charAt(i));
        }
    }
    orig_u16.push_back(static_cast<std::size_t>(unicode.length()));
    unicode = std::move(normalized);
    std::vector<SpeechSpan> spans;
    if (!prepared) {
        UnicodeString line;
        size_t line_points = 0;
        std::size_t line_u16_start = 0;
        std::size_t line_u16_end = 0;
        const auto flush = [&]() {
            if (line_points != 0) {
                spans.push_back({to_utf8(line), spans.empty() ? SpanBreak::None : SpanBreak::Sentence,
                                 line_u16_start, line_u16_end});
                line.remove();
                line_points = 0;
            }
        };
        for (int32_t idx = 0; idx < unicode.length();) {
            decltype(idx) word_end = idx;
            while (word_end < unicode.length() && !whitespace(unicode.char32At(word_end))) {
                word_end += U16_LENGTH(unicode.char32At(word_end));
            }
            UChar32 last = 0;
            while (idx < word_end) {
                auto piece_start = idx;
                size_t piece_points = 0;
                while (idx < word_end && piece_points < limit) {
                    last = unicode.char32At(idx);
                    idx += U16_LENGTH(last);
                    ++piece_points;
                }
                if (line_points + (line_points != 0) + piece_points > limit) flush();
                if (line_points == 0) line_u16_start = orig_u16[static_cast<std::size_t>(piece_start)];
                else { line.append(u' '); ++line_points; }
                line.append(unicode, piece_start, idx - piece_start);
                line_u16_end = orig_u16[static_cast<std::size_t>(idx)];
                line_points += piece_points;
            }
            if (end_sentence(last)) flush();
            for (; idx < unicode.length() && whitespace(unicode.char32At(idx));) {
                if (unicode.charAt(idx) == u'\n' && idx + 1 < unicode.length() && unicode.charAt(idx + 1) == u'\n') flush();
                idx += U16_LENGTH(unicode.char32At(idx));
            }
        }
        flush();
        return spans;
    }

    std::vector<RangedWord> sent_words;
    const auto flush_sentence = [&]() {
        if (!sent_words.empty()) {
            emit_sentence_words(sent_words, limit, spans.empty() ? SpanBreak::None : SpanBreak::Sentence, spans);
            sent_words.clear();
        }
    };
    for (int32_t idx = 0; idx < unicode.length();) {
        while (idx < unicode.length() && whitespace(unicode.char32At(idx))) {
            if (unicode.charAt(idx) == u'\n' && idx + 1 < unicode.length() && unicode.charAt(idx + 1) == u'\n') {
                flush_sentence();
            }
            idx += U16_LENGTH(unicode.char32At(idx));
        }
        if (idx >= unicode.length()) break;
        const auto word_start = idx;
        while (idx < unicode.length() && !whitespace(unicode.char32At(idx))) {
            idx += U16_LENGTH(unicode.char32At(idx));
        }
        const auto word = unicode.tempSubStringBetween(word_start, idx);
        sent_words.push_back({word, orig_u16[static_cast<std::size_t>(word_start)],
                              orig_u16[static_cast<std::size_t>(idx)]});

        auto terminal = idx;
        while (terminal > word_start) {
            const auto prev = unicode.moveIndex32(terminal, -1);
            const auto ch = unicode.char32At(prev);
            if (ch != U'»' && ch != U'”' && ch != U')' && ch != U']' && ch != U'"') break;
            terminal = prev;
        }
        UChar32 last = terminal > word_start ? unicode.char32At(unicode.moveIndex32(terminal, -1)) : 0;
        if (last == U'.' && terminal > word_start) {
            auto token = unicode.tempSubStringBetween(word_start, unicode.moveIndex32(terminal, -1));
            token.toLower(icu::Locale::getRoot());
            if (is_uk_abbrev(token)) last = 0;
        }
        if (end_sentence(last)) flush_sentence();
    }
    flush_sentence();
    return spans;
}

std::vector<std::pair<std::string, bool>> speech_spans(string_view text, std::size_t limit, bool prepared) {
    auto planned = plan_speech_spans(text, limit, prepared);
    std::vector<std::pair<std::string, bool>> out;
    out.reserve(planned.size());
    for (auto& s : planned) out.emplace_back(std::move(s.text), s.break_before != SpanBreak::None);
    return out;
}

std::vector<std::int64_t> encode_with_boundaries(
    string_view phonemes, const std::unordered_map<char32_t, std::int64_t>& ids) {
    const auto unicode = from_utf8(phonemes);
    std::vector<std::int64_t> out{0};
    for (int32_t idx = 0; idx < unicode.length();) {
        const auto cp = unicode.char32At(idx);
        if (const auto it = ids.find(cp); it != ids.end()) {
            out.push_back(it->second);
        }
        idx += U16_LENGTH(cp);
    }
    out.push_back(0);
    return out;
}

StressDictionary::StressDictionary(const std::filesystem::path& file) {
    std::ifstream input(file, std::ios::binary | std::ios::ate);
    const auto size = input.tellg();
    if (!input || size <= 0 || static_cast<std::uintmax_t>(size) > max_dictionary) {
        invalid_dictionary();
    }
    input.seekg(0);
    data_.resize(static_cast<std::size_t>(size));
    if (!input.read(data_.data(), size) || data_.back() != '\n') {
        invalid_dictionary();
    }
    string_view previous;
    for (size_t offset = 0; offset < data_.size();) {
        const size_t end = data_.find('\n', offset);
        if (end == string_view::npos || end - offset > 1024) {
            invalid_dictionary();
        }
        const auto [word, positions] = entry(static_cast<std::uint32_t>(offset));
        if (word.empty() || word <= previous) {
            invalid_dictionary();
        }
        validate_stress_positions(word, positions);
        offsets_.push_back(static_cast<std::uint32_t>(offset));
        previous = word;
        offset = end + 1;
    }
}

std::pair<string_view, string_view> StressDictionary::entry(std::uint32_t offset) const {
    const auto remaining = string_view(data_).substr(offset);
    const auto line = remaining.substr(0, remaining.find('\n'));
    const auto tab = line.find('\t');
    if (tab == string_view::npos) {
        invalid_dictionary();
    }
    return {line.substr(0, tab), line.substr(tab + 1)};
}

string_view StressDictionary::positions(string_view key) const {
    const auto it = std::lower_bound(offsets_.begin(), offsets_.end(), key,
                                     [this](std::uint32_t offset, string_view other) {
                                         return entry(offset).first < other;
                                     });
    if (it != offsets_.end()) {
        auto [word, result] = entry(*it);
        if (word == key) {
            return result;
        }
    }
    return {};
}

std::string StressDictionary::apply(string_view text) const {
    UErrorCode status = U_ZERO_ERROR;
    const auto* nfc = icu::Normalizer2::getNFCInstance(status);
    check_icu(status);
    const auto normalized = nfc->normalize(from_utf8(text), status);
    check_icu(status);

    return to_utf8(each_match(word_pattern(), normalized, [this](RegexMatcher& m, UErrorCode& s) {
        auto word = m.group(s);
        if (word.indexOf(acute) >= 0 || word.indexOf(grave) >= 0) {
            return word;
        }
        auto lookup_with_apostrophes = [this](const UnicodeString& candidate) -> string_view {
            auto found = positions(to_utf8(candidate));
            if (!found.empty()) {
                return found;
            }
            UnicodeString ascii_apos = candidate;
            ascii_apos.findAndReplace(UnicodeString(u"’"), UnicodeString(u"'"));
            ascii_apos.findAndReplace(UnicodeString(u"ʼ"), UnicodeString(u"'"));
            ascii_apos.findAndReplace(UnicodeString(u"`"), UnicodeString(u"'"));
            if (ascii_apos != candidate) {
                found = positions(to_utf8(ascii_apos));
                if (!found.empty()) {
                    return found;
                }
            }
            UnicodeString typo_apos = ascii_apos;
            typo_apos.findAndReplace(UnicodeString(u"'"), UnicodeString(u"’"));
            if (typo_apos != candidate) {
                found = positions(to_utf8(typo_apos));
                if (!found.empty()) {
                    return found;
                }
            }
            return {};
        };
        auto accents = lookup_with_apostrophes(word);
        if (accents.empty()) {
            auto lowercase = UnicodeString(word).toLower(icu::Locale::getRoot());
            accents = lookup_with_apostrophes(lowercase);
        }
        if (accents.empty() || accents == "-") {
            return word;
        }
        const auto marks = parse_positions(accents);
        auto next = marks.begin();
        UnicodeString accented;
        std::uint32_t char_pos = 0;
        for (int32_t idx = 0; idx < word.length();) {
            const auto cp = word.char32At(idx);
            accented.append(cp);
            ++char_pos;
            if (next != marks.end() && *next == char_pos) {
                accented.append(acute);
                ++next;
            }
            idx += U16_LENGTH(cp);
        }
        return accented;
    }));
}

}  // namespace holos::frontend
