#pragma once

#include <cstddef>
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
};

class OpdsCatalog {
public:
    static constexpr std::size_t kDefaultPageSize = 20;
    static constexpr std::size_t kMaxPageSize = 100;
    static constexpr std::size_t kMaxBooks = 500;
    static constexpr std::size_t kMaxScanDepth = 8;
    static constexpr std::uint64_t kMaxEpubBytes = 256ULL * 1024 * 1024;
    static constexpr std::size_t kMaxXmlBytes = 2 * 1024 * 1024;
    static constexpr std::size_t kMaxCoverBytes = 8 * 1024 * 1024;

    explicit OpdsCatalog(std::filesystem::path library_dir);

    const std::filesystem::path& root() const noexcept { return root_; }

    // Renders an Atom OPDS 1.2 acquisition feed for 1-indexed page and page_size.
    std::string render_feed(std::size_t page, std::size_t page_size) const;

    // Resolves a validated book ID to its on-disk file for streaming acquisition.
    std::optional<OpdsDownloadInfo> resolve_download(std::string_view book_id) const;

    // Extracts the cover image bytes for a validated book ID if present.
    std::optional<OpdsCoverData> read_cover(std::string_view book_id) const;

    static bool valid_book_id(std::string_view id) noexcept;

private:
    struct CachedEntry {
        std::uint64_t file_size = 0;
        std::int64_t mtime_sec = 0;
        OpdsBookMeta meta;
    };

    std::vector<OpdsBookMeta> scan_books() const;
    std::optional<OpdsBookMeta> find_book(std::string_view book_id) const;

    std::filesystem::path root_;
    mutable std::mutex cache_mutex_;
    mutable std::unordered_map<std::string, CachedEntry> meta_cache_;
};

} // namespace holos
