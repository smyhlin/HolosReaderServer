#pragma once

#include <chrono>
#include <cstddef>
#include <deque>
#include <memory>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace holos {

struct OpdsCoverData {
    std::string mime_type;
    std::string bytes;
};

struct OpdsDownloadInfo {
    std::filesystem::path full_path;
    std::string filename;
    std::uint64_t file_size = 0;
    std::string sha256_hex;
    std::shared_ptr<int> open_fd; // S95: single open-file snapshot shared by SHA-256 and HTTP stream
};

class OpdsCatalog {
public:
    static constexpr std::size_t kDefaultPageSize = 20;
    static constexpr std::size_t kMaxPageSize = 100;
    static constexpr std::size_t kMaxBooks = 100000;
    static constexpr std::size_t kMaxScanDepth = 8;
    static constexpr std::uint64_t kMaxEpubBytes = 256ULL * 1024 * 1024;
    static constexpr std::size_t kMaxXmlBytes = 2 * 1024 * 1024;
    static constexpr std::size_t kMaxCoverBytes = 8 * 1024 * 1024;

    explicit OpdsCatalog(std::filesystem::path library_dir, std::string base_path = {});
    ~OpdsCatalog();

    const std::filesystem::path& root() const noexcept { return root_; }
    const std::string& base_path() const noexcept { return base_path_; }
    static std::string normalize_base_path(std::string_view raw);

    // Renders an Atom OPDS 1.2 acquisition feed for 1-indexed page and page_size.
    std::string render_feed(std::size_t page, std::size_t page_size) const;

    // S87: Renders a feed page pinned to a catalog revision snapshot (empty rev creates a fresh snapshot).
    // Returns std::nullopt if a non-empty rev is unknown or expired.
    std::optional<std::string> render_feed_revision(std::size_t page, std::size_t page_size, std::string_view rev) const;

    // If supplied, edition must match the opened file's version before any payload is read.
    std::optional<OpdsDownloadInfo> resolve_download(std::string_view book_id, std::string_view edition = {}) const;
    std::optional<OpdsCoverData> read_cover(std::string_view book_id, std::string_view edition = {}) const;

    static bool valid_book_id(std::string_view id) noexcept;
    static bool valid_sha256_hex(std::string_view hex) noexcept;

private:
    struct BookEdition;
    struct CoverCandidate;
    struct FeedSnapshot;
    struct SnapshotEntry;
    using Book = std::shared_ptr<const BookEdition>;
    using MetadataCache = std::unordered_map<std::string, Book>;

    std::string format_feed_xml(const FeedSnapshot& snapshot, std::size_t page, std::size_t page_size) const;
    std::string_view acquisition_digest(const BookEdition& book) const;
    std::optional<CoverCandidate> resolve_cover_for_edition(
        const BookEdition& book, int fd, std::string* out_bytes, bool allow_stale_fallback) const;
    std::optional<CoverCandidate> resolve_page_cover(const BookEdition& book) const;
    std::vector<Book> scan_books() const;
    Book cached_book(const std::string& book_id) const;
    std::optional<std::filesystem::path> find_book_path(std::string_view book_id) const;

    std::filesystem::path root_;
    std::string base_path_;
    std::string instance_nonce_;
    mutable std::mutex cache_mutex_;
    mutable MetadataCache meta_cache_;
    mutable std::deque<SnapshotEntry> snapshots_;
    mutable std::uint64_t snapshot_seq_ = 0;
};

} // namespace holos
