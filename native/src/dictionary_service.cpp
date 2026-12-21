#include "holos/dictionary_service.hpp"
#include "holos/runtime.hpp"

#include "json.hpp"

#include <openssl/sha.h>
#include <unicode/locid.h>
#include <unicode/normalizer2.h>
#include <unicode/uchar.h>
#include <unicode/unistr.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <functional>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace holos {

namespace {

constexpr char32_t kCombiningAcute = 0x0301;

std::string sha256_hex_prefix(std::string_view bytes, std::size_t hex_len = 16) {
    unsigned char hash[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size(), hash);
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(SHA256_DIGEST_LENGTH * 2);
    for (unsigned char b : hash) {
        out.push_back(kHex[(b >> 4) & 0x0f]);
        out.push_back(kHex[b & 0x0f]);
    }
    if (hex_len < out.size()) out.resize(hex_len);
    return out;
}

std::string trim_ascii(std::string_view sv) {
    std::size_t b = 0;
    while (b < sv.size() && std::isspace(static_cast<unsigned char>(sv[b]))) ++b;
    std::size_t e = sv.size();
    while (e > b && std::isspace(static_cast<unsigned char>(sv[e - 1]))) --e;
    return std::string(sv.substr(b, e - b));
}

std::string to_lower_ascii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (unsigned char c : sv) out.push_back(static_cast<char>(std::tolower(c)));
    return out;
}

bool is_apostrophe_variant(UChar32 cp) {
    return cp == 0x2019 || cp == 0x02BC || cp == 0x0060 ||
           cp == 0x02B9 || cp == 0x02BD || cp == 0x2018 || cp == 0x201B;
}

bool is_cyrillic(UChar32 cp) {
    return cp >= 0x0400 && cp <= 0x04FF;
}

bool is_latin(UChar32 cp) {
    return (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z');
}

std::string unicode_to_utf8(const icu::UnicodeString& us) {
    std::string out;
    us.toUTF8String(out);
    return out;
}

icu::UnicodeString utf8_to_unicode(std::string_view sv) {
    return icu::UnicodeString::fromUTF8(icu::StringPiece(sv.data(), static_cast<int32_t>(sv.size())));
}

icu::UnicodeString compose_nfc(const icu::UnicodeString& input) {
    UErrorCode err = U_ZERO_ERROR;
    const icu::Normalizer2* nfc = icu::Normalizer2::getNFCInstance(err);
    if (U_FAILURE(err) || !nfc) return input;
    icu::UnicodeString out = nfc->normalize(input, err);
    return U_SUCCESS(err) ? out : input;
}

bool has_combining_acute(std::string_view s) {
    const icu::UnicodeString us = compose_nfc(utf8_to_unicode(s));
    for (int32_t i = 0; i < us.length();) {
        const UChar32 cp = us.char32At(i);
        if (cp == static_cast<UChar32>(kCombiningAcute)) return true;
        i += U16_LENGTH(cp);
    }
    return false;
}

std::string lowercase_preserving_stress(std::string_view raw) {
    // S99/S120: Compose canonical Unicode and strip surrounding punctuation while preserving combining acute stress (U+0301).
    std::string norm_apos = DictionaryService::normalize_apostrophes(trim_ascii(raw));
    icu::UnicodeString us = compose_nfc(utf8_to_unicode(norm_apos));
    us.toLower(icu::Locale::getRoot());
    us = compose_nfc(us);
    int32_t start = 0;
    while (start < us.length()) {
        const UChar32 cp = us.char32At(start);
        if (u_isalpha(cp) || cp == static_cast<UChar32>(kCombiningAcute)) break;
        start += U16_LENGTH(cp);
    }
    int32_t end = us.length();
    while (end > start) {
        const UChar32 cp = us.char32At(end - 1);
        const int32_t cp_len = U16_LENGTH(cp);
        const auto type = u_charType(cp);
        if (u_isalnum(cp) || type == U_NON_SPACING_MARK || type == U_COMBINING_SPACING_MARK) break;
        end -= cp_len;
    }
    icu::UnicodeString trimmed;
    us.extractBetween(start, end, trimmed);
    return unicode_to_utf8(trimmed);
}

bool ends_with_u32(const std::u32string& word, const std::u32string& suffix) {
    if (word.size() < suffix.size()) return false;
    return std::equal(suffix.rbegin(), suffix.rend(), word.rbegin());
}

std::u32string utf8_to_u32(std::string_view sv) {
    const icu::UnicodeString us = utf8_to_unicode(sv);
    std::u32string out;
    for (int32_t i = 0; i < us.length();) {
        const UChar32 cp = us.char32At(i);
        out.push_back(static_cast<char32_t>(cp));
        i += U16_LENGTH(cp);
    }
    return out;
}

std::string u32_to_utf8(const std::u32string& u32) {
    icu::UnicodeString us;
    for (char32_t cp : u32) {
        us.append(static_cast<UChar32>(cp));
    }
    return unicode_to_utf8(us);
}

struct Candidate {
    std::string lemma;
    int priority = 0;
};

void add_ukrainian_verb_infinitives(
    const std::u32string& word,
    const std::function<void(const std::string&, int)>& add) {
    static const std::vector<std::pair<std::string, std::vector<std::string>>> verb_rules = {
        {"увати", {"увати"}},
        {"ювати", {"ювати"}},
        {"ають", {"ати"}},
        {"яють", {"яти"}},
        {"ують", {"увати"}},
        {"юють", {"ювати"}},
        {"аємо", {"ати"}},
        {"яємо", {"яти"}},
        {"аєте", {"ати"}},
        {"яєте", {"яти"}},
        {"имо", {"ити"}},
        {"ите", {"ити"}},
        {"ать", {"ати", "ити"}},
        {"ять", {"яти", "ити"}},
        {"аєш", {"ати"}},
        {"яєш", {"яти"}},
        {"ає", {"ати"}},
        {"яє", {"яти"}},
        {"аю", {"ати"}},
        {"яю", {"яти"}},
        {"иш", {"ити"}},
        {"ить", {"ити"}},
        {"ала", {"ати"}},
        {"али", {"ати"}},
        {"ало", {"ати"}},
        {"ав", {"ати"}},
        {"яла", {"яти"}},
        {"яли", {"яти"}},
        {"яло", {"яти"}},
        {"яв", {"яти"}},
        {"ила", {"ити"}},
        {"или", {"ити"}},
        {"ило", {"ити"}},
        {"ив", {"ити"}},
        {"ула", {"ути"}},
        {"ули", {"ути"}},
        {"ув", {"ути"}},
        {"ла", {"ти"}},
        {"ли", {"ти"}},
        {"ло", {"ти"}},
    };
    for (const auto& [suf_u8, reps] : verb_rules) {
        const auto suf = utf8_to_u32(suf_u8);
        if (ends_with_u32(word, suf) && word.size() > suf.size() + 1) {
            const auto stem = word.substr(0, word.size() - suf.size());
            for (std::size_t idx = 0; idx < reps.size(); ++idx) {
                add(u32_to_utf8(stem) + reps[idx], 15 + static_cast<int>(idx));
            }
        }
    }
}

std::vector<std::string> candidate_lemmas(std::string_view raw_surface,
                                          std::string_view resolved_source_lang) {
    const std::string norm = DictionaryService::normalize_for_lookup(raw_surface);
    if (norm.empty()) return {};

    std::unordered_map<std::string, int> best_prio;
    std::vector<std::string> insertion_order;
    auto add = [&](const std::string& lemma, int prio) {
        const auto u32 = utf8_to_u32(lemma);
        if (u32.size() < 2) return;
        auto it = best_prio.find(lemma);
        if (it == best_prio.end()) {
            best_prio.emplace(lemma, prio);
            insertion_order.push_back(lemma);
        } else if (prio < it->second) {
            it->second = prio;
        }
    };

    // S165: Include the non-empty exact normalized key (including 1-code-point words
    // such as "я", "і", "i", "a") before applying the stem length floor to derived forms.
    best_prio.emplace(norm, 0);
    insertion_order.push_back(norm);

    if (norm.find(' ') == std::string::npos) {
        // S169: Use the resolved source language for morphology instead of re-detecting
        // from script so non-English Latin-script languages (e.g. es) do not apply English rules.
        const std::string lang = resolved_source_lang.empty()
            ? DictionaryService::detect_language(norm)
            : to_lower_ascii(resolved_source_lang);
        const std::u32string w32 = utf8_to_u32(norm);

        if (lang == "uk") {
            static const std::unordered_map<std::string, std::string> stem_alternations = {
                {"стола", "стіл"}, {"столу", "стіл"}, {"столом", "стіл"}, {"столі", "стіл"}, {"столи", "стіл"}, {"столів", "стіл"},
                {"ночі", "ніч"}, {"ніччю", "ніч"}, {"ночей", "ніч"}, {"ночам", "ніч"}, {"ночами", "ніч"},
                {"коня", "кінь"}, {"коню", "кінь"}, {"конем", "кінь"}, {"коні", "кінь"}, {"коней", "кінь"},
                {"слова", "слово"}, {"словом", "слово"}, {"слів", "слово"}, {"словах", "слово"}, {"словами", "слово"},
                {"вікна", "вікно"}, {"вікон", "вікно"}, {"вікном", "вікно"}, {"вікні", "вікно"},
                {"книжок", "книжка"}, {"книжці", "книжка"}, {"книжками", "книжка"}, {"книжках", "книжка"},
                {"книги", "книга"}, {"книзі", "книга"}, {"книгою", "книга"}, {"книг", "книга"},
                {"матері", "мати"}, {"матір", "мати"}, {"матір'ю", "мати"}, {"матерів", "мати"},
                {"імені", "ім'я"}, {"іменем", "ім'я"}, {"імена", "ім'я"}, {"імен", "ім'я"},
                {"сім'ї", "сім'я"}, {"сім'єю", "сім'я"}, {"сім'ю", "сім'я"}, {"сімей", "сім'я"},
                {"м'яча", "м'яч"}, {"м'ячем", "м'яч"}, {"м'ячі", "м'яч"}, {"м'ячів", "м'яч"},
                {"тіні", "тінь"}, {"тінню", "тінь"}, {"тіней", "тінь"}, {"тіням", "тінь"}, {"тінями", "тінь"},
                {"дорозі", "дорога"}, {"дорогою", "дорога"}, {"доріг", "дорога"},
                {"замки", "замок"}, {"замку", "замок"}, {"замком", "замок"}, {"замків", "замок"}, {"замках", "замок"},
                {"літопису", "літопис"}, {"літописом", "літопис"}, {"літописі", "літопис"}, {"літописи", "літопис"},
                {"подорожі", "подорож"}, {"подорожжю", "подорож"}, {"подорожей", "подорож"},
                {"людини", "людина"}, {"людині", "людина"}, {"людиною", "людина"}, {"людей", "людина"}, {"люди", "людина"},
            };
            if (auto it = stem_alternations.find(norm); it != stem_alternations.end()) {
                add(it->second, 1);
            }

            // Reflexive verbs (-ся / -сь)
            static const std::u32string suf_sya = utf8_to_u32("ся");
            static const std::u32string suf_s = utf8_to_u32("сь");
            if (w32.size() > 4 && (ends_with_u32(w32, suf_sya) || ends_with_u32(w32, suf_s))) {
                const auto base = w32.substr(0, w32.size() - 2);
                add(u32_to_utf8(base), 5);
                add_ukrainian_verb_infinitives(base, [&](const std::string& cand, int prio) {
                    add(cand + "ся", prio);
                    add(cand, prio + 1);
                });
            }

            // Noun declensions
            static const std::vector<std::pair<std::string, std::vector<std::string>>> noun_rules = {
                {"ами", {"а", "", "о"}},
                {"ями", {"я", "ь", "е"}},
                {"ові", {"", "о"}},
                {"еві", {"", "ь", "е"}},
                {"єві", {"й", "є"}},
                {"ою", {"а"}},
                {"ею", {"я"}},
                {"єю", {"я"}},
                {"ам", {"а", "", "о"}},
                {"ям", {"я", "ь", "е"}},
                {"ах", {"а", "", "о"}},
                {"ях", {"я", "ь", "е"}},
                {"ом", {"", "о"}},
                {"ем", {"", "ь", "е"}},
                {"єм", {"й", "є"}},
                {"ів", {"", "ь", "о", "а"}},
                {"їв", {"й", "я"}},
                {"ей", {"ь", "я", ""}},
                {"ов", {"", "о"}},
                {"и", {"а", "", "ити"}},
                {"і", {"а", "я", "", "ь", "о", "е"}},
                {"ї", {"я", "й", "є"}},
                {"у", {"а", "", "о"}},
                {"ю", {"я", "", "ь", "й"}},
                {"а", {"", "о"}},
                {"я", {"ь", "е", ""}},
                {"е", {"", "а"}},
            };
            for (const auto& [suf_u8, reps] : noun_rules) {
                const auto suf = utf8_to_u32(suf_u8);
                if (ends_with_u32(w32, suf) && w32.size() >= suf.size() + 2) {
                    const auto stem = w32.substr(0, w32.size() - suf.size());
                    const std::string stem_u8 = u32_to_utf8(stem);
                    for (std::size_t idx = 0; idx < reps.size(); ++idx) {
                        const std::string cand = stem_u8 + reps[idx];
                        if (cand != norm) add(cand, 10 + static_cast<int>(idx));
                        if (suf_u8 == "і" && reps[idx] == "а" && !stem.empty()) {
                            char32_t last = stem.back();
                            char32_t alt = 0;
                            if (last == U'ц') alt = U'к';
                            else if (last == U'з') alt = U'г';
                            else if (last == U'с') alt = U'х';
                            if (alt != 0) {
                                auto alt_stem = stem;
                                alt_stem.back() = alt;
                                add(u32_to_utf8(alt_stem) + "а", 8);
                            }
                        }
                    }
                }
            }

            // Adjective declensions
            static const std::vector<std::string> adj_suffixes = {
                "ими", "іми", "ого", "ому", "ій", "ої", "им", "ім",
                "их", "іх", "ою", "ею", "а", "я", "е", "є", "у", "ю", "і"
            };
            for (const auto& suf_u8 : adj_suffixes) {
                const auto suf = utf8_to_u32(suf_u8);
                if (ends_with_u32(w32, suf) && w32.size() >= suf.size() + 3) {
                    const std::string stem_u8 = u32_to_utf8(w32.substr(0, w32.size() - suf.size()));
                    add(stem_u8 + "ий", 20);
                    add(stem_u8 + "ій", 21);
                }
            }

            add_ukrainian_verb_infinitives(w32, add);
        } else if (lang == "en") {
            // Basic English morphology
            if (norm.size() > 4 && norm.ends_with("ies")) add(norm.substr(0, norm.size() - 3) + "y", 10);
            if (norm.size() > 4 && norm.ends_with("ied")) {
                // S189: Try consonant + -ied -> -y after exact match (priority 0) and ahead of
                // generic -ed candidates (12/13). Short 4-letter forms like died/tied are excluded.
                const char prev = norm[norm.size() - 4];
                if (prev >= 'a' && prev <= 'z' &&
                    prev != 'a' && prev != 'e' && prev != 'i' && prev != 'o' && prev != 'u') {
                    add(norm.substr(0, norm.size() - 3) + "y", 10);
                }
            }
            if (norm.size() > 3 && norm.ends_with("es")) {
                add(norm.substr(0, norm.size() - 2), 11);
                add(norm.substr(0, norm.size() - 1), 12);
            }
            if (norm.size() > 2 && norm.ends_with('s') && !norm.ends_with("ss")) {
                add(norm.substr(0, norm.size() - 1), 10);
            }
            auto is_en_vowel = [](char c) {
                return c == 'a' || c == 'e' || c == 'i' || c == 'o' || c == 'u';
            };
            auto is_en_consonant = [&](char c) {
                return c >= 'a' && c <= 'z' && !is_en_vowel(c);
            };
            auto is_cvc_silent_e_stem = [&](std::string_view stem) {
                // Single-vowel CVC stem (e.g. hop -> hoping/hoped, car -> caring/cared):
                // because the final consonant was NOT doubled before -ing/-ed, silent-e (hope, care)
                // is more plausible than the bare CVC stem (hop, car). Exclude w/x/y endings and
                // double-vowel stems (read -> reading).
                if (stem.size() < 3) return false;
                const char c1 = stem[stem.size() - 1];
                const char v = stem[stem.size() - 2];
                const char c0 = stem[stem.size() - 3];
                if (!is_en_consonant(c1) || c1 == 'w' || c1 == 'x' || c1 == 'y') return false;
                if (!is_en_vowel(v)) return false;
                if (!is_en_consonant(c0)) return false;
                return true;
            };
            auto is_doubled_consonant_stem = [&](std::string_view stem) {
                if (stem.size() < 3) return false;
                const char c1 = stem[stem.size() - 1];
                const char c2 = stem[stem.size() - 2];
                return c1 == c2 && is_en_consonant(c1);
            };
            if (norm.size() > 5 && norm.ends_with("ing")) {
                const std::string stem = norm.substr(0, norm.size() - 3);
                if (is_cvc_silent_e_stem(stem)) {
                    add(stem + "e", 12);
                    add(stem, 13);
                } else {
                    add(stem, 12);
                    if (is_doubled_consonant_stem(stem)) {
                        add(stem.substr(0, stem.size() - 1), 13);
                    }
                    add(stem + "e", 14);
                }
            }
            if (norm.size() > 4 && norm.ends_with("ed")) {
                const std::string stem = norm.substr(0, norm.size() - 2);
                if (is_cvc_silent_e_stem(stem)) {
                    add(stem + "e", 12);
                    add(stem, 13);
                } else {
                    add(stem, 12);
                    if (is_doubled_consonant_stem(stem)) {
                        add(stem.substr(0, stem.size() - 1), 13);
                    }
                    add(norm.substr(0, norm.size() - 1), 14);
                }
            }
        }
    }

    std::vector<Candidate> ranked;
    ranked.reserve(insertion_order.size());
    for (const auto& l : insertion_order) {
        ranked.push_back({l, best_prio[l]});
    }
    std::stable_sort(ranked.begin(), ranked.end(), [](const Candidate& a, const Candidate& b) {
        return a.priority < b.priority;
    });
    std::vector<std::string> out;
    out.reserve(ranked.size());
    for (auto& c : ranked) out.push_back(std::move(c.lemma));
    return out;
}

} // namespace

std::string DictionaryService::normalize_apostrophes(std::string_view raw) {
    const icu::UnicodeString us = utf8_to_unicode(raw);
    icu::UnicodeString out;
    for (int32_t i = 0; i < us.length();) {
        const UChar32 cp = us.char32At(i);
        out.append(is_apostrophe_variant(cp) ? static_cast<UChar32>('\'') : cp);
        i += U16_LENGTH(cp);
    }
    return unicode_to_utf8(out);
}

std::string DictionaryService::strip_stress_marks(std::string_view raw) {
    const icu::UnicodeString us = utf8_to_unicode(raw);
    icu::UnicodeString out;
    for (int32_t i = 0; i < us.length();) {
        const UChar32 cp = us.char32At(i);
        if (cp != static_cast<UChar32>(kCombiningAcute)) out.append(cp);
        i += U16_LENGTH(cp);
    }
    return unicode_to_utf8(out);
}

std::string DictionaryService::normalize_for_lookup(std::string_view raw) {
    // S120: Compose canonical Unicode first so decomposed sequences like і+U+0308 (-> ї),
    // и+U+0306 (-> й), and o+U+0308 (-> ö) match precomposed pack keys and preserve
    // lexical diacritics while stripping combining acute stress marks (U+0301).
    const std::string norm_apos = normalize_apostrophes(raw);
    icu::UnicodeString composed = compose_nfc(utf8_to_unicode(norm_apos));
    icu::UnicodeString unstressed;
    for (int32_t i = 0; i < composed.length();) {
        const UChar32 cp = composed.char32At(i);
        if (cp != static_cast<UChar32>(kCombiningAcute)) unstressed.append(cp);
        i += U16_LENGTH(cp);
    }
    unstressed.toLower(icu::Locale::getRoot());
    icu::UnicodeString us = compose_nfc(unstressed);

    std::vector<UChar32> cps;
    for (int32_t i = 0; i < us.length();) {
        const UChar32 cp = us.char32At(i);
        cps.push_back(cp);
        i += U16_LENGTH(cp);
    }

    // S172: Preserve trailing combining/spacing vowel signs (e.g. Devanagari U+093E/U+0940)
    // attached to a word while still trimming outer punctuation and stray leading marks.
    auto is_word_mark = [](UChar32 cp) {
        const auto type = u_charType(cp);
        return type == U_NON_SPACING_MARK || type == U_COMBINING_SPACING_MARK;
    };
    auto is_leading_trim = [](UChar32 cp) {
        return !u_isalnum(cp) && cp != '\'' && cp != '-';
    };
    auto is_trailing_trim = [&](UChar32 cp) {
        return !u_isalnum(cp) && !is_word_mark(cp) && cp != '\'' && cp != '-';
    };
    std::size_t start = 0;
    std::size_t end = cps.size();
    // S197: Trim the full outer run of punctuation, quotes/apostrophes, and hyphens
    // iteratively so punctuation inside single quotes (e.g. ‘book.’, ‘замо́к!’) is stripped
    // while internal apostrophes/hyphens and trailing combining vowel signs remain intact.
    while (start < end && (is_leading_trim(cps[start]) || cps[start] == '\'' || cps[start] == '-')) ++start;
    while (end > start && (is_trailing_trim(cps[end - 1]) || cps[end - 1] == '\'' || cps[end - 1] == '-')) --end;

    icu::UnicodeString out;
    bool prev_space = false;
    for (std::size_t i = start; i < end; ++i) {
        const UChar32 cp = cps[i];
        if (u_isUWhiteSpace(cp)) {
            if (!prev_space && out.length() > 0) {
                out.append(static_cast<UChar32>(' '));
                prev_space = true;
            }
        } else {
            prev_space = false;
            out.append(cp == 0x0130 ? static_cast<UChar32>('i') : cp);
        }
    }
    return trim_ascii(unicode_to_utf8(out));
}

std::string DictionaryService::detect_language(std::string_view raw) {
    const icu::UnicodeString us = utf8_to_unicode(raw);
    bool seen_latin = false;
    for (int32_t i = 0; i < us.length();) {
        const UChar32 cp = us.char32At(i);
        if (is_cyrillic(cp)) return "uk";
        if (is_latin(cp)) seen_latin = true;
        i += U16_LENGTH(cp);
    }
    return seen_latin ? "en" : "uk";
}

std::size_t DictionaryService::count_utf8_code_points(std::string_view text, bool& valid_utf8) {
    valid_utf8 = true;
    std::size_t count = 0;
    const auto* bytes = reinterpret_cast<const unsigned char*>(text.data());
    std::size_t i = 0;
    while (i < text.size()) {
        const unsigned char c = bytes[i];
        if (c < 0x80) {
            ++i;
        } else if ((c & 0xE0) == 0xC0) {
            if (i + 1 >= text.size() || (bytes[i + 1] & 0xC0) != 0x80 || c < 0xC2) {
                valid_utf8 = false;
                return 0;
            }
            i += 2;
        } else if ((c & 0xF0) == 0xE0) {
            if (i + 2 >= text.size() || (bytes[i + 1] & 0xC0) != 0x80 || (bytes[i + 2] & 0xC0) != 0x80) {
                valid_utf8 = false;
                return 0;
            }
            const std::uint32_t cp = ((c & 0x0F) << 12) | ((bytes[i + 1] & 0x3F) << 6) | (bytes[i + 2] & 0x3F);
            if (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF)) {
                valid_utf8 = false;
                return 0;
            }
            i += 3;
        } else if ((c & 0xF8) == 0xF0) {
            if (i + 3 >= text.size() || (bytes[i + 1] & 0xC0) != 0x80 ||
                (bytes[i + 2] & 0xC0) != 0x80 || (bytes[i + 3] & 0xC0) != 0x80) {
                valid_utf8 = false;
                return 0;
            }
            const std::uint32_t cp = ((c & 0x07) << 18) | ((bytes[i + 1] & 0x3F) << 12) |
                                     ((bytes[i + 2] & 0x3F) << 6) | (bytes[i + 3] & 0x3F);
            if (cp < 0x10000 || cp > 0x10FFFF) {
                valid_utf8 = false;
                return 0;
            }
            i += 4;
        } else {
            valid_utf8 = false;
            return 0;
        }
        ++count;
    }
    return count;
}

DictionaryService::DictionaryService(const std::filesystem::path& source_path) {
    std::error_code ec;
    if (source_path.empty() || !std::filesystem::exists(source_path, ec)) {
        throw RuntimeError("dictionary_source_unavailable");
    }

    std::vector<std::filesystem::path> files;
    if (std::filesystem::is_regular_file(source_path, ec)) {
        files.push_back(source_path);
    } else if (std::filesystem::is_directory(source_path, ec)) {
        for (const auto& entry : std::filesystem::directory_iterator(source_path, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            const auto ext = to_lower_ascii(entry.path().extension().string());
            if (ext == ".hdict") {
                files.push_back(entry.path());
            }
        }
        std::sort(files.begin(), files.end());
    } else {
        throw RuntimeError("dictionary_source_unavailable");
    }

    if (files.empty()) {
        throw RuntimeError("dictionary_source_empty");
    }

    std::string digest_input;
    for (const auto& file : files) {
        load_pack_file(file, digest_input);
    }
    if (packs_.empty()) {
        throw RuntimeError("dictionary_source_empty");
    }
    rebuild_metadata(digest_input);
}

void DictionaryService::load_pack_file(const std::filesystem::path& file_path, std::string& digest_input) {
    std::ifstream in(file_path, std::ios::binary);
    if (!in) throw RuntimeError("dictionary_source_unreadable");

    std::ostringstream raw_buf;
    raw_buf << in.rdbuf();
    const std::string content = raw_buf.str();
    if (content.empty()) return;

    digest_input += file_path.filename().string();
    digest_input.push_back('\0');
    digest_input += content;
    digest_input.push_back('\0');

    std::map<std::string, std::string> headers;
    std::vector<std::vector<std::string>> rows;

    std::string_view parse_view = content;
    if (parse_view.size() >= 3 &&
        static_cast<unsigned char>(parse_view[0]) == 0xEF &&
        static_cast<unsigned char>(parse_view[1]) == 0xBB &&
        static_cast<unsigned char>(parse_view[2]) == 0xBF) {
        parse_view.remove_prefix(3);
    }
    std::istringstream lines{std::string(parse_view)};
    std::string line;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const std::string trimmed = trim_ascii(line);
        if (trimmed.empty()) continue;
        if (trimmed.front() == '#') {
            const auto colon = trimmed.find(':');
            if (colon != std::string::npos && colon > 1) {
                headers[to_lower_ascii(trim_ascii(trimmed.substr(1, colon - 1)))] =
                    trim_ascii(trimmed.substr(colon + 1));
            }
            continue;
        }
        std::vector<std::string> cols;
        std::size_t pos = 0;
        while (true) {
            const auto tab = line.find('\t', pos);
            if (tab == std::string::npos) {
                cols.push_back(line.substr(pos));
                break;
            }
            cols.push_back(line.substr(pos, tab - pos));
            pos = tab + 1;
        }
        if (cols.size() >= 4) {
            rows.push_back(std::move(cols));
        }
    }

    if (rows.empty()) return;

    Pack pack;
    const std::string stem = file_path.stem().string();
    pack.info.id = headers.count("id") && !headers["id"].empty() ? headers["id"] : ("local-" + stem);
    pack.info.name = headers.count("name") && !headers["name"].empty() ? headers["name"] : pack.info.id;
    pack.info.source_lang = headers.count("source_lang") && !headers["source_lang"].empty()
        ? to_lower_ascii(headers["source_lang"]) : "uk";
    pack.info.target_lang = headers.count("target_lang") && !headers["target_lang"].empty()
        ? to_lower_ascii(headers["target_lang"]) : "en";
    pack.info.license = headers.count("license") && !headers["license"].empty()
        ? headers["license"] : "Operator-configured local dictionary";
    pack.info.attribution = headers.count("attribution") ? headers["attribution"] : "";
    pack.info.version = headers.count("version") && !headers["version"].empty() ? headers["version"] : "1.0";
    pack.info.local_only = true;

    bool has_translations = false;
    for (const auto& cols : rows) {
        const std::string raw_headword = trim_ascii(cols[0]);
        const std::string stressed = (cols.size() > 1 && !trim_ascii(cols[1]).empty())
            ? trim_ascii(cols[1]) : raw_headword;
        const std::string pos = cols.size() > 2 ? trim_ascii(cols[2]) : "";
        const std::string def = cols.size() > 3 ? trim_ascii(cols[3]) : "";
        const std::string trans = cols.size() > 4 ? trim_ascii(cols[4]) : "";
        const std::string ex = cols.size() > 5 ? trim_ascii(cols[5]) : "";
        const std::string norm_lemma = normalize_for_lookup(raw_headword);
        if (norm_lemma.empty()) continue;

        if (!trans.empty()) has_translations = true;

        DictionaryEntry entry;
        entry.headword = raw_headword;
        entry.stressed = stressed;
        entry.lemma = norm_lemma;
        entry.pos = pos;
        entry.definition = def;
        entry.translation = trans;
        entry.example = ex;
        entry.source_lang = pack.info.source_lang;
        entry.target_lang = pack.info.target_lang;
        entry.source_id = pack.info.id;
        entry.source_name = pack.info.name;
        entry.license = pack.info.license;

        pack.index[norm_lemma].push_back(std::move(entry));
        ++pack.info.entry_count;
    }

    pack.info.modes = (pack.info.source_lang != pack.info.target_lang && has_translations)
        ? std::vector<std::string>{"lookup", "translate"}
        : std::vector<std::string>{"lookup"};

    if (pack.info.entry_count > 0) {
        packs_.push_back(std::move(pack));
    }
}

void DictionaryService::rebuild_metadata(const std::string& digest_input) {
    modes_.clear();
    sources_.clear();
    language_pairs_.clear();
    source_id_.clear();

    bool any_translate = false;
    std::map<std::pair<std::string, std::string>, std::set<std::string>> pair_modes;
    for (std::size_t i = 0; i < packs_.size(); ++i) {
        const auto& info = packs_[i].info;
        sources_.push_back(info);
        if (i > 0) source_id_.push_back(',');
        source_id_ += info.id;

        auto& direct = pair_modes[{info.source_lang, info.target_lang}];
        for (const auto& m : info.modes) {
            direct.insert(m);
            if (m == "translate") any_translate = true;
        }
        if (info.source_lang != info.target_lang) {
            // Same-source packs also support monolingual lookup (e.g. uk -> uk).
            pair_modes[{info.source_lang, info.source_lang}].insert("lookup");
        }
    }

    modes_.push_back("lookup");
    if (any_translate) modes_.push_back("translate");

    for (const auto& [pair, modes] : pair_modes) {
        language_pairs_.push_back({
            pair.first,
            pair.second,
            std::vector<std::string>(modes.begin(), modes.end()),
        });
    }
    source_version_ = "sha256:" + sha256_hex_prefix(digest_input, 16);
}

DictionaryLookupResponse DictionaryService::lookup(const DictionaryLookupRequest& request) const {
    const std::string mode = request.mode.empty() ? "lookup" : to_lower_ascii(request.mode);
    const std::string raw_query = trim_ascii(request.text);
    const std::string norm = normalize_for_lookup(raw_query);

    std::string src = to_lower_ascii(trim_ascii(request.source_lang));
    if (src.empty() || src == "auto") {
        src = detect_language(raw_query);
    }
    std::string tgt = to_lower_ascii(trim_ascii(request.target_lang));
    if (tgt.empty()) {
        tgt = (src == "uk") ? "en" : "uk";
    }

    DictionaryLookupResponse resp;
    resp.mode = mode;
    resp.query = raw_query;
    resp.normalized_query = norm;
    resp.source_lang = src;
    resp.target_lang = tgt;
    resp.source_id = source_id_;
    resp.source_version = source_version_;
    resp.external_transfer = false;
    resp.privacy_policy = std::string(dictionary_privacy_policy);
    // S78: Built-in pack lookup does not consume approved_context; report context_used=false truthfully.
    resp.context_used = false;

    // Select matching packs for (src, tgt, mode)
    auto pack_supports_mode = [](const DictionarySourceInfo& info, std::string_view m) {
        return std::find(info.modes.begin(), info.modes.end(), m) != info.modes.end();
    };
    std::vector<const Pack*> matching_packs;
    if (mode == "translate") {
        // S168: Translate mode requires src != tgt and at least one (src, tgt) pack with
        // translations, but all compatible (src, tgt) packs (including definition-only packs)
        // must participate in exact-stress disambiguation before filtering empty translations.
        bool direction_supports_translate = false;
        if (src != tgt) {
            for (const auto& pack : packs_) {
                if (pack.info.source_lang == src && pack.info.target_lang == tgt) {
                    matching_packs.push_back(&pack);
                    if (pack_supports_mode(pack.info, "translate")) {
                        direction_supports_translate = true;
                    }
                }
            }
        }
        if (!direction_supports_translate) {
            matching_packs.clear();
        }
    } else {
        for (const auto& pack : packs_) {
            if (pack.info.source_lang == src && pack.info.target_lang == tgt) {
                matching_packs.push_back(&pack);
            }
        }
    }
    if (matching_packs.empty() && mode == "lookup" && src == tgt) {
        for (const auto& pack : packs_) {
            if (pack.info.source_lang == src) {
                matching_packs.push_back(&pack);
            }
        }
    }

    if (matching_packs.empty()) {
        resp.status = "unsupported_language_pair";
        return resp;
    }

    if (norm.empty()) {
        resp.status = "not_found";
        return resp;
    }

    const auto candidates = candidate_lemmas(raw_query, src);
    std::vector<DictionaryEntry> matched;
    // S156: Use a structured field-by-field key (including example) rather than
    // pipe-delimited string concatenation so literal '|' in fields cannot collide
    // and rows differing only in example are preserved.
    struct EntryDedupKey {
        std::string_view source_id;
        std::string_view lemma;
        std::string_view stressed;
        std::string_view pos;
        std::string_view definition;
        std::string_view translation;
        std::string_view example;
        auto operator<=>(const EntryDedupKey&) const = default;
    };
    std::set<EntryDedupKey> seen;

    auto collect_from_packs = [&](const std::vector<const Pack*>& packs_to_search) {
        for (const auto& cand : candidates) {
            for (const Pack* pack : packs_to_search) {
                auto it = pack->index.find(cand);
                if (it == pack->index.end()) continue;
                for (const auto& entry : it->second) {
                    // S77 / S156: Preserve distinct translations and examples without delimiter collisions.
                    const EntryDedupKey key{
                        entry.source_id,
                        entry.lemma,
                        entry.stressed,
                        entry.pos,
                        entry.definition,
                        entry.translation,
                        entry.example,
                    };
                    if (seen.insert(key).second) {
                        matched.push_back(entry);
                    }
                }
            }
        }
    };

    collect_from_packs(matching_packs);

    const bool explicit_stress = has_combining_acute(raw_query);
    const std::string stressed_input = explicit_stress ? lowercase_preserving_stress(raw_query) : std::string{};
    const bool has_exact_primary_stress = explicit_stress && std::any_of(
        matched.begin(), matched.end(), [&](const DictionaryEntry& entry) {
            return lowercase_preserving_stress(entry.stressed) == stressed_input;
        });

    // S88 / S133: In same-language lookup mode, consult same-source bilingual packs when the
    // primary monolingual pack has no lemma match OR lacks the explicitly requested stressed sense.
    if (mode == "lookup" && src == tgt && (matched.empty() || (explicit_stress && !has_exact_primary_stress))) {
        std::vector<const Pack*> bilingual_fallback;
        for (const auto& pack : packs_) {
            if (pack.info.source_lang == src && pack.info.target_lang != tgt) {
                bilingual_fallback.push_back(&pack);
            }
        }
        if (!bilingual_fallback.empty()) {
            collect_from_packs(bilingual_fallback);
        }
    }

    if (explicit_stress) {
        // S111: Resolve exact stress matches before filtering for translations so an explicitly
        // stressed sense without a translation never silently falls back to a different homograph.
        if (mode == "translate") {
            std::vector<DictionaryEntry> exact_stressed;
            for (const auto& entry : matched) {
                if (lowercase_preserving_stress(entry.stressed) == stressed_input) {
                    exact_stressed.push_back(entry);
                }
            }
            if (!exact_stressed.empty()) {
                matched = std::move(exact_stressed);
            }
        }
    }

    // S96: Translate mode requires an actual non-empty translation, not definition-only rows.
    if (mode == "translate") {
        matched.erase(
            std::remove_if(matched.begin(), matched.end(), [](const DictionaryEntry& entry) {
                return trim_ascii(entry.translation).empty();
            }),
            matched.end());
    }

    if (explicit_stress) {
        const std::string stressed_input = lowercase_preserving_stress(raw_query);
        std::stable_sort(matched.begin(), matched.end(), [&](const DictionaryEntry& a, const DictionaryEntry& b) {
            const bool a_match = lowercase_preserving_stress(a.stressed) == stressed_input;
            const bool b_match = lowercase_preserving_stress(b.stressed) == stressed_input;
            return a_match && !b_match;
        });
    }

    if (matched.empty()) {
        resp.status = "not_found";
        return resp;
    }

    if (!matched.front().translation.empty()) {
        resp.translation = matched.front().translation;
    }

    std::set<std::string> distinct_lemmas;
    for (const auto& e : matched) distinct_lemmas.insert(e.lemma);

    // If explicit stress mark uniquely matched the top entry, report "found" unless multiple entries share that exact stressed form.
    if (has_combining_acute(raw_query)) {
        const std::string stressed_input = lowercase_preserving_stress(raw_query);
        std::size_t exact_stressed_hits = 0;
        for (const auto& e : matched) {
            if (lowercase_preserving_stress(e.stressed) == stressed_input) ++exact_stressed_hits;
        }
        if (exact_stressed_hits == 1) {
            resp.status = "found";
        } else {
            resp.status = (matched.size() > 1 || distinct_lemmas.size() > 1) ? "ambiguous" : "found";
        }
    } else {
        resp.status = (matched.size() > 1 || distinct_lemmas.size() > 1) ? "ambiguous" : "found";
    }

    resp.total_matches = matched.size();

    // S121: Bound returned entries and serialized payload size to stay safely within
    // Reader's BoundedJson structural limit and wire byte budget while preserving ranking.
    using Json = nlohmann::json;
    const std::size_t entry_limit = request.limit
        ? std::min(*request.limit, max_dictionary_result_entries)
        : max_dictionary_result_entries;
    const std::size_t start_idx = std::min(request.offset, matched.size());

    // S157: Measure serialized envelope overhead using the actual owner_scope when provided
    // (or headroom for direct calls) and worst-case 5-byte "false" for truncated.
    const std::string measured_owner_scope = request.owner_scope.empty()
        ? std::string(128, 'x')
        : request.owner_scope;
    const std::size_t envelope_bytes = Json{
        {"mode", resp.mode},
        {"status", resp.status},
        {"query", resp.query},
        {"normalized_query", resp.normalized_query},
        {"source_lang", resp.source_lang},
        {"target_lang", resp.target_lang},
        {"source_id", resp.source_id},
        {"source_version", resp.source_version},
        {"external_transfer", resp.external_transfer},
        {"privacy_policy", resp.privacy_policy},
        {"context_used", resp.context_used},
        {"owner_scope", measured_owner_scope},
        {"translation", resp.translation},
        {"total_matches", resp.total_matches},
        {"returned_matches", resp.total_matches},
        {"truncated", false},
        {"entries", Json::array()},
    }.dump().size();

    std::size_t used_bytes = envelope_bytes;
    std::vector<DictionaryEntry> bounded;
    for (std::size_t idx = start_idx; idx < matched.size() && bounded.size() < entry_limit; ++idx) {
        const auto& e = matched[idx];
        const std::size_t entry_bytes = Json{
            {"headword", e.headword},
            {"stressed", e.stressed},
            {"lemma", e.lemma},
            {"pos", e.pos},
            {"definition", e.definition},
            {"translation", e.translation},
            {"example", e.example},
            {"source_lang", e.source_lang},
            {"target_lang", e.target_lang},
            {"source_id", e.source_id},
            {"source_name", e.source_name},
            {"license", e.license},
        }.dump().size() + (bounded.empty() ? 0 : 1);
        // S157: Enforce max_dictionary_response_bytes on every row including the first row.
        if (used_bytes + entry_bytes > max_dictionary_response_bytes) {
            break;
        }
        used_bytes += entry_bytes;
        bounded.push_back(std::move(matched[idx]));
    }

    if (start_idx < matched.size() && entry_limit > 0 && bounded.empty()) {
        resp.status = "response_too_large";
        resp.translation.clear();
        resp.returned_matches = 0;
        resp.truncated = false;
        resp.entries.clear();
        return resp;
    }

    resp.returned_matches = bounded.size();
    // Forward-only pagination: true when additional matches remain after the returned page.
    // start_idx <= resp.total_matches is guaranteed above, so subtraction cannot underflow.
    resp.truncated = bounded.size() < (resp.total_matches - start_idx);
    resp.entries = std::move(bounded);
    return resp;
}

} // namespace holos
