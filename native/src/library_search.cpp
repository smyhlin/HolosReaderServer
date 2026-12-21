#include "holos/library_search.hpp"
#include "holos/runtime.hpp"
#include "holos/sync_store.hpp"

#include "json.hpp"

#include <unicode/normalizer2.h>
#include <unicode/uchar.h>
#include <unicode/unistr.h>
#include <unicode/utf8.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <errno.h>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <set>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>

#include <openssl/sha.h>

namespace holos {
namespace {

using clock_type = std::chrono::steady_clock;

double elapsed_ms(clock_type::time_point start) {
    return std::chrono::duration<double, std::milli>(clock_type::now() - start).count();
}

std::string sha256_prefix_32(std::string_view input) {
    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(input.data()), input.size(), digest);
    static constexpr char hex[] = "0123456789abcdef";
    std::string out;
    out.resize(32);
    for (std::size_t i = 0; i < 16; ++i) {
        out[2 * i] = hex[(digest[i] >> 4) & 0x0f];
        out[2 * i + 1] = hex[digest[i] & 0x0f];
    }
    return out;
}

std::string format_epoch_ms_iso8601(std::int64_t epoch_ms) {
    const std::time_t tt = static_cast<std::time_t>(epoch_ms > 0 ? epoch_ms / 1000 : 0);
    std::tm utc{};
    gmtime_r(&tt, &utc);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &utc);
    return buf;
}

std::string now_utc_iso8601() {
    return format_epoch_ms_iso8601(static_cast<std::int64_t>(std::time(nullptr)) * 1000);
}

bool is_apostrophe_cp(UChar32 cp) noexcept {
    return cp == 0x0027 || cp == 0x2019 || cp == 0x02BC ||
           cp == 0x0060 || cp == 0x2032 || cp == 0x2018;
}

bool is_cyrillic_cp(UChar32 cp) noexcept {
    return (cp >= 0x0400 && cp <= 0x052F);
}

bool is_japanese_kana_cp(UChar32 cp) noexcept {
    return (cp >= 0x3040 && cp <= 0x30FF) || (cp >= 0x31F0 && cp <= 0x31FF);
}

bool is_devanagari_nonspacing_cp(UChar32 cp) noexcept {
    // S182: Preserve Devanagari nonspacing vowel signs, nukta, virama, and nasalization
    // marks during default accent-insensitive folding so distinct words (पुल/पल, फूल/फल)
    // do not collide while Latin/Ukrainian accent folding remains unchanged.
    return (cp >= 0x0900 && cp <= 0x0902) ||
           cp == 0x093A || cp == 0x093C ||
           (cp >= 0x0941 && cp <= 0x0948) ||
           cp == 0x094D ||
           (cp >= 0x0955 && cp <= 0x0957) ||
           (cp >= 0x0962 && cp <= 0x0963);
}

bool is_word_char(UChar32 cp) noexcept {
    const auto cat = u_charType(cp);
    return u_isalnum(cp) || cp == 0x0301 ||
           cat == U_NON_SPACING_MARK || cat == U_COMBINING_SPACING_MARK;
}

std::string normalize_unicode_impl(const icu::UnicodeString& input, bool accent_insensitive) {
    icu::UnicodeString folded = input;
    folded.foldCase();
    // S98: Compose canonical Unicode forms first so decomposed Ukrainian і+U+0308 -> ї
    // and и+U+0306 -> й normalize identically to composed ї/й while plain і/и stay distinct.
    {
        UErrorCode nfc_err = U_ZERO_ERROR;
        if (const icu::Normalizer2* nfc = icu::Normalizer2::getNFCInstance(nfc_err); U_SUCCESS(nfc_err) && nfc) {
            icu::UnicodeString composed = nfc->normalize(folded, nfc_err);
            if (U_SUCCESS(nfc_err)) folded = std::move(composed);
        }
    }

    UErrorCode err = U_ZERO_ERROR;
    const icu::Normalizer2* nfd = accent_insensitive ? icu::Normalizer2::getNFDInstance(err) : nullptr;
    if (U_FAILURE(err)) nfd = nullptr;

    icu::UnicodeString out;
    const std::int32_t len = folded.length();
    for (std::int32_t i = 0; i < len; ) {
        const UChar32 cp = folded.char32At(i);
        i += U16_LENGTH(cp);

        if (is_apostrophe_cp(cp)) {
            out.append(static_cast<UChar32>(0x0027));
            continue;
        }
        // S194: U+00AD SOFT HYPHEN is invisible hyphenation data, never part of the comparison key.
        if (cp == 0x00AD) continue;
        if (accent_insensitive) {
            if (cp == 0x0301) continue;
            if (cp == 0x0450) { out.append(static_cast<UChar32>(0x0435)); continue; }
            if (cp == 0x045D) { out.append(static_cast<UChar32>(0x0438)); continue; }
            if (is_cyrillic_cp(cp) || is_japanese_kana_cp(cp) || is_devanagari_nonspacing_cp(cp)) {
                out.append(cp);
                continue;
            }
            if (nfd) {
                icu::UnicodeString single;
                single.append(cp);
                UErrorCode derr = U_ZERO_ERROR;
                const icu::UnicodeString decomp = nfd->normalize(single, derr);
                if (U_SUCCESS(derr)) {
                    for (std::int32_t j = 0; j < decomp.length(); ) {
                        const UChar32 dcp = decomp.char32At(j);
                        j += U16_LENGTH(dcp);
                        if (u_charType(dcp) == U_NON_SPACING_MARK && dcp != 0x3099 && dcp != 0x309A) continue;
                        out.append(dcp);
                    }
                    continue;
                }
            }
        }
        out.append(cp);
    }

    std::string utf8;
    out.toUTF8String(utf8);
    return utf8;
}

struct TokenSpan {
    std::string norm;
    std::string exact;
    std::int32_t utf16_start = 0;
    std::int32_t utf16_length = 0;
};

std::vector<TokenSpan> extract_token_spans(const icu::UnicodeString& text) {
    std::vector<TokenSpan> spans;
    const std::int32_t len = text.length();
    std::int32_t i = 0;
    while (i < len) {
        UChar32 cp = text.char32At(i);
        if (!u_isalnum(cp)) {
            i += U16_LENGTH(cp);
            continue;
        }
        const std::int32_t start = i;
        std::int32_t end = i;
        while (i < len) {
            cp = text.char32At(i);
            const std::int32_t step = U16_LENGTH(cp);
            if (is_word_char(cp)) {
                i += step;
                end = i;
            } else if (cp == 0x00AD) {
                // S194: internal U+00AD soft hyphen(s) are transparent when a word char follows;
                // the span retains them so UTF-16 coordinates cover the original text.
                // Visible hyphens (U+002D) are never skipped.
                std::int32_t next = i + step;
                while (next < len && text.char32At(next) == 0x00AD) {
                    next += U16_LENGTH(static_cast<UChar32>(0x00AD));
                }
                if (end > start && next < len && is_word_char(text.char32At(next))) {
                    i = next;
                } else {
                    break;
                }
            } else if (is_apostrophe_cp(cp)) {
                const std::int32_t next = i + step;
                if (next < len && u_isalnum(text.char32At(next))) {
                    i = next;
                } else {
                    break;
                }
            } else {
                break;
            }
        }
        if (end > start) {
            const icu::UnicodeString slice = text.tempSubStringBetween(start, end);
            TokenSpan span;
            span.norm = normalize_unicode_impl(slice, true);
            span.exact = normalize_unicode_impl(slice, false);
            span.utf16_start = start;
            span.utf16_length = end - start;
            if (!span.norm.empty()) {
                spans.push_back(std::move(span));
            }
        }
    }
    return spans;
}

struct SnippetResult {
    std::string text;
    std::int32_t match_offset_utf16 = 0;
    std::int32_t match_length_utf16 = 0;
    bool match_truncated = false;
};

SnippetResult build_snippet_utf8(
    const icu::UnicodeString& full_text,
    std::int32_t match_start_u16,
    std::int32_t match_len_u16,
    std::int32_t max_window_u16 = 160) {
    SnippetResult res;
    const std::int32_t total = full_text.length();
    if (total == 0) return res;

    const std::int32_t clamped_start = std::clamp<std::int32_t>(match_start_u16, 0, total);
    const std::int32_t clamped_end = std::clamp<std::int32_t>(clamped_start + match_len_u16, clamped_start, total);
    const std::int32_t actual_len = clamped_end - clamped_start;

    std::int32_t start = 0;
    std::int32_t end = 0;
    if (actual_len <= max_window_u16) {
        start = std::max<std::int32_t>(0, clamped_start - max_window_u16 / 3);
        end = std::min<std::int32_t>(total, start + max_window_u16);
        if (clamped_end > end) {
            end = std::min<std::int32_t>(total, clamped_end + 24);
            start = std::min<std::int32_t>(clamped_start, std::max<std::int32_t>(0, end - max_window_u16));
        }
    } else {
        // Long phrase exceeding the context window: keep the opening match visible.
        start = std::max<std::int32_t>(0, clamped_start - 24);
        end = std::min<std::int32_t>(total, start + max_window_u16);
    }

    if (start > 0 && U16_IS_TRAIL(full_text.charAt(start))) --start;
    if (end < total && U16_IS_TRAIL(full_text.charAt(end))) {
        if (end > start + 1 && end - 1 > clamped_start) --end;
        else ++end;
    }

    const std::int32_t prefix_u16 = (start > 0) ? 3 : 0;
    const std::int32_t vis_start = std::max(start, clamped_start);
    const std::int32_t vis_end = std::min(end, clamped_end);

    if (start > 0) res.text += "...";
    std::string middle;
    full_text.tempSubStringBetween(start, end).toUTF8String(middle);
    for (char& c : middle) {
        if (c == '\r' || c == '\n' || c == '\t') c = ' ';
    }
    res.text += middle;
    if (end < total) res.text += "...";

    res.match_offset_utf16 = prefix_u16 + (vis_start - start);
    res.match_length_utf16 = std::max<std::int32_t>(0, vis_end - vis_start);
    res.match_truncated = (vis_start > clamped_start) || (vis_end < clamped_end);
    return res;
}

void ensure_dir_0700(const std::filesystem::path& dir) {
    if (dir.empty()) throw RuntimeError("invalid_search_store_path");
    std::filesystem::path cur;
    for (const auto& part : dir) {
        cur /= part;
        if (cur == "/" || cur.empty()) continue;
        struct stat st{};
        if (::lstat(cur.c_str(), &st) == 0) {
            if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) {
                throw RuntimeError("search_store_path_not_directory");
            }
            continue;
        }
        if (::mkdir(cur.c_str(), 0700) != 0 && errno != EEXIST) {
            throw RuntimeError("search_store_mkdir_failed");
        }
        ::chmod(cur.c_str(), 0700);
    }
    struct stat st{};
    if (::lstat(dir.c_str(), &st) != 0 || S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) {
        throw RuntimeError("search_store_dir_invalid");
    }
    ::chmod(dir.c_str(), 0700);
}

void fsync_dir(const std::filesystem::path& dir) noexcept {
    const int dfd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dfd >= 0) {
        ::fsync(dfd);
        ::close(dfd);
    }
}

void write_file_atomic_0600(
    const std::filesystem::path& dir,
    const std::string& filename,
    std::string_view content) {
    ensure_dir_0700(dir);
    const std::string tmp_name = filename + ".pending." + std::to_string(::getpid());
    const std::filesystem::path tmp_path = dir / tmp_name;
    const std::filesystem::path final_path = dir / filename;

    ::unlink(tmp_path.c_str());
    const int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) throw RuntimeError("search_store_write_open_failed");

    std::size_t written = 0;
    while (written < content.size()) {
        const ssize_t n = ::write(fd, content.data() + written, content.size() - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            ::unlink(tmp_path.c_str());
            throw RuntimeError("search_store_write_failed");
        }
        written += static_cast<std::size_t>(n);
    }
    ::fchmod(fd, 0600);
    if (::fsync(fd) != 0) {
        ::close(fd);
        ::unlink(tmp_path.c_str());
        throw RuntimeError("search_store_fsync_failed");
    }
    ::close(fd);

    if (::rename(tmp_path.c_str(), final_path.c_str()) != 0) {
        ::unlink(tmp_path.c_str());
        throw RuntimeError("search_store_rename_failed");
    }
    fsync_dir(dir);
}

std::optional<std::string> read_file_nofollow(const std::filesystem::path& path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT) return std::nullopt;
        throw RuntimeError("search_store_read_failed");
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        throw RuntimeError("search_store_not_regular_file");
    }
    std::string out;
    if (st.st_size > 0) out.reserve(static_cast<std::size_t>(st.st_size));
    char buf[8192];
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n > 0) {
            out.append(buf, static_cast<std::size_t>(n));
        } else if (n == 0) {
            break;
        } else if (errno != EINTR) {
            ::close(fd);
            throw RuntimeError("search_store_read_error");
        }
    }
    ::close(fd);
    return out;
}

using Json = nlohmann::json;

std::int64_t parse_valid_payload_created_at_ms(const Json& payload) {
    // Accept strictly positive integer epoch milliseconds through 9999-12-31T23:59:59.999Z
    // so format_epoch_ms_iso8601 always produces a valid 4-digit UTC year.
    constexpr std::int64_t kMaxValidEpochMs = 253402300799999LL;
    const auto it = payload.find("createdAtMs");
    if (it == payload.end() || !it->is_number_integer()) return 0;
    if (it->is_number_unsigned()) {
        const auto u = it->get<std::uint64_t>();
        return (u > 0 && u <= static_cast<std::uint64_t>(kMaxValidEpochMs))
            ? static_cast<std::int64_t>(u)
            : 0;
    }
    const auto s = it->get<std::int64_t>();
    return (s > 0 && s <= kMaxValidEpochMs) ? s : 0;
}

std::int64_t resolve_annotation_created_ms(const SyncAnnotationSnapshotItem& item, const Json& payload) {
    const std::int64_t payload_created_ms = parse_valid_payload_created_at_ms(payload);
    if (payload_created_ms > 0) return payload_created_ms;
    return item.first_client_updated_at_ms > 0
        ? item.first_client_updated_at_ms
        : (item.first_server_received_at_ms > 0
            ? item.first_server_received_at_ms
            : (item.client_updated_at_ms > 0 ? item.client_updated_at_ms : item.server_received_at_ms));
}

// Match ReaderSyncModels.truncateUtf16Safe(value, 512): count UTF-16 code units across
// valid UTF-8, avoid splitting surrogate pairs at unit 512, require exact length match
// with the selected range, and require exact byte equality of the safe preview prefix.
bool locator_preview_matches_utf16(std::string_view full_utf8,
                                   std::size_t expected_utf16_len,
                                   std::string_view preview_utf8,
                                   std::size_t max_utf16_units = 512) {
    if (full_utf8.empty() || preview_utf8.empty() || expected_utf16_len <= max_utf16_units) {
        return false;
    }
    std::size_t utf16_units = 0;
    std::size_t preview_byte_end = 0;
    bool preview_end_set = false;
    std::size_t i = 0;
    while (i < full_utf8.size()) {
        const auto b0 = static_cast<unsigned char>(full_utf8[i]);
        std::uint32_t cp = 0;
        std::size_t char_bytes = 0;
        if (b0 < 0x80) {
            cp = b0; char_bytes = 1;
        } else if ((b0 & 0xE0) == 0xC0 && i + 1 < full_utf8.size()) {
            const auto b1 = static_cast<unsigned char>(full_utf8[i + 1]);
            if ((b1 & 0xC0) != 0x80) return false;
            cp = ((b0 & 0x1Fu) << 6) | (b1 & 0x3Fu);
            if (cp < 0x80) return false;
            char_bytes = 2;
        } else if ((b0 & 0xF0) == 0xE0 && i + 2 < full_utf8.size()) {
            const auto b1 = static_cast<unsigned char>(full_utf8[i + 1]);
            const auto b2 = static_cast<unsigned char>(full_utf8[i + 2]);
            if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80) return false;
            cp = ((b0 & 0x0Fu) << 12) | ((b1 & 0x3Fu) << 6) | (b2 & 0x3Fu);
            if (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
            char_bytes = 3;
        } else if ((b0 & 0xF8) == 0xF0 && i + 3 < full_utf8.size()) {
            const auto b1 = static_cast<unsigned char>(full_utf8[i + 1]);
            const auto b2 = static_cast<unsigned char>(full_utf8[i + 2]);
            const auto b3 = static_cast<unsigned char>(full_utf8[i + 3]);
            if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80 || (b3 & 0xC0) != 0x80) return false;
            cp = ((b0 & 0x07u) << 18) | ((b1 & 0x3Fu) << 12) | ((b2 & 0x3Fu) << 6) | (b3 & 0x3Fu);
            if (cp < 0x10000 || cp > 0x10FFFF) return false;
            char_bytes = 4;
        } else {
            return false;
        }
        const std::size_t units = (cp > 0xFFFF) ? 2 : 1;
        if (!preview_end_set && utf16_units + units > max_utf16_units) {
            preview_byte_end = i;
            preview_end_set = true;
        }
        utf16_units += units;
        i += char_bytes;
    }
    if (!preview_end_set || utf16_units != expected_utf16_len) return false;
    return full_utf8.substr(0, preview_byte_end) == preview_utf8;
}

bool locator_anchor_consistent(const Json& lj,
                               const AnnotationLocator& loc,
                               std::string_view loc_sha,
                               std::string_view item_sha) {
    if (!lj.is_object()) return false;
    if (!item_sha.empty() && !loc_sha.empty() && loc_sha != item_sha) return false;
    if (const auto it = lj.find("unit"); it != lj.end()) {
        if (!it->is_string() || it->get<std::string>() != "utf16_code_unit") return false;
    }
    if (const auto it = lj.find("si"); it != lj.end()) {
        if (!it->is_number_integer() || it->get<std::int64_t>() != loc.chapter_index) return false;
    }
    if (const auto it = lj.find("bi"); it != lj.end()) {
        if (!it->is_number_integer() || it->get<std::int64_t>() != loc.block_id) return false;
    }
    if (const auto it = lj.find("s"); it != lj.end()) {
        if (!it->is_number_integer() || it->get<std::int64_t>() != loc.utf16_start) return false;
    }
    if (const auto it = lj.find("e"); it != lj.end()) {
        if (!it->is_number_integer() || it->get<std::int64_t>() != loc.utf16_end) return false;
    }
    return true;
}

Json locator_to_json(const AnnotationLocator& loc) {
    Json j{
        {"chapterHref", loc.chapter_href},
        {"chapterIndex", loc.chapter_index},
        {"chapterId", loc.chapter_id},
        {"chapterTitle", loc.chapter_title},
        {"fragment", loc.fragment},
        {"blockId", loc.block_id},
        {"utf16Start", loc.utf16_start},
        {"utf16End", loc.utf16_end},
        {"cfi", loc.cfi},
        {"progression", loc.progression},
        {"anchorStatus", effective_annotation_anchor_status(loc)},
    };
    if (!loc.reader_locator_json.empty()) {
        j["readerLocatorJson"] = loc.reader_locator_json;
    }
    return j;
}

AnnotationLocator locator_from_json(const Json& j) {
    AnnotationLocator loc;
    loc.chapter_index = -1;
    loc.block_id = -1;
    if (!j.is_object()) {
        loc.anchor_status = "unresolved";
        return loc;
    }
    loc.chapter_href = j.value("chapterHref", std::string{});
    loc.chapter_index = j.value("chapterIndex", -1);
    loc.chapter_id = j.value("chapterId", std::string{});
    loc.chapter_title = j.value("chapterTitle", std::string{});
    loc.fragment = j.value("fragment", std::string{});
    loc.block_id = j.value("blockId", -1);
    loc.utf16_start = j.value("utf16Start", 0);
    loc.utf16_end = j.value("utf16End", 0);
    loc.cfi = j.value("cfi", std::string{});
    loc.progression = j.value("progression", 0.0);
    loc.anchor_status = j.value("anchorStatus", std::string{"working"}) == "unresolved"
        ? "unresolved" : "working";
    loc.anchor_status = effective_annotation_anchor_status(loc);
    if (j.contains("readerLocatorJson") && j["readerLocatorJson"].is_string()) {
        loc.reader_locator_json = j["readerLocatorJson"].get<std::string>();
    }
    return loc;
}

Json annotation_to_json(const AnnotationRecord& rec) {
    return Json{
        {"id", rec.id},
        {"bookId", rec.book_id},
        {"editionId", rec.edition_id.empty() ? rec.book_id : rec.edition_id},
        {"bookTitle", rec.book_title},
        {"bookAuthors", rec.book_authors},
        {"bookLanguage", rec.book_language},
        {"locator", locator_to_json(rec.locator)},
        {"quote", rec.quote},
        {"note", rec.note},
        {"color", rec.color},
        {"tags", rec.tags},
        {"createdAt", rec.created_at},
        {"updatedAt", rec.updated_at},
        {"deleted", rec.deleted},
    };
}

AnnotationRecord annotation_from_json(const Json& j) {
    AnnotationRecord rec;
    rec.id = j.value("id", std::string{});
    rec.book_id = j.value("bookId", std::string{});
    rec.edition_id = normalize_sha256_edition_id(j.value("editionId", std::string{}));
    rec.book_title = j.value("bookTitle", std::string{});
    if (j.contains("bookAuthors") && j["bookAuthors"].is_array()) {
        for (const auto& a : j["bookAuthors"]) {
            if (a.is_string()) rec.book_authors.push_back(a.get<std::string>());
        }
    }
    rec.book_language = j.value("bookLanguage", std::string{});
    if (j.contains("locator")) {
        rec.locator = locator_from_json(j["locator"]);
    } else {
        rec.locator.chapter_index = -1;
        rec.locator.block_id = -1;
        rec.locator.anchor_status = "unresolved";
    }
    rec.quote = j.value("quote", std::string{});
    rec.note = j.value("note", std::string{});
    rec.color = j.value("color", std::string{});
    if (j.contains("tags") && j["tags"].is_array()) {
        for (const auto& t : j["tags"]) {
            if (t.is_string()) rec.tags.push_back(t.get<std::string>());
        }
    }
    rec.created_at = j.value("createdAt", std::string{});
    rec.updated_at = j.value("updatedAt", std::string{});
    rec.deleted = j.value("deleted", false);
    return rec;
}

Json book_to_json(const SearchBookRecord& book) {
    Json chapters = Json::array();
    for (const auto& ch : book.chapters) {
        Json blocks = Json::array();
        for (const auto& blk : ch.blocks) {
            blocks.push_back(Json{
                {"blockId", blk.block_id},
                {"text", blk.text},
                {"cfi", blk.cfi},
                {"progression", blk.progression},
            });
        }
        chapters.push_back(Json{
            {"index", ch.index},
            {"id", ch.id},
            {"title", ch.title},
            {"href", ch.href},
            {"blocks", std::move(blocks)},
        });
    }
    return Json{
        {"bookId", book.book_id},
        {"editionId", book.edition_id.empty() ? book.book_id : book.edition_id},
        {"title", book.title},
        {"authors", book.authors},
        {"language", book.language},
        {"updatedAt", book.updated_at},
        {"chapters", std::move(chapters)},
    };
}

// Old snapshots wrote zero for every omitted coordinate. Retain the first use
// of each valid ID, including sparse ones, before filling ambiguous positions.
template<class Row>
void check_positions(std::vector<Row>& rows, std::int32_t Row::*field, const char* error, bool legacy) {
    std::unordered_set<std::int32_t> used;
    used.reserve(rows.size());
    bool repair = false;
    for (auto& row : rows) {
        auto& id = row.*field;
        if (id >= 0 && used.insert(id).second) continue;
        if (!legacy) throw RuntimeError(error);
        id = -1;
        repair = true;
    }
    if (!repair) return;
    std::int32_t next = 0;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        auto& id = rows[i].*field;
        if (id >= 0) continue;
        next = std::max(next, static_cast<std::int32_t>(i));
        while (!used.insert(next).second) ++next;
        id = next++;
    }
}

void check_book_positions(SearchBookRecord& book, bool legacy = false) {
    check_positions(book.chapters, &SearchBookChapter::index, "invalid_chapter_index", legacy);
    for (auto& chapter : book.chapters) {
        check_positions(chapter.blocks, &SearchBookBlock::block_id, "invalid_block_id", legacy);
    }
}

SearchBookRecord book_from_json(const Json& j) {
    SearchBookRecord book;
    book.book_id = j.value("bookId", std::string{});
    book.edition_id = normalize_sha256_edition_id(j.value("editionId", std::string{}));
    book.title = j.value("title", std::string{});
    if (j.contains("authors") && j["authors"].is_array()) {
        for (const auto& a : j["authors"]) {
            if (a.is_string()) book.authors.push_back(a.get<std::string>());
        }
    }
    book.language = j.value("language", std::string{});
    book.updated_at = j.value("updatedAt", std::string{});
    if (j.contains("chapters") && j["chapters"].is_array()) {
        for (const auto& chj : j["chapters"]) {
            if (!chj.is_object()) continue;
            SearchBookChapter ch;
            ch.index = chj.value("index", -1);
            ch.id = chj.value("id", std::string{});
            ch.title = chj.value("title", std::string{});
            ch.href = chj.value("href", std::string{});
            if (chj.contains("blocks") && chj["blocks"].is_array()) {
                for (const auto& bj : chj["blocks"]) {
                    if (!bj.is_object()) continue;
                    SearchBookBlock blk;
                    blk.block_id = bj.value("blockId", -1);
                    blk.text = bj.value("text", std::string{});
                    blk.cfi = bj.value("cfi", std::string{});
                    blk.progression = bj.value("progression", 0.0);
                    ch.blocks.push_back(std::move(blk));
                }
            }
            book.chapters.push_back(std::move(ch));
        }
    }
    check_book_positions(book, /*legacy=*/true);
    return book;
}

struct IndexedBlockDoc {
    std::uint64_t doc_id = 0;
    std::string book_id;
    std::string edition_id;
    std::string book_title;
    std::int32_t chapter_index = 0;
    std::string chapter_id;
    std::string chapter_title;
    std::string chapter_href;
    std::int32_t block_id = 0;
    std::string cfi;
    double progression = 0.0;
    std::string raw_text;
    std::vector<TokenSpan> spans;
    std::size_t approx_bytes = 0;
};

struct IndexedAnnotationDoc {
    std::string combined_text;
    std::vector<TokenSpan> spans;
    std::size_t approx_bytes = 0;
};

std::size_t estimate_spans_bytes(const std::vector<TokenSpan>& spans) {
    std::size_t bytes = spans.capacity() * sizeof(TokenSpan);
    for (const auto& s : spans) {
        bytes += s.norm.size() + s.exact.size();
    }
    return bytes;
}

struct MatchLocation {
    bool exact_matched = false;
    bool phrase_matched = false;
    std::int32_t utf16_start = 0;
    std::int32_t utf16_length = 0;
};

MatchLocation locate_match_in_spans(
    const std::vector<TokenSpan>& doc_spans,
    const std::vector<TokenSpan>& query_spans,
    bool accent_insensitive) {
    MatchLocation loc;
    if (doc_spans.empty() || query_spans.empty()) return loc;

    auto token_matches = [&](const TokenSpan& doc_tok, const TokenSpan& q_tok) {
        return accent_insensitive ? (doc_tok.norm == q_tok.norm) : (doc_tok.exact == q_tok.exact);
    };

    // Check every query token exists under the requested accent sensitivity.
    std::int32_t first_start = -1;
    std::int32_t first_len = 0;
    for (const auto& q : query_spans) {
        bool found = false;
        for (const auto& d : doc_spans) {
            if (token_matches(d, q)) {
                if (first_start < 0 || d.utf16_start < first_start) {
                    first_start = d.utf16_start;
                    first_len = d.utf16_length;
                }
                found = true;
                break;
            }
        }
        if (!found) return loc;
    }
    loc.exact_matched = true;
    loc.utf16_start = first_start >= 0 ? first_start : 0;
    loc.utf16_length = first_len;

    // Check consecutive phrase match for multi-token queries.
    if (query_spans.size() >= 2 && doc_spans.size() >= query_spans.size()) {
        for (std::size_t i = 0; i + query_spans.size() <= doc_spans.size(); ++i) {
            bool all = true;
            for (std::size_t j = 0; j < query_spans.size(); ++j) {
                if (!token_matches(doc_spans[i + j], query_spans[j])) {
                    all = false;
                    break;
                }
            }
            if (all) {
                loc.phrase_matched = true;
                loc.utf16_start = doc_spans[i].utf16_start;
                const auto& last = doc_spans[i + query_spans.size() - 1];
                loc.utf16_length = (last.utf16_start + last.utf16_length) - loc.utf16_start;
                break;
            }
        }
    }
    return loc;
}

double bm25_score(
    std::uint32_t tf,
    std::size_t doc_len,
    double avg_doc_len,
    std::size_t total_docs,
    std::size_t df) {
    if (tf == 0 || total_docs == 0 || df == 0) return 0.0;
    constexpr double k1 = 1.2;
    constexpr double b = 0.75;
    const double n = static_cast<double>(total_docs);
    const double d = static_cast<double>(df);
    const double idf = std::log(1.0 + (n - d + 0.5) / (d + 0.5));
    const double dl = static_cast<double>(std::max<std::size_t>(1, doc_len));
    const double avgdl = std::max(1.0, avg_doc_len);
    const double f = static_cast<double>(tf);
    return idf * ((f * (k1 + 1.0)) / (f + k1 * (1.0 - b + b * (dl / avgdl))));
}

struct WorkMetadata {
    std::string_view title;
    std::string_view author;
};

std::optional<std::size_t> take_length(std::string_view& input) {
    const auto colon = input.find(':');
    if (colon == std::string_view::npos || colon == 0) return std::nullopt;
    std::size_t length = 0;
    const auto end = input.data() + colon;
    const auto parsed = std::from_chars(input.data(), end, length);
    if (parsed.ec != std::errc{} || parsed.ptr != end) return std::nullopt;
    input.remove_prefix(colon + 1);
    return length;
}

// Reader sends UTF-16 code-unit counts, not UTF-8 byte offsets. Never split a scalar.
std::optional<std::string_view> take_work_field(
    std::string_view& input, std::size_t units, bool bounded) {
    const auto size = static_cast<std::int32_t>(input.size());
    std::int32_t offset = 0;
    while (units != 0 && offset < size) {
        UChar32 cp;
        U8_NEXT(input.data(), offset, size, cp);
        if (cp < 0 || static_cast<std::size_t>(U16_LENGTH(cp)) > units) return std::nullopt;
        units -= U16_LENGTH(cp);
    }
    if (units != 0 && !bounded) return std::nullopt;
    const auto field = input.substr(0, offset);
    input.remove_prefix(offset);
    return field;
}

std::optional<WorkMetadata> decode_work2(std::string_view input, bool bounded) {
    const auto title_length = take_length(input);
    if (!title_length) return std::nullopt;
    const auto title = take_work_field(input, *title_length, bounded);
    if (!title) return std::nullopt;
    if (bounded && input.empty()) return WorkMetadata{*title, {}};
    if (input.empty() || input.front() != '|') return std::nullopt;
    input.remove_prefix(1);
    const auto author_length = take_length(input);
    if (!author_length) {
        // A bounded ID can end inside the author's length prefix.
        if (bounded && input.find_first_not_of("0123456789") == std::string_view::npos) {
            return WorkMetadata{*title, {}};
        }
        return std::nullopt;
    }
    const auto author = take_work_field(input, *author_length, bounded);
    if (!author || !input.empty()) return std::nullopt;
    return WorkMetadata{*title, *author};
}

WorkMetadata edition_group_metadata(std::string_view group) {
    const bool work2 = group.starts_with("work2:");
    if (work2) {
        if (const auto work = decode_work2(group.substr(6), false)) return *work;
    }

    // Reader truncates only at a scalar boundary and appends '#'+16 hex digits.
    // Its longest scalar is four bytes, so a bounded ID occupies 253–256 bytes.
    const bool has_hash_suffix = group.size() > 17 && group[group.size() - 17] == '#' &&
        group.substr(group.size() - 16).find_first_not_of("0123456789abcdef") == std::string_view::npos;
    if (work2) {
        if (has_hash_suffix && group.size() >= 253) {
            group.remove_suffix(17);
            if (const auto work = decode_work2(group.substr(6), true)) return *work;
        }
        return {};
    }
    if (!group.starts_with("work:")) return {};
    if (has_hash_suffix) group.remove_suffix(17);
    group.remove_prefix(5);
    const auto bar = group.find('|');
    return {group.substr(0, bar), bar == std::string_view::npos ? std::string_view{} : group.substr(bar + 1)};
}

std::string optional_string(const Json& object, std::string_view key) {
    const auto field = object.find(key);
    return field != object.end() && field->is_string() ? field->get<std::string>() : std::string{};
}

enum class AnnotationSource { direct, sync, legacy };

struct StoredAnnotation {
    AnnotationRecord record;
    AnnotationSource source = AnnotationSource::direct;
};

using AnnotationRows = std::map<std::string, StoredAnnotation>;

struct OwnerPartition {
    bool loaded = false;
    bool has_initial_index = false;
    std::uint64_t generation = 0;
    std::optional<SyncAnnotationCheckpoint> synced_checkpoint{SyncAnnotationCheckpoint{}};
    std::optional<SyncAnnotationCheckpoint> checked_sync_checkpoint{SyncAnnotationCheckpoint{}};
    std::uint64_t next_doc_id = 1;
    std::map<std::string, SearchBookRecord> books;
    AnnotationRows annotations;

    // Resolve the catalog at read time: books.json stays the sole book commit
    // point, including when reopening a projection whose sync checkpoint is current.
    mutable std::unordered_map<std::string_view, const SearchBookRecord*> by_edition;

    const SearchBookRecord* synced_book(const StoredAnnotation& row) const {
        if (row.source != AnnotationSource::sync || books.empty()) return nullptr;
        if (by_edition.empty()) {
            by_edition.reserve(books.size());
            // Ordered book IDs give duplicate editions a deterministic first match.
            for (const auto& [_, book] : books) by_edition.try_emplace(book.edition_id, &book);
        }
        const auto& edition = row.record.edition_id;
        if (edition.empty()) return nullptr;
        if (const auto it = by_edition.find(edition); it != by_edition.end()) return it->second;
        return nullptr;
    }

    static const SearchBookChapter* synced_chapter(
        const SearchBookRecord* book,
        const AnnotationLocator& loc) {
        if (!book || book->chapters.empty()) return nullptr;
        if (loc.chapter_index >= 0) {
            for (const auto& ch : book->chapters) {
                if (ch.index == loc.chapter_index) return &ch;
            }
            return nullptr;
        }
        if (!loc.chapter_href.empty()) {
            const SearchBookChapter* unique_match = nullptr;
            for (const auto& ch : book->chapters) {
                if (ch.href == loc.chapter_href) {
                    if (unique_match) return nullptr;
                    unique_match = &ch;
                }
            }
            return unique_match;
        }
        return nullptr;
    }

    static void apply_synced_metadata(const SearchBookRecord* book, AnnotationRecord& rec) {
        if (!book) return;
        rec.book_id = book->book_id;
        rec.book_title = book->title;
        rec.book_authors = book->authors;
        rec.book_language = book->language;
        if (const auto* ch = synced_chapter(book, rec.locator)) {
            rec.locator.chapter_id = ch->id;
            rec.locator.chapter_title = ch->title;
            if (rec.locator.chapter_href.empty() && !ch->href.empty()) {
                rec.locator.chapter_href = ch->href;
            }
            rec.locator.anchor_status = effective_annotation_anchor_status(rec.locator);
        }
    }

    bool matches_book_filter(
        const StoredAnnotation& row,
        const SearchBookRecord* matched_book,
        std::string_view filter_book_id) const {
        if (filter_book_id.empty()) return true;
        if (matched_book) return matched_book->book_id == filter_book_id;
        if (row.record.book_id != filter_book_id) return false;
        if (row.source == AnnotationSource::sync) {
            // Do not attach a synced annotation to an indexed book that currently serves a
            // different edition under the same book ID (#155).
            if (const auto bit = books.find(std::string(filter_book_id)); bit != books.end()) {
                if (!row.record.edition_id.empty() && bit->second.edition_id != row.record.edition_id) {
                    return false;
                }
            }
        }
        return true;
    }

    // Book inverted index (separate from annotations per #29)
    std::unordered_map<std::uint64_t, IndexedBlockDoc> book_docs;
    std::unordered_map<std::string, std::vector<std::uint64_t>> book_doc_ids_by_book;
    std::unordered_map<std::string, std::unordered_map<std::uint64_t, std::uint32_t>> book_inverted;
    std::size_t total_book_tokens = 0;
    std::size_t book_docs_bytes = 0;

    // Annotation inverted index (populated only when annotation_indexing_enabled_)
    std::unordered_map<std::string, IndexedAnnotationDoc> annotation_docs;
    std::unordered_map<std::string, std::unordered_map<std::string, std::uint32_t>> annotation_inverted;
    std::size_t total_annotation_tokens = 0;
    std::size_t annotation_docs_bytes = 0;

    double last_initial_index_ms = 0.0;
    double last_incremental_update_ms = 0.0;

    std::size_t estimate_memory_bytes() const {
        std::size_t bytes = book_docs_bytes + annotation_docs_bytes;
        for (const auto& [term, postings] : book_inverted) {
            bytes += term.size() + postings.size() * (sizeof(std::uint64_t) + sizeof(std::uint32_t) + 16);
        }
        for (const auto& [term, postings] : annotation_inverted) {
            bytes += term.size() + postings.size() * (32 + sizeof(std::uint32_t) + 16);
        }
        return bytes;
    }

    void remove_book_from_index(const std::string& book_id) {
        // Both replacement and removal come here before changing the owning map.
        if (!by_edition.empty()) by_edition.clear();
        const auto it = book_doc_ids_by_book.find(book_id);
        if (it == book_doc_ids_by_book.end()) return;
        for (std::uint64_t doc_id : it->second) {
            const auto dit = book_docs.find(doc_id);
            if (dit == book_docs.end()) continue;
            const auto& doc = dit->second;
            total_book_tokens = (total_book_tokens >= doc.spans.size())
                ? (total_book_tokens - doc.spans.size()) : 0;
            book_docs_bytes = (book_docs_bytes >= doc.approx_bytes)
                ? (book_docs_bytes - doc.approx_bytes) : 0;
            std::unordered_set<std::string> seen_terms;
            for (const auto& sp : doc.spans) {
                if (!seen_terms.insert(sp.norm).second) continue;
                const auto pit = book_inverted.find(sp.norm);
                if (pit != book_inverted.end()) {
                    pit->second.erase(doc_id);
                    if (pit->second.empty()) book_inverted.erase(pit);
                }
            }
            book_docs.erase(dit);
        }
        book_doc_ids_by_book.erase(it);
    }

    std::size_t index_book(const SearchBookRecord& book) {
        remove_book_from_index(book.book_id);
        std::vector<std::uint64_t> doc_ids;
        const std::string eff_edition = book.edition_id.empty() ? book.book_id : book.edition_id;
        for (const auto& ch : book.chapters) {
            for (const auto& blk : ch.blocks) {
                IndexedBlockDoc doc;
                doc.doc_id = next_doc_id++;
                doc.book_id = book.book_id;
                doc.edition_id = eff_edition;
                doc.book_title = book.title;
                doc.chapter_index = ch.index;
                doc.chapter_id = ch.id;
                doc.chapter_title = ch.title;
                doc.chapter_href = ch.href;
                doc.block_id = blk.block_id;
                doc.cfi = blk.cfi;
                doc.progression = blk.progression;
                doc.raw_text = blk.text;

                const icu::UnicodeString ustr = icu::UnicodeString::fromUTF8(
                    icu::StringPiece(doc.raw_text.data(), static_cast<std::int32_t>(doc.raw_text.size())));
                doc.spans = extract_token_spans(ustr);
                doc.approx_bytes = sizeof(IndexedBlockDoc) + doc.raw_text.size() +
                    doc.book_id.size() + doc.edition_id.size() + doc.book_title.size() +
                    doc.chapter_id.size() + doc.chapter_title.size() + doc.chapter_href.size() +
                    doc.cfi.size() + estimate_spans_bytes(doc.spans);

                for (const auto& sp : doc.spans) {
                    book_inverted[sp.norm][doc.doc_id] += 1;
                }
                total_book_tokens += doc.spans.size();
                book_docs_bytes += doc.approx_bytes;
                doc_ids.push_back(doc.doc_id);
                book_docs.emplace(doc.doc_id, std::move(doc));
            }
        }
        const std::size_t count = doc_ids.size();
        book_doc_ids_by_book.emplace(book.book_id, std::move(doc_ids));
        return count;
    }

    void remove_annotation_from_index(const std::string& annotation_id) {
        const auto it = annotation_docs.find(annotation_id);
        if (it == annotation_docs.end()) return;
        const auto& doc = it->second;
        total_annotation_tokens = (total_annotation_tokens >= doc.spans.size())
            ? (total_annotation_tokens - doc.spans.size()) : 0;
        annotation_docs_bytes = (annotation_docs_bytes >= doc.approx_bytes)
            ? (annotation_docs_bytes - doc.approx_bytes) : 0;
        std::unordered_set<std::string> seen_terms;
        for (const auto& sp : doc.spans) {
            if (!seen_terms.insert(sp.norm).second) continue;
            const auto pit = annotation_inverted.find(sp.norm);
            if (pit != annotation_inverted.end()) {
                pit->second.erase(annotation_id);
                if (pit->second.empty()) annotation_inverted.erase(pit);
            }
        }
        annotation_docs.erase(it);
    }

    void index_annotation(const AnnotationRecord& rec) {
        remove_annotation_from_index(rec.id);
        if (rec.deleted) return;

        IndexedAnnotationDoc doc;
        if (!rec.quote.empty() && !rec.note.empty()) {
            doc.combined_text = rec.quote + "\n" + rec.note;
        } else if (!rec.quote.empty()) {
            doc.combined_text = rec.quote;
        } else {
            doc.combined_text = rec.note;
        }
        const icu::UnicodeString ustr = icu::UnicodeString::fromUTF8(
            icu::StringPiece(doc.combined_text.data(), static_cast<std::int32_t>(doc.combined_text.size())));
        doc.spans = extract_token_spans(ustr);
        doc.approx_bytes = sizeof(IndexedAnnotationDoc) + doc.combined_text.size() +
            rec.id.size() + estimate_spans_bytes(doc.spans);

        for (const auto& sp : doc.spans) {
            annotation_inverted[sp.norm][rec.id] += 1;
        }
        total_annotation_tokens += doc.spans.size();
        annotation_docs_bytes += doc.approx_bytes;
        annotation_docs.emplace(rec.id, std::move(doc));
    }
};

} // namespace

bool valid_search_owner_id(std::string_view id) noexcept {
    if (id.empty() || id.size() > 64) return false;
    if (id.front() == '.' || id.find("..") != std::string_view::npos) return false;
    constexpr std::string_view allowed = "abcdefghijklmnopqrstuvwxyz0123456789._-";
    return id.find_first_not_of(allowed) == std::string_view::npos;
}

bool valid_search_book_id(std::string_view id) noexcept {
    if (id.empty() || id.size() > 128) return false;
    if (id.front() == '.' || id.find("..") != std::string_view::npos) return false;
    for (char c : id) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == ':';
        if (!ok) return false;
    }
    return true;
}

bool parse_search_scope(std::string_view raw, SearchScope& out) noexcept {
    if (raw.empty() || raw == "all") {
        out = SearchScope::all;
        return true;
    }
    if (raw == "books" || raw == "book") {
        out = SearchScope::books;
        return true;
    }
    if (raw == "annotations" || raw == "annotation") {
        out = SearchScope::annotations;
        return true;
    }
    return false;
}

std::string_view search_scope_name(SearchScope scope) noexcept {
    switch (scope) {
        case SearchScope::all: return "all";
        case SearchScope::books: return "books";
        case SearchScope::annotations: return "annotations";
    }
    return "all";
}

std::string normalize_search_text(std::string_view utf8, bool accent_insensitive) {
    const icu::UnicodeString ustr = icu::UnicodeString::fromUTF8(
        icu::StringPiece(utf8.data(), static_cast<std::int32_t>(utf8.size())));
    return normalize_unicode_impl(ustr, accent_insensitive);
}

std::vector<std::string> tokenize_search_text(std::string_view utf8, bool accent_insensitive) {
    const icu::UnicodeString ustr = icu::UnicodeString::fromUTF8(
        icu::StringPiece(utf8.data(), static_cast<std::int32_t>(utf8.size())));
    const auto spans = extract_token_spans(ustr);
    std::vector<std::string> out;
    out.reserve(spans.size());
    for (const auto& sp : spans) {
        out.push_back(accent_insensitive ? sp.norm : sp.exact);
    }
    return out;
}

struct LibrarySearchStore::Impl {
    std::filesystem::path root_dir;
    bool annotation_indexing_enabled = true;
    mutable std::mutex mu;
    mutable std::unordered_map<std::string, OwnerPartition> owners;

    std::filesystem::path owner_domain_dir(std::string_view owner_id) const {
        return root_dir / "owners" / std::string(owner_id) / "search";
    }

    OwnerPartition& ensure_loaded_locked(std::string_view owner_id) const {
        if (!valid_search_owner_id(owner_id)) {
            throw RuntimeError("invalid_search_owner_id");
        }
        const std::string key(owner_id);
        if (const auto existing = owners.find(key); existing != owners.end() && existing->second.loaded) {
            return existing->second;
        }

        OwnerPartition part;
        const auto dir = owner_domain_dir(owner_id);
        std::uint64_t marker_gen = 0;
        try {
            if (const auto gen_raw = read_file_nofollow(dir / ".generation")) {
                marker_gen = std::stoull(*gen_raw);
            }
        } catch (...) {
            marker_gen = 0;
        }
        std::uint64_t books_gen = 0;
        if (const auto books_raw = read_file_nofollow(dir / "books.json")) {
            try {
                const Json root = Json::parse(*books_raw);
                if (root.is_object()) {
                    books_gen = root.value("generation", std::uint64_t{0});
                }
                if (root.is_object() && root.contains("books") && root["books"].is_array()) {
                    const auto t0 = clock_type::now();
                    for (const auto& bj : root["books"]) {
                        SearchBookRecord rec = book_from_json(bj);
                        if (!valid_search_book_id(rec.book_id)) continue;
                        if (rec.edition_id.empty()) rec.edition_id = rec.book_id;
                        part.index_book(rec);
                        part.books[rec.book_id] = std::move(rec);
                    }
                    if (!part.books.empty()) {
                        part.has_initial_index = true;
                        part.last_initial_index_ms = elapsed_ms(t0);
                    }
                }
            } catch (...) {
                throw RuntimeError("search_store_corrupt_books");
            }
        }
        std::uint64_t ann_gen = 0;
        if (const auto ann_raw = read_file_nofollow(dir / "annotations.json")) {
            try {
                const Json root = Json::parse(*ann_raw);
                bool legacy_projection = false;
                if (root.is_object()) {
                    ann_gen = root.value("generation", std::uint64_t{0});
                    legacy_projection = root.value("syncedSeq", std::uint64_t{0}) != 0;
                    const std::uint32_t projection_version =
                        root.value("syncProjectionVersion", std::uint32_t{1});
                    if (const auto checkpoint = root.find("syncCheckpoint"); checkpoint != root.end()) {
                        if (checkpoint->is_null()) {
                            part.synced_checkpoint.reset();
                        } else {
                            part.synced_checkpoint = SyncAnnotationCheckpoint{
                                checkpoint->at("seq").get<std::uint64_t>(),
                                checkpoint->at("eventSha256").get<std::string>()};
                        }
                    } else if (legacy_projection) {
                        part.synced_checkpoint.reset();
                    }
                    // S175 / S186 / S187: Replay from the sync journal once when upgrading pre-v4 projections
                    // so existing synced rows recover locator evidence, valid payload.createdAtMs, and full
                    // locator quotes without requiring a new edit or rewriting sync events.
                    if (projection_version < 4 &&
                        part.synced_checkpoint && part.synced_checkpoint->seq > 0) {
                        part.synced_checkpoint.reset();
                    }
                    part.checked_sync_checkpoint = part.synced_checkpoint;
                }
                if (root.is_object() && root.contains("annotations") && root["annotations"].is_array()) {
                    for (const auto& aj : root["annotations"]) {
                        AnnotationRecord rec = annotation_from_json(aj);
                        if (!valid_annotation_id(rec.id)) continue;
                        if (rec.edition_id.empty()) rec.edition_id = rec.book_id;
                        auto source = legacy_projection ? AnnotationSource::legacy : AnnotationSource::direct;
                        if (const auto derived = aj.find("syncDerived"); derived != aj.end()) {
                            source = derived->is_null() ? AnnotationSource::legacy
                                : (derived->get<bool>() ? AnnotationSource::sync : AnnotationSource::direct);
                        }
                        // Repair legacy sync projections that stored paragraph fragments in chapterId (#159)
                        // without rewriting directly indexed annotations.
                        if (source == AnnotationSource::sync &&
                            aj.contains("locator") && aj["locator"].is_object() &&
                            !aj["locator"].contains("fragment") &&
                            !rec.locator.chapter_id.empty()) {
                            rec.locator.fragment = std::move(rec.locator.chapter_id);
                            rec.locator.chapter_id.clear();
                        }
                        rec.locator.anchor_status = effective_annotation_anchor_status(rec.locator);
                        if (annotation_indexing_enabled && !rec.deleted) {
                            part.index_annotation(rec);
                        }
                        const auto id = rec.id;
                        part.annotations.insert_or_assign(id, StoredAnnotation{std::move(rec), source});
                    }
                }
            } catch (...) {
                throw RuntimeError("search_store_corrupt_annotations");
            }
        }
        part.generation = std::max({marker_gen, books_gen, ann_gen});
        part.loaded = true;
        auto [it, _] = owners.insert_or_assign(key, std::move(part));
        return it->second;
    }

    void write_generation_marker_best_effort(const std::filesystem::path& dir, std::uint64_t gen) const noexcept {
        try {
            write_file_atomic_0600(dir, ".generation", std::to_string(gen) + "\n");
        } catch (...) {
        }
    }

    void persist_books_stage_locked(
        std::string_view owner_id,
        const std::map<std::string, SearchBookRecord>& current_books,
        std::uint64_t next_gen,
        const std::map<std::string, SearchBookRecord>& upserts,
        std::string_view removed_id = {}) const {
        const auto dir = owner_domain_dir(owner_id);
        Json arr = Json::array();
        for (const auto& [id, book] : current_books) {
            if (!removed_id.empty() && id == removed_id) continue;
            if (const auto ov = upserts.find(id); ov != upserts.end()) {
                arr.push_back(book_to_json(ov->second));
            } else {
                arr.push_back(book_to_json(book));
            }
        }
        for (const auto& [id, book] : upserts) {
            if (!current_books.contains(id) && (removed_id.empty() || id != removed_id)) {
                arr.push_back(book_to_json(book));
            }
        }
        Json root{
            {"version", 1},
            {"ownerId", std::string(owner_id)},
            {"generation", next_gen},
            {"books", std::move(arr)},
        };
        write_file_atomic_0600(dir, "books.json", root.dump(2) + "\n");
    }

    void persist_annotations_stage_locked(
        std::string_view owner_id,
        const AnnotationRows& current_annotations,
        std::uint64_t next_gen,
        const std::optional<SyncAnnotationCheckpoint>& checkpoint,
        const AnnotationRows& upserts,
        bool rebuild = false) const {
        const auto dir = owner_domain_dir(owner_id);
        Json arr = Json::array();
        const auto append = [&](const StoredAnnotation& row) {
            auto json = annotation_to_json(row.record);
            json["syncDerived"] = row.source == AnnotationSource::legacy ? Json(nullptr)
                : Json(row.source == AnnotationSource::sync);
            arr.push_back(std::move(json));
        };
        for (const auto& [id, row] : current_annotations) {
            if (const auto ov = upserts.find(id); ov != upserts.end()) {
                append(ov->second);
            } else if (!rebuild || row.source != AnnotationSource::sync) {
                append(row);
            }
        }
        for (const auto& [id, row] : upserts) {
            if (!current_annotations.contains(id)) append(row);
        }
        Json root{
            {"version", 1},
            {"syncProjectionVersion", 4},
            {"ownerId", std::string(owner_id)},
            {"generation", next_gen},
            {"syncCheckpoint", checkpoint ? Json{{"seq", checkpoint->seq},
                {"eventSha256", checkpoint->event_sha256}} : Json(nullptr)},
            {"annotations", std::move(arr)},
        };
        write_file_atomic_0600(dir, "annotations.json", root.dump(2) + "\n");
    }
};

LibrarySearchStore::LibrarySearchStore(
    std::filesystem::path root_dir,
    bool annotation_indexing_enabled)
    : impl_(std::make_unique<Impl>()) {
    if (root_dir.empty()) throw RuntimeError("invalid_search_store_path");
    ensure_dir_0700(root_dir);
    ensure_dir_0700(root_dir / "owners");
    impl_->root_dir = std::move(root_dir);
    impl_->annotation_indexing_enabled = annotation_indexing_enabled;
}

LibrarySearchStore::~LibrarySearchStore() = default;

const std::filesystem::path& LibrarySearchStore::root() const noexcept {
    return impl_->root_dir;
}

bool LibrarySearchStore::annotation_indexing_enabled() const noexcept {
    return impl_->annotation_indexing_enabled;
}

IndexMutationResult LibrarySearchStore::upsert_book(
    std::string_view owner_id,
    const SearchBookRecord& book) {
    if (!valid_search_book_id(book.book_id)) {
        throw RuntimeError("invalid_book_id");
    }
    std::lock_guard<std::mutex> lock(impl_->mu);
    auto& part = impl_->ensure_loaded_locked(owner_id);
    const auto t0 = clock_type::now();

    const bool is_initial = !part.has_initial_index && part.books.empty();
    SearchBookRecord normalized = book;
    check_book_positions(normalized);
    if (normalized.edition_id.empty()) normalized.edition_id = normalized.book_id;
    normalized.edition_id = normalize_sha256_edition_id(normalized.edition_id);
    if (normalized.updated_at.empty()) normalized.updated_at = now_utc_iso8601();

    const std::uint64_t next_gen = part.generation + 1;
    std::map<std::string, SearchBookRecord> upserts;
    upserts.emplace(normalized.book_id, normalized);
    impl_->persist_books_stage_locked(owner_id, part.books, next_gen, upserts);

    const std::size_t blocks = part.index_book(normalized);
    part.books[normalized.book_id] = normalized;
    part.generation = next_gen;
    impl_->write_generation_marker_best_effort(impl_->owner_domain_dir(owner_id), next_gen);

    const double ms = elapsed_ms(t0);
    if (is_initial) {
        part.has_initial_index = true;
        part.last_initial_index_ms = ms;
    } else {
        part.last_incremental_update_ms = ms;
    }

    IndexMutationResult res;
    res.owner_id = std::string(owner_id);
    res.id = normalized.book_id;
    res.edition_id = normalized.edition_id;
    res.index_mode = is_initial ? "initial" : "incremental";
    res.indexing_ms = ms;
    res.block_count = blocks;
    res.book_count = part.books.size();
    res.annotation_count = part.annotations.size();
    res.indexed_terms = part.book_inverted.size();
    res.index_memory_bytes = part.estimate_memory_bytes();
    res.generation = part.generation;
    res.removed = false;
    return res;
}

IndexMutationResult LibrarySearchStore::upsert_books_batch(
    std::string_view owner_id,
    const std::vector<SearchBookRecord>& books) {
    for (const auto& book : books) {
        if (!valid_search_book_id(book.book_id)) {
            throw RuntimeError("invalid_book_id");
        }
    }
    std::lock_guard<std::mutex> lock(impl_->mu);
    auto& part = impl_->ensure_loaded_locked(owner_id);
    const auto t0 = clock_type::now();

    const bool is_initial = !part.has_initial_index && part.books.empty();
    std::map<std::string, SearchBookRecord> upserts;
    std::string last_id;
    std::string last_edition;
    for (const auto& book : books) {
        SearchBookRecord normalized = book;
        check_book_positions(normalized);
        if (normalized.edition_id.empty()) normalized.edition_id = normalized.book_id;
        normalized.edition_id = normalize_sha256_edition_id(normalized.edition_id);
        if (normalized.updated_at.empty()) normalized.updated_at = now_utc_iso8601();
        last_id = normalized.book_id;
        last_edition = normalized.edition_id;
        if (!upserts.try_emplace(last_id, std::move(normalized)).second) {
            throw RuntimeError("duplicate_book_id");
        }
    }
    const std::uint64_t next_gen = part.generation + 1;
    impl_->persist_books_stage_locked(owner_id, part.books, next_gen, upserts);

    std::size_t total_blocks = 0;
    for (auto& [id, normalized] : upserts) {
        total_blocks += part.index_book(normalized);
        part.books.insert_or_assign(id, std::move(normalized));
    }
    part.generation = next_gen;
    impl_->write_generation_marker_best_effort(impl_->owner_domain_dir(owner_id), next_gen);

    const double ms = elapsed_ms(t0);
    if (is_initial && !part.books.empty()) {
        part.has_initial_index = true;
        part.last_initial_index_ms = ms;
    } else {
        part.last_incremental_update_ms = ms;
    }

    IndexMutationResult res;
    res.owner_id = std::string(owner_id);
    res.id = last_id;
    res.edition_id = last_edition;
    res.index_mode = is_initial ? "initial" : "incremental";
    res.indexing_ms = ms;
    res.block_count = total_blocks;
    res.book_count = part.books.size();
    res.annotation_count = part.annotations.size();
    res.indexed_terms = part.book_inverted.size();
    res.index_memory_bytes = part.estimate_memory_bytes();
    res.generation = part.generation;
    res.removed = false;
    return res;
}

std::optional<IndexMutationResult> LibrarySearchStore::remove_book(
    std::string_view owner_id,
    std::string_view book_id) {
    if (!valid_search_book_id(book_id)) {
        throw RuntimeError("invalid_book_id");
    }
    std::lock_guard<std::mutex> lock(impl_->mu);
    auto& part = impl_->ensure_loaded_locked(owner_id);
    const auto t0 = clock_type::now();
    const std::string key(book_id);
    const auto it = part.books.find(key);
    if (it == part.books.end()) return std::nullopt;

    const std::string edition_id = it->second.edition_id;
    const std::uint64_t next_gen = part.generation + 1;
    const std::map<std::string, SearchBookRecord> empty_upserts;
    impl_->persist_books_stage_locked(owner_id, part.books, next_gen, empty_upserts, key);

    part.remove_book_from_index(key);
    part.books.erase(it);
    part.generation = next_gen;
    impl_->write_generation_marker_best_effort(impl_->owner_domain_dir(owner_id), next_gen);

    const double ms = elapsed_ms(t0);
    part.last_incremental_update_ms = ms;

    IndexMutationResult res;
    res.owner_id = std::string(owner_id);
    res.id = key;
    res.edition_id = edition_id;
    res.index_mode = "incremental";
    res.indexing_ms = ms;
    res.block_count = part.book_docs.size();
    res.book_count = part.books.size();
    res.annotation_count = part.annotations.size();
    res.indexed_terms = part.book_inverted.size();
    res.index_memory_bytes = part.estimate_memory_bytes();
    res.generation = part.generation;
    res.removed = true;
    return res;
}

std::vector<SearchBookSummary> LibrarySearchStore::list_books(std::string_view owner_id) const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    const auto& part = impl_->ensure_loaded_locked(owner_id);
    std::vector<SearchBookSummary> out;
    out.reserve(part.books.size());
    for (const auto& [id, book] : part.books) {
        SearchBookSummary s;
        s.book_id = book.book_id;
        s.edition_id = book.edition_id.empty() ? book.book_id : book.edition_id;
        s.title = book.title;
        s.authors = book.authors;
        s.language = book.language;
        s.chapter_count = book.chapters.size();
        for (const auto& ch : book.chapters) s.block_count += ch.blocks.size();
        s.updated_at = book.updated_at;
        out.push_back(std::move(s));
    }
    return out;
}

IndexMutationResult LibrarySearchStore::upsert_annotation(
    std::string_view owner_id,
    const AnnotationRecord& annotation) {
    if (!valid_annotation_id(annotation.id)) {
        throw RuntimeError("invalid_annotation_id");
    }
    if (!valid_search_book_id(annotation.book_id)) {
        throw RuntimeError("invalid_book_id");
    }
    std::lock_guard<std::mutex> lock(impl_->mu);
    auto& part = impl_->ensure_loaded_locked(owner_id);
    const auto t0 = clock_type::now();

    AnnotationRecord normalized = annotation;
    if (normalized.edition_id.empty()) normalized.edition_id = normalized.book_id;
    normalized.edition_id = normalize_sha256_edition_id(normalized.edition_id);
    if (normalized.created_at.empty()) normalized.created_at = now_utc_iso8601();
    if (normalized.updated_at.empty()) normalized.updated_at = normalized.created_at;
    normalized.locator.anchor_status = effective_annotation_anchor_status(normalized.locator);

    const std::uint64_t next_gen = part.generation + 1;
    AnnotationRows upserts;
    auto id = normalized.id;
    upserts.emplace(id, StoredAnnotation{std::move(normalized)});
    impl_->persist_annotations_stage_locked(owner_id, part.annotations, next_gen, part.synced_checkpoint, upserts);

    const auto& current = part.annotations.insert_or_assign(id, std::move(upserts.begin()->second)).first->second.record;
    if (impl_->annotation_indexing_enabled) {
        part.index_annotation(current);
    }
    part.generation = next_gen;
    impl_->write_generation_marker_best_effort(impl_->owner_domain_dir(owner_id), next_gen);

    const double ms = elapsed_ms(t0);
    part.last_incremental_update_ms = ms;

    IndexMutationResult res;
    res.owner_id = std::string(owner_id);
    res.id = current.id;
    res.edition_id = current.edition_id;
    res.index_mode = "incremental";
    res.indexing_ms = ms;
    res.block_count = part.book_docs.size();
    res.book_count = part.books.size();
    res.annotation_count = part.annotations.size();
    res.indexed_terms = part.book_inverted.size() + part.annotation_inverted.size();
    res.index_memory_bytes = part.estimate_memory_bytes();
    res.generation = part.generation;
    res.removed = current.deleted;
    return res;
}

std::optional<IndexMutationResult> LibrarySearchStore::delete_annotation(
    std::string_view owner_id,
    std::string_view annotation_id) {
    if (!valid_annotation_id(annotation_id)) {
        throw RuntimeError("invalid_annotation_id");
    }
    std::lock_guard<std::mutex> lock(impl_->mu);
    auto& part = impl_->ensure_loaded_locked(owner_id);
    const auto t0 = clock_type::now();
    const std::string key(annotation_id);
    const auto it = part.annotations.find(key);
    if (it == part.annotations.end()) return std::nullopt;

    auto deleted_row = it->second;
    deleted_row.record.deleted = true;
    deleted_row.record.updated_at = now_utc_iso8601();
    const std::uint64_t next_gen = part.generation + 1;
    AnnotationRows upserts;
    upserts.emplace(key, std::move(deleted_row));
    impl_->persist_annotations_stage_locked(owner_id, part.annotations, next_gen, part.synced_checkpoint, upserts);

    it->second = std::move(upserts.begin()->second);
    if (impl_->annotation_indexing_enabled) {
        part.remove_annotation_from_index(key);
    }
    part.generation = next_gen;
    impl_->write_generation_marker_best_effort(impl_->owner_domain_dir(owner_id), next_gen);

    const double ms = elapsed_ms(t0);
    part.last_incremental_update_ms = ms;

    IndexMutationResult res;
    res.owner_id = std::string(owner_id);
    res.id = key;
    res.edition_id = it->second.record.edition_id;
    res.index_mode = "incremental";
    res.indexing_ms = ms;
    res.block_count = part.book_docs.size();
    res.book_count = part.books.size();
    res.annotation_count = part.annotations.size();
    res.indexed_terms = part.book_inverted.size() + part.annotation_inverted.size();
    res.index_memory_bytes = part.estimate_memory_bytes();
    res.generation = part.generation;
    res.removed = true;
    return res;
}

std::size_t LibrarySearchStore::sync_annotations_from(std::string_view owner_id, SyncStore& sync_store) {
    std::lock_guard<std::mutex> lock(impl_->mu);
    auto& part = impl_->ensure_loaded_locked(owner_id);
    auto delta = sync_store.snapshot_annotations_since(owner_id, part.checked_sync_checkpoint);

    AnnotationRows upserts;
    for (const auto& item : delta.items) {
        const std::string ann_id = valid_annotation_id(item.sync_id)
            ? item.sync_id
            : ("sync-" + sha256_prefix_32(item.sync_id));

        AnnotationRecord rec;
        rec.locator.chapter_index = -1;
        rec.locator.block_id = -1;
        rec.locator.anchor_status = "unresolved";
        if (const auto existing = part.annotations.find(ann_id); existing != part.annotations.end()) {
            const auto source = existing->second.source;
            // Only the first replay can infer provenance for overlapping legacy rows.
            if (source == AnnotationSource::direct ||
                (source == AnnotationSource::legacy && part.synced_checkpoint)) continue;
        }
        rec.id = ann_id;
        rec.deleted = item.deleted;
        Json payload = Json::parse(item.payload_json, nullptr, false);
        if (!payload.is_object()) payload = Json::object();

        const std::int64_t created_ms = resolve_annotation_created_ms(item, payload);
        const std::int64_t updated_ms = item.client_updated_at_ms > 0
            ? item.client_updated_at_ms : item.server_received_at_ms;
        const std::string created_iso = created_ms > 0 ? format_epoch_ms_iso8601(created_ms) : now_utc_iso8601();
        const std::string updated_iso = updated_ms > 0 ? format_epoch_ms_iso8601(updated_ms) : now_utc_iso8601();
        rec.created_at = created_iso;
        rec.updated_at = updated_iso;

        std::string pub_id;
        std::string loc_sha;
        std::string loc_href;
        std::string loc_frag;
        std::string loc_quote;
        std::string raw_reader_locator_json;
        Json loc_json;
        if (payload.contains("locatorJson") && payload["locatorJson"].is_string()) {
            const std::string candidate = payload["locatorJson"].get<std::string>();
            const Json lj = Json::parse(candidate, nullptr, false);
            if (lj.is_object()) {
                raw_reader_locator_json = candidate;
                pub_id = optional_string(lj, "pub");
                loc_sha = normalize_sha256_edition_id(optional_string(lj, "sha"));
                loc_href = optional_string(lj, "href");
                loc_frag = optional_string(lj, "frag");
                loc_quote = optional_string(lj, "q");
                loc_json = lj;
            }
        }
        const std::string norm_item_sha = normalize_sha256_edition_id(item.book_sha256);

        if (!item.deleted || rec.book_id.empty()) {
            // Persist the fallback independently of exact edition matches, which
            // can appear or disappear without another Reader event.
            const std::string known_sha = !norm_item_sha.empty()
                ? norm_item_sha
                : (is_sha256_hex(loc_sha) ? loc_sha : std::string{});
            auto edition_compatible = [&](const SearchBookRecord& candidate) {
                return known_sha.empty() || candidate.edition_id == known_sha;
            };

            const SearchBookRecord* matched_book = nullptr;
            if (!pub_id.empty()) {
                if (const auto bit = part.books.find(pub_id);
                    bit != part.books.end() && edition_compatible(bit->second)) {
                    matched_book = &bit->second;
                }
            }
            if (!matched_book && !item.edition_group_id.empty()) {
                if (const auto bit = part.books.find(item.edition_group_id);
                    bit != part.books.end() && edition_compatible(bit->second)) {
                    matched_book = &bit->second;
                }
            }

            if (matched_book) {
                rec.book_id = matched_book->book_id;
                rec.edition_id = !norm_item_sha.empty()
                    ? norm_item_sha
                    : (!loc_sha.empty() ? loc_sha : matched_book->edition_id);
                rec.book_title = matched_book->title;
                rec.book_authors = matched_book->authors;
                rec.book_language = matched_book->language;
            } else {
                if (!pub_id.empty() && valid_search_book_id(pub_id)) {
                    rec.book_id = pub_id;
                } else if (!norm_item_sha.empty() && valid_search_book_id(norm_item_sha)) {
                    rec.book_id = norm_item_sha;
                } else if (!item.edition_group_id.empty() && valid_search_book_id(item.edition_group_id)) {
                    rec.book_id = item.edition_group_id;
                } else {
                    const std::string seed = !item.edition_group_id.empty() ? item.edition_group_id : ann_id;
                    rec.book_id = "sync-work-" + sha256_prefix_32(seed);
                }
                rec.edition_id = !norm_item_sha.empty()
                    ? norm_item_sha
                    : (!loc_sha.empty() ? loc_sha : normalize_sha256_edition_id(rec.book_id));
                const auto [title, author] = edition_group_metadata(item.edition_group_id);
                rec.book_title = title.empty() ? item.edition_group_id : std::string(title);
                rec.book_authors.clear();
                if (!author.empty()) rec.book_authors.emplace_back(author);
                rec.book_language.clear();
            }
        }

        if (!item.deleted || !payload.empty()) {
            rec.note = optional_string(payload, "noteText");
            rec.color = optional_string(payload, "colorHex");

            AnnotationLocator loc;
            loc.chapter_href = loc_href;
            loc.fragment = loc_frag;
            loc.chapter_index = payload.contains("spineIndex") && payload["spineIndex"].is_number_integer()
                ? payload["spineIndex"].get<std::int32_t>() : -1;
            loc.block_id = payload.contains("blockIndex") && payload["blockIndex"].is_number_integer()
                ? payload["blockIndex"].get<std::int32_t>() : -1;
            loc.utf16_start = payload.contains("startOffset") && payload["startOffset"].is_number_integer()
                ? payload["startOffset"].get<std::int32_t>() : 0;
            loc.utf16_end = payload.contains("endOffset") && payload["endOffset"].is_number_integer()
                ? payload["endOffset"].get<std::int32_t>() : 0;
            loc.anchor_status = effective_annotation_anchor_status(loc);
            loc.reader_locator_json = std::move(raw_reader_locator_json);

            rec.quote = optional_string(payload, "quote");
            if (rec.quote.empty()) {
                rec.quote = std::move(loc_quote);
            } else if (!loc_quote.empty() &&
                       loc.utf16_start >= 0 && loc.utf16_end > loc.utf16_start &&
                       locator_anchor_consistent(loc_json, loc, loc_sha, norm_item_sha) &&
                       locator_preview_matches_utf16(
                           loc_quote,
                           static_cast<std::size_t>(loc.utf16_end - loc.utf16_start),
                           rec.quote)) {
                rec.quote = std::move(loc_quote);
            }
            rec.locator = std::move(loc);
        }

        upserts.insert_or_assign(ann_id, StoredAnnotation{std::move(rec), AnnotationSource::sync});
    }

    if (upserts.empty() && !delta.rebuild) {
        part.checked_sync_checkpoint = std::move(delta.checkpoint);
        return 0;
    }

    const std::uint64_t next_gen = part.generation + 1;
    std::optional<SyncAnnotationCheckpoint> checkpoint(std::move(delta.checkpoint));
    impl_->persist_annotations_stage_locked(owner_id, part.annotations, next_gen, checkpoint, upserts, delta.rebuild);

    // Do not change any live rows or index entries until annotations.json is committed.
    if (delta.rebuild) {
        for (auto it = part.annotations.begin(); it != part.annotations.end();) {
            if (it->second.source == AnnotationSource::sync && !upserts.contains(it->first)) {
                part.remove_annotation_from_index(it->first);
                it = part.annotations.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& [id, row] : upserts) {
        if (impl_->annotation_indexing_enabled) part.index_annotation(row.record);
        part.annotations.insert_or_assign(id, std::move(row));
    }
    part.generation = next_gen;
    part.synced_checkpoint = std::move(checkpoint);
    part.checked_sync_checkpoint = part.synced_checkpoint;
    impl_->write_generation_marker_best_effort(impl_->owner_domain_dir(owner_id), next_gen);
    return upserts.size();
}

std::vector<AnnotationRecord> LibrarySearchStore::list_annotations(
    std::string_view owner_id,
    std::string_view book_id,
    std::string_view edition_id,
    bool include_deleted) const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    const auto& part = impl_->ensure_loaded_locked(owner_id);
    const std::string norm_edition_filter = normalize_sha256_edition_id(edition_id);
    std::vector<AnnotationRecord> out;
    out.reserve(part.annotations.size());
    for (const auto& [_, row] : part.annotations) {
        const auto& rec = row.record;
        if (rec.deleted && !include_deleted) continue;
        if (!norm_edition_filter.empty() &&
            normalize_sha256_edition_id(rec.edition_id) != norm_edition_filter) continue;
        const auto* book = part.synced_book(row);
        if (!part.matches_book_filter(row, book, book_id)) continue;
        auto& result = out.emplace_back(rec);
        OwnerPartition::apply_synced_metadata(book, result);
    }
    return out;
}

AnnotationExportResult LibrarySearchStore::export_annotations(
    std::string_view owner_id,
    const AnnotationExportOptions& options) const {
    const auto all = list_annotations(owner_id, options.book_id, options.edition_id, options.include_deleted);
    AnnotationExportOptions scoped = options;
    scoped.owner_id = std::string(owner_id);
    return render_annotations_export(all, scoped);
}

SearchQueryResponse LibrarySearchStore::search(
    std::string_view owner_id,
    const SearchQueryRequest& request) const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    const auto& part = impl_->ensure_loaded_locked(owner_id);
    const auto t0 = clock_type::now();

    const icu::UnicodeString q_ustr = icu::UnicodeString::fromUTF8(
        icu::StringPiece(request.query.data(), static_cast<std::int32_t>(request.query.size())));
    if (static_cast<std::size_t>(q_ustr.countChar32()) > max_search_query_code_points) {
        throw RuntimeError("search_query_too_long");
    }
    const auto q_spans = extract_token_spans(q_ustr);

    std::size_t limit = request.limit == 0 ? default_search_limit : request.limit;
    if (limit > max_search_limit) limit = max_search_limit;

    SearchQueryResponse resp;
    resp.owner_id = std::string(owner_id);
    resp.query = request.query;
    resp.scope = std::string(search_scope_name(request.scope));
    resp.accent_insensitive = request.accent_insensitive;
    resp.limit = limit;
    resp.offset = request.offset;
    resp.generation = part.generation;
    resp.index_memory_bytes = part.estimate_memory_bytes();

    if (q_spans.empty()) {
        resp.query_time_ms = elapsed_ms(t0);
        return resp;
    }

    // Deduplicate normalized query terms for posting intersection.
    std::vector<std::string> unique_terms;
    unique_terms.reserve(q_spans.size());
    std::unordered_set<std::string> seen_q;
    for (const auto& sp : q_spans) {
        if (seen_q.insert(sp.norm).second) {
            unique_terms.push_back(sp.norm);
        }
    }

    std::vector<SearchHit> all_hits;

    // 1. Search books index if scope allows.
    if (request.scope == SearchScope::all || request.scope == SearchScope::books) {
        const std::size_t total_docs = part.book_docs.size();
        if (total_docs > 0) {
            std::vector<const std::unordered_map<std::uint64_t, std::uint32_t>*> postings_list;
            postings_list.reserve(unique_terms.size());
            bool all_present = true;
            for (const auto& term : unique_terms) {
                const auto it = part.book_inverted.find(term);
                if (it == part.book_inverted.end() || it->second.empty()) {
                    all_present = false;
                    break;
                }
                postings_list.push_back(&it->second);
            }
            if (all_present) {
                std::sort(postings_list.begin(), postings_list.end(),
                    [](const auto* a, const auto* b) { return a->size() < b->size(); });
                const double avg_dl = static_cast<double>(part.total_book_tokens) / static_cast<double>(total_docs);

                for (const auto& [doc_id, _tf0] : *postings_list.front()) {
                    bool in_all = true;
                    for (std::size_t i = 1; i < postings_list.size(); ++i) {
                        if (!postings_list[i]->contains(doc_id)) {
                            in_all = false;
                            break;
                        }
                    }
                    if (!in_all) continue;

                    const auto dit = part.book_docs.find(doc_id);
                    if (dit == part.book_docs.end()) continue;
                    const auto& doc = dit->second;
                    if (!request.book_id.empty() && doc.book_id != request.book_id) continue;
                    if (!request.edition_id.empty() &&
                        normalize_sha256_edition_id(doc.edition_id) != normalize_sha256_edition_id(request.edition_id)) continue;

                    const auto match = locate_match_in_spans(doc.spans, q_spans, request.accent_insensitive);
                    if (!match.exact_matched) continue;

                    double score = 0.0;
                    for (const auto& term : unique_terms) {
                        const auto& pmap = part.book_inverted.at(term);
                        const std::uint32_t tf = pmap.at(doc_id);
                        score += bm25_score(tf, doc.spans.size(), avg_dl, total_docs, pmap.size());
                    }
                    if (match.phrase_matched) score *= 1.5;

                    const icu::UnicodeString doc_ustr = icu::UnicodeString::fromUTF8(
                        icu::StringPiece(doc.raw_text.data(), static_cast<std::int32_t>(doc.raw_text.size())));
                    SearchHit hit;
                    hit.kind = "book";
                    hit.id = doc.book_id + ":" + std::to_string(doc.chapter_index) + ":" + std::to_string(doc.block_id);
                    hit.book_id = doc.book_id;
                    hit.edition_id = doc.edition_id;
                    hit.book_title = doc.book_title;
                    hit.chapter_index = doc.chapter_index;
                    hit.chapter_id = doc.chapter_id;
                    hit.chapter_title = doc.chapter_title;
                    hit.chapter_href = doc.chapter_href;
                    hit.block_id = doc.block_id;
                    hit.utf16_start = match.utf16_start;
                    hit.utf16_end = match.utf16_start + match.utf16_length;
                    hit.match_offset_utf16 = match.utf16_start;
                    hit.match_length_utf16 = match.utf16_length;
                    hit.cfi = doc.cfi;
                    hit.progression = doc.progression;
                    const auto snip = build_snippet_utf8(doc_ustr, match.utf16_start, match.utf16_length);
                    hit.snippet = snip.text;
                    hit.snippet_match_offset_utf16 = snip.match_offset_utf16;
                    hit.snippet_match_length_utf16 = snip.match_length_utf16;
                    hit.snippet_match_truncated = snip.match_truncated;
                    hit.score = score;
                    all_hits.push_back(std::move(hit));
                }
            }
        }
    }

    // 2. Search annotations index if enabled and scope allows.
    if (impl_->annotation_indexing_enabled &&
        (request.scope == SearchScope::all || request.scope == SearchScope::annotations)) {
        const std::size_t total_docs = part.annotation_docs.size();
        if (total_docs > 0) {
            std::vector<const std::unordered_map<std::string, std::uint32_t>*> postings_list;
            postings_list.reserve(unique_terms.size());
            bool all_present = true;
            for (const auto& term : unique_terms) {
                const auto it = part.annotation_inverted.find(term);
                if (it == part.annotation_inverted.end() || it->second.empty()) {
                    all_present = false;
                    break;
                }
                postings_list.push_back(&it->second);
            }
            if (all_present) {
                std::sort(postings_list.begin(), postings_list.end(),
                    [](const auto* a, const auto* b) { return a->size() < b->size(); });
                const double avg_dl = static_cast<double>(part.total_annotation_tokens) / static_cast<double>(total_docs);

                for (const auto& [ann_id, _tf0] : *postings_list.front()) {
                    bool in_all = true;
                    for (std::size_t i = 1; i < postings_list.size(); ++i) {
                        if (!postings_list[i]->contains(ann_id)) {
                            in_all = false;
                            break;
                        }
                    }
                    if (!in_all) continue;

                    const auto dit = part.annotation_docs.find(ann_id);
                    if (dit == part.annotation_docs.end()) continue;
                    const auto& doc = dit->second;
                    const auto& row = part.annotations.at(ann_id);
                    const auto& rec = row.record;
                    if (!request.edition_id.empty() &&
                        normalize_sha256_edition_id(rec.edition_id) != normalize_sha256_edition_id(request.edition_id)) continue;
                    const auto* book = part.synced_book(row);
                    if (!part.matches_book_filter(row, book, request.book_id)) continue;
                    const auto& book_id = book ? book->book_id : rec.book_id;

                    const auto match = locate_match_in_spans(doc.spans, q_spans, request.accent_insensitive);
                    if (!match.exact_matched) continue;

                    double score = 0.0;
                    for (const auto& term : unique_terms) {
                        const auto& pmap = part.annotation_inverted.at(term);
                        const std::uint32_t tf = pmap.at(ann_id);
                        score += bm25_score(tf, doc.spans.size(), avg_dl, total_docs, pmap.size());
                    }
                    if (match.phrase_matched) score *= 1.5;

                    const icu::UnicodeString doc_ustr = icu::UnicodeString::fromUTF8(
                        icu::StringPiece(doc.combined_text.data(), static_cast<std::int32_t>(doc.combined_text.size())));
                    SearchHit hit;
                    hit.kind = "annotation";
                    hit.id = ann_id;
                    hit.book_id = book_id;
                    hit.edition_id = rec.edition_id;
                    AnnotationRecord resolved = rec;
                    OwnerPartition::apply_synced_metadata(book, resolved);
                    hit.book_title = resolved.book_title;
                    hit.chapter_index = resolved.locator.chapter_index;
                    hit.chapter_id = resolved.locator.chapter_id;
                    hit.chapter_title = resolved.locator.chapter_title;
                    hit.chapter_href = resolved.locator.chapter_href;
                    hit.fragment = resolved.locator.fragment;
                    hit.block_id = resolved.locator.block_id;
                    hit.utf16_start = resolved.locator.utf16_start;
                    hit.utf16_end = resolved.locator.utf16_end;
                    hit.match_offset_utf16 = match.utf16_start;
                    hit.match_length_utf16 = match.utf16_length;
                    hit.cfi = resolved.locator.cfi;
                    hit.progression = resolved.locator.progression;
                    hit.anchor_status = effective_annotation_anchor_status(resolved.locator);
                    const auto snip = build_snippet_utf8(doc_ustr, match.utf16_start, match.utf16_length);
                    hit.snippet = snip.text;
                    hit.snippet_match_offset_utf16 = snip.match_offset_utf16;
                    hit.snippet_match_length_utf16 = snip.match_length_utf16;
                    hit.snippet_match_truncated = snip.match_truncated;
                    hit.score = score;
                    all_hits.push_back(std::move(hit));
                }
            }
        }
    }

    // Deterministic ranking: highest score first, then stable structural tie-breakers.
    std::sort(all_hits.begin(), all_hits.end(), [](const SearchHit& a, const SearchHit& b) {
        if (std::abs(a.score - b.score) > 1e-9) return a.score > b.score;
        if (a.kind != b.kind) return a.kind < b.kind;
        if (a.book_id != b.book_id) return a.book_id < b.book_id;
        if (a.chapter_index != b.chapter_index) return a.chapter_index < b.chapter_index;
        if (a.block_id != b.block_id) return a.block_id < b.block_id;
        if (a.match_offset_utf16 != b.match_offset_utf16) return a.match_offset_utf16 < b.match_offset_utf16;
        return a.id < b.id;
    });

    resp.total_hits = all_hits.size();
    if (request.offset < all_hits.size()) {
        const std::size_t end = std::min(all_hits.size(), request.offset + limit);
        resp.hits.assign(
            std::make_move_iterator(all_hits.begin() + static_cast<std::ptrdiff_t>(request.offset)),
            std::make_move_iterator(all_hits.begin() + static_cast<std::ptrdiff_t>(end)));
        resp.has_more = (end < all_hits.size());
    } else {
        resp.has_more = false;
    }
    resp.query_time_ms = elapsed_ms(t0);
    return resp;
}

OwnerSearchStats LibrarySearchStore::stats(std::string_view owner_id) const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    const auto& part = impl_->ensure_loaded_locked(owner_id);
    OwnerSearchStats st;
    st.owner_id = std::string(owner_id);
    st.annotation_indexing_enabled = impl_->annotation_indexing_enabled;
    st.book_count = part.books.size();
    st.block_count = part.book_docs.size();
    st.annotation_count = part.annotations.size();
    for (const auto& [_, row] : part.annotations) {
        if (!row.record.deleted) ++st.active_annotation_count;
    }
    st.book_terms = part.book_inverted.size();
    st.annotation_terms = part.annotation_inverted.size();
    st.index_memory_bytes = part.estimate_memory_bytes();
    st.generation = part.generation;
    st.last_initial_index_ms = part.last_initial_index_ms;
    st.last_incremental_update_ms = part.last_incremental_update_ms;
    return st;
}

} // namespace holos
