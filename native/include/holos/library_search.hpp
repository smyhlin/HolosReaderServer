#pragma once

#include "holos/annotation_export.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace holos {

class SyncStore;

inline constexpr std::string_view default_search_owner_id = "deployment-owner-v1";
inline constexpr std::size_t max_search_query_code_points = 512;
inline constexpr std::size_t default_search_limit = 20;
inline constexpr std::size_t max_search_limit = 100;

struct SearchBookBlock {
    std::int32_t block_id = 0;
    std::string text;
    std::string cfi;
    double progression = 0.0;
};

struct SearchBookChapter {
    std::int32_t index = 0;
    std::string id;
    std::string title;
    std::string href;
    std::vector<SearchBookBlock> blocks;
};

struct SearchBookRecord {
    std::string book_id;
    std::string edition_id;
    std::string title;
    std::vector<std::string> authors;
    std::string language;
    std::string updated_at;
    std::vector<SearchBookChapter> chapters;
};

struct SearchBookSummary {
    std::string book_id;
    std::string edition_id;
    std::string title;
    std::vector<std::string> authors;
    std::string language;
    std::size_t chapter_count = 0;
    std::size_t block_count = 0;
    std::string updated_at;
};

enum class SearchScope {
    all,
    books,
    annotations,
};

struct SearchQueryRequest {
    std::string query;
    SearchScope scope = SearchScope::all;
    std::string book_id;
    std::string edition_id;
    bool accent_insensitive = true;
    std::size_t limit = default_search_limit;
    std::size_t offset = 0;
};

struct SearchHit {
    // "book" or "annotation"
    std::string kind;
    std::string id;
    std::string book_id;
    std::string edition_id;
    std::string book_title;
    std::int32_t chapter_index = 0;
    std::string chapter_id;
    std::string chapter_title;
    std::string chapter_href;
    std::string fragment;
    std::int32_t block_id = 0;
    std::int32_t utf16_start = 0;
    std::int32_t utf16_end = 0;
    std::int32_t match_offset_utf16 = 0;
    std::int32_t match_length_utf16 = 0;
    std::int32_t snippet_match_offset_utf16 = 0;
    std::int32_t snippet_match_length_utf16 = 0;
    bool snippet_match_truncated = false;
    std::string cfi;
    double progression = 0.0;
    std::string anchor_status;
    std::string snippet;
    double score = 0.0;
};

struct SearchQueryResponse {
    std::string owner_id;
    std::string query;
    std::string scope;
    bool accent_insensitive = true;
    std::size_t total_hits = 0;
    std::size_t limit = default_search_limit;
    std::size_t offset = 0;
    bool has_more = false;
    double query_time_ms = 0.0;
    std::uint64_t generation = 0;
    std::size_t index_memory_bytes = 0;
    std::vector<SearchHit> hits;
};

struct IndexMutationResult {
    std::string owner_id;
    std::string id;
    std::string edition_id;
    // "initial" or "incremental"
    std::string index_mode;
    double indexing_ms = 0.0;
    std::size_t block_count = 0;
    std::size_t book_count = 0;
    std::size_t annotation_count = 0;
    std::size_t indexed_terms = 0;
    std::size_t index_memory_bytes = 0;
    std::uint64_t generation = 0;
    bool removed = false;
};

struct OwnerSearchStats {
    std::string owner_id;
    bool annotation_indexing_enabled = true;
    std::size_t book_count = 0;
    std::size_t block_count = 0;
    std::size_t annotation_count = 0;
    std::size_t active_annotation_count = 0;
    std::size_t book_terms = 0;
    std::size_t annotation_terms = 0;
    std::size_t index_memory_bytes = 0;
    std::uint64_t generation = 0;
    double last_initial_index_ms = 0.0;
    double last_incremental_update_ms = 0.0;
};

bool valid_search_owner_id(std::string_view id) noexcept;
bool valid_search_book_id(std::string_view id) noexcept;
bool parse_search_scope(std::string_view raw, SearchScope& out) noexcept;
std::string_view search_scope_name(SearchScope scope) noexcept;

// Ukrainian-aware + multilingual UTF-8 normalization & tokenization (exposed for tests).
std::string normalize_search_text(std::string_view utf8, bool accent_insensitive);
std::vector<std::string> tokenize_search_text(std::string_view utf8, bool accent_insensitive);

// Thread-safe, owner-partitioned persistent library & annotation search + export store.
// Compatible with C11's OwnerStoreRoot layout: <root>/owners/<owner_id>/search/ (0700 dirs, 0600 files,
// O_NOFOLLOW, atomic .pending -> final rename, monotonic .generation counter).
class LibrarySearchStore {
public:
    explicit LibrarySearchStore(
        std::filesystem::path root_dir,
        bool annotation_indexing_enabled = true);
    ~LibrarySearchStore();
    LibrarySearchStore(const LibrarySearchStore&) = delete;
    LibrarySearchStore& operator=(const LibrarySearchStore&) = delete;

    const std::filesystem::path& root() const noexcept;
    bool annotation_indexing_enabled() const noexcept;

    // Book library indexing (independent of annotation sync).
    IndexMutationResult upsert_book(std::string_view owner_id, const SearchBookRecord& book);
    IndexMutationResult upsert_books_batch(std::string_view owner_id, const std::vector<SearchBookRecord>& books);
    std::optional<IndexMutationResult> remove_book(std::string_view owner_id, std::string_view book_id);
    std::vector<SearchBookSummary> list_books(std::string_view owner_id) const;

    // Annotation persistence, indexing, and export (#25 + #29).
    IndexMutationResult upsert_annotation(std::string_view owner_id, const AnnotationRecord& annotation);
    std::optional<IndexMutationResult> delete_annotation(std::string_view owner_id, std::string_view annotation_id);
    std::size_t sync_annotations_from(std::string_view owner_id, SyncStore& sync_store);
    std::vector<AnnotationRecord> list_annotations(
        std::string_view owner_id,
        std::string_view book_id = {},
        std::string_view edition_id = {},
        bool include_deleted = false) const;
    AnnotationExportResult export_annotations(
        std::string_view owner_id,
        const AnnotationExportOptions& options) const;

    // Owner-scoped search across library books and/or synced annotations.
    SearchQueryResponse search(std::string_view owner_id, const SearchQueryRequest& request) const;

    // Per-owner index telemetry.
    OwnerSearchStats stats(std::string_view owner_id) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace holos
