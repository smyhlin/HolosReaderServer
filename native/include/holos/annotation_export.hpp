#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace holos {

struct AnnotationLocator {
    std::string chapter_href;
    std::int32_t chapter_index = 0;
    std::string chapter_id;
    std::string chapter_title;
    std::string fragment;
    std::int32_t block_id = 0;
    std::int32_t utf16_start = 0;
    std::int32_t utf16_end = 0;
    std::string cfi;
    double progression = 0.0;
    // "working" or "unresolved"
    std::string anchor_status = "working";
    // S175: Verbatim serialized Reader locatorJson object (preserves occ, pre, suf, u, sha, pub, etc.)
    std::string reader_locator_json;
};

struct AnnotationRecord {
    std::string id;
    std::string book_id;
    std::string edition_id;
    std::string book_title;
    std::vector<std::string> book_authors;
    std::string book_language;
    AnnotationLocator locator;
    std::string quote;
    std::string note;
    std::string color;
    std::vector<std::string> tags;
    std::string created_at;
    std::string updated_at;
    bool deleted = false;
};

enum class AnnotationExportFormat {
    markdown,
    json,
    text,
    html,
};

struct AnnotationExportOptions {
    AnnotationExportFormat format = AnnotationExportFormat::markdown;
    std::string owner_id;
    std::string book_id;
    std::string edition_id;
    std::vector<std::string> annotation_ids;
    bool has_annotation_id_filter = false;
    bool include_unresolved = true;
    bool include_deleted = false;
    bool obsidian_frontmatter = true;
    std::string exported_at;
};

struct AnnotationExportResult {
    AnnotationExportFormat format = AnnotationExportFormat::markdown;
    std::string content_type;
    std::string suggested_extension;
    std::string body;
    std::string sha256_hex;
    std::size_t annotation_count = 0;
    std::size_t working_anchor_count = 0;
    std::size_t unresolved_anchor_count = 0;
    bool local_export_only = true;
};

bool parse_export_format(std::string_view raw, AnnotationExportFormat& out) noexcept;
std::string_view export_format_name(AnnotationExportFormat fmt) noexcept;
bool valid_annotation_id(std::string_view id) noexcept;
bool is_sha256_hex(std::string_view value) noexcept;
std::string normalize_sha256_edition_id(std::string_view value);
bool has_valid_annotation_position(const AnnotationLocator& loc) noexcept;
std::string effective_annotation_anchor_status(const AnnotationLocator& loc);

// Filters and deterministically renders owner-scoped annotations to Markdown (Obsidian-friendly),
// JSON, plain text, or HTML. Never requires third-party accounts or mutates input records.
AnnotationExportResult render_annotations_export(
    const std::vector<AnnotationRecord>& records,
    const AnnotationExportOptions& options);

} // namespace holos
