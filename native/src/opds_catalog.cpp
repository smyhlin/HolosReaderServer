#include "holos/opds_catalog.hpp"
#include "holos/speech.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <openssl/sha.h>
#include <unicode/normalizer2.h>
#include <unicode/unistr.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <random>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstring>
#include <ctime>
#include <iterator>
#include <limits>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace holos {
namespace {

constexpr std::size_t kMaxZipEntries = 4096;
constexpr std::size_t kMaxEocdSearch = 65536 + 22;

std::string hex_prefix_sha256(std::string_view data, std::size_t hex_chars) {
    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(data.data()), data.size(), digest);
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(hex_chars);
    for (std::size_t i = 0; i < SHA256_DIGEST_LENGTH && out.size() < hex_chars; ++i) {
        out.push_back(kHex[digest[i] >> 4]);
        if (out.size() < hex_chars) out.push_back(kHex[digest[i] & 0x0f]);
    }
    return out;
}

std::string sha256_fd_hex(int fd, std::uint64_t expected_size) {
    if (::lseek(fd, 0, SEEK_SET) != 0) return {};
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    std::array<unsigned char, 65536> buf{};
    std::uint64_t total = 0;
    while (total < expected_size) {
        const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(buf.size(), expected_size - total));
        const ssize_t got = ::read(fd, buf.data(), want);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) break;
        SHA256_Update(&ctx, buf.data(), static_cast<std::size_t>(got));
        total += static_cast<std::uint64_t>(got);
    }
    if (total != expected_size) return {};
    if (::lseek(fd, 0, SEEK_SET) != 0) return {};
    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256_Final(digest, &ctx);
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(SHA256_DIGEST_LENGTH * 2, '0');
    for (std::size_t i = 0; i < SHA256_DIGEST_LENGTH; ++i) {
        out[i * 2] = kHex[(digest[i] >> 4) & 0x0Fu];
        out[i * 2 + 1] = kHex[digest[i] & 0x0Fu];
    }
    return out;
}

class Fd {
public:
    explicit Fd(int fd = -1) : fd_(fd) {}
    ~Fd() { reset(-1); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;

    int get() const { return fd_; }
    int release() { return std::exchange(fd_, -1); }
    void reset(int fd) {
        if (fd_ >= 0) ::close(fd_);
        fd_ = fd;
    }

private:
    int fd_;
};

struct FileVersion {
    std::uint64_t dev, ino, size;
    std::int64_t mtime_sec, mtime_nsec, ctime_sec, ctime_nsec;

    bool operator==(const FileVersion&) const = default;

    std::string token(std::string_view book_id) const {
        return hex_prefix_sha256("opds-file-version-v1:" + std::string(book_id) + ":" + std::to_string(dev) + ":" +
            std::to_string(ino) + ":" + std::to_string(size) + ":" + std::to_string(mtime_sec) +
            ":" + std::to_string(mtime_nsec) + ":" + std::to_string(ctime_sec) + ":" +
            std::to_string(ctime_nsec), 64);
    }
};

std::optional<FileVersion> book_version(const struct stat& st) {
    if (!S_ISREG(st.st_mode) || st.st_size <= 0 ||
        static_cast<std::uint64_t>(st.st_size) > OpdsCatalog::kMaxEpubBytes) return std::nullopt;
    return FileVersion{
        static_cast<std::uint64_t>(st.st_dev), static_cast<std::uint64_t>(st.st_ino),
        static_cast<std::uint64_t>(st.st_size), st.st_mtim.tv_sec, st.st_mtim.tv_nsec,
        st.st_ctim.tv_sec, st.st_ctim.tv_nsec
    };
}

std::optional<FileVersion> book_version(int fd) {
    struct stat st{};
    if (fd < 0 || ::fstat(fd, &st) != 0) return std::nullopt;
    return book_version(st);
}

Fd open_book(const std::filesystem::path& root, const std::filesystem::path& relative) {
    // The scanner canonicalizes aliases. Do not follow newly substituted symlinks when opening
    // any component of that canonical library-relative path.
    constexpr int dir_flags = O_PATH | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW;
    Fd directory(::open(root.root_path().c_str(), dir_flags));
    for (const auto& part : root.relative_path()) {
        if (directory.get() < 0) return Fd();
        directory.reset(::openat(directory.get(), part.c_str(), dir_flags));
    }
    for (auto part = relative.begin(); directory.get() >= 0 && part != relative.end(); ++part) {
        if (std::next(part) == relative.end())
            return Fd(::openat(directory.get(), part->c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
        directory.reset(::openat(directory.get(), part->c_str(), dir_flags));
    }
    return Fd();
}

bool read_at(int fd, void* data, std::size_t size, std::uint64_t offset) {
    auto* out = static_cast<unsigned char*>(data);
    while (size > 0) {
        const auto n = ::pread(fd, out, size, static_cast<off_t>(offset));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        out += n;
        size -= static_cast<std::size_t>(n);
        offset += static_cast<std::uint64_t>(n);
    }
    return true;
}

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

std::string fold_title_key(std::string_view s) {
    icu::UnicodeString us = icu::UnicodeString::fromUTF8(
        icu::StringPiece(s.data(), static_cast<int32_t>(s.size())));
    UErrorCode err = U_ZERO_ERROR;
    if (const icu::Normalizer2* nfc = icu::Normalizer2::getNFCInstance(err); U_SUCCESS(err) && nfc) {
        icu::UnicodeString composed = nfc->normalize(us, err);
        if (U_SUCCESS(err)) us = std::move(composed);
    }
    us.foldCase();
    err = U_ZERO_ERROR;
    if (const icu::Normalizer2* nfc = icu::Normalizer2::getNFCInstance(err); U_SUCCESS(err) && nfc) {
        icu::UnicodeString composed = nfc->normalize(us, err);
        if (U_SUCCESS(err)) us = std::move(composed);
    }
    std::string out;
    us.toUTF8String(out);
    return out;
}

std::string trim_ws(std::string_view s) {
    std::size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    std::size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    return std::string(s.substr(start, end - start));
}

bool has_epub_extension(const std::filesystem::path& p) {
    return to_lower_ascii(p.extension().string()) == ".epub";
}

std::string sanitize_filename(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (unsigned char c : raw) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_') out.push_back(static_cast<char>(c));
        else if (c == ' ') out.push_back('_');
    }
    while (!out.empty() && out.front() == '.') out.erase(out.begin());
    if (out.empty()) out = "book.epub";
    if (to_lower_ascii(out).size() < 5 || to_lower_ascii(out).substr(out.size() - 5) != ".epub") out += ".epub";
    if (out.size() > 128) out = out.substr(0, 123) + ".epub";
    return out;
}

std::string format_rfc3339_utc(std::int64_t epoch_sec) {
    std::time_t tt = static_cast<std::time_t>(epoch_sec > 0 ? epoch_sec : 0);
    std::tm tm{};
    gmtime_r(&tt, &tm);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return std::string(buf);
}

std::string xml_escape_bounded(std::string_view input, std::size_t max_escaped_bytes) {
    std::string out;
    out.reserve(std::min(input.size() + 16, max_escaped_bytes));
    std::size_t i = 0;
    while (i < input.size()) {
        const unsigned char c = static_cast<unsigned char>(input[i]);
        if (c < 0x80) {
            ++i;
            if (c < 0x20 && c != '\t' && c != '\n' && c != '\r') continue;
            std::string_view esc;
            char single = static_cast<char>(c);
            switch (c) {
                case '&': esc = "&amp;"; break;
                case '<': esc = "&lt;"; break;
                case '>': esc = "&gt;"; break;
                case '"': esc = "&quot;"; break;
                case '\'': esc = "&apos;"; break;
                default: esc = std::string_view(&single, 1); break;
            }
            if (out.size() + esc.size() > max_escaped_bytes) break;
            out.append(esc);
            continue;
        }
        std::size_t seq_len = 1;
        if ((c & 0xE0) == 0xC0) seq_len = 2;
        else if ((c & 0xF0) == 0xE0) seq_len = 3;
        else if ((c & 0xF8) == 0xF0) seq_len = 4;
        if (i + seq_len > input.size()) break;
        bool valid_cont = true;
        for (std::size_t k = 1; k < seq_len; ++k) {
            if ((static_cast<unsigned char>(input[i + k]) & 0xC0) != 0x80) {
                valid_cont = false;
                break;
            }
        }
        if (!valid_cont) {
            ++i;
            continue;
        }
        if (out.size() + seq_len > max_escaped_bytes) break;
        out.append(input.substr(i, seq_len));
        i += seq_len;
    }
    return out;
}

std::string xml_escape(std::string_view input) {
    return xml_escape_bounded(input, std::numeric_limits<std::size_t>::max());
}
void append_utf8(std::string& out, std::uint32_t cp) {
    if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return;
    if (cp < 0x80) out.push_back(static_cast<char>(cp));
    else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

std::string xml_unescape(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (std::size_t i = 0; i < input.size(); ++i) {
        if (input[i] != '&') { out.push_back(input[i]); continue; }
        const auto semi = input.find(';', i + 1);
        if (semi == std::string_view::npos || semi - i > 16) { out.push_back(input[i]); continue; }
        const auto ent = input.substr(i + 1, semi - i - 1);
        if (ent == "amp") out.push_back('&');
        else if (ent == "lt") out.push_back('<');
        else if (ent == "gt") out.push_back('>');
        else if (ent == "quot") out.push_back('"');
        else if (ent == "apos") out.push_back('\'');
        else if (ent.size() >= 2 && ent[0] == '#') {
            std::uint32_t cp = 0;
            int base = 10;
            std::string_view num = ent.substr(1);
            if (!num.empty() && (num[0] == 'x' || num[0] == 'X')) { base = 16; num.remove_prefix(1); }
            const auto res = std::from_chars(num.data(), num.data() + num.size(), cp, base);
            if (res.ec == std::errc{} && res.ptr == num.data() + num.size()) append_utf8(out, cp);
        } else {
            out.append(input.substr(i, semi - i + 1));
        }
        i = semi;
    }
    return out;
}

std::string percent_decode_path(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    auto hex_val = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (std::size_t i = 0; i < input.size(); ++i) {
        if (input[i] == '%' && i + 2 < input.size()) {
            const int hi = hex_val(input[i + 1]);
            const int lo = hex_val(input[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(input[i]);
    }
    return out;
}

std::optional<std::string> normalize_zip_path(std::string_view base_dir, std::string_view rel, bool is_uri = true) {
    if (rel.empty() || rel.find('\0') != std::string_view::npos || rel.find('\\') != std::string_view::npos)
        return std::nullopt;
    if (is_uri) {
        const auto qpos = rel.find_first_of("?#");
        if (qpos != std::string_view::npos) rel = rel.substr(0, qpos);
        if (rel.empty()) return std::nullopt;
    }
    const std::string decoded = is_uri ? percent_decode_path(rel) : std::string(rel);
    if (decoded.empty() || decoded.front() == '/' ||
        decoded.find('\0') != std::string::npos || decoded.find('\\') != std::string::npos)
        return std::nullopt;
    std::string combined;
    if (!base_dir.empty()) {
        combined.assign(base_dir);
        if (combined.back() != '/') combined.push_back('/');
    }
    combined += decoded;
    std::vector<std::string_view> parts;
    std::size_t pos = 0;
    while (pos <= combined.size()) {
        const auto slash = combined.find('/', pos);
        const auto seg = (slash == std::string::npos)
            ? std::string_view(combined).substr(pos)
            : std::string_view(combined).substr(pos, slash - pos);
        if (seg == "..") {
            if (parts.empty()) return std::nullopt;
            parts.pop_back();
        } else if (!seg.empty() && seg != ".") {
            parts.push_back(seg);
        }
        if (slash == std::string::npos) break;
        pos = slash + 1;
    }
    if (parts.empty()) return std::nullopt;
    std::string normalized;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) normalized.push_back('/');
        normalized.append(parts[i]);
    }
    return normalized;
}

std::string parent_zip_dir(std::string_view zip_path) {
    const auto slash = zip_path.rfind('/');
    return slash == std::string_view::npos ? std::string{} : std::string(zip_path.substr(0, slash));
}

struct ZipEntry {
    std::uint16_t method = 0;
    std::uint32_t compressed_size = 0;
    std::uint32_t uncompressed_size = 0;
    std::uint32_t local_header_offset = 0;
};

std::uint16_t rd16(const unsigned char* p) {
    return static_cast<std::uint16_t>(p[0]) | (static_cast<std::uint16_t>(p[1]) << 8);
}
std::uint32_t rd32(const unsigned char* p) {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

class BoundedZip {
public:
    bool open(int fd, std::uint64_t file_size) {
        if (file_size < 22) return false;
        fd_ = fd;
        file_size_ = file_size;
        const std::size_t tail_len = static_cast<std::size_t>(std::min<std::uint64_t>(file_size_, kMaxEocdSearch));
        std::vector<unsigned char> tail(tail_len);
        if (!read_at(fd_, tail.data(), tail_len, file_size_ - tail_len)) return false;
        std::size_t eocd_pos = std::string::npos;
        for (std::size_t i = tail_len - 22; ; --i) {
            if (rd32(tail.data() + i) == 0x06054b50U) {
                const std::uint16_t comment_len = rd16(tail.data() + i + 20);
                if (i + 22 + comment_len == tail_len) { eocd_pos = i; break; }
            }
            if (i == 0) break;
        }
        if (eocd_pos == std::string::npos) return false;
        const std::uint16_t entry_count = rd16(tail.data() + eocd_pos + 10);
        const std::uint32_t cd_size = rd32(tail.data() + eocd_pos + 12);
        const std::uint32_t cd_offset = rd32(tail.data() + eocd_pos + 16);
        if (entry_count > kMaxZipEntries || static_cast<std::uint64_t>(cd_offset) + cd_size > file_size_ ||
            cd_size > 16U * 1024 * 1024) return false;
        std::vector<unsigned char> cd(cd_size);
        if (!read_at(fd_, cd.data(), cd_size, cd_offset)) return false;
        std::size_t off = 0;
        for (std::uint16_t i = 0; i < entry_count; ++i) {
            if (off + 46 > cd_size || rd32(cd.data() + off) != 0x02014b50U) return false;
            const std::uint16_t method = rd16(cd.data() + off + 10);
            const std::uint32_t comp_size = rd32(cd.data() + off + 20);
            const std::uint32_t uncomp_size = rd32(cd.data() + off + 24);
            const std::uint16_t name_len = rd16(cd.data() + off + 28);
            const std::uint16_t extra_len = rd16(cd.data() + off + 30);
            const std::uint16_t comment_len = rd16(cd.data() + off + 32);
            const std::uint32_t local_off = rd32(cd.data() + off + 42);
            if (off + 46 + name_len + extra_len + comment_len > cd_size) return false;
            std::string name(reinterpret_cast<const char*>(cd.data() + off + 46), name_len);
            if (const auto norm = normalize_zip_path({}, name, /*is_uri=*/false))
                entries_[*norm] = ZipEntry{method, comp_size, uncomp_size, local_off};
            off += 46 + name_len + extra_len + comment_len;
        }
        return true;
    }

    bool entry_within_bounds(std::string_view name, std::size_t max_bytes) const {
        const auto it = entries_.find(std::string(name));
        if (it == entries_.end()) return false;
        const ZipEntry& e = it->second;
        if (e.uncompressed_size == 0 || e.uncompressed_size > max_bytes ||
            e.compressed_size > max_bytes + 65536) return false;
        if (e.method != 0 && e.method != 8) return false;
        if (e.method == 0 && e.compressed_size == 0) return false;
        if (static_cast<std::uint64_t>(e.local_header_offset) + 30 > file_size_) return false;
        return true;
    }

    std::optional<std::string> read_entry(std::string_view name, std::size_t max_bytes) {
        const auto it = entries_.find(std::string(name));
        if (it == entries_.end()) return std::nullopt;
        const ZipEntry& e = it->second;
        if (e.uncompressed_size > max_bytes || e.compressed_size > max_bytes + 65536) return std::nullopt;
        if (static_cast<std::uint64_t>(e.local_header_offset) + 30 > file_size_) return std::nullopt;
        unsigned char lfh[30];
        if (!read_at(fd_, lfh, sizeof(lfh), e.local_header_offset) || rd32(lfh) != 0x04034b50U)
            return std::nullopt;
        const std::uint64_t data_offset =
            static_cast<std::uint64_t>(e.local_header_offset) + 30 + rd16(lfh + 26) + rd16(lfh + 28);
        if (data_offset + e.compressed_size > file_size_) return std::nullopt;
        std::string comp(e.compressed_size, '\0');
        if (!read_at(fd_, comp.data(), comp.size(), data_offset)) return std::nullopt;
        if (e.method == 0) return comp.size() > max_bytes ? std::nullopt : std::optional<std::string>(std::move(comp));
        if (e.method != 8) return std::nullopt;
        z_stream zs{};
        if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) return std::nullopt;
        struct InflateGuard { z_stream* s; ~InflateGuard() { inflateEnd(s); } } guard{&zs};
        zs.next_in = reinterpret_cast<Bytef*>(comp.data());
        zs.avail_in = static_cast<uInt>(comp.size());
        std::string out;
        out.reserve(std::min<std::size_t>(e.uncompressed_size, max_bytes));
        std::array<unsigned char, 16384> chunk{};
        int rc = Z_OK;
        while (rc != Z_STREAM_END) {
            zs.next_out = chunk.data();
            zs.avail_out = static_cast<uInt>(chunk.size());
            rc = inflate(&zs, Z_NO_FLUSH);
            if (rc != Z_OK && rc != Z_STREAM_END) return std::nullopt;
            const std::size_t produced = chunk.size() - zs.avail_out;
            if (out.size() + produced > max_bytes) return std::nullopt;
            out.append(reinterpret_cast<const char*>(chunk.data()), produced);
            if (rc == Z_OK && zs.avail_in == 0 && produced == 0) return std::nullopt;
        }
        return out;
    }

private:
    int fd_ = -1; // borrowed from the caller
    std::uint64_t file_size_ = 0;
    std::unordered_map<std::string, ZipEntry> entries_;
};
std::string local_tag_name(std::string_view raw) {
    const auto colon = raw.rfind(':');
    return to_lower_ascii(colon == std::string_view::npos ? raw : raw.substr(colon + 1));
}

struct XmlAttrs {
    std::unordered_map<std::string, std::string> map;
    std::string get(std::string_view key) const {
        const auto it = map.find(to_lower_ascii(key));
        return it == map.end() ? std::string{} : it->second;
    }
};

XmlAttrs parse_attrs(std::string_view s) {
    XmlAttrs attrs;
    std::size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
        if (i >= s.size() || s[i] == '/' || s[i] == '>') break;
        const std::size_t kstart = i;
        while (i < s.size() && !std::isspace(static_cast<unsigned char>(s[i])) &&
               s[i] != '=' && s[i] != '/' && s[i] != '>') ++i;
        const std::string key = local_tag_name(s.substr(kstart, i - kstart));
        while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
        if (i >= s.size() || s[i] != '=') continue;
        ++i;
        while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
        if (i >= s.size() || (s[i] != '"' && s[i] != '\'')) continue;
        const char quote = s[i++];
        const std::size_t vstart = i;
        while (i < s.size() && s[i] != quote) ++i;
        if (i >= s.size()) break;
        if (!key.empty()) attrs.map[key] = xml_unescape(s.substr(vstart, i - vstart));
        ++i;
    }
    return attrs;
}

struct XmlElement {
    std::string name;
    XmlAttrs attrs;
    std::string text;
    std::vector<std::string> ancestors;
};

std::vector<XmlElement> scan_xml_elements(std::string_view xml) {
    std::vector<XmlElement> result;
    std::vector<std::string> stack;
    std::size_t i = 0;
    while (i < xml.size()) {
        const auto lt = xml.find('<', i);
        if (lt == std::string_view::npos) break;
        if (xml.substr(lt, 4) == "<!--") {
            const auto end = xml.find("-->", lt + 4);
            if (end == std::string_view::npos) break;
            i = end + 3;
            continue;
        }
        if (xml.substr(lt, 9) == "<![CDATA[") {
            const auto end = xml.find("]]>", lt + 9);
            if (end == std::string_view::npos) break;
            i = end + 3;
            continue;
        }
        if (lt + 1 < xml.size() && xml[lt + 1] == '?') {
            const auto end = xml.find("?>", lt + 2);
            if (end == std::string_view::npos) break;
            i = end + 2;
            continue;
        }
        if (lt + 1 < xml.size() && xml[lt + 1] == '!') {
            const auto gt = xml.find('>', lt + 2);
            if (gt == std::string_view::npos) break;
            i = gt + 1;
            continue;
        }
        if (lt + 1 < xml.size() && xml[lt + 1] == '/') {
            const auto gt = xml.find('>', lt + 2);
            if (gt == std::string_view::npos) break;
            const auto cname = local_tag_name(trim_ws(xml.substr(lt + 2, gt - (lt + 2))));
            for (std::size_t k = stack.size(); k > 0; --k) {
                if (stack[k - 1] == cname) {
                    stack.resize(k - 1);
                    break;
                }
            }
            i = gt + 1;
            continue;
        }
        std::size_t p = lt + 1;
        char quote = 0;
        while (p < xml.size()) {
            const char c = xml[p];
            if (quote) { if (c == quote) quote = 0; }
            else { if (c == '"' || c == '\'') quote = c; else if (c == '>') break; }
            ++p;
        }
        if (p >= xml.size()) break;
        std::string_view inside = xml.substr(lt + 1, p - (lt + 1));
        const bool self_closing = !inside.empty() && inside.back() == '/';
        if (self_closing) inside.remove_suffix(1);
        std::size_t nend = 0;
        while (nend < inside.size() && !std::isspace(static_cast<unsigned char>(inside[nend]))) ++nend;
        const std::string lname = local_tag_name(inside.substr(0, nend));
        XmlAttrs attrs = parse_attrs(inside.substr(nend));
        std::string text;
        if (!self_closing &&
            (lname == "title" || lname == "creator" || lname == "language" ||
             lname == "identifier" || lname == "description" || lname == "meta")) {
            std::size_t scan = p + 1;
            while (scan < xml.size()) {
                const auto next_lt = xml.find('<', scan);
                if (next_lt == std::string_view::npos) break;
                // S158: Decode XML entities once on ordinary character data only.
                text.append(xml_unescape(xml.substr(scan, next_lt - scan)));
                if (xml.substr(next_lt, 4) == "<!--") {
                    const auto cend = xml.find("-->", next_lt + 4);
                    if (cend == std::string_view::npos) break;
                    scan = cend + 3;
                    continue;
                }
                if (next_lt + 1 < xml.size() && xml[next_lt + 1] == '?') {
                    const auto pend = xml.find("?>", next_lt + 2);
                    if (pend == std::string_view::npos) break;
                    scan = pend + 2;
                    continue;
                }
                if (xml.substr(next_lt, 9) == "<![CDATA[") {
                    const auto cend = xml.find("]]>", next_lt + 9);
                    if (cend == std::string_view::npos) break;
                    // S158: Preserve CDATA payload literally without entity unescaping.
                    text.append(xml.substr(next_lt + 9, cend - (next_lt + 9)));
                    scan = cend + 3;
                    continue;
                }
                if (next_lt + 1 < xml.size() && xml[next_lt + 1] == '/') {
                    const auto cgt = xml.find('>', next_lt + 2);
                    if (cgt == std::string_view::npos) break;
                    const auto cname = local_tag_name(trim_ws(xml.substr(next_lt + 2, cgt - (next_lt + 2))));
                    scan = cgt + 1;
                    if (cname == lname) break;
                    continue;
                }
                break;
            }
            text = trim_ws(text);
        }
        result.push_back(XmlElement{lname, std::move(attrs), std::move(text), stack});
        if (!self_closing && !lname.empty()) stack.push_back(lname);
        i = p + 1;
    }
    return result;
}

bool valid_image_mime(std::string_view mime) {
    const auto lower = to_lower_ascii(mime);
    return lower == "image/jpeg" || lower == "image/jpg" ||
           lower == "image/png" || lower == "image/webp" || lower == "image/gif";
}

std::string normalize_image_mime(std::string_view mime) {
    const auto lower = to_lower_ascii(mime);
    return lower == "image/jpg" ? "image/jpeg" : lower;
}

std::string guess_image_mime_from_path(std::string_view path) {
    const auto dot = path.rfind('.');
    if (dot == std::string_view::npos) return {};
    const auto ext = to_lower_ascii(path.substr(dot));
    if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
    if (ext == ".png") return "image/png";
    if (ext == ".webp") return "image/webp";
    if (ext == ".gif") return "image/gif";
    return {};
}

bool has_token(std::string_view list, std::string_view token) {
    std::size_t pos = 0;
    while (pos < list.size()) {
        while (pos < list.size() && std::isspace(static_cast<unsigned char>(list[pos]))) ++pos;
        const std::size_t start = pos;
        while (pos < list.size() && !std::isspace(static_cast<unsigned char>(list[pos]))) ++pos;
        if (pos > start && to_lower_ascii(list.substr(start, pos - start)) == token) return true;
    }
    return false;
}

struct CoverCandidateInfo {
    std::string zip_path;
    std::string mime;
};

struct BookMetadata {
    std::string title;
    std::vector<std::string> authors;
    std::string language, identifier, series, series_index, summary;
    std::vector<CoverCandidateInfo> cover_candidates;
};

// S174: Decode UTF-16LE/BE (BOM-prefixed or BOM-less XML starting with '<') and UTF-8 BOM
// into validated, size-bounded UTF-8 before byte-oriented XML scanning.
std::optional<std::string> decode_xml_to_utf8(std::string_view raw, std::size_t max_decoded_bytes) {
    if (raw.empty()) return std::string{};
    const auto b0 = static_cast<unsigned char>(raw[0]);
    if (raw.size() >= 3 && b0 == 0xEF &&
        static_cast<unsigned char>(raw[1]) == 0xBB &&
        static_cast<unsigned char>(raw[2]) == 0xBF) {
        return std::string(raw.substr(3));
    }
    bool is_utf16 = false;
    bool little_endian = true;
    std::size_t offset = 0;
    if (raw.size() >= 2) {
        const auto b1 = static_cast<unsigned char>(raw[1]);
        if (b0 == 0xFF && b1 == 0xFE) {
            is_utf16 = true;
            little_endian = true;
            offset = 2;
        } else if (b0 == 0xFE && b1 == 0xFF) {
            is_utf16 = true;
            little_endian = false;
            offset = 2;
        } else if (b0 == '<' && b1 == 0x00) {
            is_utf16 = true;
            little_endian = true;
            offset = 0;
        } else if (b0 == 0x00 && b1 == '<') {
            is_utf16 = true;
            little_endian = false;
            offset = 0;
        }
    }
    if (!is_utf16) {
        return std::string(raw);
    }
    const std::size_t payload_bytes = raw.size() - offset;
    if ((payload_bytes & 1u) != 0) {
        return std::nullopt; // Truncated UTF-16 byte stream
    }
    std::string out;
    out.reserve(std::min<std::size_t>(payload_bytes, max_decoded_bytes));
    auto read_u16 = [&](std::size_t pos) -> std::uint16_t {
        const auto c0 = static_cast<unsigned char>(raw[pos]);
        const auto c1 = static_cast<unsigned char>(raw[pos + 1]);
        return little_endian
            ? static_cast<std::uint16_t>(c0 | (c1 << 8))
            : static_cast<std::uint16_t>((c0 << 8) | c1);
    };
    auto append_utf8 = [&](std::uint32_t cp) -> bool {
        if (cp <= 0x7Fu) {
            if (out.size() + 1 > max_decoded_bytes) return false;
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FFu) {
            if (out.size() + 2 > max_decoded_bytes) return false;
            out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp <= 0xFFFFu) {
            if (out.size() + 3 > max_decoded_bytes) return false;
            out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp <= 0x10FFFFu) {
            if (out.size() + 4 > max_decoded_bytes) return false;
            out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else {
            return false;
        }
        return true;
    };
    for (std::size_t pos = offset; pos < raw.size(); pos += 2) {
        const std::uint16_t u1 = read_u16(pos);
        if (u1 >= 0xD800u && u1 <= 0xDBFFu) {
            if (pos + 2 >= raw.size()) return std::nullopt; // Truncated surrogate pair
            const std::uint16_t u2 = read_u16(pos + 2);
            if (u2 < 0xDC00u || u2 > 0xDFFFu) return std::nullopt; // Invalid low surrogate
            pos += 2;
            const std::uint32_t cp = 0x10000u +
                ((static_cast<std::uint32_t>(u1 - 0xD800u) << 10) |
                 static_cast<std::uint32_t>(u2 - 0xDC00u));
            if (!append_utf8(cp)) return std::nullopt;
        } else if (u1 >= 0xDC00u && u1 <= 0xDFFFu) {
            return std::nullopt; // Unpaired low surrogate
        } else {
            if (!append_utf8(u1)) return std::nullopt;
        }
    }
    return out;
}

void parse_epub_metadata(BoundedZip& zip, BookMetadata& meta) {
    const auto container_raw = zip.read_entry("META-INF/container.xml", OpdsCatalog::kMaxXmlBytes);
    if (!container_raw) return;
    const auto container_xml = decode_xml_to_utf8(*container_raw, OpdsCatalog::kMaxXmlBytes);
    if (!container_xml) return;
    // S195: Collect normalized rootfile candidates in declaration order and select the
    // first existing eligible OPF (omitted or application/oebps-package+xml media-type)
    // using bounded ZIP membership checks before inflating, matching Reader's package choice.
    std::vector<std::string> opf_candidates;
    for (const auto& el : scan_xml_elements(*container_xml)) {
        if (el.name != "rootfile") continue;
        const auto raw_path = el.attrs.get("full-path");
        if (raw_path.empty()) continue;
        const auto normalized = normalize_zip_path({}, raw_path);
        if (!normalized) continue;
        const auto mt = to_lower_ascii(trim_ws(el.attrs.get("media-type")));
        if (mt.empty() || mt == "application/oebps-package+xml") {
            opf_candidates.push_back(*normalized);
        }
    }
    std::optional<std::string> opf_zip_path;
    for (const auto& cand : opf_candidates) {
        if (zip.entry_within_bounds(cand, OpdsCatalog::kMaxXmlBytes)) {
            opf_zip_path = cand;
            break;
        }
    }
    if (!opf_zip_path) return;
    const auto opf_raw = zip.read_entry(*opf_zip_path, OpdsCatalog::kMaxXmlBytes);
    if (!opf_raw) return;
    const auto opf_xml = decode_xml_to_utf8(*opf_raw, OpdsCatalog::kMaxXmlBytes);
    if (!opf_xml) return;
    struct ManifestItem { std::string id, href, media_type, properties; };
    std::vector<ManifestItem> manifest;
    std::string epub2_cover_id;
    std::string unique_id_ref;
    std::vector<std::pair<std::string, std::string>> identifiers;
    std::vector<std::pair<std::string, std::string>> titles;
    struct CreatorEntry {
        std::string id;
        std::string attr_role;
        std::string name;
    };
    std::vector<CreatorEntry> creators;
    std::vector<std::pair<std::string, std::string>> collections;
    std::string calibre_series;
    std::string calibre_series_index;
    std::unordered_map<std::string, std::string> title_types;
    std::unordered_map<std::string, std::string> collection_types;
    std::unordered_map<std::string, std::string> collection_positions;
    std::unordered_map<std::string, std::vector<std::string>> creator_roles;
    auto parse_refines_id = [](std::string_view raw) -> std::string {
        // S183: Keep trimmed owning string alive while stripping '#' so long (non-SSO) IDs never dangle.
        const std::string trimmed = trim_ws(raw);
        std::string_view t = trimmed;
        if (!t.empty() && t.front() == '#') t.remove_prefix(1);
        return trim_ws(t);
    };
    for (const auto& el : scan_xml_elements(*opf_xml)) {
        const bool in_collection =
            std::find(el.ancestors.begin(), el.ancestors.end(), "collection") != el.ancestors.end();
        const bool in_package_metadata =
            !in_collection &&
            std::find(el.ancestors.begin(), el.ancestors.end(), "metadata") != el.ancestors.end();
        if (el.name == "package" && unique_id_ref.empty()) {
            unique_id_ref = el.attrs.get("unique-identifier");
        } else if (el.name == "item" && !in_collection) {
            ManifestItem item{el.attrs.get("id"), el.attrs.get("href"), el.attrs.get("media-type"), el.attrs.get("properties")};
            if (!item.href.empty()) manifest.push_back(std::move(item));
        } else if (!in_package_metadata) {
            continue;
        } else if (el.name == "title" && !el.text.empty()) {
            titles.emplace_back(trim_ws(el.attrs.get("id")), el.text);
        } else if (el.name == "creator" && !el.text.empty()) {
            if (creators.size() < 256) {
                std::string attr_role = trim_ws(el.attrs.get("opf:role"));
                if (attr_role.empty()) attr_role = trim_ws(el.attrs.get("role"));
                creators.push_back(CreatorEntry{trim_ws(el.attrs.get("id")), to_lower_ascii(attr_role), el.text});
            }
        } else if (el.name == "language" && meta.language.empty() && !el.text.empty()) meta.language = el.text;
        else if (el.name == "identifier" && !el.text.empty()) {
            identifiers.emplace_back(el.attrs.get("id"), el.text);
        }
        else if (el.name == "description" && meta.summary.empty() && !el.text.empty()) {
            // S86: Truncate on a valid UTF-8 scalar boundary (never split multi-byte sequences).
            std::size_t cut = std::min<std::size_t>(el.text.size(), 1024);
            while (cut > 0 && cut < el.text.size() && (static_cast<unsigned char>(el.text[cut]) & 0xC0u) == 0x80u) {
                --cut;
            }
            meta.summary = el.text.substr(0, cut);
        }
        else if (el.name == "meta") {
            const auto name = to_lower_ascii(el.attrs.get("name"));
            const auto prop = to_lower_ascii(el.attrs.get("property"));
            if (name == "cover" && epub2_cover_id.empty()) epub2_cover_id = el.attrs.get("content");
            else if (name == "calibre:series" && calibre_series.empty()) {
                calibre_series = trim_ws(el.attrs.get("content"));
            } else if (name == "calibre:series_index" && calibre_series_index.empty()) {
                calibre_series_index = trim_ws(el.attrs.get("content"));
            } else if (prop == "belongs-to-collection" && !el.text.empty()) {
                collections.emplace_back(trim_ws(el.attrs.get("id")), el.text);
            } else if (prop == "title-type" && !el.text.empty()) {
                const std::string target_id = parse_refines_id(el.attrs.get("refines"));
                if (!target_id.empty()) {
                    title_types.emplace(target_id, to_lower_ascii(trim_ws(el.text)));
                }
            } else if (prop == "collection-type" && !el.text.empty()) {
                const std::string target_id = parse_refines_id(el.attrs.get("refines"));
                if (!target_id.empty()) {
                    collection_types.emplace(target_id, to_lower_ascii(trim_ws(el.text)));
                }
            } else if (prop == "group-position" && !el.text.empty()) {
                const std::string target_id = parse_refines_id(el.attrs.get("refines"));
                const std::string pos_val = trim_ws(el.text);
                if (!target_id.empty() && !pos_val.empty()) {
                    collection_positions.emplace(target_id, pos_val);
                }
            } else if (prop == "role" && !el.text.empty()) {
                const std::string target_id = parse_refines_id(el.attrs.get("refines"));
                if (!target_id.empty()) {
                    const std::string role_val = to_lower_ascii(trim_ws(el.text));
                    if (!role_val.empty()) {
                        creator_roles[target_id].push_back(role_val);
                    }
                }
            }
        }
    }
    // S164: Select dc:title refined as title-type=main (order-independent), falling back to first dc:title.
    for (const auto& [id_attr, text] : titles) {
        if (!id_attr.empty()) {
            if (auto it = title_types.find(id_attr); it != title_types.end() && it->second == "main") {
                meta.title = text;
                break;
            }
        }
    }
    if (meta.title.empty() && !titles.empty()) {
        meta.title = titles.front().second;
    }
    // S179: Select authors using EPUB 3 role refinements and EPUB 2 opf:role attributes before
    // applying the 16-author limit. Prefer explicit authors ("aut"/"author"), falling back to
    // unqualified creators (empty role); omit creators explicitly marked as non-authors (e.g. trl/ill).
    // S180: Accumulate all role refinements per creator (including forward references).
    // Treat creator as author if ANY role is "aut"/"author"; deduplicate credit and preserve order.
    {
        auto has_author_role = [&](const CreatorEntry& c) -> bool {
            if (!c.id.empty()) {
                if (auto it = creator_roles.find(c.id); it != creator_roles.end()) {
                    for (const auto& r : it->second) {
                        if (r == "aut" || r == "author") return true;
                    }
                }
            }
            return c.attr_role == "aut" || c.attr_role == "author";
        };
        auto has_any_role = [&](const CreatorEntry& c) -> bool {
            if (!c.id.empty()) {
                if (auto it = creator_roles.find(c.id); it != creator_roles.end() && !it->second.empty()) {
                    return true;
                }
            }
            return !c.attr_role.empty();
        };
        auto push_unique_author = [&](const std::string& name) {
            if (meta.authors.size() >= 16) return;
            for (const auto& existing : meta.authors) {
                if (existing == name) return;
            }
            meta.authors.push_back(name);
        };
        for (const auto& c : creators) {
            if (has_author_role(c)) {
                push_unique_author(c.name);
            }
        }
        if (meta.authors.empty()) {
            for (const auto& c : creators) {
                if (!has_any_role(c)) {
                    push_unique_author(c.name);
                }
            }
        }
    }
    // S164: Select belongs-to-collection refined as collection-type=series (order-independent),
    // falling back to first unrefined belongs-to-collection (never collection-type=set), then calibre:series.
    for (const auto& [id_attr, text] : collections) {
        if (!id_attr.empty()) {
            if (auto it = collection_types.find(id_attr); it != collection_types.end() && it->second == "series") {
                meta.series = text;
                if (auto pit = collection_positions.find(id_attr); pit != collection_positions.end()) {
                    meta.series_index = pit->second;
                }
                break;
            }
        }
    }
    if (meta.series.empty()) {
        for (const auto& [id_attr, text] : collections) {
            if (id_attr.empty() || collection_types.find(id_attr) == collection_types.end()) {
                meta.series = text;
                if (!id_attr.empty()) {
                    if (auto pit = collection_positions.find(id_attr); pit != collection_positions.end()) {
                        meta.series_index = pit->second;
                    }
                }
                break;
            }
        }
    }
    if (meta.series.empty() && !calibre_series.empty()) {
        meta.series = calibre_series;
        meta.series_index = calibre_series_index;
    }
    // S85: Select dc:identifier matching package unique-identifier, falling back to first non-empty identifier.
    if (!unique_id_ref.empty()) {
        for (const auto& [id_attr, text] : identifiers) {
            if (id_attr == unique_id_ref) { meta.identifier = text; break; }
        }
    }
    if (meta.identifier.empty() && !identifiers.empty()) {
        meta.identifier = identifiers.front().second;
    }
    const std::string opf_dir = parent_zip_dir(*opf_zip_path);
    auto try_add_cover_candidate = [&](const ManifestItem& item) {
        const auto resolved = normalize_zip_path(opf_dir, item.href);
        if (!resolved) return;
        std::string mime = valid_image_mime(item.media_type) ? normalize_image_mime(item.media_type)
                                                             : guess_image_mime_from_path(*resolved);
        if (mime.empty()) return;
        if (!zip.entry_within_bounds(*resolved, OpdsCatalog::kMaxCoverBytes)) return;
        for (const auto& existing : meta.cover_candidates) {
            if (existing.zip_path == *resolved) return;
        }
        meta.cover_candidates.push_back(CoverCandidateInfo{*resolved, std::move(mime)});
    };
    for (const auto& item : manifest) {
        if (has_token(item.properties, "cover-image")) try_add_cover_candidate(item);
    }
    if (!epub2_cover_id.empty()) {
        for (const auto& item : manifest) {
            if (item.id == epub2_cover_id) try_add_cover_candidate(item);
        }
    }
    for (const auto& item : manifest) {
        const auto lid = to_lower_ascii(item.id);
        if ((lid == "cover" || lid == "cover-image" || lid == "cover_image") &&
            valid_image_mime(item.media_type)) {
            try_add_cover_candidate(item);
        }
    }
}

bool path_stays_within_root(const std::filesystem::path& root, const std::filesystem::path& target) {
    auto r_it = root.begin(), t_it = target.begin();
    for (; r_it != root.end(); ++r_it, ++t_it) if (t_it == target.end() || *r_it != *t_it) return false;
    return t_it != target.end();
}

template<class Visit>
void visit_epubs(const std::filesystem::path& root, Visit visit) {
    std::error_code ec;
    std::filesystem::recursive_directory_iterator it(
        root, std::filesystem::directory_options::skip_permission_denied, ec);
    if (ec) return;

    std::unordered_set<std::filesystem::path> seen;
    for (const auto end = std::filesystem::recursive_directory_iterator{}; it != end; it.increment(ec)) {
        if (ec) { ec.clear(); continue; }
        if (static_cast<std::size_t>(it.depth()) > OpdsCatalog::kMaxScanDepth) {
            it.disable_recursion_pending();
            continue;
        }
        const auto& entry = *it;
        if (entry.is_symlink(ec) && entry.is_directory(ec)) {
            it.disable_recursion_pending();
            continue;
        }
        if (!entry.is_regular_file(ec) || !has_epub_extension(entry.path())) continue;
        const auto canon = std::filesystem::canonical(entry.path(), ec);
        if (ec || !path_stays_within_root(root, canon)) continue;
        const auto relative = canon.lexically_relative(root);

        struct stat st{};
        if (::lstat(canon.c_str(), &st) != 0) continue;
        const auto version = book_version(st);
        if (!version || !seen.emplace(relative).second) continue;
        if (!visit(relative, *version) || seen.size() >= OpdsCatalog::kMaxBooks) return;
    }
}
} // namespace

struct OpdsCatalog::CoverCandidate {
    std::string zip_path;
    std::string mime;
};

struct OpdsCatalog::BookEdition {
    BookEdition(std::string id, std::filesystem::path relative, FileVersion version, int fd)
        : id(std::move(id)), relative(std::move(relative)), version(version) {
        BoundedZip zip;
        if (zip.open(fd, version.size)) parse_epub_metadata(zip, meta);
        if (meta.title.empty()) {
            meta.title = trim_ws(this->relative.stem().string());
            if (meta.title.empty()) meta.title = "Untitled";
        }
        folded_title = fold_title_key(meta.title);
    }

    std::string id;
    std::filesystem::path relative;
    FileVersion version;
    BookMetadata meta;
    std::string folded_title;

    // Digest and cover payload verification are lazy so off-page books do not read payload bytes.
    mutable std::mutex digest_mutex;
    mutable std::string digest;
    mutable bool cover_verified = false;
    mutable std::optional<CoverCandidate> verified_cover;
};

struct OpdsCatalog::FeedSnapshot {
    std::string rev;
    std::string state_digest;
    std::vector<Book> books;
    std::int64_t latest_mtime = 0;
};

struct OpdsCatalog::SnapshotEntry {
    std::shared_ptr<const FeedSnapshot> snapshot;
    std::chrono::steady_clock::time_point last_used_at;
};

std::string OpdsCatalog::normalize_base_path(std::string_view raw) {
    if (raw.empty() || raw == "/") return {};
    if (raw.size() > 256 || raw.front() != '/') {
        throw RuntimeError("invalid_opds_base_path");
    }
    std::string_view trimmed = raw;
    if (trimmed.size() > 1 && trimmed.back() == '/') {
        trimmed.remove_suffix(1);
    }
    if (trimmed.empty() || trimmed == "/") {
        throw RuntimeError("invalid_opds_base_path");
    }
    for (char c : trimmed) {
        const unsigned char uc = static_cast<unsigned char>(c);
        const bool ok = (uc >= 'A' && uc <= 'Z') || (uc >= 'a' && uc <= 'z') ||
                        (uc >= '0' && uc <= '9') || c == '/' || c == '-' ||
                        c == '_' || c == '.' || c == '~';
        if (!ok) {
            throw RuntimeError("invalid_opds_base_path");
        }
    }
    // Reject empty segments ("//"), "." and ".." segments.
    std::size_t pos = 1;
    while (pos <= trimmed.size()) {
        const std::size_t slash = trimmed.find('/', pos);
        const std::string_view seg = (slash == std::string_view::npos)
            ? trimmed.substr(pos)
            : trimmed.substr(pos, slash - pos);
        if (seg.empty() || seg == "." || seg == "..") {
            throw RuntimeError("invalid_opds_base_path");
        }
        if (slash == std::string_view::npos) break;
        pos = slash + 1;
    }
    return std::string(trimmed);
}

OpdsCatalog::OpdsCatalog(std::filesystem::path library_dir, std::string base_path)
    : base_path_(normalize_base_path(base_path)) {
    std::error_code ec;
    if (library_dir.empty() || !std::filesystem::exists(library_dir, ec) ||
        !std::filesystem::is_directory(library_dir, ec)) {
        throw RuntimeError("opds_library_dir_invalid");
    }
    root_ = std::filesystem::canonical(library_dir, ec);
    if (ec || !std::filesystem::is_directory(root_, ec)) {
        throw RuntimeError("opds_library_dir_invalid");
    }
    // S#107: Bind snapshot tokens to an instance-unique nonce so a recreated catalog or
    // restarted server never reuses a pre-restart revision token even with the same book count.
    static std::atomic<std::uint64_t> instance_counter{0};
    std::random_device rd;
    const std::uint64_t r1 = (static_cast<std::uint64_t>(rd()) << 32) ^ static_cast<std::uint64_t>(rd());
    const auto now_ns = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto seq = ++instance_counter;
    instance_nonce_ = hex_prefix_sha256(
        std::to_string(r1) + ":" + std::to_string(now_ns) + ":" + std::to_string(seq) + ":" + root_.string(),
        16);
}

OpdsCatalog::~OpdsCatalog() = default;

bool OpdsCatalog::valid_book_id(std::string_view id) noexcept {
    if (id.size() != 32) return false;
    for (char c : id) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

bool OpdsCatalog::valid_sha256_hex(std::string_view hex) noexcept {
    if (hex.size() != 64) return false;
    for (char c : hex) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

std::vector<OpdsCatalog::Book> OpdsCatalog::scan_books() const {
    std::vector<Book> books;
    MetadataCache next_cache;
    visit_epubs(root_, [&](const std::filesystem::path& relative, const FileVersion& version) {
        const auto id = hex_prefix_sha256(relative.generic_string(), 32);
        auto book = cached_book(id);
        if (!book || book->version != version) {
            const auto fd = open_book(root_, relative);
            if (book_version(fd.get()) != version) return true;
            book = std::make_shared<BookEdition>(id, relative, version, fd.get());
            if (book_version(fd.get()) != version) return true;
        }
        next_cache.emplace(book->id, book);
        books.push_back(std::move(book));
        return true;
    });
    {
        std::lock_guard lock(cache_mutex_);
        meta_cache_.swap(next_cache);
    }
    std::sort(books.begin(), books.end(), [](const Book& a, const Book& b) {
        if (a->folded_title != b->folded_title) return a->folded_title < b->folded_title;
        if (a->meta.title != b->meta.title) return a->meta.title < b->meta.title;
        if (a->meta.identifier != b->meta.identifier) return a->meta.identifier < b->meta.identifier;
        return a->relative.native() < b->relative.native();
    });
    return books;
}

OpdsCatalog::Book OpdsCatalog::cached_book(const std::string& book_id) const {
    std::lock_guard lock(cache_mutex_);
    const auto found = meta_cache_.find(book_id);
    return found == meta_cache_.end() ? nullptr : found->second;
}

std::optional<std::filesystem::path> OpdsCatalog::find_book_path(std::string_view book_id) const {
    if (!valid_book_id(book_id)) return std::nullopt;
    const auto cached = cached_book(std::string(book_id));
    // If only a symlink made this path discoverable, require the alias to still be present.
    if (cached && has_epub_extension(cached->relative) &&
        static_cast<std::size_t>(std::distance(cached->relative.begin(), cached->relative.end())) <= kMaxScanDepth + 1)
        return cached->relative;

    std::optional<std::filesystem::path> relative;
    visit_epubs(root_, [&](const std::filesystem::path& path, const FileVersion&) {
        if (hex_prefix_sha256(path.generic_string(), 32) != book_id) return true;
        relative = path;
        return false;
    });
    return relative;
}

std::string_view OpdsCatalog::acquisition_digest(const BookEdition& book) const {
    std::lock_guard lock(book.digest_mutex);
    if (!book.digest.empty()) return book.digest;
    const auto fd = open_book(root_, book.relative);
    if (book_version(fd.get()) != book.version) return {};
    auto digest = sha256_fd_hex(fd.get(), book.version.size);
    if (book_version(fd.get()) != book.version || digest.empty()) return {};
    book.digest = std::move(digest);
    return book.digest;
}

std::optional<OpdsCatalog::CoverCandidate> OpdsCatalog::resolve_cover_for_edition(
    const BookEdition& book, int fd, std::string* out_bytes, bool allow_stale_fallback) const {
    if (book.meta.cover_candidates.empty()) return std::nullopt;
    const auto fallback = allow_stale_fallback
        ? std::optional<CoverCandidate>{CoverCandidate{
              book.meta.cover_candidates.front().zip_path,
              book.meta.cover_candidates.front().mime,
          }}
        : std::nullopt;

    std::optional<CoverCandidate> known;
    bool already_verified = false;
    {
        std::lock_guard lock(book.digest_mutex);
        if (book.cover_verified) {
            already_verified = true;
            known = book.verified_cover;
        }
    }
    if (already_verified) {
        if (!known || !out_bytes) return known;
        if (book_version(fd) != book.version) return std::nullopt;
        BoundedZip zip;
        if (!zip.open(fd, book.version.size)) return std::nullopt;
        auto bytes = zip.read_entry(known->zip_path, kMaxCoverBytes);
        if (!bytes || bytes->empty() || book_version(fd) != book.version) return std::nullopt;
        *out_bytes = std::move(*bytes);
        return known;
    }

    if (book_version(fd) != book.version) return fallback;
    BoundedZip zip;
    if (!zip.open(fd, book.version.size)) {
        if (book_version(fd) == book.version) {
            std::lock_guard lock(book.digest_mutex);
            if (!book.cover_verified) {
                book.cover_verified = true;
                book.verified_cover = std::nullopt;
            }
            return book.verified_cover;
        }
        return fallback;
    }

    for (const auto& cand : book.meta.cover_candidates) {
        auto bytes = zip.read_entry(cand.zip_path, kMaxCoverBytes);
        if (bytes && !bytes->empty()) {
            if (book_version(fd) != book.version) return fallback;
            std::optional<CoverCandidate> resolved;
            {
                std::lock_guard lock(book.digest_mutex);
                if (!book.cover_verified) {
                    book.cover_verified = true;
                    book.verified_cover = CoverCandidate{cand.zip_path, cand.mime};
                }
                resolved = book.verified_cover;
            }
            if (!resolved) return std::nullopt;
            if (out_bytes) {
                if (resolved->zip_path == cand.zip_path) {
                    *out_bytes = std::move(*bytes);
                } else {
                    auto exact = zip.read_entry(resolved->zip_path, kMaxCoverBytes);
                    if (!exact || exact->empty() || book_version(fd) != book.version) return std::nullopt;
                    *out_bytes = std::move(*exact);
                }
            }
            return resolved;
        }
    }

    if (book_version(fd) == book.version) {
        std::lock_guard lock(book.digest_mutex);
        if (!book.cover_verified) {
            book.cover_verified = true;
            book.verified_cover = std::nullopt;
        }
        return book.verified_cover;
    }
    return fallback;
}

std::optional<OpdsCatalog::CoverCandidate> OpdsCatalog::resolve_page_cover(const BookEdition& book) const {
    if (book.meta.cover_candidates.empty()) return std::nullopt;
    {
        std::lock_guard lock(book.digest_mutex);
        if (book.cover_verified) return book.verified_cover;
    }
    const auto fd = open_book(root_, book.relative);
    return resolve_cover_for_edition(book, fd.get(), nullptr, /*allow_stale_fallback=*/true);
}

std::string OpdsCatalog::render_feed(std::size_t page, std::size_t page_size) const {
    return *render_feed_revision(page, page_size, {});
}

std::optional<std::string> OpdsCatalog::render_feed_revision(std::size_t page, std::size_t page_size,
                                                             std::string_view rev) const {
    constexpr auto kSnapshotTtl = std::chrono::minutes(10);
    constexpr std::size_t kMaxSnapshots = 16;
    const auto prune = [&](std::chrono::steady_clock::time_point now) {
        while (!snapshots_.empty() && (now - snapshots_.front().last_used_at) > kSnapshotTtl)
            snapshots_.pop_front();
    };
    const auto compute_state_digest = [](const std::vector<Book>& books) {
        std::ostringstream key;
        key << books.size() << '\n';
        for (const auto& b : books) {
            key << b->id << '\0' << b->relative.generic_string() << '\0'
                << b->version.dev << ':' << b->version.ino << ':' << b->version.size << ':'
                << b->version.mtime_sec << ':' << b->version.mtime_nsec << ':'
                << b->version.ctime_sec << ':' << b->version.ctime_nsec << '\n';
        }
        return hex_prefix_sha256(key.str(), 64);
    };
    const auto same_state = [](const FeedSnapshot& snap, std::string_view state_digest, const std::vector<Book>& books) {
        if (snap.state_digest != state_digest || snap.books.size() != books.size()) return false;
        for (std::size_t i = 0; i < books.size(); ++i) {
            const auto& lhs = *snap.books[i];
            const auto& rhs = *books[i];
            if (lhs.id != rhs.id || lhs.relative != rhs.relative || !(lhs.version == rhs.version)) {
                return false;
            }
        }
        return true;
    };

    if (!rev.empty()) {
        std::shared_ptr<const FeedSnapshot> snapshot;
        {
            std::lock_guard lock(cache_mutex_);
            const auto now = std::chrono::steady_clock::now();
            prune(now);
            for (auto it = snapshots_.begin(); it != snapshots_.end(); ++it) {
                if (it->snapshot->rev == rev) {
                    snapshot = it->snapshot;
                    auto entry = *it;
                    entry.last_used_at = now;
                    snapshots_.erase(it);
                    snapshots_.push_back(std::move(entry));
                    break;
                }
            }
        }
        if (!snapshot) return std::nullopt;
        return format_feed_xml(*snapshot, page, page_size);
    }

    auto books = scan_books();
    const auto state_digest = compute_state_digest(books);
    std::shared_ptr<const FeedSnapshot> snapshot;
    {
        std::lock_guard lock(cache_mutex_);
        const auto now = std::chrono::steady_clock::now();
        prune(now);
        for (auto it = snapshots_.rbegin(); it != snapshots_.rend(); ++it) {
            if (same_state(*it->snapshot, state_digest, books)) {
                snapshot = it->snapshot;
                const auto fwd = std::prev(it.base());
                auto entry = *fwd;
                entry.last_used_at = now;
                snapshots_.erase(fwd);
                snapshots_.push_back(std::move(entry));
                break;
            }
        }
        if (!snapshot) {
            auto created = std::make_shared<FeedSnapshot>();
            created->books = std::move(books);
            created->state_digest = state_digest;
            for (const auto& book : created->books)
                created->latest_mtime = std::max(created->latest_mtime, book->version.mtime_sec);
            created->rev = hex_prefix_sha256(
                instance_nonce_ + ":" + std::to_string(++snapshot_seq_) + ":" + std::to_string(created->books.size()),
                16);
            if (snapshots_.size() >= kMaxSnapshots) snapshots_.pop_front();
            snapshots_.push_back(SnapshotEntry{created, now});
            snapshot = std::move(created);
        }
    }
    return format_feed_xml(*snapshot, page, page_size);
}

std::string OpdsCatalog::format_feed_xml(const FeedSnapshot& snapshot, std::size_t page,
                                         std::size_t page_size) const {
    const auto& books = snapshot.books;
    const auto& rev = snapshot.rev;
    const std::size_t total = books.size();
    const std::size_t start = (page - 1) * page_size;
    const std::size_t end = std::min(total, start + page_size);
    const bool has_prev = page > 1;
    const bool has_next = start < total && end < total;

    std::ostringstream xml;
    xml << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        << "<feed xmlns=\"http://www.w3.org/2005/Atom\""
        << " xmlns:dc=\"http://purl.org/dc/terms/\""
        << " xmlns:opds=\"http://opds-spec.org/2010/catalog\"\n"        << " xmlns:calibre=\"http://calibre.kovidgoyal.net/2009/metadata\">\n"
        << "  <id>urn:holos:opds:catalog</id>\n"
        << "  <title>Holos Library</title>\n"
        << "  <updated>" << format_rfc3339_utc(snapshot.latest_mtime) << "</updated>\n"
        << "  <link rel=\"self\" href=\"" << base_path_ << "/v1/opds/catalog.xml?page=" << page
        << "&amp;page_size=" << page_size
        << "&amp;rev=" << rev
        << "\" type=\"application/atom+xml;profile=opds-catalog;kind=acquisition\"/>\n"
        << "  <link rel=\"start\" href=\"" << base_path_ << "/v1/opds/catalog.xml\""
        << " type=\"application/atom+xml;profile=opds-catalog;kind=acquisition\"/>\n";
    if (has_prev) {
        xml << "  <link rel=\"previous\" href=\"" << base_path_ << "/v1/opds/catalog.xml?page=" << (page - 1)
            << "&amp;page_size=" << page_size
            << "&amp;rev=" << rev
            << "\" type=\"application/atom+xml;profile=opds-catalog;kind=acquisition\"/>\n";
    }
    if (has_next) {
        xml << "  <link rel=\"next\" href=\"" << base_path_ << "/v1/opds/catalog.xml?page=" << (page + 1)
            << "&amp;page_size=" << page_size
            << "&amp;rev=" << rev
            << "\" type=\"application/atom+xml;profile=opds-catalog;kind=acquisition\"/>\n";
    }

    constexpr std::string_view kFeedFooter = "</feed>\n";
    std::string feed = xml.str();
    std::size_t remaining_budget =
        (feed.size() + kFeedFooter.size() < kMaxXmlBytes)
            ? (kMaxXmlBytes - feed.size() - kFeedFooter.size())
            : 0;

    for (std::size_t idx = start; idx < end; ++idx) {
        const auto& book = *books[idx];
        const auto& meta = book.meta;
        const bool duplicate_title = (idx > 0 && books[idx - 1]->folded_title == book.folded_title) ||
            (idx + 1 < total && books[idx + 1]->folded_title == book.folded_title);
        // S184: Detect primary-ID collisions and equal basenames across the catalog snapshot.
        bool duplicate_id = false;
        bool duplicate_basename = false;
        const std::string base_name = book.relative.filename().generic_string();
        if (duplicate_title) {
            for (std::size_t j = 0; j < total; ++j) {
                if (j == idx || books[j]->folded_title != book.folded_title) continue;
                if (!meta.identifier.empty() && books[j]->meta.identifier == meta.identifier) {
                    duplicate_id = true;
                }
                if (books[j]->relative.filename().generic_string() == base_name) {
                    duplicate_basename = true;
                }
            }
        }
        const auto digest = acquisition_digest(book);
        const auto cover = resolve_page_cover(book);
        const bool has_cover = cover.has_value();
        const auto edition = has_cover || digest.empty() ? book.version.token(book.id) : std::string{};

        std::string entry_prefix =
            "  <entry>\n"
            "    <id>urn:holos:opds:book:" + book.id + "</id>\n";

        std::ostringstream tail_ss;
        tail_ss << "    <updated>" << format_rfc3339_utc(book.version.mtime_sec) << "</updated>\n";
        if (has_cover) {
            tail_ss << "    <link rel=\"http://opds-spec.org/image\" href=\"" << base_path_ << "/v1/opds/books/"
                    << book.id << "/cover?edition=" << edition << "\" type=\"" << xml_escape(cover->mime) << "\"/>\n"
                    << "    <link rel=\"http://opds-spec.org/image/thumbnail\" href=\"" << base_path_ << "/v1/opds/books/"
                    << book.id << "/cover?edition=" << edition << "\" type=\"" << xml_escape(cover->mime) << "\"/>\n";
        }
        tail_ss << "    <link rel=\"http://opds-spec.org/acquisition\" href=\"" << base_path_ << "/v1/opds/books/"
                << book.id << "/download"
                << (digest.empty() ? "?edition=" : "?sha256=") << (digest.empty() ? std::string_view(edition) : digest)
                << "\" type=\"application/epub+zip\" length=\""
                << book.version.size << "\"/>\n"
                << "  </entry>\n";
        const std::string entry_tail = tail_ss.str();

        const std::size_t entries_left = end - idx;
        const std::size_t entry_budget = remaining_budget / entries_left;
        const std::size_t required_overhead = entry_prefix.size() + entry_tail.size();
        constexpr std::size_t kTitleWrapperBytes = 20; // "    <title></title>\n"
        const std::size_t avail_for_title_and_opt =
            (entry_budget > required_overhead) ? (entry_budget - required_overhead) : 0;
        const std::size_t raw_title_budget =
            (avail_for_title_and_opt > kTitleWrapperBytes) ? (avail_for_title_and_opt - kTitleWrapperBytes) : 0;
        const std::size_t max_title_bytes = std::min<std::size_t>(
            raw_title_budget,
            std::max<std::size_t>(512, raw_title_budget / 4));
        const std::string title_line =
            "    <title>" + xml_escape_bounded(meta.title, max_title_bytes) + "</title>\n";

        std::size_t opt_budget =
            (avail_for_title_and_opt > title_line.size()) ? (avail_for_title_and_opt - title_line.size()) : 0;

        std::string dc_xml;
        auto append_tag = [&](std::string& dst, std::string_view open_tag, std::string_view close_tag,
                              std::string_view raw_val, std::size_t cap_escaped) {
            const std::size_t wrapper = open_tag.size() + close_tag.size();
            if (raw_val.empty() || opt_budget <= wrapper) return;
            const std::size_t max_esc = std::min(opt_budget - wrapper, cap_escaped);
            const std::string esc = xml_escape_bounded(raw_val, max_esc);
            if (esc.empty()) return;
            dst.append(open_tag);
            dst.append(esc);
            dst.append(close_tag);
            opt_budget -= (wrapper + esc.size());
        };

        append_tag(dc_xml, "    <dc:language>", "</dc:language>\n", meta.language, 128);
        append_tag(dc_xml, "    <dc:identifier>", "</dc:identifier>\n", meta.identifier, 512);
        append_tag(dc_xml, "    <dc:isPartOf>", "</dc:isPartOf>\n", meta.series, 512);
        if (!meta.series.empty() && !meta.series_index.empty()) {
            append_tag(dc_xml, "    <calibre:series_index>", "</calibre:series_index>\n", meta.series_index, 64);
        }

        std::string summary = meta.summary;
        if (duplicate_title) {
            std::string edition_tag;
            if (!meta.identifier.empty() && !duplicate_id) {
                edition_tag = "Edition: " + meta.identifier;
            } else {
                const std::string short_id = book.id.size() > 8 ? book.id.substr(0, 8) : book.id;
                edition_tag = duplicate_basename
                    ? ("File: " + base_name + " [" + short_id + "]")
                    : ("File: " + base_name);
            }
            summary = summary.empty() ? edition_tag : (edition_tag + " - " + summary);
        }
        append_tag(dc_xml, "    <summary>", "</summary>\n", summary, 2048);

        std::string authors_xml;
        for (const auto& author : meta.authors) {
            constexpr std::string_view kOpen = "    <author><name>";
            constexpr std::string_view kClose = "</name></author>\n";
            if (opt_budget <= kOpen.size() + kClose.size()) break;
            append_tag(authors_xml, kOpen, kClose, author, opt_budget - (kOpen.size() + kClose.size()));
        }

        // Preserve original element order: id, title, updated, authors, dc:*, summary, links.
        const auto updated_end = entry_tail.find('\n') + 1;
        std::string entry;
        entry.reserve(entry_prefix.size() + title_line.size() + entry_tail.size() + authors_xml.size() + dc_xml.size());
        entry.append(entry_prefix);
        entry.append(title_line);
        entry.append(entry_tail.substr(0, updated_end));
        entry.append(authors_xml);
        entry.append(dc_xml);
        entry.append(entry_tail.substr(updated_end));

        remaining_budget = (remaining_budget > entry.size()) ? (remaining_budget - entry.size()) : 0;
        feed.append(entry);
    }
    feed.append(kFeedFooter);
    return feed;
}

std::optional<OpdsDownloadInfo> OpdsCatalog::resolve_download(std::string_view book_id, std::string_view edition) const {
    const auto relative = find_book_path(book_id);
    if (!relative) return std::nullopt;
    auto fd = open_book(root_, *relative);
    const auto version = book_version(fd.get());
    if (!version || (!edition.empty() && version->token(book_id) != edition)) return std::nullopt;
    auto digest = sha256_fd_hex(fd.get(), version->size);
    if (digest.empty() || book_version(fd.get()) != version) return std::nullopt;
    auto fd_handle = std::shared_ptr<int>(new int(fd.release()), [](int* p) { ::close(*p); delete p; });
    return OpdsDownloadInfo{root_ / *relative, sanitize_filename(relative->filename().string()),
                            version->size, std::move(digest), std::move(fd_handle)};
}

std::optional<OpdsCoverData> OpdsCatalog::read_cover(std::string_view book_id, std::string_view edition) const {
    const auto relative = find_book_path(book_id);
    if (!relative) return std::nullopt;
    const auto fd = open_book(root_, *relative);
    const auto version = book_version(fd.get());
    if (!version || (!edition.empty() && version->token(book_id) != edition)) return std::nullopt;

    auto book = cached_book(std::string(book_id));
    if (!book || book->version != *version) {
        book = std::make_shared<BookEdition>(std::string(book_id), *relative, *version, fd.get());
        if (book_version(fd.get()) != version) return std::nullopt;
        {
            std::lock_guard lock(cache_mutex_);
            if (meta_cache_.size() < kMaxBooks) meta_cache_.insert_or_assign(book->id, book);
        }
    }
    std::string bytes;
    const auto resolved = resolve_cover_for_edition(*book, fd.get(), &bytes, /*allow_stale_fallback=*/false);
    if (!resolved || bytes.empty()) return std::nullopt;
    return OpdsCoverData{resolved->mime, std::move(bytes)};
}

} // namespace holos
