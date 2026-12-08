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

struct OpdsBookMeta {
    std::string id;              // 32-char lowercase hex SHA-256 prefix of relative path
    std::string relative_path;   // normalized POSIX relative path within library root
    std::filesystem::path full_path;
    std::string filename;        // sanitized basename for Content-Disposition
    std::uint64_t file_size = 0;
    std::int64_t mtime_sec = 0;
    std::string content_sha256;  // 64-char lowercase hex SHA-256 of the advertised EPUB edition
    std::string title;
    std::vector<std::string> authors;
    std::string language;
    std::string identifier;
    std::string series;
    std::string summary;
    std::string cover_zip_path;  // empty if no cover image found
    std::string cover_mime;      // e.g. image/jpeg, image/png
};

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

    explicit OpdsCatalog(std::filesystem::path library_dir);

    const std::filesystem::path& root() const noexcept { return root_; }

    // Renders an Atom OPDS 1.2 acquisition feed for 1-indexed page and page_size.
    std::string render_feed(std::size_t page, std::size_t page_size) const;

    // S87: Renders a feed page pinned to a catalog revision snapshot (empty rev creates a fresh snapshot).
    // Returns std::nullopt if a non-empty rev is unknown or expired.
    std::optional<std::string> render_feed_revision(std::size_t page, std::size_t page_size, std::string_view rev) const;

    // Resolves a validated book ID to its on-disk file for streaming acquisition.
    std::optional<OpdsDownloadInfo> resolve_download(std::string_view book_id) const;

    // Extracts the cover image bytes for a validated book ID if present.
    std::optional<OpdsCoverData> read_cover(std::string_view book_id) const;

    static bool valid_book_id(std::string_view id) noexcept;
    static bool valid_sha256_hex(std::string_view hex) noexcept;

private:
    struct CachedEntry {
        std::uint64_t dev = 0;
        std::uint64_t ino = 0;
        std::uint64_t file_size = 0;
        std::int64_t mtime_sec = 0;
        std::int64_t mtime_nsec = 0;
        std::int64_t ctime_sec = 0;
        std::int64_t ctime_nsec = 0;
        OpdsBookMeta meta;
    };

    struct FeedSnapshot {
        std::string rev;
        std::vector<OpdsBookMeta> books;
        std::chrono::steady_clock::time_point created_at;
    };

    std::string format_feed_xml(const std::vector<OpdsBookMeta>& books, std::size_t page,
                                std::size_t page_size, std::string_view rev) const;

    std::vector<OpdsBookMeta> scan_books() const;
    std::optional<OpdsBookMeta> find_book(std::string_view book_id) const;

    std::filesystem::path root_;
    std::string instance_nonce_;
    mutable std::mutex cache_mutex_;
    mutable std::unordered_map<std::string, CachedEntry> meta_cache_;
    mutable std::deque<FeedSnapshot> snapshots_;
    mutable std::uint64_t snapshot_seq_ = 0;
};

} // namespace holos
