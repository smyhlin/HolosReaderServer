#include "holos/annotation_export.hpp"

#include "json.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <iomanip>
#include <map>
#include <set>
#include <sstream>
#include <unordered_set>

#include <openssl/sha.h>

namespace holos {
namespace {

std::string sha256_hex_string(std::string_view data) {
    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(data.data()), data.size(), digest);
    static constexpr char hex[] = "0123456789abcdef";
    std::string out;
    out.resize(SHA256_DIGEST_LENGTH * 2);
    for (std::size_t i = 0; i < SHA256_DIGEST_LENGTH; ++i) {
        out[2 * i] = hex[(digest[i] >> 4) & 0x0f];
        out[2 * i + 1] = hex[digest[i] & 0x0f];
    }
    return out;
}

std::string current_utc_iso8601() {
    const std::time_t now = std::time(nullptr);
    std::tm utc{};
    gmtime_r(&now, &utc);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &utc);
    return buf;
}

std::string yaml_quote(std::string_view input) {
    std::string out;
    out.reserve(input.size() + 2);
    out.push_back('"');
    for (unsigned char c : input) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '"': out += "\\\""; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default: out.push_back(static_cast<char>(c)); break;
        }
    }
    out.push_back('"');
    return out;
}

std::string html_escape(std::string_view input) {
    std::string out;
    out.reserve(input.size() + 16);
    for (char c : input) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&#39;"; break;
            default: out.push_back(c); break;
        }
    }
    return out;
}

std::string normalize_anchor_status(std::string_view status) {
    return status == "unresolved" ? "unresolved" : "working";
}

// Preserves exact quote bytes line-by-line inside a Markdown blockquote.
void append_markdown_blockquote(std::string& out, std::string_view quote) {
    if (quote.empty()) return;
    std::size_t pos = 0;
    while (pos <= quote.size()) {
        const auto nl = quote.find('\n', pos);
        const std::string_view line = (nl == std::string_view::npos)
            ? quote.substr(pos)
            : quote.substr(pos, nl - pos);
        if (line.empty()) {
            out += ">\n";
        } else {
            out += "> ";
            out.append(line.data(), line.size());
            out.push_back('\n');
        }
        if (nl == std::string_view::npos) break;
        pos = nl + 1;
    }
}

std::string format_locator_inline(const AnnotationLocator& loc) {
    std::ostringstream os;
    os << "chapter=" << loc.chapter_index;
    if (!loc.chapter_id.empty()) os << "; chapterId=" << loc.chapter_id;
    if (!loc.chapter_href.empty()) os << "; href=" << loc.chapter_href;
    if (!loc.fragment.empty()) os << "; fragment=" << loc.fragment;
    os << "; block=" << loc.block_id
       << "; range=" << loc.utf16_start << "-" << loc.utf16_end;
    if (!loc.cfi.empty()) os << "; cfi=" << loc.cfi;
    os << "; anchor=" << effective_annotation_anchor_status(loc);
    return os.str();
}

std::string render_markdown(
    const std::vector<AnnotationRecord>& items,
    const AnnotationExportOptions& options,
    const std::string& exported_at,
    std::size_t working_count,
    std::size_t unresolved_count) {
    std::string out;

    // Collect distinct book metadata for frontmatter / heading.
    std::set<std::string> book_ids;
    std::set<std::string> edition_ids;
    for (const auto& item : items) {
        book_ids.insert(item.book_id);
        edition_ids.insert(item.edition_id.empty() ? item.book_id : item.edition_id);
    }

    if (options.obsidian_frontmatter) {
        out += "---\n";
        out += "schema: holos-annotations-export-v1\n";
        out += "local_export: true\n";
        if (!options.owner_id.empty()) {
            out += "owner_scope: " + yaml_quote(options.owner_id) + "\n";
        }
        if (!options.book_id.empty()) {
            out += "book_id: " + yaml_quote(options.book_id) + "\n";
        } else if (book_ids.size() == 1) {
            out += "book_id: " + yaml_quote(*book_ids.begin()) + "\n";
        }
        if (!options.edition_id.empty()) {
            out += "edition_id: " + yaml_quote(options.edition_id) + "\n";
        } else if (edition_ids.size() == 1) {
            out += "edition_id: " + yaml_quote(*edition_ids.begin()) + "\n";
        }
        if (items.size() > 0 && book_ids.size() == 1) {
            if (!items.front().book_title.empty()) {
                out += "title: " + yaml_quote(items.front().book_title) + "\n";
            }
            if (!items.front().book_authors.empty()) {
                out += "authors:\n";
                for (const auto& author : items.front().book_authors) {
                    out += "  - " + yaml_quote(author) + "\n";
                }
            }
            if (!items.front().book_language.empty()) {
                out += "language: " + yaml_quote(items.front().book_language) + "\n";
            }
        }
        out += "exported_at: " + yaml_quote(exported_at) + "\n";
        out += "annotation_count: " + std::to_string(items.size()) + "\n";
        out += "working_anchors: " + std::to_string(working_count) + "\n";
        out += "unresolved_anchors: " + std::to_string(unresolved_count) + "\n";
        out += "---\n\n";
    }

    if (items.empty()) {
        out += "# Annotations Export\n\n";
        if (!options.book_id.empty()) {
            out += "- Book ID: `" + options.book_id + "`\n";
        }
        if (!options.edition_id.empty()) {
            out += "- Edition ID: `" + options.edition_id + "`\n";
        }
        out += "- Exported At: `" + exported_at + "`\n\n";
        out += "_No matching annotations._\n";
        return out;
    }

    // Group by (book_id, edition_id), then by (chapter_index, chapter_title).
    std::string current_book_key;
    std::string current_chapter_key;
    for (const auto& item : items) {
        const std::string eff_edition = item.edition_id.empty() ? item.book_id : item.edition_id;
        const std::string book_key = item.book_id + "\x1f" + eff_edition;
        if (book_key != current_book_key) {
            if (!current_book_key.empty()) out += "\n";
            current_book_key = book_key;
            current_chapter_key.clear();
            const std::string title = item.book_title.empty() ? item.book_id : item.book_title;
            out += "# " + title + "\n\n";
            out += "- Book ID: `" + item.book_id + "`\n";
            out += "- Edition ID: `" + eff_edition + "`\n";
            if (!item.book_authors.empty()) {
                out += "- Authors: ";
                for (std::size_t i = 0; i < item.book_authors.size(); ++i) {
                    if (i > 0) out += ", ";
                    out += item.book_authors[i];
                }
                out += "\n";
            }
            if (!item.book_language.empty()) {
                out += "- Language: `" + item.book_language + "`\n";
            }
            out += "\n";
        }

        const std::string chapter_label = !item.locator.chapter_title.empty()
            ? item.locator.chapter_title
            : (!item.locator.chapter_id.empty()
                ? item.locator.chapter_id
                : ("Chapter " + std::to_string(item.locator.chapter_index)));
        const std::string chapter_key = std::to_string(item.locator.chapter_index) + "\x1f" + chapter_label;
        if (chapter_key != current_chapter_key) {
            current_chapter_key = chapter_key;
            out += "## " + chapter_label + "\n\n";
        }

        const std::string anchor_status = effective_annotation_anchor_status(item.locator);
        out += "### Annotation `" + item.id + "`";
        if (anchor_status == "unresolved") {
            out += " [UNRESOLVED ANCHOR]";
        }
        if (item.deleted) {
            out += " [DELETED]";
        }
        out += "\n\n";

        out += "- Locator: `" + format_locator_inline(item.locator) + "`\n";
        if (!item.created_at.empty()) {
            out += "- Created: `" + item.created_at + "`\n";
        }
        if (!item.updated_at.empty()) {
            out += "- Updated: `" + item.updated_at + "`\n";
        }
        if (!item.color.empty()) {
            out += "- Color: `" + item.color + "`\n";
        }
        if (!item.tags.empty()) {
            out += "- Tags: ";
            for (std::size_t i = 0; i < item.tags.size(); ++i) {
                if (i > 0) out += ", ";
                out += "`#" + item.tags[i] + "`";
            }
            out += "\n";
        }
        out += "\n";

        if (!item.quote.empty()) {
            append_markdown_blockquote(out, item.quote);
            out += "\n";
        }
        if (!item.note.empty()) {
            out += item.note;
            if (out.back() != '\n') out.push_back('\n');
            out += "\n";
        }
    }
    return out;
}

std::string render_json(
    const std::vector<AnnotationRecord>& items,
    const AnnotationExportOptions& options,
    const std::string& exported_at,
    std::size_t working_count,
    std::size_t unresolved_count) {
    using Json = nlohmann::json;
    Json arr = Json::array();
    for (const auto& item : items) {
        const std::string eff_edition = item.edition_id.empty() ? item.book_id : item.edition_id;
        arr.push_back(Json{
            {"id", item.id},
            {"bookId", item.book_id},
            {"editionId", eff_edition},
            {"bookTitle", item.book_title},
            {"bookAuthors", item.book_authors},
            {"bookLanguage", item.book_language},
            {"locator", [&]() {
                Json loc_j{
                    {"chapterHref", item.locator.chapter_href},
                    {"chapterIndex", item.locator.chapter_index},
                    {"chapterId", item.locator.chapter_id},
                    {"chapterTitle", item.locator.chapter_title},
                    {"fragment", item.locator.fragment},
                    {"blockId", item.locator.block_id},
                    {"utf16Start", item.locator.utf16_start},
                    {"utf16End", item.locator.utf16_end},
                    {"cfi", item.locator.cfi},
                    {"progression", item.locator.progression},
                    {"anchorStatus", effective_annotation_anchor_status(item.locator)},
                };
                if (!item.locator.reader_locator_json.empty()) {
                    const Json parsed = Json::parse(item.locator.reader_locator_json, nullptr, false);
                    if (parsed.is_object()) {
                        loc_j["readerLocatorJson"] = item.locator.reader_locator_json;
                        loc_j["readerLocator"] = parsed;
                        if (parsed.contains("occ") && parsed["occ"].is_number_integer()) {
                            loc_j["hrefOccurrence"] = parsed["occ"].get<std::int32_t>();
                        }
                        if (parsed.contains("pre") && parsed["pre"].is_string()) {
                            loc_j["quotePrefix"] = parsed["pre"].get<std::string>();
                        }
                        if (parsed.contains("suf") && parsed["suf"].is_string()) {
                            loc_j["quoteSuffix"] = parsed["suf"].get<std::string>();
                        }
                        if (parsed.contains("unit") && parsed["unit"].is_string() &&
                            !parsed["unit"].get_ref<const std::string&>().empty()) {
                            loc_j["offsetUnit"] = parsed["unit"].get<std::string>();
                        } else if (parsed.contains("u") && parsed["u"].is_string() &&
                                   !parsed["u"].get_ref<const std::string&>().empty()) {
                            loc_j["offsetUnit"] = parsed["u"].get<std::string>();
                        }
                    }
                }
                return loc_j;
            }()},
            {"quote", item.quote},
            {"note", item.note},
            {"color", item.color},
            {"tags", item.tags},
            {"createdAt", item.created_at},
            {"updatedAt", item.updated_at},
            {"deleted", item.deleted},
        });
    }
    Json root{
        {"schema", "holos-annotations-export-v1"},
        {"localExportOnly", true},
        {"ownerScope", options.owner_id},
        {"exportedAt", exported_at},
        {"count", items.size()},
        {"workingAnchors", working_count},
        {"unresolvedAnchors", unresolved_count},
        {"annotations", std::move(arr)},
    };
    if (!options.book_id.empty()) root["bookId"] = options.book_id;
    if (!options.edition_id.empty()) root["editionId"] = options.edition_id;
    return root.dump(2) + "\n";
}

std::string render_text(
    const std::vector<AnnotationRecord>& items,
    const AnnotationExportOptions& options,
    const std::string& exported_at) {
    std::string out;
    out += "Holos Annotations Export (local)\n";
    out += "Exported At: " + exported_at + "\n";
    if (!options.book_id.empty()) out += "Book ID: " + options.book_id + "\n";
    if (!options.edition_id.empty()) out += "Edition ID: " + options.edition_id + "\n";
    out += "Count: " + std::to_string(items.size()) + "\n\n";
    if (items.empty()) {
        out += "No matching annotations.\n";
        return out;
    }
    for (const auto& item : items) {
        const std::string eff_edition = item.edition_id.empty() ? item.book_id : item.edition_id;
        out += "========================================\n";
        out += "Book: " + (item.book_title.empty() ? item.book_id : item.book_title)
            + " [" + item.book_id + " / " + eff_edition + "]\n";
        out += "Chapter: " + (item.locator.chapter_title.empty()
            ? std::to_string(item.locator.chapter_index)
            : item.locator.chapter_title) + "\n";
        out += "Annotation ID: " + item.id + (item.deleted ? " [DELETED]\n" : "\n");
        out += "Locator: " + format_locator_inline(item.locator) + "\n";
        if (!item.created_at.empty()) out += "Created: " + item.created_at + "\n";
        if (!item.updated_at.empty()) out += "Updated: " + item.updated_at + "\n";
        if (!item.quote.empty()) {
            out += "Quote:\n" + item.quote;
            if (out.back() != '\n') out.push_back('\n');
        }
        if (!item.note.empty()) {
            out += "Note:\n" + item.note;
            if (out.back() != '\n') out.push_back('\n');
        }
        out += "\n";
    }
    return out;
}

std::string render_html(
    const std::vector<AnnotationRecord>& items,
    const AnnotationExportOptions& options,
    const std::string& exported_at) {
    std::string out;
    out += "<!DOCTYPE html>\n<html lang=\"en\">\n<head>\n<meta charset=\"utf-8\">\n"
           "<title>Holos Annotations Export</title>\n</head>\n<body>\n";
    out += "<header><h1>Holos Annotations Export</h1><p>Exported: " + html_escape(exported_at)
        + " | Count: " + std::to_string(items.size()) + "</p></header>\n";
    if (items.empty()) {
        out += "<p>No matching annotations.</p>\n";
    } else {
        for (const auto& item : items) {
            const std::string status = effective_annotation_anchor_status(item.locator);
            out += "<article data-annotation-id=\"" + html_escape(item.id)
                + "\" data-book-id=\"" + html_escape(item.book_id)
                + "\" data-anchor-status=\"" + status
                + "\" data-deleted=\"" + (item.deleted ? "true" : "false") + "\">\n";
            out += "  <h2>" + html_escape(item.book_title.empty() ? item.book_id : item.book_title)
                + (item.deleted ? " [DELETED]" : "") + "</h2>\n";
            if (!item.locator.chapter_title.empty()) {
                out += "  <h3>" + html_escape(item.locator.chapter_title) + "</h3>\n";
            }
            out += "  <p class=\"locator\">" + html_escape(format_locator_inline(item.locator)) + "</p>\n";
            if (!item.quote.empty()) {
                out += "  <blockquote><pre>" + html_escape(item.quote) + "</pre></blockquote>\n";
            }
            if (!item.note.empty()) {
                out += "  <div class=\"note\"><pre>" + html_escape(item.note) + "</pre></div>\n";
            }
            out += "</article>\n";
        }
    }
    out += "</body>\n</html>\n";
    return out;
}

} // namespace

bool parse_export_format(std::string_view raw, AnnotationExportFormat& out) noexcept {
    if (raw.empty() || raw == "markdown" || raw == "md") {
        out = AnnotationExportFormat::markdown;
        return true;
    }
    if (raw == "json") {
        out = AnnotationExportFormat::json;
        return true;
    }
    if (raw == "text" || raw == "txt" || raw == "plain") {
        out = AnnotationExportFormat::text;
        return true;
    }
    if (raw == "html") {
        out = AnnotationExportFormat::html;
        return true;
    }
    return false;
}

std::string_view export_format_name(AnnotationExportFormat fmt) noexcept {
    switch (fmt) {
        case AnnotationExportFormat::markdown: return "markdown";
        case AnnotationExportFormat::json: return "json";
        case AnnotationExportFormat::text: return "text";
        case AnnotationExportFormat::html: return "html";
    }
    return "markdown";
}

bool valid_annotation_id(std::string_view id) noexcept {
    if (id.empty() || id.size() > 128) return false;
    if (id.front() == '.') return false;
    for (char c : id) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == ':';
        if (!ok) return false;
    }
    return true;
}

bool is_sha256_hex(std::string_view value) noexcept {
    if (value.size() != 64) return false;
    for (char c : value) {
        const bool ok = (c >= '0' && c <= '9') ||
                        (c >= 'a' && c <= 'f') ||
                        (c >= 'A' && c <= 'F');
        if (!ok) return false;
    }
    return true;
}

std::string normalize_sha256_edition_id(std::string_view value) {
    std::string out(value);
    if (is_sha256_hex(value)) {
        for (char& c : out) {
            if (c >= 'A' && c <= 'F') c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return out;
}

bool has_valid_annotation_position(const AnnotationLocator& loc) noexcept {
    if (loc.chapter_index < 0 || loc.block_id < 0) return false;
    if (loc.utf16_start < 0 || loc.utf16_end < loc.utf16_start) return false;
    const bool has_positive_progression = std::isfinite(loc.progression) && loc.progression > 0.0;
    const bool has_range = loc.utf16_end > loc.utf16_start;
    return has_range || loc.utf16_start > 0 || has_positive_progression ||
           !loc.cfi.empty() || !loc.chapter_href.empty() ||
           !loc.chapter_id.empty() || !loc.chapter_title.empty() ||
           !loc.fragment.empty();
}

std::string effective_annotation_anchor_status(const AnnotationLocator& loc) {
    if (loc.anchor_status == "unresolved" || !has_valid_annotation_position(loc)) {
        return "unresolved";
    }
    return "working";
}

AnnotationExportResult render_annotations_export(
    const std::vector<AnnotationRecord>& records,
    const AnnotationExportOptions& options) {
    std::unordered_set<std::string> id_filter(
        options.annotation_ids.begin(), options.annotation_ids.end());
    const bool apply_id_filter = options.has_annotation_id_filter || !options.annotation_ids.empty();

    const std::string norm_filter_edition = normalize_sha256_edition_id(options.edition_id);
    std::vector<AnnotationRecord> filtered;
    filtered.reserve(records.size());
    for (const auto& rec : records) {
        if (rec.deleted && !options.include_deleted) continue;
        if (!options.book_id.empty() && rec.book_id != options.book_id) continue;
        if (!norm_filter_edition.empty()) {
            const std::string eff = normalize_sha256_edition_id(
                rec.edition_id.empty() ? rec.book_id : rec.edition_id);
            if (eff != norm_filter_edition) continue;
        }
        if (apply_id_filter && id_filter.find(rec.id) == id_filter.end()) continue;
        const std::string status = effective_annotation_anchor_status(rec.locator);
        if (status == "unresolved" && !options.include_unresolved) continue;
        filtered.push_back(rec);
    }

    std::sort(filtered.begin(), filtered.end(), [](const AnnotationRecord& a, const AnnotationRecord& b) {
        const std::string ea = a.edition_id.empty() ? a.book_id : a.edition_id;
        const std::string eb = b.edition_id.empty() ? b.book_id : b.edition_id;
        if (a.book_id != b.book_id) return a.book_id < b.book_id;
        if (ea != eb) return ea < eb;
        if (a.locator.chapter_index != b.locator.chapter_index) {
            return a.locator.chapter_index < b.locator.chapter_index;
        }
        if (a.locator.block_id != b.locator.block_id) {
            return a.locator.block_id < b.locator.block_id;
        }
        if (a.locator.utf16_start != b.locator.utf16_start) {
            return a.locator.utf16_start < b.locator.utf16_start;
        }
        if (a.created_at != b.created_at) return a.created_at < b.created_at;
        return a.id < b.id;
    });

    std::size_t working = 0;
    std::size_t unresolved = 0;
    for (const auto& rec : filtered) {
        if (effective_annotation_anchor_status(rec.locator) == "unresolved") {
            ++unresolved;
        } else {
            ++working;
        }
    }

    const std::string exported_at = options.exported_at.empty()
        ? current_utc_iso8601()
        : options.exported_at;

    AnnotationExportResult result;
    result.format = options.format;
    result.annotation_count = filtered.size();
    result.working_anchor_count = working;
    result.unresolved_anchor_count = unresolved;
    result.local_export_only = true;

    switch (options.format) {
        case AnnotationExportFormat::markdown:
            result.content_type = "text/markdown; charset=utf-8";
            result.suggested_extension = ".md";
            result.body = render_markdown(filtered, options, exported_at, working, unresolved);
            break;
        case AnnotationExportFormat::json:
            result.content_type = "application/json; charset=utf-8";
            result.suggested_extension = ".json";
            result.body = render_json(filtered, options, exported_at, working, unresolved);
            break;
        case AnnotationExportFormat::text:
            result.content_type = "text/plain; charset=utf-8";
            result.suggested_extension = ".txt";
            result.body = render_text(filtered, options, exported_at);
            break;
        case AnnotationExportFormat::html:
            result.content_type = "text/html; charset=utf-8";
            result.suggested_extension = ".html";
            result.body = render_html(filtered, options, exported_at);
            break;
    }

    result.sha256_hex = sha256_hex_string(result.body);
    return result;
}

} // namespace holos
