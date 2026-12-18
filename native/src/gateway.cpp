#include "holos/gateway.hpp"
#include "holos/recipe_identity.hpp"
#include "holos/library_search.hpp"
#include "holos/opds_catalog.hpp"
#include "holos/recipe_identity.hpp"
#include "holos/sync_store.hpp"
#include "holos/dictionary_service.hpp"
#include "opus_ogg.hpp"
#include "holos/voice_enrollment.hpp"
#ifdef HOLOS_CONTEXTUAL_STRESS
#include "holos/contextual_stress.hpp"
#endif

#include "json.hpp"
#include "jobs.hpp"
#include "timing_contract.hpp"
#include "picohttpparser.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <openssl/crypto.h>
#include <openssl/sha.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace holos {
namespace {
using namespace std::chrono_literals;
using clock_type = std::chrono::steady_clock;
constexpr std::size_t max_header = 16384;
constexpr std::size_t max_body = 16384;
constexpr std::size_t max_text = 2000;
constexpr std::size_t max_connections = 16;
constexpr std::size_t max_samples = sample_rate * 8;
constexpr auto io_timeout = 10s;
constexpr auto connection_timeout = 120s;
constexpr std::size_t auth_size = 7 + 256;
using Auth = std::array<unsigned char, auth_size>;

class Fd {
public:
    explicit Fd(int fd) noexcept : fd_(fd) {}
    Fd(Fd&& other) noexcept : fd_(other.release()) {}
    ~Fd() { if (fd_ >= 0) ::close(fd_); }
    int get() const noexcept { return fd_; }
    int release() noexcept { return std::exchange(fd_, -1); }
private:
    int fd_;
};

bool wait_for(int fd, short flags, clock_type::time_point limit) noexcept {
    pollfd pfd{fd, flags, 0};
    while (clock_type::now() < limit) {
        const auto ms = std::chrono::ceil<std::chrono::milliseconds>(limit - clock_type::now()).count();
        const auto result = ::poll(&pfd, 1, static_cast<int>(std::max<std::int64_t>(1, ms)));
        if (result > 0) return (pfd.revents & flags) != 0;
        if (result == 0 || errno != EINTR) return false;
    }
    return false;
}

bool iequals(std::string_view left, std::string_view right) {
    auto lower = [](unsigned char ch) {
        return static_cast<unsigned char>(ch >= 'A' && ch <= 'Z' ? ch + ('a' - 'A') : ch);
    };
    return left.size() == right.size()
        && std::equal(left.begin(), left.end(), right.begin(),
                      [&](unsigned char a, unsigned char b) { return lower(a) == lower(b); });
}
std::string_view trim_ascii(std::string_view text) {
    const auto start = text.find_first_not_of(" \t");
    if (start == std::string_view::npos) return {};
    return text.substr(start, text.find_last_not_of(" \t") - start + 1);
}

bool decimal(std::string_view raw, unsigned& value, std::size_t limit) {
    if (raw.empty() || raw.size() > limit ||
        !std::all_of(raw.begin(), raw.end(), [](char x) { return x >= '0' && x <= '9'; })) return false;
    auto result = std::from_chars(raw.data(), raw.data() + raw.size(), value);
    return result.ec == std::errc{} && result.ptr == raw.data() + raw.size();
}

bool local_host(std::string_view host) {
    const auto port_at = host.starts_with('[') ? host.find(':', host.find(']')) : host.find(':');
    if (port_at != std::string_view::npos) {
        unsigned port = 0;
        if (!decimal(host.substr(port_at + 1), port, 5) || port > 65535) return false;
        host = host.substr(0, port_at);
    }
    return iequals(host, "localhost") || host == "127.0.0.1" || host == "[::1]";
}

std::string_view reason(int status) {
    switch (status) {
        case 202: return "Accepted";
        case 409: return "Conflict";
        case 200: return "OK";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 408: return "Request Timeout";
        case 410: return "Gone";
        case 413: return "Payload Too Large";
        case 412: return "Precondition Failed";
        case 415: return "Unsupported Media Type";
        case 417: return "Expectation Failed";
        case 422: return "Unprocessable Content";
        case 431: return "Request Header Fields Too Large";
        case 500: return "Internal Server Error";
        case 503: return "Service Unavailable";
        case 505: return "HTTP Version Not Supported";
        case 507: return "Insufficient Storage";
        default: return "Error";
    }
}

class Connection {
public:
    explicit Connection(int fd, std::chrono::milliseconds io_limit = io_timeout,
                        std::chrono::milliseconds conn_limit = connection_timeout)
        : fd(fd), io_limit_(io_limit), deadline(clock_type::now() + conn_limit) {}
    std::chrono::milliseconds io_limit() const noexcept { return io_limit_; }
    bool cancelled() const {
        if (clock_type::now() >= deadline) return true;
        char scratch;
        const auto rc = ::recv(fd, &scratch, 1, MSG_PEEK | MSG_DONTWAIT);
        // Extra inbound bytes are unsupported pipelining; EOF/reset is also cancellation.
        return rc >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR);
    }
    bool write(std::string_view bytes, bool enforce_connection_deadline = true) const {
        auto next_limit = [&] {
            const auto idle = clock_type::now() + io_limit_;
            return enforce_connection_deadline ? std::min(deadline, idle) : idle;
        };
        auto limit = next_limit();
        while (!bytes.empty() && clock_type::now() < limit) {
            const auto n = ::send(fd, bytes.data(), bytes.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
            if (n > 0) {
                bytes.remove_prefix(static_cast<std::size_t>(n));
                if (!bytes.empty()) limit = next_limit();
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                if (!wait_for(fd, POLLOUT, limit)) return false;
            } else {
                return false;
            }
        }
        return bytes.empty();
    }

    ssize_t read(char* destination, std::size_t length, clock_type::time_point limit) const {
        while (wait_for(fd, POLLIN, limit)) {
            const auto count = ::recv(fd, destination, length, MSG_DONTWAIT);
            if (count >= 0) return count;
            if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) return -1;
        }
        return -1;
    }

    void json(int status, std::string_view body, std::string_view extra = {}) const {
        std::string response = "HTTP/1.1 " + std::to_string(status) + " ";
        response += reason(status);
        response += "\r\nConnection: close\r\nCache-Control: no-store\r\nContent-Type: application/json\r\nContent-Length: ";
        response += std::to_string(body.size()) + "\r\n";
        response += extra;
        response += "\r\n";
        response += body;
        write(response);
    }
    void error(int status, std::string_view name, std::string_view extra = {}) const {
        json(status, "{\"error\":\"" + std::string(name) + "\"}", extra);
    }

private:
    int fd;
    std::chrono::milliseconds io_limit_;
    clock_type::time_point deadline;
};

struct Request {
    std::array<char, max_header> bytes;
    std::array<phr_header, 32> headers{};
    std::size_t used = 0, head_size = 0, header_count = 0;
    std::string_view method, path;
    int version = -1;

    std::pair<unsigned, std::string_view> header(std::string_view name) const {
        unsigned count = 0;
        std::string_view found;
        for (std::size_t i = 0; i < header_count; ++i) {
            auto& header = headers[i];
            if (header.name && iequals({header.name, header.name_len}, name)) {
                ++count;
                found = {header.value, header.value_len};
            }
        }
        return {count, found};
    }
};

bool headers_valid(Request& request, const Connection& wire) {
    const auto deadline = clock_type::now() + wire.io_limit();
    std::size_t previous = 0;
    const char* method = nullptr;
    const char* path = nullptr;
    std::size_t method_len = 0, path_len = 0;
    while (request.used < request.bytes.size()) {
        const auto count = wire.read(request.bytes.data() + request.used, request.bytes.size() - request.used, deadline);
        if (count <= 0) return false;
        request.used += static_cast<std::size_t>(count);
        request.header_count = request.headers.size();
        const int parsed = phr_parse_request(
            request.bytes.data(), request.used, &method, &method_len, &path, &path_len, &request.version,
            request.headers.data(), &request.header_count, previous);
        if (parsed == -2) {
            previous = request.used;
            continue;
        }
        if (parsed < 0) {
            wire.error(400, "invalid_http_request");
            return false;
        }
        request.head_size = static_cast<std::size_t>(parsed);
        bool has_lf = false;
        for (std::size_t i = 0; i < request.head_size; ++i) {
            if (request.bytes[i] == '\n' && (i == 0 || request.bytes[i - 1] != '\r')) has_lf = true;
        }
        if (has_lf || request.bytes.front() == '\r' ||
            std::any_of(request.headers.begin(), request.headers.begin() + request.header_count,
                [](const auto& header) { return header.name == nullptr; })) {
            wire.error(400, "invalid_http_request");
            return false;
        }
        request.method = {method, method_len};
        request.path = {path, path_len};
        return true;
    }
    wire.error(431, "headers_too_large");
    return false;
}

std::optional<OwnerIdentity> authenticate_request(const Request& request, OwnerRegistry& registry, bool allow_basic) {
    registry.reload_if_changed();
    auto [count, supplied] = request.header("authorization");
    if (count != 1 || supplied.find('\0') != std::string_view::npos) return std::nullopt;
    if (auto owner = registry.authenticate_bearer(supplied)) return owner;
    if (!allow_basic || supplied.size() <= 6 || !iequals(supplied.substr(0, 6), "Basic ")) return std::nullopt;
    return std::nullopt;
}

std::optional<std::string_view> strip_opds_base_path(std::string_view raw_path, std::string_view base_path) {
    const auto q = raw_path.find('?');
    const auto p = (q == std::string_view::npos) ? raw_path : raw_path.substr(0, q);
    if (!base_path.empty() && p.starts_with(base_path)) {
        const auto rem = p.substr(base_path.size());
        if (rem == "/v1/opds" || rem.starts_with("/v1/opds/")) return rem;
    }
    if (p == "/v1/opds" || p.starts_with("/v1/opds/")) return p;
    return std::nullopt;
}

std::optional<std::string> decode_base64_strict(std::string_view input) {
    if (input.empty() || input.size() > 512 || (input.size() % 4) != 0) return std::nullopt;
    auto val = [](unsigned char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    std::string out;
    out.reserve((input.size() / 4) * 3);
    for (std::size_t i = 0; i < input.size(); i += 4) {
        const int a = val(static_cast<unsigned char>(input[i]));
        const int b = val(static_cast<unsigned char>(input[i + 1]));
        const bool pad2 = (input[i + 2] == '=');
        const bool pad3 = (input[i + 3] == '=');
        if (a < 0 || b < 0 || (pad2 && !pad3)) return std::nullopt;
        if ((pad2 || pad3) && i + 4 != input.size()) return std::nullopt;
        const int c = pad2 ? 0 : val(static_cast<unsigned char>(input[i + 2]));
        const int d = pad3 ? 0 : val(static_cast<unsigned char>(input[i + 3]));
        if (c < 0 || d < 0) return std::nullopt;
        const std::uint32_t triple = (static_cast<std::uint32_t>(a) << 18) |
                                     (static_cast<std::uint32_t>(b) << 12) |
                                     (static_cast<std::uint32_t>(c) << 6) |
                                     static_cast<std::uint32_t>(d);
        out.push_back(static_cast<char>((triple >> 16) & 0xff));
        if (!pad2) out.push_back(static_cast<char>((triple >> 8) & 0xff));
        if (!pad3) out.push_back(static_cast<char>(triple & 0xff));
    }
    return out;
}

std::optional<std::string> url_decode_param(std::string_view raw) {
    auto hex_val = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::string out;
    out.reserve(raw.size());
    for (std::size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '+') {
            out.push_back(' ');
        } else if (raw[i] == '%') {
            if (i + 2 >= raw.size()) return std::nullopt;
            const int hi = hex_val(raw[i + 1]);
            const int lo = hex_val(raw[i + 2]);
            if (hi < 0 || lo < 0) return std::nullopt;
            out.push_back(static_cast<char>((hi << 4) | lo));
            i += 2;
        } else {
            out.push_back(raw[i]);
        }
    }
    return out;
}

bool parse_bool_param(std::string_view v, bool& out) noexcept {
    if (v == "1" || v == "true") { out = true; return true; }
    if (v == "0" || v == "false") { out = false; return true; }
    return false;
}

nlohmann::json mutation_result_to_json(const IndexMutationResult& r) {
    return nlohmann::json{
        {"ownerId", r.owner_id},
        {"id", r.id},
        {"editionId", r.edition_id},
        {"indexMode", r.index_mode},
        {"indexingMs", r.indexing_ms},
        {"blockCount", r.block_count},
        {"bookCount", r.book_count},
        {"annotationCount", r.annotation_count},
        {"indexedTerms", r.indexed_terms},
        {"indexMemoryBytes", r.index_memory_bytes},
        {"generation", r.generation},
        {"removed", r.removed},
    };
}

nlohmann::json annotation_record_to_json(const AnnotationRecord& rec) {
    return nlohmann::json{
        {"id", rec.id},
        {"bookId", rec.book_id},
        {"editionId", rec.edition_id.empty() ? rec.book_id : rec.edition_id},
        {"bookTitle", rec.book_title},
        {"bookAuthors", rec.book_authors},
        {"bookLanguage", rec.book_language},
        {"locator", {
            {"chapterHref", rec.locator.chapter_href},
            {"chapterIndex", rec.locator.chapter_index},
            {"chapterId", rec.locator.chapter_id},
            {"chapterTitle", rec.locator.chapter_title},
            {"fragment", rec.locator.fragment},
            {"blockId", rec.locator.block_id},
            {"utf16Start", rec.locator.utf16_start},
            {"utf16End", rec.locator.utf16_end},
            {"cfi", rec.locator.cfi},
            {"progression", rec.locator.progression},
            {"anchorStatus", effective_annotation_anchor_status(rec.locator)},
        }},
        {"quote", rec.quote},
        {"note", rec.note},
        {"color", rec.color},
        {"tags", rec.tags},
        {"createdAt", rec.created_at},
        {"updatedAt", rec.updated_at},
        {"deleted", rec.deleted},
    };
}

bool parse_book_record_json(const nlohmann::json& j, SearchBookRecord& out) {
    if (!j.is_object()) return false;
    const auto coordinate = [](const nlohmann::json& obj, const char* name, std::size_t position,
                               std::int32_t& out) {
        const auto field = obj.find(name);
        if (field == obj.end()) {
            out = static_cast<std::int32_t>(position);
            return true;
        }
        if (!field->is_number_integer() || *field < 0 || *field > INT32_MAX) return false;
        out = field->get<std::int32_t>();
        return true;
    };
    if (j.contains("bookId")) {
        if (!j["bookId"].is_string()) return false;
        out.book_id = j["bookId"].get<std::string>();
    }
    if (j.contains("editionId")) {
        if (!j["editionId"].is_string()) return false;
        out.edition_id = normalize_sha256_edition_id(j["editionId"].get<std::string>());
    }
    if (j.contains("title")) {
        if (!j["title"].is_string()) return false;
        out.title = j["title"].get<std::string>();
    }
    if (j.contains("authors")) {
        if (!j["authors"].is_array()) return false;
        for (const auto& a : j["authors"]) {
            if (!a.is_string()) return false;
            out.authors.push_back(a.get<std::string>());
        }
    }
    if (j.contains("language")) {
        if (!j["language"].is_string()) return false;
        out.language = j["language"].get<std::string>();
    }
    if (j.contains("updatedAt")) {
        if (!j["updatedAt"].is_string()) return false;
        out.updated_at = j["updatedAt"].get<std::string>();
    }
    if (j.contains("chapters")) {
        if (!j["chapters"].is_array() || j["chapters"].size() > 2048) return false;
        for (const auto& chj : j["chapters"]) {
            if (!chj.is_object()) return false;
            SearchBookChapter ch;
            if (!coordinate(chj, "index", out.chapters.size(), ch.index)) return false;
            if (chj.contains("id")) {
                if (!chj["id"].is_string()) return false;
                ch.id = chj["id"].get<std::string>();
            }
            if (chj.contains("title")) {
                if (!chj["title"].is_string()) return false;
                ch.title = chj["title"].get<std::string>();
            }
            if (chj.contains("href")) {
                if (!chj["href"].is_string()) return false;
                ch.href = chj["href"].get<std::string>();
            }
            if (chj.contains("blocks")) {
                if (!chj["blocks"].is_array() || chj["blocks"].size() > 16384) return false;
                for (const auto& bj : chj["blocks"]) {
                    if (!bj.is_object()) return false;
                    SearchBookBlock blk;
                    if (!coordinate(bj, "blockId", ch.blocks.size(), blk.block_id)) return false;
                    if (!bj.contains("text") || !bj["text"].is_string()) return false;
                    blk.text = bj["text"].get<std::string>();
                    if (bj.contains("cfi")) {
                        if (!bj["cfi"].is_string()) return false;
                        blk.cfi = bj["cfi"].get<std::string>();
                    }
                    if (bj.contains("progression")) {
                        if (!bj["progression"].is_number()) return false;
                        blk.progression = bj["progression"].get<double>();
                    }
                    ch.blocks.push_back(std::move(blk));
                }
            }
            out.chapters.push_back(std::move(ch));
        }
    }
    return true;
}

bool parse_annotation_record_json(const nlohmann::json& j, AnnotationRecord& out) {
    if (!j.is_object()) return false;
    out.locator.chapter_index = -1;
    out.locator.block_id = -1;
    if (j.contains("id")) {
        if (!j["id"].is_string()) return false;
        out.id = j["id"].get<std::string>();
    }
    if (!j.contains("bookId") || !j["bookId"].is_string()) return false;
    out.book_id = j["bookId"].get<std::string>();
    if (j.contains("editionId")) {
        if (!j["editionId"].is_string()) return false;
        out.edition_id = normalize_sha256_edition_id(j["editionId"].get<std::string>());
    }
    if (j.contains("bookTitle")) {
        if (!j["bookTitle"].is_string()) return false;
        out.book_title = j["bookTitle"].get<std::string>();
    }
    if (j.contains("bookAuthors")) {
        if (!j["bookAuthors"].is_array()) return false;
        for (const auto& a : j["bookAuthors"]) {
            if (!a.is_string()) return false;
            out.book_authors.push_back(a.get<std::string>());
        }
    }
    if (j.contains("bookLanguage")) {
        if (!j["bookLanguage"].is_string()) return false;
        out.book_language = j["bookLanguage"].get<std::string>();
    }
    if (j.contains("locator")) {
        const auto& lj = j["locator"];
        if (!lj.is_object()) return false;
        if (lj.contains("chapterHref")) {
            if (!lj["chapterHref"].is_string()) return false;
            out.locator.chapter_href = lj["chapterHref"].get<std::string>();
        }
        if (lj.contains("chapterIndex")) {
            if (!lj["chapterIndex"].is_number_integer()) return false;
            out.locator.chapter_index = lj["chapterIndex"].get<std::int32_t>();
        }
        if (lj.contains("chapterId")) {
            if (!lj["chapterId"].is_string()) return false;
            out.locator.chapter_id = lj["chapterId"].get<std::string>();
        }
        if (lj.contains("chapterTitle")) {
            if (!lj["chapterTitle"].is_string()) return false;
            out.locator.chapter_title = lj["chapterTitle"].get<std::string>();
        }
        if (lj.contains("fragment")) {
            if (!lj["fragment"].is_string()) return false;
            out.locator.fragment = lj["fragment"].get<std::string>();
        }
        if (lj.contains("blockId")) {
            if (!lj["blockId"].is_number_integer()) return false;
            out.locator.block_id = lj["blockId"].get<std::int32_t>();
        }
        if (lj.contains("utf16Start")) {
            if (!lj["utf16Start"].is_number_integer()) return false;
            out.locator.utf16_start = lj["utf16Start"].get<std::int32_t>();
        }
        if (lj.contains("utf16End")) {
            if (!lj["utf16End"].is_number_integer()) return false;
            out.locator.utf16_end = lj["utf16End"].get<std::int32_t>();
        }
        if (lj.contains("cfi")) {
            if (!lj["cfi"].is_string()) return false;
            out.locator.cfi = lj["cfi"].get<std::string>();
        }
        if (lj.contains("progression")) {
            if (!lj["progression"].is_number()) return false;
            out.locator.progression = lj["progression"].get<double>();
        }
        if (lj.contains("anchorStatus")) {
            if (!lj["anchorStatus"].is_string()) return false;
            const auto st = lj["anchorStatus"].get<std::string>();
            if (st != "working" && st != "unresolved") return false;
            out.locator.anchor_status = st;
        }
    }
    if (j.contains("quote")) {
        if (!j["quote"].is_string()) return false;
        out.quote = j["quote"].get<std::string>();
    }
    if (j.contains("note")) {
        if (!j["note"].is_string()) return false;
        out.note = j["note"].get<std::string>();
    }
    if (j.contains("color")) {
        if (!j["color"].is_string()) return false;
        out.color = j["color"].get<std::string>();
    }
    if (j.contains("tags")) {
        if (!j["tags"].is_array()) return false;
        for (const auto& t : j["tags"]) {
            if (!t.is_string()) return false;
            out.tags.push_back(t.get<std::string>());
        }
    }
    if (j.contains("createdAt")) {
        if (!j["createdAt"].is_string()) return false;
        out.created_at = j["createdAt"].get<std::string>();
    }
    if (j.contains("updatedAt")) {
        if (!j["updatedAt"].is_string()) return false;
        out.updated_at = j["updatedAt"].get<std::string>();
    }
    if (j.contains("deleted")) {
        if (!j["deleted"].is_boolean()) return false;
        out.deleted = j["deleted"].get<bool>();
    }
    out.locator.anchor_status = effective_annotation_anchor_status(out.locator);
    return true;
}

std::optional<OwnerIdentity> authenticate_opds(const Request& request, OwnerRegistry& registry) {
    if (auto owner = authenticate_request(request, registry, false)) return owner;
    auto [count, supplied] = request.header("authorization");
    if (count != 1 || supplied.size() <= 6 || supplied.find('\0') != std::string_view::npos) return std::nullopt;
    if (!iequals(supplied.substr(0, 6), "Basic ")) return std::nullopt;
    const auto decoded = decode_base64_strict(supplied.substr(6));
    if (!decoded || decoded->find('\0') != std::string::npos) return std::nullopt;
    const auto colon = decoded->find(':');
    if (colon == std::string::npos) return std::nullopt;
    const std::string_view password = std::string_view(*decoded).substr(colon + 1);
    return registry.authenticate_basic_password(password);
}

struct InvalidPayload {};
struct UnsupportedTextMode {};
struct InvalidPreparedText {};
struct UnsupportedAdaptiveVoice {};
struct PrivateVoiceUnavailable {};
struct UnsupportedAudioAddon {};
struct UnsupportedAudioFormat {};
struct StaleRecipe {};
struct UnsupportedNarrationControlsVersion {};
struct UnsupportedLiveTimingVersion {};
struct UnsupportedNarrationControl {};
struct InvalidNarrationControl {};
using VoiceCatalog = std::vector<std::shared_ptr<Engine>>;

auto openai_voice_aliases(std::string_view primary) {
    static const auto alternate = holos_voice_id(HolosPreset::speaker43);
    return std::array<std::pair<std::string_view, std::string_view>, 2>{{
        {"alloy", primary}, {"nova", alternate}
    }};
}

constexpr std::string_view voice_plan_prefix = "holos-adaptive-voice-plan-v1\n";

std::string_view bounded_device_label(std::string_view raw) noexcept {
    if (raw.empty() || raw.size() > 64) return "unknown";
    for (unsigned char c : raw) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '-' || c == '_' || c == ':' || c == '.';
        if (!ok) return "unknown";
    }
    return raw;
}

bool valid_adaptive_id(std::string_view id) {
    constexpr std::string_view allowed="abcdefghijklmnopqrstuvwxyz0123456789-_.";
    return !id.empty() && id.size()<=128 && id.find_first_not_of(allowed)==id.npos;
}

std::string sha256(std::string_view bytes) {
    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(bytes.data()),bytes.size(),digest);
    return hex_digest(digest);
}

VoiceCatalog make_voice_catalog(const std::shared_ptr<Engine>& primary, VoiceCatalog others) {
    if (others.empty()) return {};
    if (!primary || others.size()>47) throw std::invalid_argument("invalid adaptive voice catalog");
    others.push_back(primary);
    std::set<std::string_view> voices, recipes;
    for (const auto& selected:others) {
        if (!selected || selected->rate()<=0 || !selected->supports_prepared_text() ||
            !valid_adaptive_id(selected->voice()) || !valid_adaptive_id(selected->recipe()) ||
            !valid_adaptive_id(selected->model_id()) || !valid_adaptive_id(selected->backend()) ||
            !voices.insert(selected->voice()).second ||
            !recipes.insert(selected->recipe()).second)
            throw std::invalid_argument("incompatible adaptive voice catalog");
    }
    std::sort(others.begin(),others.end(),[](const auto& a,const auto& b){return a->voice()<b->voice();});
    return others;
}

std::string adaptive_recipe(const VoiceCatalog& catalog,bool flashsr=false) {
    if (catalog.empty()) return {};
    std::string bytes=flashsr ? "holos-adaptive-offline-catalog-flashsr-v1\n" :
                               "holos-adaptive-offline-catalog-v1\n";
    for (const auto& voice:catalog)
        bytes+=std::string(voice->voice())+'\t'+std::string(voice->recipe())+'\t'+
               std::string(voice->model_id())+'\t'+std::string(voice->backend())+'\t'+std::to_string(voice->rate())+"\t1\tpcm_s16le\n";
    return "adaptive-v1-"+sha256(bytes);
}

bool matches_version(const nlohmann::json& value, int expected) {
    return value.is_number_integer() && value == expected;
}

void require_adaptive(const nlohmann::json& config,const VoiceCatalog& catalog) {
    if (catalog.empty() || !matches_version(config.at("adaptiveVoiceVersion"), 1))
        throw UnsupportedAdaptiveVoice{};
    if (!config.contains("textMode") || config.at("textMode")!=prepared_text_mode)
        throw UnsupportedTextMode{};
}

std::shared_ptr<Engine> select_voice(const nlohmann::json& config,const VoiceCatalog& catalog,
                                    const VoiceCatalog& alternate={}, const VoiceCatalog& private_voices={}) {
    const auto voice=config.at("voice").get<std::string_view>();
    const auto recipe=config.at("recipe").get<std::string_view>();
    if (!valid_adaptive_id(voice) || !valid_adaptive_id(recipe)) throw InvalidPayload{};
    bool found_voice=false;
    for (const auto* entries:{&catalog,&alternate,&private_voices}) {
        for (const auto& selected:*entries) {
            if (selected->voice()!=voice) continue;
            found_voice=true;
            if (selected->recipe()==recipe) return selected;
        }
    }
    if (found_voice) throw StaleRecipe{};
    if (voice.starts_with("holos-private-")) throw PrivateVoiceUnavailable{};
    throw UnsupportedAdaptiveVoice{};
}

bool requests_addons(const nlohmann::json& config) {
    return config.contains("audioAddonVersion") || config.contains("audioAddons");
}
using EngineHandle=std::shared_ptr<Engine>;


// Tags adaptive offline voice profiles with the Save worker's 135 ms inter-voice
// transition policy (#126) so fresh adaptive saves and Reader compatibility keys
// distinguish post-transition caches from pre-upgrade downloads without altering
// live or non-adaptive offline recipes.
class AdaptiveOfflineVoiceEngine final : public Engine {
    EngineHandle source_;
    std::string recipe_;
public:
    explicit AdaptiveOfflineVoiceEngine(EngineHandle source)
        : source_(std::move(source)),
          recipe_(adaptive_offline_voice_recipe(source_->recipe())) {}
    std::string_view voice() const noexcept override { return source_->voice(); }
    std::string_view recipe() const noexcept override { return recipe_; }
    std::string_view model_id() const noexcept override { return source_->model_id(); }
    std::string_view backend() const noexcept override { return source_->backend(); }
    std::string_view device() const noexcept override { return source_->device(); }
    int rate() const noexcept override { return source_->rate(); }
    std::string_view offline_timing_granularity() const noexcept override {
        return source_->offline_timing_granularity();
    }
    std::string_view live_timing_granularity() const noexcept override {
        return source_->live_timing_granularity();
    }
    bool supports_prepared_text() const noexcept override { return source_->supports_prepared_text(); }
    bool valid_prepared_text(std::string_view text) const override { return source_->valid_prepared_text(text); }
    NarrationControlSupport narration_control_support(bool is_live) const noexcept override {
        return source_->narration_control_support(is_live);
    }
    EngineResult synthesize(std::string_view text, float speed, PcmSink& sink) override {
        return source_->synthesize(text, speed, sink);
    }
    EngineResult synthesize_prepared(std::string_view text, float speed, PcmSink& sink) override {
        return source_->synthesize_prepared(text, speed, sink);
    }
};

VoiceCatalog wrap_adaptive_offline_catalog(const VoiceCatalog& catalog) {
    VoiceCatalog out;
    out.reserve(catalog.size());
    for (const auto& entry : catalog) {
        out.push_back(std::make_shared<AdaptiveOfflineVoiceEngine>(entry));
    }
    return out;
}

// An alternate 48 kHz profile lets an adaptive plan switch between native
// voice rates without reopening the Android AudioTrack or corrupting WAV offsets.
class Pcm48Engine final : public Engine {
    EngineHandle source_;
    std::string recipe_;
public:
    explicit Pcm48Engine(EngineHandle source)
        :source_(std::move(source)),recipe_(std::string(source_->recipe())+"-pcm48-r1") {}
    std::string_view voice() const noexcept override { return source_->voice(); }
    std::string_view recipe() const noexcept override { return recipe_; }
    std::string_view model_id() const noexcept override { return source_->model_id(); }
    std::string_view backend() const noexcept override { return source_->backend(); }
    std::string_view device() const noexcept override { return source_->device(); }
    int rate() const noexcept override { return 48000; }
    std::string_view offline_timing_granularity() const noexcept override {
        return source_->offline_timing_granularity();
    }
    std::string_view live_timing_granularity() const noexcept override {
        return source_->live_timing_granularity();
    }
    bool supports_prepared_text() const noexcept override { return source_->supports_prepared_text(); }
    bool valid_prepared_text(std::string_view text) const override { return source_->valid_prepared_text(text); }
    NarrationControlSupport narration_control_support(bool is_live) const noexcept override {
        return source_->narration_control_support(is_live);
    }
    EngineResult synthesize(std::string_view,float,PcmSink&) override { return EngineResult::failed; }
    EngineResult synthesize_prepared(std::string_view text,float speed,PcmSink& sink) override {
        // Integer phase survives source chunk boundaries. Retain one previous
        // sample so interpolation is identical for every source chunk size.
        const auto source_rate=static_cast<std::uint64_t>(source_->rate());
        const auto output_rate=static_cast<std::uint64_t>(rate());
        std::uint64_t next=0, seen=0;
        std::int64_t previous=0;
        std::vector<std::int16_t> out;
        out.reserve(2048);
        const auto flush=[&] {
            if (out.empty()) return true;
            const bool accepted=sink.send(out);
            out.clear();
            return accepted;
        };
        auto sample=[&](std::int64_t value) {
            out.push_back(static_cast<std::int16_t>(value));
            next+=source_rate;
            return out.size()<2048 || flush();
        };
        PcmSink input([&]{return sink.cancelled();},[&](std::span<const std::int16_t> pcm) {
            for (const auto current:pcm) {
                if (!seen) previous=current;
                const auto end=seen*output_rate;
                while (next<=end) {
                    const auto weight=static_cast<std::int64_t>(end-next);
                    const auto divisor=static_cast<std::int64_t>(output_rate);
                    if (!sample((previous*weight+current*(divisor-weight))/divisor)) return false;
                }
                previous=current;
                ++seen;
            }
            return flush();
        }, [&](TimingSpan span) {
            sink.emit_span(TimingSpan{
                span.utf16_start,
                span.utf16_end,
                scale_presentation_frames(span.start_frame, static_cast<unsigned>(source_rate), static_cast<unsigned>(output_rate)),
                scale_presentation_frames(span.end_frame, static_cast<unsigned>(source_rate), static_cast<unsigned>(output_rate)),
            });
        });
        const auto result=source_->synthesize_prepared(text,speed,input);
        if (result!=EngineResult::completed) return result;
        while (next<seen*output_rate) if (!sample(previous)) return EngineResult::cancelled;
        return flush() ? EngineResult::completed : EngineResult::cancelled;
    }
};

struct PrivateProfiles {
    VoiceCatalog dry, flash, mixed, mixed_flash;
};

VoiceCatalog make_pcm48_catalog(const VoiceCatalog& dry,const VoiceCatalog& flash={}) {
    VoiceCatalog result;
    for (const auto& source:dry) {
        const auto wet=std::find_if(flash.begin(),flash.end(),[&](const auto& entry) {
            return entry->voice()==source->voice();
        });
        if (source->rate()>48000) throw std::invalid_argument("mixed voice exceeds output sample rate");
        result.push_back(wet==flash.end() ? std::make_shared<Pcm48Engine>(source) : *wet);
    }
    return result;
}

void check_addon_catalog(const EngineHandle& primary,const EngineHandle& flash) {
    if (!flash) return;
    if (!primary || primary->rate()!=24000 || flash->rate()!=48000 ||
        primary->voice()!=flash->voice() || primary->model_id()!=flash->model_id() ||
        primary->backend()!=flash->backend() ||
        primary->recipe()==flash->recipe() || !flash->supports_prepared_text() ||
        !valid_adaptive_id(flash->voice()) || !valid_adaptive_id(flash->recipe()) ||
        !valid_adaptive_id(flash->model_id()) || !valid_adaptive_id(flash->backend()))
        throw std::invalid_argument("invalid flashsr catalog");
}

VoiceCatalog make_flash_adaptive(const VoiceCatalog& dry,const EngineHandle& flash_primary,VoiceCatalog others) {
    if (!flash_primary || dry.empty()) {
        if (!others.empty()) throw std::invalid_argument("flashsr adaptive catalog has no matching dry profiles");
        return {};
    }
    auto enhanced=make_voice_catalog(flash_primary,std::move(others));
    const auto dry_primary=std::find_if(dry.begin(),dry.end(),[&](const auto& voice) {
        return voice->voice()==flash_primary->voice();
    });
    if (dry_primary==dry.end()) throw std::invalid_argument("flashsr primary has no matching dry profile");
    const auto expected=std::count_if(dry.begin(),dry.end(),[&](const auto& voice) {
        return voice->rate()==(*dry_primary)->rate() && voice->model_id()==(*dry_primary)->model_id() &&
               voice->backend()==(*dry_primary)->backend();
    });
    if (enhanced.size()!=static_cast<std::size_t>(expected))
        throw std::invalid_argument("flashsr adaptive catalog is incomplete");
    std::set<std::string_view> dry_recipes;
    for (const auto& e:dry) dry_recipes.insert(e->recipe());
    for (const auto& voice:enhanced) {
        const auto matching=std::find_if(dry.begin(),dry.end(),[&](const auto& entry) {
            return entry->voice()==voice->voice();
        });
        check_addon_catalog(matching==dry.end() ? nullptr : *matching,voice);
        if (dry_recipes.contains(voice->recipe()))
            throw std::invalid_argument("flashsr adaptive recipe overlaps dry catalog");
    }
    return enhanced;
}

void require_flashsr(const nlohmann::json& config,const EngineHandle& profile) {
    using Json=nlohmann::json;
    if (!profile ||
        !config.contains("audioAddonVersion") || !config.at("audioAddonVersion").is_number_integer() ||
        config.at("audioAddonVersion")!=1 || !config.contains("audioAddons") ||
        config.at("audioAddons")!=Json::array({flashsr_addon_id})) throw UnsupportedAudioAddon{};
    if (!config.contains("textMode") || config.at("textMode")!=prepared_text_mode)
        throw UnsupportedTextMode{};
}

std::string plan_digest(const std::vector<Chapter>& chapters) {
    std::string bytes(voice_plan_prefix);
    for (const auto& chapter:chapters)
        for (const auto& block:chapter.blocks) {
            const auto prefix=std::to_string(chapter.id)+'\t'+std::to_string(block.id)+'\t';
            for (std::size_t i=0; i<block.segments.size(); ++i) {
                const auto& engine=block.segments[i].engine;
                bytes+=prefix+std::to_string(i)+'\t'+std::string(engine->voice())+'\t'+
                       std::string(engine->recipe())+'\n';
            }
        }
    return sha256(bytes);
}

NarrationControl parse_narration_control(const nlohmann::json& obj, const Engine& engine, bool is_live) {
    if (!obj.is_object() || obj.empty()) throw InvalidNarrationControl{};
    const auto support = engine.narration_control_support(is_live);
    NarrationControl control{};
    control.active = true;
    for (const auto& item : obj.items()) {
        if (item.key() == "rate") {
            if (!support.rate) throw UnsupportedNarrationControl{};
            if (!item.value().is_number() || item.value().is_boolean()) throw InvalidNarrationControl{};
            const double rate = item.value().get<double>();
            if (!std::isfinite(rate) || rate < narration_rate_min || rate > narration_rate_max)
                throw InvalidNarrationControl{};
            control.has_rate = true;
            control.rate_milli = static_cast<unsigned>(std::llround(rate * 1000.0));
        } else if (item.key() == "breakMs") {
            if (!support.break_ms) throw UnsupportedNarrationControl{};
            if (!item.value().is_number_integer() || item.value().is_boolean()) throw InvalidNarrationControl{};
            const auto ms = item.value().get<std::int64_t>();
            if (ms < 0 || ms > static_cast<std::int64_t>(narration_break_max_ms))
                throw InvalidNarrationControl{};
            control.has_break_ms = true;
            control.break_ms = static_cast<unsigned>(ms);
        } else {
            throw UnsupportedNarrationControl{};
        }
    }
    return control;
}

std::string narration_controls_plan_digest(const std::vector<Chapter>& chapters) {
    std::string bytes(narration_controls_plan_prefix);
    for (const auto& chapter : chapters) {
        for (const auto& block : chapter.blocks) {
            const auto prefix = std::to_string(chapter.id) + '\t' + std::to_string(block.id) + '\t';
            for (std::size_t i = 0; i < block.segments.size(); ++i) {
                const auto& ctrl = block.segments[i].control;
                bytes += prefix + std::to_string(i) + '\t';
                bytes += ctrl.has_rate ? std::to_string(ctrl.rate_milli) : "default";
                bytes += '\t' + std::to_string(ctrl.has_break_ms ? ctrl.break_ms : 0u) + '\n';
            }
        }
    }
    return sha256(bytes);
}

nlohmann::json narration_controls_descriptor(const Engine& engine, bool is_live) {
    const auto support = engine.narration_control_support(is_live);
    nlohmann::json supported = nlohmann::json::array();
    nlohmann::json bounds = nlohmann::json::object();
    if (support.rate) {
        supported.push_back("rate");
        bounds["rate"] = {
            {"min", narration_rate_min},
            {"max", narration_rate_max},
            {"mode", "relative_multiplier"},
            {"effectiveSpeedMin", narration_effective_speed_min},
            {"effectiveSpeedMax", narration_effective_speed_max}
        };
    }
    if (support.break_ms) {
        supported.push_back("breakMs");
        bounds["breakMs"] = {
            {"min", 0},
            {"max", narration_break_max_ms},
            {"position", "after"}
        };
    }
    return nlohmann::json{
        {"version", narration_controls_version},
        {"recipe", narration_controls_recipe},
        {"optIn", true},
        {"representation", "structured_json"},
        {"source", "explicit_authored"},
        {"distinctFromAutomaticEmotion", true},
        {"precedence", "explicit_over_automatic"},
        {"operation", is_live ? "live" : "offline"},
        {"supported", std::move(supported)},
        {"bounds", std::move(bounds)}
    };
}

struct CheckedText {
    std::string text;
    std::size_t leading_utf16;
    std::size_t original_utf16;
};

struct Payload {
    CheckedText input;
    float speed;
    bool prepared;
    bool adaptive;
    bool flashsr;
    bool ogg_opus;
    bool live_timing;
    NarrationControl narration_control;
    std::shared_ptr<Engine> engine;
};

bool unicode_space(unsigned code) {
    return (code >= 9 && code <= 13) || (code >= 28 && code <= 32)
        || code == 0x85 || code == 0xa0 || code == 0x1680
        || (code >= 0x2000 && code <= 0x200a) || code == 0x2028 || code == 0x2029
        || code == 0x202f || code == 0x205f || code == 0x3000;
}

CheckedText trim_validate_utf8(std::string_view text) {
    std::size_t first = std::string::npos, last = 0, chars = 0, trailing_chars = 0;
    std::size_t leading_utf16 = 0, original_utf16 = 0;
    bool interior_control = false, trailing_control = false;
    for (std::size_t start = 0, pos = 0; pos < text.size(); start = pos) {
        unsigned code = static_cast<unsigned char>(text[pos++]);
        // JSON parser already checked canonical UTF-8 and escaped surrogates.
        if (code >= 0xc0) {
            unsigned tails = code < 0xe0 ? 1 : (code < 0xf0 ? 2 : 3);
            code &= (0x7f >> (tails + 1));
            if (tails > text.size() - pos) throw InvalidPayload{};
            for (; tails != 0; --tails) code = (code << 6) | (static_cast<unsigned char>(text[pos++]) & 0x3f);
        }
        original_utf16 += code > 0xffff ? 2 : 1;
        if (unicode_space(code)) {
            if (first == std::string::npos) {
                leading_utf16 = original_utf16;
            } else {
                ++trailing_chars;
                trailing_control |= code < 32 && code != '\n' && code != '\r' && code != '\t';
            }
        } else {
            if (first == std::string::npos) first = start;
            last = pos;
            chars += trailing_chars + 1;
            trailing_chars = 0;
            interior_control |= trailing_control || code < 32;
            trailing_control = false;
        }
    }
    if (first == std::string::npos || chars > max_text || interior_control) throw InvalidPayload{};
    return {std::string(text.substr(first, last - first)), leading_utf16, original_utf16};
}

bool parse_text_mode(const nlohmann::json& config, const Engine& engine) {
    if (!config.contains("textMode")) return false;
    if (!config["textMode"].is_string() || config["textMode"] != prepared_text_mode ||
        !engine.supports_prepared_text()) throw UnsupportedTextMode{};
    return true;
}

CheckedText checked_text(std::string_view text, const Engine& engine, bool prepared) {
    auto clean = trim_validate_utf8(text);
    if (prepared && !engine.valid_prepared_text(clean.text)) throw InvalidPreparedText{};
    return clean;
}

Payload parse_payload(const std::string& raw, const std::shared_ptr<Engine>& primary, const VoiceCatalog& catalog,const EngineHandle& flash,
                      const VoiceCatalog& adaptive_flash,const VoiceCatalog& mixed,const VoiceCatalog& mixed_flash,
                      const PrivateProfiles& private_voices) {
    using json = nlohmann::json;
    std::vector<std::set<std::string>> keys;
    auto object = json::parse(raw, [&](int depth, json::parse_event_t event, json& value) {
        using E = json::parse_event_t;
        if (depth > 4) throw InvalidPayload{};
        if (event == E::object_start) keys.emplace_back();
        if (event == E::key && !keys.back().insert(value.get<std::string>()).second)
            throw InvalidPayload{};
        if (event == E::object_end) keys.pop_back();
        return true;
    });
    if (!object.is_object() || !object.contains("text") || !object["text"].is_string())
        throw InvalidPayload{};
    for (const auto& item : object.items()) {
        if (item.key()!="text" && item.key()!="voice" && item.key()!="speed" && item.key()!="textMode" &&
            item.key()!="adaptiveVoiceVersion" && item.key()!="recipe" && item.key()!="audioAddonVersion" &&
            item.key()!="audioAddons" && item.key()!="audioFormat" &&
            item.key()!="narrationControlsVersion" && item.key()!="narrationControl" &&
            item.key()!="liveTimingVersion") throw InvalidPayload{};
    }
    double speed = 1.0;
    if (object.contains("speed")) {
        if (!object["speed"].is_number()) throw InvalidPayload{};
        speed = object["speed"].get<double>();
        if (!std::isfinite(speed) || speed < 0.5 || speed > 2.5) throw InvalidPayload{};
    }
    const auto adaptive=object.contains("adaptiveVoiceVersion");
    const auto flashsr=requests_addons(object);
    auto engine=primary;
    if (flashsr) {
        require_flashsr(object,flash);
        if (adaptive) {
            if (adaptive_flash.empty()) throw UnsupportedAudioAddon{};
            require_adaptive(object,adaptive_flash);
            engine=select_voice(object,adaptive_flash,mixed_flash,private_voices.flash);
        } else {
            const auto voice=object.at("voice").get<std::string_view>();
            const auto recipe=object.at("recipe").get<std::string_view>();
            if (!valid_adaptive_id(voice) || !valid_adaptive_id(recipe)) throw InvalidPayload{};
            if (voice!=flash->voice()) throw UnsupportedAudioAddon{};
            if (recipe!=flash->recipe()) throw StaleRecipe{};
            engine=flash;
        }
    } else if (adaptive) {
        require_adaptive(object,catalog);
        auto eligible=private_voices.dry;
        eligible.insert(eligible.end(),private_voices.mixed.begin(),private_voices.mixed.end());
        engine=select_voice(object,catalog,mixed,eligible);
    } else {
        if (object.contains("voice") &&
            (!object["voice"].is_string() || object["voice"].get<std::string_view>() != engine->voice()))
            throw InvalidPayload{};
        if (object.contains("recipe")) {
            if (!object["recipe"].is_string()) throw InvalidPayload{};
            const auto recipe = object["recipe"].get<std::string_view>();
            if (recipe.empty() || recipe.size() > 128 ||
                !std::all_of(recipe.begin(), recipe.end(),
                             [](unsigned char c) { return c > 0x20 && c < 0x7f; }))
                throw InvalidPayload{};
            if (recipe != engine->recipe()) throw StaleRecipe{};
        }
    }
    bool ogg_opus = false;
    if (object.contains("audioFormat")) {
        if (!object["audioFormat"].is_string()) throw UnsupportedAudioFormat{};
        const auto fmt = object["audioFormat"].get<std::string_view>();
        if (fmt == "ogg_opus") {
#ifdef HOLOS_OGG_OPUS
            if (engine->rate() != 24000 && engine->rate() != 48000) throw UnsupportedAudioFormat{};
            ogg_opus = true;
#else
            throw UnsupportedAudioFormat{};
#endif
        } else if (fmt != "pcm_s16le") {
            throw UnsupportedAudioFormat{};
        }
    }
    NarrationControl narration_control{};
    const bool has_nc_version = object.contains("narrationControlsVersion");
    const bool has_nc_body = object.contains("narrationControl");
    if (has_nc_version || has_nc_body) {
        if (!has_nc_version || !has_nc_body) throw InvalidNarrationControl{};
        if (!matches_version(object.at("narrationControlsVersion"), narration_controls_version))
            throw UnsupportedNarrationControlsVersion{};
        narration_control = parse_narration_control(object.at("narrationControl"), *engine, true);
    }
    bool live_timing = false;
    if (object.contains("liveTimingVersion")) {
        if (!matches_version(object.at("liveTimingVersion"), kLiveTimingVersion))
            throw UnsupportedLiveTimingVersion{};
        live_timing = true;
    }
    const auto prepared=parse_text_mode(object,*engine);
    const float effective_speed = narration_control.active
        ? effective_narration_speed(speed, narration_control)
        : static_cast<float>(speed);
    return {checked_text(object["text"].get_ref<const std::string&>(),*engine,prepared),effective_speed,
            prepared,adaptive,flashsr,ogg_opus,live_timing,narration_control,std::move(engine)};
}

constexpr std::string_view pcm_header =
    "HTTP/1.1 200 OK\r\n"
    "Content-Type: audio/pcm\r\nX-Holos-Audio-Format: pcm_s16le\r\n"
    "X-Holos-Sample-Rate: 24000\r\nX-Holos-Channels: 1\r\n"
    "Transfer-Encoding: chunked\r\nCache-Control: no-store\r\n"
    "X-Accel-Buffering: no\r\nConnection: close\r\n\r\n";

std::optional<std::string> read_body(const Request& request, const Connection& wire, size_t limit=max_body,
                                     std::string_view required_media="application/json") {
    const auto [media_count, media] = request.header("content-type");
    if (media_count != 1 || !iequals(trim_ascii(media.substr(0, media.find(';'))), required_media)) {
        wire.error(415, required_media=="audio/wav" ? "audio_wav_required" : "application_json_required");
        return {};
    }
    if (request.header("transfer-encoding").first || request.header("content-encoding").first) {
        wire.error(400, "unsupported_request_framing");
        return {};
    }
    const auto [length_count, raw_length] = request.header("content-length");
    unsigned length = 0;
    if (length_count != 1 || !decimal(raw_length, length, 9)) {
        wire.error(400, "invalid_content_length");
        return {};
    }
    if (length == 0 || length > limit) {
        wire.error(413, "body_size_out_of_range");
        return {};
    }
    const auto received = request.used - request.head_size;
    if (received > length) {
        wire.error(400, "invalid_synthesis_request");
        return {};
    }
    std::string body(length, '\0');
    std::memcpy(body.data(), request.bytes.data() + request.head_size, received);
    const auto deadline = clock_type::now() + wire.io_limit();
    for (std::size_t offset = received; offset < length;) {
        const auto count = wire.read(body.data() + offset, length - offset, deadline);
        if (count <= 0) {
            wire.error(400, "invalid_synthesis_request");
            return {};
        }
        offset += static_cast<std::size_t>(count);
    }
    return body;
}
} // namespace

struct ProfileCatalogs {
    explicit ProfileCatalogs(const ProfileGeneration& profile);

    VoiceCatalog adaptive_live, adaptive_offline, legacy_adaptive_live, legacy_adaptive_offline;
    VoiceCatalog mixed_live, mixed_offline, mixed_flash_live, mixed_flash_offline;
    VoiceCatalog flash_adaptive_live, flash_adaptive_offline;
    std::string adaptive_offline_recipe, legacy_adaptive_offline_recipe, flash_adaptive_offline_recipe;
    std::string mixed_offline_recipe, mixed_flash_offline_recipe;
};

struct GatewayState {
    std::unique_ptr<ProfileRegistry> profiles;
    std::shared_ptr<OwnerRegistry> owners;
    std::shared_ptr<TimingDiagnostics> timings;
    std::unique_ptr<Jobs> jobs;
    AudioAddonEngines addons;

    PrivateProfiles private_profiles(const ProfileCatalogs& catalogs, const std::vector<PrivateVoice>& voices,
                                     bool offline) const {
        PrivateProfiles profiles;
        if (!addons.private_voice) return profiles;
        for (const auto& voice:voices) {
            auto dry=addons.private_voice(voice,offline,false);
            if (dry) {
                if (!catalogs.mixed_offline.empty()) {
                    EngineHandle mixed_engine = std::make_shared<Pcm48Engine>(dry);
                    if (offline) mixed_engine = std::make_shared<AdaptiveOfflineVoiceEngine>(std::move(mixed_engine));
                    profiles.mixed.push_back(std::move(mixed_engine));
                }
                if (offline) dry = std::make_shared<AdaptiveOfflineVoiceEngine>(std::move(dry));
                profiles.dry.push_back(std::move(dry));
            }
            if (auto flash=addons.private_voice(voice,offline,true)) {
                if (offline) flash = std::make_shared<AdaptiveOfflineVoiceEngine>(std::move(flash));
                if (!catalogs.mixed_flash_offline.empty()) profiles.mixed_flash.push_back(flash);
                profiles.flash.push_back(std::move(flash));
            }
        }
        return profiles;
    }

    std::vector<PrivateVoice> enrolled_voices(std::string_view owner_id) const {
        return addons.voice_enrollment ? addons.voice_enrollment->list(owner_id) : std::vector<PrivateVoice>{};
    }

    static nlohmann::json private_voice_descriptor(const PrivateVoice& voice) {
        return {{"id",voice.id},{"model","holos-tts"}};
    }

    void dictionary_request(const Request& request, const Connection& wire, const OwnerIdentity& caller) {
        if (!addons.dictionary_service) return wire.error(404, "not_found");
        using Json = nlohmann::json;
        const auto qpos = request.path.find('?');
        const auto path = (qpos == std::string_view::npos) ? request.path : request.path.substr(0, qpos);
        if (path != "/v1/dictionary/lookup") return wire.error(404, "not_found");
        if (request.method != "POST") return wire.error(405, "method_not_allowed");

        const auto body = read_body(request, wire, max_dictionary_request_bytes);
        if (!body) return;

        DictionaryLookupRequest dreq;
        try {
            const Json root = Json::parse(*body);
            if (!root.is_object() || !root.contains("text") || !root["text"].is_string()) {
                return wire.error(400, "invalid_dictionary_request");
            }
            dreq.text = root["text"].get<std::string>();
            bool valid_utf8 = true;
            const auto text_cps = DictionaryService::count_utf8_code_points(dreq.text, valid_utf8);
            if (!valid_utf8) return wire.error(400, "invalid_utf8");
            if (text_cps == 0) return wire.error(400, "empty_text");
            if (text_cps > max_dictionary_text_code_points) return wire.error(413, "text_too_long");

            if (root.contains("source_lang")) {
                if (!root["source_lang"].is_string()) return wire.error(400, "invalid_dictionary_request");
                dreq.source_lang = root["source_lang"].get<std::string>();
            }
            if (root.contains("target_lang")) {
                if (!root["target_lang"].is_string()) return wire.error(400, "invalid_dictionary_request");
                dreq.target_lang = root["target_lang"].get<std::string>();
            }
            if (root.contains("mode")) {
                if (!root["mode"].is_string()) return wire.error(400, "invalid_dictionary_request");
                const std::string mode = root["mode"].get<std::string>();
                if (mode != "lookup" && mode != "translate") return wire.error(400, "invalid_dictionary_mode");
                dreq.mode = mode;
            }
            if (root.contains("allow_external_transfer")) {
                if (!root["allow_external_transfer"].is_boolean()) return wire.error(400, "invalid_dictionary_request");
                dreq.allow_external_transfer = root["allow_external_transfer"].get<bool>();
            }
            if (root.contains("approved_context") && !root["approved_context"].is_null()) {
                if (!root["approved_context"].is_string()) return wire.error(400, "invalid_dictionary_request");
                std::string ctx = root["approved_context"].get<std::string>();
                bool ctx_utf8 = true;
                const auto ctx_cps = DictionaryService::count_utf8_code_points(ctx, ctx_utf8);
                if (!ctx_utf8) return wire.error(400, "invalid_utf8");
                if (ctx_cps > max_dictionary_context_code_points) return wire.error(413, "context_too_long");
                if (ctx_cps > 0) dreq.approved_context = std::move(ctx);
            }
            if (root.contains("offset") && !root["offset"].is_null()) {
                const auto& ov = root["offset"];
                if (!ov.is_number_integer()) return wire.error(400, "invalid_dictionary_request");
                const auto raw_off = ov.get<std::int64_t>();
                if (raw_off < 0) return wire.error(400, "invalid_dictionary_request");
                dreq.offset = static_cast<std::size_t>(raw_off);
            }
            if (root.contains("limit") && !root["limit"].is_null()) {
                const auto& lv = root["limit"];
                if (!lv.is_number_integer()) return wire.error(400, "invalid_dictionary_request");
                const auto raw_lim = lv.get<std::int64_t>();
                if (raw_lim <= 0) return wire.error(400, "invalid_dictionary_request");
                dreq.limit = std::min<std::size_t>(static_cast<std::size_t>(raw_lim), max_dictionary_result_entries);
            }
        } catch (...) {
            return wire.error(400, "invalid_dictionary_request");
        }

        dreq.owner_scope = caller.id;
        const auto resp = addons.dictionary_service->lookup(dreq);
        if (resp.status == "unsupported_language_pair") {
            return wire.json(422, Json{
                {"error", "unsupported_language_pair"},
                {"mode", resp.mode},
                {"source_lang", resp.source_lang},
                {"target_lang", resp.target_lang},
                {"source_id", resp.source_id},
                {"source_version", resp.source_version},
                {"external_transfer", false},
                {"privacy_policy", resp.privacy_policy},
            }.dump());
        }
        auto too_large_response = [&]() {
            return wire.json(422, Json{
                {"error", "dictionary_response_too_large"},
                {"mode", resp.mode},
                {"source_lang", resp.source_lang},
                {"target_lang", resp.target_lang},
                {"source_id", resp.source_id},
                {"source_version", resp.source_version},
                {"max_response_bytes", max_dictionary_response_bytes},
                {"external_transfer", false},
                {"privacy_policy", resp.privacy_policy},
            }.dump());
        };
        if (resp.status == "response_too_large") {
            return too_large_response();
        }

        Json entries = Json::array();
        for (const auto& e : resp.entries) {
            entries.push_back(Json{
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
            });
        }
        const std::string response_body = Json{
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
            {"owner_scope", caller.id},
            {"translation", resp.translation},
            {"total_matches", resp.total_matches},
            {"returned_matches", resp.returned_matches},
            {"truncated", resp.truncated},
            {"entries", std::move(entries)},
        }.dump();
        if (response_body.size() > max_dictionary_response_bytes) {
            return too_large_response();
        }
        return wire.json(200, response_body);
    }

    void sync_search_annotations(std::string_view owner_id, bool ignore_errors = false) {
        if (!addons.sync_store || !addons.search_store) return;
        if (ignore_errors) {
            try {
                (void)addons.search_store->sync_annotations_from(owner_id, *addons.sync_store);
            } catch (...) {
            }
        } else {
            (void)addons.search_store->sync_annotations_from(owner_id, *addons.sync_store);
        }
    }

    static bool is_search_storage_error(std::string_view code) noexcept {
        return code.starts_with("search_store_") || code.starts_with("sync_store_");
    }

    void search_request(const Request& request, const Connection& wire, const std::string& owner_id) {
        if (!addons.search_store) return wire.error(404, "not_found");
        using Json = nlohmann::json;
        const auto qpos = request.path.find('?');
        const auto path = (qpos == std::string_view::npos) ? request.path : request.path.substr(0, qpos);
        const auto query = (qpos == std::string_view::npos) ? std::string_view{} : request.path.substr(qpos + 1);

        try {
            sync_search_annotations(owner_id, false);
        } catch (const RuntimeError& e) {
            return wire.error(is_search_storage_error(e.what()) ? 503 : 400, e.what());
        }

        if (path == "/v1/search/stats" && request.method == "GET") {
            try {
                const auto st = addons.search_store->stats(owner_id);
                return wire.json(200, Json{
                    {"ownerId", st.owner_id},
                    {"annotationIndexingEnabled", st.annotation_indexing_enabled},
                    {"bookCount", st.book_count},
                    {"blockCount", st.block_count},
                    {"annotationCount", st.annotation_count},
                    {"activeAnnotationCount", st.active_annotation_count},
                    {"bookTerms", st.book_terms},
                    {"annotationTerms", st.annotation_terms},
                    {"indexMemoryBytes", st.index_memory_bytes},
                    {"generation", st.generation},
                    {"lastInitialIndexMs", st.last_initial_index_ms},
                    {"lastIncrementalUpdateMs", st.last_incremental_update_ms},
                }.dump());
            } catch (const RuntimeError& e) {
                return wire.error(is_search_storage_error(e.what()) ? 503 : 400, e.what());
            }
        }

        if (path == "/v1/search/books" && request.method == "GET") {
            try {
                const auto books = addons.search_store->list_books(owner_id);
                Json arr = Json::array();
                for (const auto& b : books) {
                    arr.push_back(Json{
                        {"bookId", b.book_id},
                        {"editionId", b.edition_id},
                        {"title", b.title},
                        {"authors", b.authors},
                        {"language", b.language},
                        {"chapterCount", b.chapter_count},
                        {"blockCount", b.block_count},
                        {"updatedAt", b.updated_at},
                    });
                }
                return wire.json(200, Json{{"ownerId", owner_id}, {"books", std::move(arr)}}.dump());
            } catch (const RuntimeError& e) {
                return wire.error(is_search_storage_error(e.what()) ? 503 : 400, e.what());
            }
        }

        if (path == "/v1/search/books/batch" && request.method == "POST") {
            const auto body = read_body(request, wire, 8 * 1024 * 1024);
            if (!body) return;
            std::vector<SearchBookRecord> recs;
            try {
                const Json root = Json::parse(*body);
                if (!root.is_object() || !root.contains("books") || !root["books"].is_array()) {
                    return wire.error(400, "invalid_search_books_batch");
                }
                recs.reserve(root["books"].size());
                for (const auto& bj : root["books"]) {
                    SearchBookRecord rec;
                    if (!parse_book_record_json(bj, rec) || !valid_search_book_id(rec.book_id)) {
                        return wire.error(400, "invalid_search_book");
                    }
                    recs.push_back(std::move(rec));
                }
            } catch (...) {
                return wire.error(400, "invalid_search_books_batch");
            }
            try {
                const auto res = addons.search_store->upsert_books_batch(owner_id, recs);
                return wire.json(200, mutation_result_to_json(res).dump());
            } catch (const RuntimeError& e) {
                return wire.error(is_search_storage_error(e.what()) ? 503 : 400, e.what());
            }
        }

        constexpr std::string_view books_prefix = "/v1/search/books/";
        if (path.starts_with(books_prefix)) {
            const auto book_id = path.substr(books_prefix.size());
            if (book_id.find('/') != std::string_view::npos || !valid_search_book_id(book_id)) {
                return wire.error(400, "invalid_book_id");
            }
            if (request.method == "PUT") {
                const auto body = read_body(request, wire, 8 * 1024 * 1024);
                if (!body) return;
                SearchBookRecord rec;
                try {
                    const Json root = Json::parse(*body);
                    if (!parse_book_record_json(root, rec)) return wire.error(400, "invalid_search_book");
                    if (rec.book_id.empty()) rec.book_id = std::string(book_id);
                    else if (rec.book_id != book_id) return wire.error(400, "book_id_mismatch");
                } catch (...) {
                    return wire.error(400, "invalid_search_book");
                }
                try {
                    const auto res = addons.search_store->upsert_book(owner_id, rec);
                    return wire.json(200, mutation_result_to_json(res).dump());
                } catch (const RuntimeError& e) {
                    return wire.error(is_search_storage_error(e.what()) ? 503 : 400, e.what());
                }
            }
            if (request.method == "DELETE") {
                try {
                    const auto res = addons.search_store->remove_book(owner_id, book_id);
                    if (!res) return wire.error(404, "not_found");
                    return wire.json(200, mutation_result_to_json(*res).dump());
                } catch (const RuntimeError& e) {
                    return wire.error(is_search_storage_error(e.what()) ? 503 : 400, e.what());
                }
            }
            return wire.error(405, "method_not_allowed");
        }

        if (path == "/v1/search/query" && (request.method == "POST" || request.method == "GET")) {
            SearchQueryRequest qreq;
            if (request.method == "POST") {
                const auto body = read_body(request, wire, 64 * 1024);
                if (!body) return;
                try {
                    const Json root = Json::parse(*body);
                    if (!root.is_object() || !root.contains("query") || !root["query"].is_string()) {
                        return wire.error(400, "invalid_search_query");
                    }
                    qreq.query = root["query"].get<std::string>();
                    if (root.contains("scope")) {
                        if (!root["scope"].is_string() || !parse_search_scope(root["scope"].get<std::string>(), qreq.scope)) {
                            return wire.error(400, "invalid_search_scope");
                        }
                    }
                    if (root.contains("bookId")) {
                        if (!root["bookId"].is_string()) return wire.error(400, "invalid_search_query");
                        qreq.book_id = root["bookId"].get<std::string>();
                    }
                    if (root.contains("editionId")) {
                        if (!root["editionId"].is_string()) return wire.error(400, "invalid_search_query");
                        qreq.edition_id = root["editionId"].get<std::string>();
                    }
                    if (root.contains("accentInsensitive")) {
                        if (!root["accentInsensitive"].is_boolean()) return wire.error(400, "invalid_search_query");
                        qreq.accent_insensitive = root["accentInsensitive"].get<bool>();
                    }
                    if (root.contains("limit")) {
                        if (!root["limit"].is_number_unsigned()) return wire.error(400, "invalid_search_query");
                        qreq.limit = root["limit"].get<std::size_t>();
                    }
                    if (root.contains("offset")) {
                        if (!root["offset"].is_number_unsigned()) return wire.error(400, "invalid_search_query");
                        qreq.offset = root["offset"].get<std::size_t>();
                    }
                } catch (...) {
                    return wire.error(400, "invalid_search_query");
                }
            } else {
                std::size_t pos = 0;
                while (pos < query.size()) {
                    const auto amp = query.find('&', pos);
                    const auto param = (amp == std::string_view::npos) ? query.substr(pos) : query.substr(pos, amp - pos);
                    if (!param.empty()) {
                        const auto eq = param.find('=');
                        if (eq == std::string_view::npos) return wire.error(400, "invalid_search_query");
                        const auto k = param.substr(0, eq);
                        const auto decoded = url_decode_param(param.substr(eq + 1));
                        if (!decoded) return wire.error(400, "invalid_search_query");
                        if (k == "q" || k == "query") qreq.query = *decoded;
                        else if (k == "scope") {
                            if (!parse_search_scope(*decoded, qreq.scope)) return wire.error(400, "invalid_search_scope");
                        } else if (k == "bookId") qreq.book_id = *decoded;
                        else if (k == "editionId") qreq.edition_id = *decoded;
                        else if (k == "accentInsensitive") {
                            if (!parse_bool_param(*decoded, qreq.accent_insensitive)) return wire.error(400, "invalid_search_query");
                        } else if (k == "limit") {
                            unsigned v = 0;
                            if (!decimal(*decoded, v, 4)) return wire.error(400, "invalid_search_query");
                            qreq.limit = v;
                        } else if (k == "offset") {
                            unsigned v = 0;
                            if (!decimal(*decoded, v, 6)) return wire.error(400, "invalid_search_query");
                            qreq.offset = v;
                        }
                    }
                    if (amp == std::string_view::npos) break;
                    pos = amp + 1;
                }
            }

            try {
                const auto resp = addons.search_store->search(owner_id, qreq);
                Json hits = Json::array();
                for (const auto& h : resp.hits) {
                    Json hj{
                        {"kind", h.kind},
                        {"id", h.id},
                        {"bookId", h.book_id},
                        {"editionId", h.edition_id},
                        {"bookTitle", h.book_title},
                        {"chapterIndex", h.chapter_index},
                        {"chapterId", h.chapter_id},
                        {"chapterTitle", h.chapter_title},
                        {"chapterHref", h.chapter_href},
                        {"blockId", h.block_id},
                        {"utf16Start", h.utf16_start},
                        {"utf16End", h.utf16_end},
                        {"matchOffsetUtf16", h.match_offset_utf16},
                        {"matchLengthUtf16", h.match_length_utf16},
                        {"snippetMatchOffsetUtf16", h.snippet_match_offset_utf16},
                        {"snippetMatchLengthUtf16", h.snippet_match_length_utf16},
                        {"snippetMatchTruncated", h.snippet_match_truncated},
                        {"cfi", h.cfi},
                        {"progression", h.progression},
                        {"snippet", h.snippet},
                        {"score", h.score},
                    };
                    if (!h.fragment.empty()) hj["fragment"] = h.fragment;
                    if (!h.anchor_status.empty()) hj["anchorStatus"] = h.anchor_status;
                    hits.push_back(std::move(hj));
                }
                return wire.json(200, Json{
                    {"ownerId", resp.owner_id},
                    {"query", resp.query},
                    {"scope", resp.scope},
                    {"accentInsensitive", resp.accent_insensitive},
                    {"totalHits", resp.total_hits},
                    {"limit", resp.limit},
                    {"offset", resp.offset},
                    {"hasMore", resp.has_more},
                    {"queryTimeMs", resp.query_time_ms},
                    {"generation", resp.generation},
                    {"indexMemoryBytes", resp.index_memory_bytes},
                    {"hits", std::move(hits)},
                }.dump());
            } catch (const RuntimeError& e) {
                return wire.error(is_search_storage_error(e.what()) ? 503 : 400, e.what());
            }
        }
        return wire.error(404, "not_found");
    }

    void annotation_request(const Request& request, const Connection& wire, const std::string& owner_id) {
        if (!addons.search_store) return wire.error(404, "not_found");
        using Json = nlohmann::json;
        const auto qpos = request.path.find('?');
        const auto path = (qpos == std::string_view::npos) ? request.path : request.path.substr(0, qpos);
        const auto query = (qpos == std::string_view::npos) ? std::string_view{} : request.path.substr(qpos + 1);

        try {
            sync_search_annotations(owner_id, false);
        } catch (const RuntimeError& e) {
            return wire.error(is_search_storage_error(e.what()) ? 503 : 400, e.what());
        }

        if (path == "/v1/annotations" && request.method == "GET") {
            std::string book_id, edition_id;
            bool include_deleted = false;
            std::size_t pos = 0;
            while (pos < query.size()) {
                const auto amp = query.find('&', pos);
                const auto param = (amp == std::string_view::npos) ? query.substr(pos) : query.substr(pos, amp - pos);
                if (!param.empty()) {
                    const auto eq = param.find('=');
                    if (eq == std::string_view::npos) return wire.error(400, "invalid_annotations_query");
                    const auto k = param.substr(0, eq);
                    const auto decoded = url_decode_param(param.substr(eq + 1));
                    if (!decoded) return wire.error(400, "invalid_annotations_query");
                    if (k == "bookId") book_id = *decoded;
                    else if (k == "editionId") edition_id = *decoded;
                    else if (k == "includeDeleted") {
                        if (!parse_bool_param(*decoded, include_deleted)) return wire.error(400, "invalid_annotations_query");
                    }
                }
                if (amp == std::string_view::npos) break;
                pos = amp + 1;
            }
            try {
                const auto anns = addons.search_store->list_annotations(owner_id, book_id, edition_id, include_deleted);
                Json arr = Json::array();
                for (const auto& a : anns) arr.push_back(annotation_record_to_json(a));
                return wire.json(200, Json{{"ownerId", owner_id}, {"annotations", std::move(arr)}}.dump());
            } catch (const RuntimeError& e) {
                return wire.error(is_search_storage_error(e.what()) ? 503 : 400, e.what());
            }
        }

        if (path == "/v1/annotations/export" && (request.method == "POST" || request.method == "GET")) {
            AnnotationExportOptions opts;
            opts.owner_id = owner_id;
            if (request.method == "POST") {
                const auto body = read_body(request, wire, 256 * 1024);
                if (!body) return;
                try {
                    const Json root = Json::parse(*body);
                    if (!root.is_object()) return wire.error(400, "invalid_export_request");
                    if (root.contains("format")) {
                        if (!root["format"].is_string() || !parse_export_format(root["format"].get<std::string>(), opts.format)) {
                            return wire.error(400, "unsupported_export_format");
                        }
                    }
                    if (root.contains("bookId")) {
                        if (!root["bookId"].is_string()) return wire.error(400, "invalid_export_request");
                        opts.book_id = root["bookId"].get<std::string>();
                    }
                    if (root.contains("editionId")) {
                        if (!root["editionId"].is_string()) return wire.error(400, "invalid_export_request");
                        opts.edition_id = root["editionId"].get<std::string>();
                    }
                    if (root.contains("annotationIds")) {
                        if (!root["annotationIds"].is_array()) return wire.error(400, "invalid_export_request");
                        opts.has_annotation_id_filter = true;
                        for (const auto& id : root["annotationIds"]) {
                            if (!id.is_string()) return wire.error(400, "invalid_export_request");
                            opts.annotation_ids.push_back(id.get<std::string>());
                        }
                    }
                    if (root.contains("includeUnresolved")) {
                        if (!root["includeUnresolved"].is_boolean()) return wire.error(400, "invalid_export_request");
                        opts.include_unresolved = root["includeUnresolved"].get<bool>();
                    }
                    if (root.contains("includeDeleted")) {
                        if (!root["includeDeleted"].is_boolean()) return wire.error(400, "invalid_export_request");
                        opts.include_deleted = root["includeDeleted"].get<bool>();
                    }
                    if (root.contains("obsidianFrontmatter")) {
                        if (!root["obsidianFrontmatter"].is_boolean()) return wire.error(400, "invalid_export_request");
                        opts.obsidian_frontmatter = root["obsidianFrontmatter"].get<bool>();
                    }
                    if (root.contains("exportedAt")) {
                        if (!root["exportedAt"].is_string()) return wire.error(400, "invalid_export_request");
                        opts.exported_at = root["exportedAt"].get<std::string>();
                    }
                } catch (...) {
                    return wire.error(400, "invalid_export_request");
                }
            } else {
                std::size_t pos = 0;
                while (pos < query.size()) {
                    const auto amp = query.find('&', pos);
                    const auto param = (amp == std::string_view::npos) ? query.substr(pos) : query.substr(pos, amp - pos);
                    if (!param.empty()) {
                        const auto eq = param.find('=');
                        if (eq == std::string_view::npos) return wire.error(400, "invalid_export_request");
                        const auto k = param.substr(0, eq);
                        const auto decoded = url_decode_param(param.substr(eq + 1));
                        if (!decoded) return wire.error(400, "invalid_export_request");
                        if (k == "format") {
                            if (!parse_export_format(*decoded, opts.format)) return wire.error(400, "unsupported_export_format");
                        } else if (k == "bookId") opts.book_id = *decoded;
                        else if (k == "editionId") opts.edition_id = *decoded;
                        else if (k == "includeUnresolved") {
                            if (!parse_bool_param(*decoded, opts.include_unresolved)) return wire.error(400, "invalid_export_request");
                        } else if (k == "includeDeleted") {
                            if (!parse_bool_param(*decoded, opts.include_deleted)) return wire.error(400, "invalid_export_request");
                        } else if (k == "obsidianFrontmatter") {
                            if (!parse_bool_param(*decoded, opts.obsidian_frontmatter)) return wire.error(400, "invalid_export_request");
                        }
                    }
                    if (amp == std::string_view::npos) break;
                    pos = amp + 1;
                }
            }

            AnnotationExportResult exported;
            try {
                exported = addons.search_store->export_annotations(owner_id, opts);
            } catch (const RuntimeError& e) {
                return wire.error(is_search_storage_error(e.what()) ? 503 : 400, e.what());
            }
            std::string header = "HTTP/1.1 200 OK\r\nConnection: close\r\nCache-Control: no-store\r\n"
                                 "Content-Type: " + exported.content_type + "\r\n"
                                 "Content-Disposition: attachment; filename=\"annotations" + exported.suggested_extension + "\"\r\n"
                                 "X-Holos-Local-Export: true\r\n"
                                 "X-Holos-Export-SHA256: " + exported.sha256_hex + "\r\n"
                                 "X-Holos-Annotation-Count: " + std::to_string(exported.annotation_count) + "\r\n"
                                 "X-Holos-Working-Anchors: " + std::to_string(exported.working_anchor_count) + "\r\n"
                                 "X-Holos-Unresolved-Anchors: " + std::to_string(exported.unresolved_anchor_count) + "\r\n"
                                 "Content-Length: " + std::to_string(exported.body.size()) + "\r\n\r\n";
            if (wire.write(header)) wire.write(exported.body);
            return;
        }

        constexpr std::string_view ann_prefix = "/v1/annotations/";
        if (path.starts_with(ann_prefix)) {
            const auto ann_id = path.substr(ann_prefix.size());
            if (ann_id.find('/') != std::string_view::npos || !valid_annotation_id(ann_id)) {
                return wire.error(400, "invalid_annotation_id");
            }
            if (request.method == "PUT") {
                const auto body = read_body(request, wire, 512 * 1024);
                if (!body) return;
                AnnotationRecord rec;
                try {
                    const Json root = Json::parse(*body);
                    if (!parse_annotation_record_json(root, rec)) return wire.error(400, "invalid_annotation");
                    if (rec.id.empty()) rec.id = std::string(ann_id);
                    else if (rec.id != ann_id) return wire.error(400, "annotation_id_mismatch");
                    if (!valid_search_book_id(rec.book_id)) return wire.error(400, "invalid_book_id");
                } catch (...) {
                    return wire.error(400, "invalid_annotation");
                }
                try {
                    const auto res = addons.search_store->upsert_annotation(owner_id, rec);
                    return wire.json(200, mutation_result_to_json(res).dump());
                } catch (const RuntimeError& e) {
                    return wire.error(is_search_storage_error(e.what()) ? 503 : 400, e.what());
                }
            }
            if (request.method == "DELETE") {
                try {
                    const auto res = addons.search_store->delete_annotation(owner_id, ann_id);
                    if (!res) return wire.error(404, "not_found");
                    return wire.json(200, mutation_result_to_json(*res).dump());
                } catch (const RuntimeError& e) {
                    return wire.error(is_search_storage_error(e.what()) ? 503 : 400, e.what());
                }
            }
            return wire.error(405, "method_not_allowed");
        }
        return wire.error(404, "not_found");
    }

    void opds_request(const Request& request, const Connection& wire) {
        if (!addons.opds_catalog) return wire.error(404, "not_found");
        if (request.method != "GET") return wire.error(404, "not_found");
        const auto qpos = request.path.find('?');
        const auto stripped = strip_opds_base_path(request.path, addons.opds_catalog->base_path());
        if (!stripped) return wire.error(404, "not_found");
        const auto path = *stripped;
        const auto query = (qpos == std::string_view::npos) ? std::string_view{} : request.path.substr(qpos + 1);

        if (path == "/v1/opds" || path == "/v1/opds/" || path == "/v1/opds/catalog.xml") {
            std::size_t page = 1;
            std::size_t page_size = OpdsCatalog::kDefaultPageSize;
            std::string_view rev;
            std::size_t pos = 0;
            while (pos < query.size()) {
                const auto amp = query.find('&', pos);
                const auto param = (amp == std::string_view::npos) ? query.substr(pos) : query.substr(pos, amp - pos);
                if (!param.empty()) {
                    const auto eq = param.find('=');
                    if (eq == std::string_view::npos) return wire.error(400, "invalid_opds_query");
                    const auto k = param.substr(0, eq);
                    const auto v = param.substr(eq + 1);
                    if (k == "page" || k == "page_size") {
                        unsigned parsed = 0;
                        if (!decimal(v, parsed, 6) || parsed == 0) return wire.error(400, "invalid_opds_query");
                        if (k == "page") {
                            if (parsed > 100000) return wire.error(400, "invalid_opds_query");
                            page = parsed;
                        } else {
                            if (parsed > OpdsCatalog::kMaxPageSize) return wire.error(400, "invalid_opds_query");
                            page_size = parsed;
                        }
                    } else if (k == "rev") {
                        if (v.size() != 16) return wire.error(400, "invalid_opds_query");
                        for (char c : v) {
                            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
                                return wire.error(400, "invalid_opds_query");
                        }
                        rev = v;
                    }
                }
                if (amp == std::string_view::npos) break;
                pos = amp + 1;
            }
            const auto maybe_xml = addons.opds_catalog->render_feed_revision(page, page_size, rev);
            if (!maybe_xml) return wire.error(410, "opds_revision_expired");
            const std::string& xml = *maybe_xml;
            std::string header = "HTTP/1.1 200 OK\r\nConnection: close\r\nCache-Control: no-store\r\n"
                                 "Content-Type: application/atom+xml;profile=opds-catalog;kind=acquisition;charset=utf-8\r\n"
                                 "Content-Length: " + std::to_string(xml.size()) + "\r\n\r\n";
            if (wire.write(header)) wire.write(xml);
            return;
        }

        constexpr std::string_view books_prefix = "/v1/opds/books/";
        if (path.starts_with(books_prefix)) {
            const auto rest = path.substr(books_prefix.size());
            const auto slash = rest.find('/');
            if (slash == std::string_view::npos || rest.find('/', slash + 1) != std::string_view::npos)
                return wire.error(404, "not_found");
            const auto book_id = rest.substr(0, slash);
            const auto action = rest.substr(slash + 1);
            if (!OpdsCatalog::valid_book_id(book_id)) return wire.error(404, "not_found");

            if (action != "cover" && action != "download") return wire.error(404, "not_found");

            std::string_view edition, expected_sha256;
            if (!query.empty()) {
                const auto eq = query.find('=');
                if (eq == std::string_view::npos) return wire.error(400, "invalid_opds_query");
                const auto key = query.substr(0, eq);
                const auto value = query.substr(eq + 1);
                if (!OpdsCatalog::valid_sha256_hex(value)) return wire.error(400, "invalid_opds_query");
                if (key == "edition") edition = value;
                else if (key == "sha256" && action == "download") expected_sha256 = value;
                else return wire.error(400, "invalid_opds_query");
            }

            if (action == "cover") {
                const auto cover = addons.opds_catalog->read_cover(book_id, edition);
                if (!cover) {
                    if (!edition.empty()) return wire.error(410, "opds_edition_changed");
                    return wire.error(404, "not_found");
                }
                std::string header = "HTTP/1.1 200 OK\r\nConnection: close\r\nCache-Control: no-store\r\n"
                                     "Content-Type: " + cover->mime_type + "\r\n"
                                     "Content-Length: " + std::to_string(cover->bytes.size()) + "\r\n\r\n";
                if (wire.write(header)) wire.write(cover->bytes);
                return;
            }
            {
                const auto info = addons.opds_catalog->resolve_download(book_id, edition);
                if (!info || (!expected_sha256.empty() && info->sha256_hex != expected_sha256)) {
                    if (!edition.empty() || !expected_sha256.empty()) return wire.error(410, "opds_edition_changed");
                    return wire.error(404, "not_found");
                }
                const int fd = *info->open_fd;
                std::string header = "HTTP/1.1 200 OK\r\nConnection: close\r\nCache-Control: no-store\r\n"
                                     "Content-Type: application/epub+zip\r\n"
                                     "Content-Length: " + std::to_string(info->file_size) + "\r\n"
                                     "Content-Disposition: attachment; filename=\"" + info->filename + "\"\r\n"
                                     "X-Holos-Content-SHA256: " + info->sha256_hex + "\r\n\r\n";
                if (!wire.write(header, false)) return;
                std::array<char, 65536> buf{};
                std::uint64_t remaining = info->file_size;
                while (remaining > 0 && !stopped.load(std::memory_order_acquire)) {
                    const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(buf.size(), remaining));
                    const ssize_t got = ::read(fd, buf.data(), want);
                    if (got < 0 && errno == EINTR) continue;
                    if (got <= 0) break;
                    if (!wire.write({buf.data(), static_cast<std::size_t>(got)}, false)) break;
                    remaining -= static_cast<std::uint64_t>(got);
                }
                return;
            }
        }
        return wire.error(404, "not_found");
    }

    void sync_request(const Request& request, const Connection& wire, const OwnerIdentity& caller) {
        if (!addons.sync_store) return wire.error(422, "sync_unavailable");
        const auto q = request.path.find('?');
        const auto path = (q == std::string_view::npos) ? request.path : request.path.substr(0, q);
        const auto query = (q == std::string_view::npos) ? std::string_view{} : request.path.substr(q + 1);
        const std::string_view owner_id = caller.id;

        if (path == "/v1/sync/status" && request.method == "GET") {
            const auto res = addons.sync_store->status(owner_id);
            if (res.status != 200) return wire.error(res.status, res.error_code);
            return wire.json(200, res.body_json);
        }
        if (path == "/v1/sync/events" && request.method == "GET") {
            std::uint64_t since = 0;
            std::size_t limit = 100;
            std::size_t pos = 0;
            while (pos < query.size()) {
                const auto amp = query.find('&', pos);
                const auto part = (amp == std::string_view::npos) ? query.substr(pos) : query.substr(pos, amp - pos);
                const auto eq = part.find('=');
                if (eq != std::string_view::npos) {
                    const auto k = part.substr(0, eq);
                    const auto v = part.substr(eq + 1);
                    if (k == "since") {
                        std::uint64_t parsed = 0;
                        const auto [ptr, ec] = std::from_chars(v.data(), v.data() + v.size(), parsed);
                        if (ec != std::errc{} || ptr != v.data() + v.size()) return wire.error(400, "invalid_since");
                        since = parsed;
                    } else if (k == "limit") {
                        std::size_t parsed = 0;
                        const auto [ptr, ec] = std::from_chars(v.data(), v.data() + v.size(), parsed);
                        if (ec != std::errc{} || ptr != v.data() + v.size() || parsed == 0) return wire.error(400, "invalid_limit");
                        limit = parsed;
                    }
                }
                if (amp == std::string_view::npos) break;
                pos = amp + 1;
            }
            const auto res = addons.sync_store->pull_events(owner_id, since, limit);
            if (res.status != 200) return wire.error(res.status, res.error_code);
            return wire.json(200, res.body_json);
        }
        if (path == "/v1/sync/events" && request.method == "POST") {
            const auto body = read_body(request, wire, sync_max_request_bytes);
            if (!body) return;
            const auto res = addons.sync_store->push_events(owner_id, *body);
            if (res.status != 200) return wire.error(res.status, res.error_code);
            // #128: Propagate committed annotation upserts/deletes to owner search/export without
            // failing an already-committed sync push on transient indexing/storage faults.
            sync_search_annotations(owner_id, /*ignore_errors=*/true);
            return wire.json(200, res.body_json);
        }
        return wire.error(404, "not_found");
    }

    void private_voice_request(const Request& request, const Connection& wire, const OwnerIdentity& caller) {
        if (!owners || !addons.voice_enrollment) return wire.error(404,"not_found");
        constexpr std::string_view enrollment_prefix="/v1/voice-enrollments/";
        constexpr std::string_view voice_prefix="/v1/private-voices/";
        if (request.method=="GET" && request.path=="/v1/private-voices") {
            auto voices=nlohmann::json::array();
            for (const auto& voice:enrolled_voices(caller.id)) voices.push_back(private_voice_descriptor(voice));
            return wire.json(200,nlohmann::json{{"voices",voices}}.dump());
        }
        try {
            if (request.method=="PUT" && request.path.starts_with(enrollment_prefix)) {
                const auto key=request.path.substr(enrollment_prefix.size());
                if (key.size()!=32 || key.find_first_not_of("0123456789abcdef")!=key.npos)
                    return wire.error(400,"invalid_voice_enrollment_key");
                const auto wav=read_body(request,wire,voice_reference_max_bytes,"audio/wav");
                if (!wav) return;
                const auto voice=addons.voice_enrollment->enroll(key,sha256(*wav),*wav,
                    [&]{return stopped.load(std::memory_order_acquire) || wire.cancelled();},
                    caller.id, caller.quota.max_private_voices);
                return wire.json(200,private_voice_descriptor(voice).dump());
            }
            if (request.method=="DELETE" && request.path.starts_with(voice_prefix)) {
                if (!addons.voice_enrollment->erase(request.path.substr(voice_prefix.size()), caller.id))
                    return wire.error(404,"private_voice_unavailable");
                return wire.json(200,R"({"deleted":true})");
            }
        } catch (const VoiceEnrollmentError& failure) {
            return wire.error(failure.status,failure.what());
        } catch (const InvalidVoiceReference& failure) {
            return wire.error(422,failure.what());
        } catch (...) {
            return wire.error(500,"voice_enrollment_failed");
        }
        wire.error(404,"not_found");
    }

    static void add_job_options(nlohmann::json& receipt,const Jobs::Job& job) {
#ifdef HOLOS_EXPERIMENTAL_EMOTION
        if (job.paragraph_pacing) receipt["emotionPacingRecipe"]=research::paragraph_pacing_recipe;
        if(job.pacing) job.pacing->identity(receipt);
#endif
        if (job.flashsr) {
            receipt["audioAddonVersion"]=1;
            receipt["audioAddons"]={flashsr_addon_id};
            receipt["sampleRate"]=job.rate;
        }
        if (job.ogg_opus) {
            receipt["audioFormat"]="ogg_opus";
        }
        if (!job.narration_controls_plan.empty()) {
            receipt["narrationControlsVersion"]=narration_controls_version;
            receipt["narrationControlsRecipe"]=job.narration_controls_recipe;
            receipt["narrationControlsPlanSha256"]=job.narration_controls_plan;
            receipt["narrationControlsSource"]="explicit_authored";
        }
    }

    static nlohmann::json submit_receipt(std::string_view id,const Jobs::Job& job) {
        nlohmann::json receipt{{"id",id},{"requestSha256",job.fingerprint},{"recipe",job.recipe}};
        if (job.prepared) receipt["textMode"]=prepared_text_mode;
        if (!job.voice_plan.empty()) {
            receipt["adaptiveVoiceVersion"]=1;
            receipt["voicePlanSha256"]=job.voice_plan;
        }
        add_job_options(receipt,job);
        return receipt;
    }

    std::atomic_size_t downloads = 0;

    void offline(const Request& req, const Connection& wire, const OwnerIdentity& caller) {
        using Json = nlohmann::json;
        if (!owners || !jobs) return wire.error(404,"not_found");
        constexpr std::string_view base = "/v1/jobs";
        bool keyed = req.method == "PUT" && req.path.starts_with("/v1/jobs/");
        if ((req.path == base && req.method == "POST") || keyed) {
            std::string key;
            if (keyed) {
                key = req.path.substr(base.size()+1);
                if (key.size()!=32 || key.find_first_not_of("0123456789abcdef")!=key.npos)
                    return wire.error(400,"invalid_job_id");
            }
            auto raw = read_body(req, wire, 2*1024*1024);
            if (!raw) return;
            const auto fingerprint=sha256(*raw);
            if (keyed) {
                std::unique_lock lock(jobs->mutex);
                if (const auto existing=jobs->lookup(caller.id, key)) {
                    lock.unlock();
                    if (existing->fingerprint!=fingerprint) return wire.error(409,"job_id_conflict");
                    return wire.json(202,submit_receipt(key,*existing).dump());
                }
            }
            std::vector<Chapter> chapters;
            bool book=false;
            bool prepared=false;
            bool adaptive=false, flashsr=false, ogg_opus=false, narration_controls=false;
            const auto active_gen = profiles->active();
            const auto& catalogs = *active_gen->catalogs;
            auto job_engine = active_gen->offline;
            std::string recipe(job_engine->recipe()), voice_plan;
            std::string narration_controls_rec, narration_controls_plan;
            double speed=1.0;
            EngineHandle selected_job_voice;
            const VoiceCatalog* job_catalog=nullptr;
            PrivateProfiles private_offline;
            const VoiceCatalog* private_job_catalog=nullptr;
#ifdef HOLOS_EXPERIMENTAL_EMOTION
            std::shared_ptr<research::PacingJob> pacing;
            std::shared_ptr<research::ParagraphPacing> paragraph_pacing;
#endif
            try {
                std::vector<std::set<std::string>> keys;
                auto j = Json::parse(*raw, [&](int depth, Json::parse_event_t event, Json& value){
                    using E=Json::parse_event_t;
                    if (depth > 8) throw InvalidPayload{};
                    if (event==E::object_start) keys.emplace_back();
                    if (event==E::key && !keys.back().insert(value.get<std::string>()).second) throw InvalidPayload{};
                    if (event==E::object_end) keys.pop_back();
                    return true;
                });
                if (!j.is_object() || j.size() != 1+static_cast<size_t>(j.contains("config"))) throw InvalidPayload{};
#ifdef HOLOS_EXPERIMENTAL_EMOTION
                if(j.contains("config") && j.at("config").contains("emotionPreparedBlockVersion")) {
                    if(!keyed || !addons.emotion) return wire.error(422,"emotion_unavailable");
                    if(!addons.emotion->available()) return wire.error(503,"emotion_resource_unavailable","Retry-After: 1\r\n");
                    pacing=research::parse_save(j,*raw,addons.emotion);
                    book=true;prepared=true;recipe=pacing->recipe;
                    for(const auto& b:pacing->blocks) {
                        if(chapters.empty()||chapters.back().id!=static_cast<int>(b.chapter))
                            chapters.push_back({static_cast<int>(b.chapter),{}});
                        chapters.back().blocks.push_back({static_cast<int>(b.id),{}});
                    }
                } else {
#endif
                book=j.contains("chapters");
                if (j.contains("config")) {
                    const auto& config=j.at("config");
                    adaptive=config.contains("adaptiveVoiceVersion");
                    flashsr=requests_addons(config);
                    if (flashsr) {
                        if (!keyed || !book) throw InvalidPayload{};
                        require_flashsr(config,active_gen->flash_offline);
                        job_engine=active_gen->flash_offline;
                        recipe=job_engine->recipe();
                    }
                    const bool has_audio_format = config.contains("audioFormat");
                    const bool has_nc_version = config.contains("narrationControlsVersion");
                    const bool has_nc_recipe = config.contains("narrationControlsRecipe");
                    if (!config.is_object() || config.size()!=2+static_cast<size_t>(config.contains("textMode"))+
                        static_cast<size_t>(adaptive)+2*static_cast<size_t>(flashsr)+static_cast<size_t>(has_audio_format)+
                        static_cast<size_t>(has_nc_version)+static_cast<size_t>(has_nc_recipe)
#ifdef HOLOS_EXPERIMENTAL_EMOTION
                        +static_cast<size_t>(config.contains("emotionPacingRecipe"))
#endif
                        || !config.at("recipe").is_string() || !config.at("speed").is_number())
                        throw InvalidPayload{};
                    if (has_nc_version) {
                        if (!matches_version(config.at("narrationControlsVersion"), narration_controls_version))
                            throw UnsupportedNarrationControlsVersion{};
                        narration_controls = true;
                    }
                    if (has_nc_recipe) {
                        if (!narration_controls || !config.at("narrationControlsRecipe").is_string())
                            throw InvalidNarrationControl{};
                        if (config.at("narrationControlsRecipe").get<std::string_view>() != narration_controls_recipe)
                            throw StaleRecipe{};
                    }
                    if (has_audio_format) {
                        if (!config.at("audioFormat").is_string()) throw UnsupportedAudioFormat{};
                        const auto fmt = config.at("audioFormat").get<std::string_view>();
                        if (fmt == "ogg_opus") {
#ifdef HOLOS_OGG_OPUS
                            ogg_opus = true;
#else
                            throw UnsupportedAudioFormat{};
#endif
                        } else if (fmt != "pcm_s16le") {
                            throw UnsupportedAudioFormat{};
                        }
                    }
                    if (adaptive) {
                        if (!keyed || !book) throw InvalidPayload{};
                        if (flashsr && catalogs.flash_adaptive_offline.empty()) throw UnsupportedAudioAddon{};
                        const auto requested=config.at("recipe").get<std::string_view>();
                        const auto& mixed=flashsr ? catalogs.mixed_flash_offline : catalogs.mixed_offline;
                        const auto& mixed_recipe=flashsr ? catalogs.mixed_flash_offline_recipe : catalogs.mixed_offline_recipe;
                        if (!mixed.empty() && requested==mixed_recipe) {
                            job_catalog=&mixed;
                            recipe=mixed_recipe;
                        } else if (!flashsr && !catalogs.legacy_adaptive_offline.empty() &&
                                   requested==catalogs.legacy_adaptive_offline_recipe) {
                            job_catalog=&catalogs.legacy_adaptive_offline;
                            recipe=catalogs.legacy_adaptive_offline_recipe;
                        } else {
                            job_catalog=flashsr ? &catalogs.flash_adaptive_offline : &catalogs.adaptive_offline;
                            recipe=flashsr ? catalogs.flash_adaptive_offline_recipe : catalogs.adaptive_offline_recipe;
                        }
                        require_adaptive(config,*job_catalog);
                        private_offline=private_profiles(catalogs,enrolled_voices(caller.id),true);
                        if (job_catalog==&catalogs.mixed_offline) private_job_catalog=&private_offline.mixed;
                        else if (job_catalog==&catalogs.mixed_flash_offline) private_job_catalog=&private_offline.mixed_flash;
                        else if (job_catalog==&catalogs.flash_adaptive_offline) private_job_catalog=&private_offline.flash;
                        else if (job_catalog==&catalogs.adaptive_offline) private_job_catalog=&private_offline.dry;
                    }
                    if (config.at("recipe").get<std::string_view>()!=recipe) throw StaleRecipe{};
                    auto candidate=config.at("speed").get<double>();
                    if (!std::isfinite(candidate) || candidate<.5 || candidate>2.5) throw InvalidPayload{};
                    speed=candidate;
                    prepared=parse_text_mode(config,*job_engine);
#ifdef HOLOS_EXPERIMENTAL_EMOTION
                    if (config.contains("emotionPacingRecipe")) {
                        if (!keyed || !book || !prepared) throw InvalidPayload{};
                        if (!addons.paragraph_pacing) return wire.error(422,"emotion_unavailable");
                        if (config.at("emotionPacingRecipe")!=research::paragraph_pacing_recipe)
                            throw StaleRecipe{};
                        paragraph_pacing=addons.paragraph_pacing;
                    }
#endif
                }
                auto parse_id=[](const Json& row) {
                    if (!row.at("id").is_number_unsigned() || row.at("id").get<uint64_t>()>INT32_MAX)
                        throw InvalidPayload{};
                    return row.at("id").get<int>();
                };
                auto add_chapter=[&](int id,const Json& list) {
                    if (!list.is_array() || list.empty() || list.size()>1024) throw InvalidPayload{};
                    Chapter chapter{id,{}};
                    for (const auto& row:list) {
                        if (!row.is_object()) throw InvalidPayload{};
                        const bool row_has_nc = row.contains("narrationControl");
                        if (row_has_nc && (!narration_controls || !row.contains("text")))
                            throw InvalidNarrationControl{};
                        if (row.size() != 2 + static_cast<size_t>(row_has_nc)) throw InvalidPayload{};
                        auto block_id=parse_id(row);
                        if (!chapter.blocks.empty() && block_id<=chapter.blocks.back().id) throw InvalidPayload{};
                        Block block{block_id,{}};
                        std::size_t segment_base = 0;
                        auto add_segment=[&](const Json& text,const std::shared_ptr<Engine>& selected,
                                             NarrationControl control={}) {
                            if (adaptive) {
                                if (!selected_job_voice) selected_job_voice=selected;
                                if (selected->rate()!=selected_job_voice->rate() ||
                                    (job_catalog!=&catalogs.mixed_offline && job_catalog!=&catalogs.mixed_flash_offline &&
                                     selected->model_id()!=selected_job_voice->model_id()))
                                    throw UnsupportedAdaptiveVoice{};
                            }
                            auto input = checked_text(text.get_ref<const std::string&>(), *selected, prepared);
                            block.segments.push_back({std::move(input.text), selected, control,
                                                      segment_base + input.leading_utf16});
                            segment_base += input.original_utf16 + 1; // Reader joins submitted segments with one space.
                        };
                        if (row.contains("text")) {
                            if (adaptive) throw InvalidPayload{};
                            NarrationControl control{};
                            if (row_has_nc) control = parse_narration_control(row.at("narrationControl"), *job_engine, false);
                            add_segment(row.at("text"),job_engine,control);
                        } else {
                            const auto& segments=row.at("segments");
                            if (!segments.is_array() || segments.empty() || segments.size()>16) throw InvalidPayload{};
                            for (const auto& segment:segments) {
                                if (adaptive) {
                                    if (!segment.is_object()) throw InvalidPayload{};
                                    const bool seg_has_nc = segment.contains("narrationControl");
                                    if (seg_has_nc && !narration_controls) throw InvalidNarrationControl{};
                                    if (segment.size() != 3 + static_cast<size_t>(seg_has_nc)) throw InvalidPayload{};
                                    const auto selected=private_job_catalog
                                        ? select_voice(segment,*job_catalog,{},*private_job_catalog)
                                        : select_voice(segment,*job_catalog);
                                    NarrationControl control{};
                                    if (seg_has_nc) control = parse_narration_control(segment.at("narrationControl"), *selected, false);
                                    add_segment(segment.at("text"),selected,control);
                                } else if (segment.is_object()) {
                                    if (!narration_controls || segment.size() != 2 ||
                                        !segment.contains("text") || !segment.contains("narrationControl"))
                                        throw InvalidNarrationControl{};
                                    const auto control = parse_narration_control(segment.at("narrationControl"), *job_engine, false);
                                    add_segment(segment.at("text"),job_engine,control);
                                } else {
                                    add_segment(segment,job_engine);
                                }
                            }
                        }
                        chapter.blocks.push_back(std::move(block));
                    }
                    chapters.push_back(std::move(chapter));
                };
                if (book) {
                    const auto& list=j.at("chapters");
                    if (!list.is_array() || list.empty() || list.size()>256) throw InvalidPayload{};
                    for (const auto& chapter:list) {
                        if (!chapter.is_object() || chapter.size()!=2) throw InvalidPayload{};
                        auto id=parse_id(chapter);
                        if (!chapters.empty() && id<=chapters.back().id) throw InvalidPayload{};
                        add_chapter(id,chapter.at("blocks"));
                    }
                } else {
                    if (raw->size()>max_body || j.at("blocks").size()>64) throw InvalidPayload{};
                    add_chapter(0,j.at("blocks"));
                }
                if (adaptive) voice_plan=plan_digest(chapters);
                if (narration_controls) {
                    narration_controls_plan = narration_controls_plan_digest(chapters);
                    narration_controls_rec = std::string(narration_controls_recipe) + "-" + narration_controls_plan.substr(0, 16);
                }
                const int effective_rate = (selected_job_voice ? selected_job_voice : job_engine)->rate();
                if (ogg_opus && effective_rate != 24000 && effective_rate != 48000) throw UnsupportedAudioFormat{};
#ifdef HOLOS_EXPERIMENTAL_EMOTION
                }
#endif
            } catch (const UnsupportedTextMode&) { return wire.error(422,"unsupported_text_mode"); }
              catch (const UnsupportedAdaptiveVoice&) { return wire.error(422,"adaptive_voice_unavailable"); }
              catch (const PrivateVoiceUnavailable&) { return wire.error(422,"private_voice_unavailable"); }
              catch (const UnsupportedAudioAddon&) { return wire.error(422,"audio_addon_unavailable"); }
        catch (const UnsupportedAudioFormat&) { return wire.error(422,"unsupported_audio_format"); }
              catch (const StaleRecipe&) { return wire.error(412,"recipe_changed"); }
              catch (const InvalidPreparedText&) { return wire.error(422,"invalid_prepared_text"); }
              catch (const UnsupportedNarrationControlsVersion&) { return wire.error(400,"unsupported_narration_controls_version"); }
              catch (const UnsupportedNarrationControl&) { return wire.error(400,"unsupported_narration_control"); }
              catch (const InvalidNarrationControl&) { return wire.error(400,"invalid_narration_control"); }
#ifdef HOLOS_EXPERIMENTAL_EMOTION
              catch (const research::BlockError& e) {
                auto code=std::string_view(e.what());
                if(code=="emotion_recipe_changed") return wire.error(412,"recipe_changed");
                return wire.error(422,code);
              }
#endif
              catch (...) { return wire.error(400,"invalid_chapter"); }
            std::string id;
            Jobs::Handle job;
            try {
                std::lock_guard lock(jobs->mutex);
                job=key.empty() ? nullptr : jobs->lookup(caller.id, key);
                if (job) id=key;
                else {
                    id=jobs->create(std::move(chapters),book,speed,prepared,key,fingerprint,std::move(recipe),
                                    std::move(voice_plan),(selected_job_voice ? selected_job_voice : job_engine)->rate(),flashsr,ogg_opus
#ifdef HOLOS_EXPERIMENTAL_EMOTION
                                    ,std::move(pacing),std::move(paragraph_pacing)
#endif
                                    ,std::move(narration_controls_rec),std::move(narration_controls_plan)
                                    ,active_gen
                                    ,caller.id
                                    ,caller.quota.max_active_jobs
                                    );
                    if (!id.empty()) job=jobs->lookup(caller.id, id);
                }
            } catch (const JobSpoolError&) {
                if (timings) {
                    timings->record_spool_unavailable();
                    timings->record(TimingEvent{
                        .operation = TimingOperation::save,
                        .queued = true,
                        .outcome = TimingOutcome::failed,
                        .synthesis_status = TimingSynthesisStatus::not_started,
                        .delivery_status = TimingDeliveryStatus::failed,
                        .queue_wait_ms = 0.0,
                        .server_first_pcm_ms = std::nullopt,
                        .synthesis_ms = 0.0,
                        .total_ms = 0.0,
                        .pcm_frames = 0,
                        .sample_rate = (selected_job_voice ? selected_job_voice : job_engine)->rate(),
                        .addons = TimingAddonStages{
                            .prepared_text = prepared,
                            .adaptive_voice = adaptive,
                            .flashsr = flashsr,
                            .ogg_opus = ogg_opus,
#ifdef HOLOS_EXPERIMENTAL_EMOTION
                            .emotion_pacing = static_cast<bool>(pacing || paragraph_pacing),
#endif
                        },
                        .storage_failure = SaveStorageStage::spool,
                    });
                }
                return wire.error(503, "job_spool_unavailable");
            }
            if (!job) {
                if (timings) {
                    timings->record(TimingEvent{
                        .operation = TimingOperation::save,
                        .queued = true,
                        .outcome = TimingOutcome::rejected_queue_full,
                        .synthesis_status = TimingSynthesisStatus::not_started,
                        .delivery_status = TimingDeliveryStatus::not_started,
                        .queue_wait_ms = 0.0,
                        .server_first_pcm_ms = std::nullopt,
                        .synthesis_ms = 0.0,
                        .total_ms = 0.0,
                        .pcm_frames = 0,
                        .sample_rate = (selected_job_voice ? selected_job_voice : job_engine)->rate(),
                        .addons = TimingAddonStages{
                            .prepared_text = prepared,
                            .adaptive_voice = adaptive,
                            .flashsr = flashsr,
                            .ogg_opus = ogg_opus,
#ifdef HOLOS_EXPERIMENTAL_EMOTION
                            .emotion_pacing = static_cast<bool>(pacing || paragraph_pacing),
#endif
                        },
                    });
                }
                return wire.error(503,"queue_full","Retry-After: 1\r\n");
            }
            if (job->fingerprint!=fingerprint) return wire.error(409,"job_id_conflict");
            return wire.json(202,submit_receipt(id,*job).dump());
        }
        if (!req.path.starts_with("/v1/jobs/")) return wire.error(404,"not_found");
        auto tail = req.path.substr(base.size()+1);
        auto split = tail.find('/');
        std::string id(tail.substr(0,split));
        std::unique_lock lock(jobs->mutex);
        auto job = jobs->lookup(caller.id, id);
        if (!job) { lock.unlock(); return wire.error(404,"not_found"); }
        if (split == tail.npos && req.method == "DELETE") {
            jobs->erase(caller.id, id, job);
            lock.unlock();
            return wire.json(202,"{}");
        }
        if (split == tail.npos && req.method == "GET") {
            Json result{{"state",job->state},{"completedBlocks",job->done},{"totalBlocks",job->total},
                        {"requestSha256",job->fingerprint},{"recipe",job->recipe},{"speed",job->speed}};
            if (job->prepared) result["textMode"]=prepared_text_mode;
            if (!job->voice_plan.empty()) {
                result["adaptiveVoiceVersion"]=1;
                result["voicePlanSha256"]=job->voice_plan;
            }
            add_job_options(result,*job);
#ifdef HOLOS_EXPERIMENTAL_EMOTION
            if(job->pacing) {
                result.erase("speed");
                if(job->state=="ready") result.update(job->pacing->terminal);
            }
#endif
            if (!job->failure.empty()) result["failureCode"]=job->failure;
            if (job->book) {
                result["chapters"]=Json::array();
                for (size_t i=0;i<job->chapters.size();++i)
                    result["chapters"].push_back({{"id",job->chapters[i].id},{"ready",i<job->completed_chapters
#ifdef HOLOS_EXPERIMENTAL_EMOTION
                        && (!job->pacing || job->state=="ready")
#endif
                    }});
            }
            lock.unlock();
            auto encoded=result.dump();
#ifdef HOLOS_EXPERIMENTAL_EMOTION
            if(job->pacing && encoded.size()>research::emotion_ready_max)
                return wire.error(500,"emotion_receipt_byte_cap");
#endif
            return wire.json(200,encoded);
        }
        if (split == tail.npos || req.method != "GET") { lock.unlock(); return wire.error(404,"not_found"); }
        auto name = tail.substr(split+1);
        size_t index=0;
        if (job->book) {
            if (!name.starts_with("chapters/")) { lock.unlock(); return wire.error(404,"not_found"); }
            name.remove_prefix(9);
            auto slash=name.find('/');
            unsigned chapter_id=0;
            if (slash==name.npos || !decimal(name.substr(0,slash),chapter_id,10) || chapter_id>INT32_MAX) {
                lock.unlock(); return wire.error(404,"not_found");
            }
            auto found=std::lower_bound(job->chapters.begin(),job->chapters.end(),static_cast<int>(chapter_id),
                [](const Chapter& chapter,int id){return chapter.id<id;});
            if (found==job->chapters.end() || found->id!=static_cast<int>(chapter_id)) {
                lock.unlock(); return wire.error(404,"not_found");
            }
            index=static_cast<size_t>(found-job->chapters.begin());
            name.remove_prefix(slash+1);
        }
        const auto& names = artifact_names_for(job->ogg_opus);
        auto artifact=std::find(names.begin(),names.end(),name);
        const bool is_timing_sidecar = (artifact == names.end() && name == timing_sidecar_name);
        if (artifact==names.end() && !is_timing_sidecar) { lock.unlock(); return wire.error(404,"not_found"); }
#ifdef HOLOS_EXPERIMENTAL_EMOTION
        if(job->pacing && job->state!="ready") {lock.unlock();return wire.error(409,"chapter_unavailable");}
#endif
        if (index>=job->completed_chapters) { lock.unlock(); return wire.error(409,"chapter_unavailable"); }
        if (is_timing_sidecar && !job->chapters[index].timing_artifact.has_value()) {
            lock.unlock();
            return wire.error(404,"not_found");
        }
        if (downloads.fetch_add(1) >= 2) {
            downloads.fetch_sub(1);
            lock.unlock();
            if (timings) timings->record_download_rejected();
            return wire.error(503, "downloads_busy", "Retry-After: 1\r\n");
        }
        struct ReleaseDownload {
            std::atomic_size_t& counter;
            ~ReleaseDownload() { counter.fetch_sub(1); }
        } release{downloads};
        auto lease = jobs->admit_download(job);
        auto dir = lease.job()->dir / std::to_string(lease.job()->chapters[index].id);
        auto receipt = is_timing_sidecar
            ? *lease.job()->chapters[index].timing_artifact
            : lease.job()->chapters[index].artifacts[artifact - names.begin()];
        lock.unlock();
        auto path = dir / name;
        std::ifstream file(path,std::ios::binary);
        if (!file) return wire.error(500,"artifact_unavailable");
        auto type = name=="chapter.wav" ? "audio/wav"
            : (name=="chapter.ogg" ? "audio/ogg"
            : (is_timing_sidecar ? "application/json" : "text/plain"));
        if (!wire.write(std::string("HTTP/1.1 200 OK\r\nConnection: close\r\nCache-Control: no-store\r\nContent-Type: ")+type+
            "\r\nContent-Length: "+std::to_string(receipt.bytes)+"\r\nX-Holos-Content-SHA256: "+receipt.sha256+"\r\n\r\n",
            false)) return;
        std::array<char,32768> data;
        while (file.read(data.data(),data.size()) || file.gcount()) {
            if (stopped.load(std::memory_order_acquire)) return;
            if (!wire.write({data.data(),static_cast<size_t>(file.gcount())}, false)) return;
        }
    }
    std::atomic_bool stopped = false;
    std::atomic_size_t connections = 0;
    std::atomic_flag running = ATOMIC_FLAG_INIT;

#ifdef HOLOS_EXPERIMENTAL_EMOTION
    void estimate_paragraph(const Request& request,const Connection& wire) {
        auto raw=read_body(request,wire,256*1024);
        if (!raw) return;
        double speed=1.;
        std::vector<std::string> segments;
        try {
            const auto body=research::strict_parse(*raw);
            research::shape(body,{"recipe","textMode","speed","segments"});
            if (body.at("recipe")!=research::paragraph_pacing_recipe) throw StaleRecipe{};
            if (body.at("textMode")!=prepared_text_mode || !body.at("speed").is_number()) throw InvalidPayload{};
            speed=body.at("speed").get<double>();
            const auto& list=body.at("segments");
            if (!std::isfinite(speed) || speed<.5 || speed>2.5 || !list.is_array() || list.empty() || list.size()>16)
                throw InvalidPayload{};
            const auto active_live = profiles->active()->live;
            for (const auto& segment:list)
                segments.push_back(checked_text(segment.get_ref<const std::string&>(),*active_live,true).text);
        } catch (const StaleRecipe&) {
            return wire.error(412,"recipe_changed");
        } catch (...) {
            return wire.error(422,"invalid_prepared_pacing_input");
        }
        try {
            std::vector<std::string_view> prepared(segments.begin(),segments.end());
            const auto tempo=addons.paragraph_pacing->estimate(prepared,speed,research::Access::live,
                [&]{return stopped.load(std::memory_order_acquire) || wire.cancelled();});
            wire.json(200,nlohmann::json{{"recipe",research::paragraph_pacing_recipe},
                {"speedMilli",tempo.speed_milli},{"pauseMs",tempo.pause_ms}}.dump());
        } catch (const research::BlockError& error) {
            const std::string_view reason=error.what();
            if (wire.cancelled()) return;
            if (reason=="emotion_busy" || reason=="emotion_deadline")
                return wire.error(503,"emotion_busy","Retry-After: 1\r\n");
            wire.error(500,"emotion_pacing_failed");
        } catch (...) {
            if (!wire.cancelled()) wire.error(500,"emotion_pacing_failed");
        }
    }

    void emotion_live(const Request& request,const Connection& wire) {
        using namespace research;
        if(!addons.emotion->available()) return wire.error(503,"emotion_resource_unavailable","Retry-After: 1\r\n");
        auto body=read_body(request,wire,emotion_http_max);
        if(!body)return;
        std::optional<research::Block> parsed;
        try {parsed=parse_live(*body,addons.emotion->live);}
        catch(const BlockError& e) {
            auto code=std::string_view(e.what());
            if(code=="emotion_recipe_changed")return wire.error(412,"recipe_changed");
            return wire.error(422,code);
        }
        catch(...) {return wire.error(400,"emotion_invalid_payload");}
        if(running.test_and_set(std::memory_order_acquire))
            return wire.error(503,"synthesis_busy","Retry-After: 1\r\n");
        struct Release {std::atomic_flag& f;~Release(){f.clear(std::memory_order_release);}} release{running};
        const auto cancelled=[&]{return stopped.load(std::memory_order_acquire)||wire.cancelled();};
        std::optional<Decision> decision;
        try {decision=addons.emotion->live.plan(*parsed,Access::live,Clock::now()+std::chrono::seconds(2),cancelled);}
        catch(const BlockError& e) {
            if(cancelled())return;
            const auto error=std::string_view(e.what());
            if(error=="emotion_busy"||error=="emotion_deadline")
                return wire.error(503,error,"Retry-After: 1\r\n");
            return wire.error(500,"emotion_pacing_failed");
        }
        catch(...) {if(!cancelled())wire.error(500,"emotion_pacing_failed");return;}
        if(!addons.emotion->available()) return wire.error(503,"emotion_resource_unavailable","Retry-After: 1\r\n");
        bool started=false;
        try {
            const auto request_digest=research::sha256(*body);
            addons.emotion->live.render(*parsed,*decision,cancelled,[&](auto samples) {
                if(cancelled()||samples.empty()||samples.size()>max_samples)return false;
                if(!started) {
                    std::string header(pcm_header);
                    header.insert(header.size()-2,wire_receipt_headers(*parsed,*decision,request_digest));
                    started=true;
                    if(!wire.write(header))return false;
                }
                std::array<char,32> length{};
                auto end=std::to_chars(length.data(),length.data()+length.size(),samples.size_bytes(),16);
                std::string packed(length.data(),end.ptr);
                packed+="\r\n";
                packed.reserve(packed.size()+samples.size_bytes()+2);
                for(auto sample:samples) {
                    auto value=static_cast<std::uint16_t>(sample);
                    packed.push_back(static_cast<char>(value&255));
                    packed.push_back(static_cast<char>(value>>8));
                }
                packed+="\r\n";
                return wire.write(packed);
            });
        } catch(...) {
            if(!started&&!cancelled())wire.error(500,"emotion_pacing_failed");
            return;
        }
        if(!cancelled()) {
            if(started)wire.write("0\r\n\r\n");
            else wire.error(422,"no_speech");
        }
    }
#endif
#ifdef HOLOS_CONTEXTUAL_STRESS
    void contextual(const Request& request, const Connection& wire) {
        const auto body = read_body(request, wire, contextual_max_request);
        if (!body) return;
        const auto cancelled = [&] { return stopped.load(std::memory_order_acquire) || wire.cancelled(); };
        try {
            const auto resolution = addons.contextual_stress->resolve(*body, cancelled);
            if (!cancelled()) wire.json(200, resolution,
                "X-Holos-Stress-Recipe: " + std::string(addons.contextual_stress->recipe()) + "\r\n");
        } catch (const ContextualPayload&) {
            if (!cancelled()) wire.error(422, "contextual_invalid_projection");
        } catch (const ContextualBusy&) {
            if (!cancelled()) wire.error(503, "contextual_busy", "Retry-After: 1\r\n");
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[holos-server] contextual_stress error: %s\n", e.what());
            if (!cancelled()) wire.error(500, "contextual_inference_failed");
        } catch (...) {
            std::fprintf(stderr, "[holos-server] contextual_stress error: unknown exception\n");
            if (!cancelled()) wire.error(500, "contextual_inference_failed");
        }
    }
#endif
    void openai_speech(const Request& request, const Connection& wire) {
        using Json = nlohmann::json;
        const auto body = read_body(request, wire);
        if (!body) return;
        const auto active_gen = profiles->active();
        const auto& active_live = active_gen->live;
        const auto& adaptive_live = active_gen->catalogs->adaptive_live;

        std::string input_text;
        std::string format = "wav";
        float speed = 1.0f;
        std::shared_ptr<Engine> selected;
        try {
            const auto obj = Json::parse(*body);
            if (!obj.is_object()) return wire.error(400, "invalid_openai_speech_request");
            for (const auto& [k, _] : obj.items()) {
                if (k != "model" && k != "input" && k != "voice" && k != "response_format" && k != "speed")
                    return wire.error(400, "invalid_openai_speech_request");
            }
            if (!obj.contains("model") || !obj.at("model").is_string())
                return wire.error(400, "unsupported_model");
            const std::string model = obj.at("model").get<std::string>();
            const bool model_ok = (model == "holos-tts" || model == "tts-1" || model == "tts-1-hd" ||
                                   (!active_live->model_id().empty() && model == active_live->model_id()) ||
                                   model == active_live->recipe());
            if (!model_ok) return wire.error(400, "unsupported_model");

            if (!obj.contains("voice") || !obj.at("voice").is_string())
                return wire.error(400, "unknown_voice");
            auto target = obj.at("voice").get<std::string_view>();
            for (const auto& [alias, canonical] : openai_voice_aliases(active_live->voice())) {
                if (target == alias) {
                    target = canonical;
                    break;
                }
            }
            if (target == active_live->voice()) {
                selected = active_live;
            } else {
                for (const auto& alt : adaptive_live) {
                    if (alt->voice() == target) {
                        selected = alt;
                        break;
                    }
                }
            }
            if (!selected) return wire.error(400, "unknown_voice");

            if (obj.contains("response_format")) {
                if (!obj.at("response_format").is_string())
                    return wire.error(400, "unsupported_response_format");
                format = obj.at("response_format").get<std::string>();
            }
            const bool is_wav = (format == "wav");
            const bool is_pcm = (format == "pcm");
            bool is_opus = false;
#ifdef HOLOS_OGG_OPUS
            if (format == "opus") {
                if (selected->rate() != 24000 && selected->rate() != 48000)
                    return wire.error(400, "unsupported_response_format");
                is_opus = true;
            }
#endif
            if (!is_wav && !is_pcm && !is_opus)
                return wire.error(400, "unsupported_response_format");

            if (obj.contains("speed")) {
                if (!obj.at("speed").is_number())
                    return wire.error(400, "invalid_openai_speech_request");
                const double s = obj.at("speed").get<double>();
                if (!std::isfinite(s) || s < 0.5 || s > 2.5)
                    return wire.error(400, "invalid_openai_speech_request");
                speed = static_cast<float>(s);
            }

            if (!obj.contains("input") || !obj.at("input").is_string())
                return wire.error(400, "invalid_openai_speech_input");
            try {
                input_text = checked_text(obj.at("input").get_ref<const std::string&>(), *selected, false).text;
            } catch (...) {
                return wire.error(400, "invalid_openai_speech_input");
            }
        } catch (...) {
            return wire.error(400, "invalid_openai_speech_request");
        }

        const bool is_wav = (format == "wav");
        const bool is_opus = (format == "opus");
        const auto accepted_at = timings ? clock_type::now() : clock_type::time_point{};
        if (running.test_and_set(std::memory_order_acquire)) {
            if (timings) {
                timings->record(TimingEvent{
                    .operation = TimingOperation::play,
                    .queued = false,
                    .outcome = TimingOutcome::rejected_busy,
                    .synthesis_status = TimingSynthesisStatus::not_started,
                    .delivery_status = TimingDeliveryStatus::not_started,
                    .queue_wait_ms = 0.0,
                    .server_first_pcm_ms = std::nullopt,
                    .synthesis_ms = 0.0,
                    .total_ms = duration_ms(clock_type::now() - accepted_at),
                    .pcm_frames = 0,
                    .sample_rate = selected->rate(),
                    .addons = TimingAddonStages{
                        .prepared_text = false,
                        .adaptive_voice = (selected != active_live),
                        .flashsr = false,
                        .ogg_opus = is_opus,
                    },
                });
            }
            return wire.error(503, "synthesis_busy", "Retry-After: 1\r\n");
        }
        struct ReleaseSlot {
            std::atomic_flag& flag;
            ~ReleaseSlot() { flag.clear(std::memory_order_release); }
        } release{running};

        const auto synth_started_at = timings ? clock_type::now() : clock_type::time_point{};
        std::optional<clock_type::time_point> first_pcm_at;
        std::uint64_t pcm_frames = 0;
        bool started = false, failed = false, write_failed = false;

        const auto write_chunk = [&](const char* data, std::size_t len) -> bool {
            if (len == 0) return true;
            std::array<char, 32> length{};
            const auto encoded = std::to_chars(length.data(), length.data() + length.size(), len, 16);
            std::vector<char> chunk;
            chunk.reserve((encoded.ptr - length.data()) + 4 + len);
            chunk.insert(chunk.end(), length.data(), encoded.ptr);
            chunk.insert(chunk.end(), {'\r', '\n'});
            chunk.insert(chunk.end(), data, data + len);
            chunk.insert(chunk.end(), {'\r', '\n'});
            return wire.write({chunk.data(), chunk.size()});
        };

        // Bounded buffer for canonical RIFF/WAVE responses (64 MiB cap).
        constexpr std::size_t max_wav_pcm_bytes = 64u * 1024u * 1024u;
        std::vector<char> wav_pcm;
#ifdef HOLOS_OGG_OPUS
        std::unique_ptr<OggOpusStreamEncoder> opus_encoder;
        if (is_opus) {
            opus_encoder = std::make_unique<OggOpusStreamEncoder>(
                selected->rate(),
                [&](std::span<const std::uint8_t> page) {
                    if (failed) return false;
                    if (!write_chunk(reinterpret_cast<const char*>(page.data()), page.size())) {
                        write_failed = true;
                        failed = true;
                        return false;
                    }
                    return true;
                });
        }
#endif
        PcmSink sink([&] { return stopped.load(std::memory_order_acquire) || wire.cancelled(); },
            [&](std::span<const std::int16_t> samples) {
                if (failed || samples.empty() || samples.size() > max_samples) {
                    failed = true;
                    return false;
                }
                if (timings) {
                    if (!first_pcm_at) first_pcm_at = clock_type::now();
                    pcm_frames += samples.size();
                }
                if (is_wav) {
                    if (wav_pcm.size() + samples.size_bytes() > max_wav_pcm_bytes) {
                        failed = true;
                        return false;
                    }
                    const std::size_t old_sz = wav_pcm.size();
                    wav_pcm.resize(old_sz + samples.size_bytes());
                    char* dst = wav_pcm.data() + old_sz;
                    for (const auto sample : samples) {
                        const auto word = static_cast<std::uint16_t>(sample);
                        *dst++ = static_cast<char>(word & 255);
                        *dst++ = static_cast<char>(word >> 8);
                    }
                    return true;
                }
                if (!started) {
                    started = true;
                    std::string header(pcm_header);
                    if (is_opus) {
                        header.replace(header.find("audio/pcm"), 9, "audio/ogg; codecs=opus");
                        header.replace(header.find("pcm_s16le"), 9, "ogg_opus");
                    }
                    header.replace(header.find("24000"), 5, std::to_string(selected->rate()));
                    header.insert(header.size() - 2, "X-Holos-Recipe: " + std::string(selected->recipe()) + "\r\n");
                    header.insert(header.size() - 2, "X-Holos-Voice: " + std::string(selected->voice()) + "\r\n");
                    if (!wire.write(header)) { write_failed = true; failed = true; return false; }
                }
#ifdef HOLOS_OGG_OPUS
                if (opus_encoder) {
                    if (!opus_encoder->push_pcm(samples)) failed = true;
                    return !failed;
                }
#endif
                std::vector<char> pcm_bytes;
                pcm_bytes.reserve(samples.size_bytes());
                for (const auto sample : samples) {
                    const auto word = static_cast<std::uint16_t>(sample);
                    pcm_bytes.push_back(static_cast<char>(word & 255));
                    pcm_bytes.push_back(static_cast<char>(word >> 8));
                }
                if (!write_chunk(pcm_bytes.data(), pcm_bytes.size())) {
                    write_failed = true;
                    failed = true;
                }
                return !failed;
            });

        EngineResult result = EngineResult::failed;
        try {
            if (!sink.cancelled()) {
                result = selected->synthesize(input_text, speed, sink);
            }
        } catch (...) {
            // Never log raw input text or adapter exceptions.
        }
        const auto synth_ended_at = timings ? clock_type::now() : clock_type::time_point{};
        const auto record_openai = [&](TimingOutcome outcome,
                                       TimingSynthesisStatus synth_status,
                                       TimingDeliveryStatus delivery_status) {
            if (!timings) return;
            const auto ended = clock_type::now();
            std::optional<double> first_pcm_ms;
            if (first_pcm_at) first_pcm_ms = duration_ms(*first_pcm_at - accepted_at);
            timings->record(TimingEvent{
                .operation = TimingOperation::play,
                .queued = false,
                .outcome = outcome,
                .synthesis_status = synth_status,
                .delivery_status = delivery_status,
                .queue_wait_ms = 0.0,
                .server_first_pcm_ms = first_pcm_ms,
                .synthesis_ms = duration_ms(synth_ended_at - synth_started_at),
                .total_ms = duration_ms(ended - accepted_at),
                .pcm_frames = pcm_frames,
                .sample_rate = selected->rate(),
                .addons = TimingAddonStages{
                    .prepared_text = false,
                    .adaptive_voice = (selected != active_live),
                    .flashsr = false,
                    .ogg_opus = is_opus,
                },
            });
        };

        if (sink.cancelled() || result == EngineResult::cancelled) {
            record_openai(TimingOutcome::cancelled, TimingSynthesisStatus::cancelled,
                          started ? TimingDeliveryStatus::failed : TimingDeliveryStatus::not_started);
            return;
        }
        if (result != EngineResult::completed || failed) {
            if (!started) wire.error(500, "synthesis_failed");
            record_openai(TimingOutcome::failed, TimingSynthesisStatus::failed,
                          write_failed ? TimingDeliveryStatus::failed : TimingDeliveryStatus::not_started);
            return;
        }
        if (is_wav) {
            if (wav_pcm.empty()) {
                wire.error(422, "no_speech");
                record_openai(TimingOutcome::failed, TimingSynthesisStatus::succeeded, TimingDeliveryStatus::not_started);
                return;
            }
            const auto data_bytes = static_cast<std::uint32_t>(wav_pcm.size());
            const auto sr = static_cast<std::uint32_t>(selected->rate());
            const auto byte_rate = sr * 2u;
            std::array<char, 44> hdr{};
            auto put_u32 = [&](std::size_t off, std::uint32_t v) {
                hdr[off + 0] = static_cast<char>(v & 0xffu);
                hdr[off + 1] = static_cast<char>((v >> 8) & 0xffu);
                hdr[off + 2] = static_cast<char>((v >> 16) & 0xffu);
                hdr[off + 3] = static_cast<char>((v >> 24) & 0xffu);
            };
            auto put_u16 = [&](std::size_t off, std::uint16_t v) {
                hdr[off + 0] = static_cast<char>(v & 0xffu);
                hdr[off + 1] = static_cast<char>((v >> 8) & 0xffu);
            };
            std::memcpy(hdr.data() + 0, "RIFF", 4);
            put_u32(4, 36u + data_bytes);
            std::memcpy(hdr.data() + 8, "WAVEfmt ", 8);
            put_u32(16, 16u);
            put_u16(20, 1u);   // PCM
            put_u16(22, 1u);   // mono
            put_u32(24, sr);
            put_u32(28, byte_rate);
            put_u16(32, 2u);   // block align
            put_u16(34, 16u);  // bits per sample
            std::memcpy(hdr.data() + 36, "data", 4);
            put_u32(40, data_bytes);
            std::string resp = "HTTP/1.1 200 OK\r\nConnection: close\r\nCache-Control: no-store\r\n"
                               "Content-Type: audio/wav\r\nX-Holos-Audio-Format: wav\r\n"
                               "X-Holos-Sample-Rate: " + std::to_string(sr) + "\r\n"
                               "X-Holos-Channels: 1\r\n"
                               "X-Holos-Recipe: " + std::string(selected->recipe()) + "\r\n"
                               "X-Holos-Voice: " + std::string(selected->voice()) + "\r\n"
                               "Content-Length: " + std::to_string(hdr.size() + wav_pcm.size()) + "\r\n\r\n";
            bool ok = wire.write(resp, false) &&
                      wire.write({hdr.data(), hdr.size()}, false) &&
                      wire.write({wav_pcm.data(), wav_pcm.size()}, false);
            record_openai(ok ? TimingOutcome::completed : TimingOutcome::failed,
                          TimingSynthesisStatus::succeeded,
                          ok ? TimingDeliveryStatus::succeeded : TimingDeliveryStatus::failed);
            return;
        }
#ifdef HOLOS_OGG_OPUS
        if (opus_encoder && started) {
            if (!opus_encoder->finish()) {
                record_openai(TimingOutcome::failed, TimingSynthesisStatus::succeeded, TimingDeliveryStatus::failed);
                return;
            }
        }
#endif
        if (!started) {
            wire.error(422, "no_speech");
            record_openai(TimingOutcome::failed, TimingSynthesisStatus::succeeded, TimingDeliveryStatus::not_started);
            return;
        }
        const bool ok = wire.write("0\r\n\r\n");
        record_openai(ok ? TimingOutcome::completed : TimingOutcome::failed,
                      TimingSynthesisStatus::succeeded,
                      ok ? TimingDeliveryStatus::succeeded : TimingDeliveryStatus::failed);
    }

    void connection(int fd) {
        const auto io_limit = addons.io_timeout_ms > 0
            ? std::chrono::milliseconds(addons.io_timeout_ms)
            : std::chrono::duration_cast<std::chrono::milliseconds>(io_timeout);
        const auto conn_limit = addons.connection_timeout_ms > 0
            ? std::chrono::milliseconds(addons.connection_timeout_ms)
            : std::chrono::duration_cast<std::chrono::milliseconds>(connection_timeout);
        Connection wire(fd, io_limit, conn_limit);
        Request request;
        if (!headers_valid(request, wire)) return;
        if (request.version != 1) return wire.error(505, "http_1_1_required");
        if (request.header("expect").first) return wire.error(417, "expectation_not_supported");
        if (request.header("origin").first) return wire.error(403, "browser_origin_not_supported");
        const auto [host_count, host] = request.header("host");
        if (host_count != 1 || host.empty()) return wire.error(400, "invalid_host");
        if (!owners && !local_host(host)) return wire.error(403, "loopback_host_required");
        if (request.path == "/healthz" && request.method == "GET") {
            // Backend is a fixed implementation label, not request metadata.
            return wire.json(200, nlohmann::json{{"status","ready"},{"backend",profiles->active()->live->backend()}}.dump());
        }
        const std::string_view opds_bp = addons.opds_catalog
            ? std::string_view(addons.opds_catalog->base_path())
            : std::string_view{};
        if (strip_opds_base_path(request.path, opds_bp).has_value()) {
            if (owners && !authenticate_opds(request, *owners)) {
                if (!addons.opds_catalog)
                    return wire.error(401, "unauthorized", "WWW-Authenticate: Bearer\r\n");
                constexpr std::string_view auth_doc =
                    R"({"error":"unauthorized","id":"urn:holos:opds:auth","title":"Holos Library","authentication":[{"type":"http://opds-spec.org/auth/basic"}]})";
                std::string resp = "HTTP/1.1 401 Unauthorized\r\nConnection: close\r\nCache-Control: no-store\r\n"
                                   "Content-Type: application/opds-authentication+json\r\n"
                                   "WWW-Authenticate: Bearer, Basic realm=\"Holos OPDS\"\r\n"
                                   "Content-Length: " + std::to_string(auth_doc.size()) + "\r\n\r\n";
                if (wire.write(resp)) wire.write(auth_doc);
                return;
            }
            if (!addons.opds_catalog) return wire.error(404, "not_found");
            return opds_request(request, wire);
        }
        OwnerIdentity caller{std::string(default_single_owner_id), {}, OwnerRole::operator_role, {}};
        if (owners) {
            auto authed = authenticate_request(request, *owners, false);
            if (!authed) return wire.error(401, "unauthorized", "WWW-Authenticate: Bearer\r\n");
            caller = std::move(*authed);
        }
        if (request.path == "/v1/dictionary" || request.path.starts_with("/v1/dictionary/")) {
            return dictionary_request(request, wire, caller);
        }
        if (request.path == "/v1/search" || request.path.starts_with("/v1/search/")) {
            return search_request(request, wire, caller.id);
        }
        if (request.path == "/v1/annotations" || request.path.starts_with("/v1/annotations/") ||
            request.path.starts_with("/v1/annotations?")) {
            return annotation_request(request, wire, caller.id);
        }
        if (request.path == "/v1/emotion-pacing-prepared" && request.method == "POST") {
#ifdef HOLOS_EXPERIMENTAL_EMOTION
            if (addons.paragraph_pacing) return estimate_paragraph(request, wire);
#endif
            return wire.error(422, "emotion_unavailable");
        }
#ifdef HOLOS_EXPERIMENTAL_EMOTION
        if(addons.emotion && request.path=="/v1/synthesize-prepared-block" && request.method=="POST")
            return emotion_live(request,wire);
        if(addons.emotion && !addons.emotion->local() && request.path=="/v1/experiments/emotion" && request.method=="GET") {
            return wire.json(200,research::emotion_descriptor(addons.emotion->live.recipe(),false).dump());
        }
#endif
        if (request.path == "/v1/contextual-stress-prepared" && request.method == "POST") {
#ifdef HOLOS_CONTEXTUAL_STRESS
            if (addons.contextual_stress) return contextual(request, wire);
#endif
            return wire.error(422, "contextual_stress_unavailable");
        }
        if (request.path=="/v1/private-voices" || request.path.starts_with("/v1/private-voices/") ||
            request.path.starts_with("/v1/voice-enrollments/")) return private_voice_request(request,wire,caller);
        if (request.path == "/v1/sync" || request.path.starts_with("/v1/sync/") ||
            request.path.starts_with("/v1/sync?")) return sync_request(request, wire, caller);
        if (request.path == "/v1/jobs" || request.path.starts_with("/v1/jobs/")) return offline(request,wire,caller);
        if (request.path == "/v1/capabilities" && request.method == "GET") {
            using Json=nlohmann::json;
            auto describe=[](const Engine& selected, bool is_live = false) {
                Json descriptor{{"voice",selected.voice()},{"recipe",selected.recipe()},{"sampleRate",selected.rate()},
                            {"backend",selected.backend()},{"device",bounded_device_label(selected.device())},
                            {"channels",1},{"format","pcm_s16le"}};
                if (selected.supports_prepared_text()) descriptor["textModes"]={prepared_text_mode};
                const auto timing_gran = parse_timing_granularity(
                    is_live ? selected.live_timing_granularity() : selected.offline_timing_granularity())
                    .value_or(TimingGranularity::block);
                descriptor["timing"] = to_json(default_timing_capability(
                    is_live, timing_gran, is_live ? kLiveTimingWireFormat : std::string_view{}));
                descriptor["narrationControls"] = narration_controls_descriptor(selected, is_live);
#ifdef HOLOS_OGG_OPUS
                if (selected.rate() == 24000 || selected.rate() == 48000) {
                    descriptor["audioFormats"] = {"pcm_s16le", "ogg_opus"};
                    descriptor["opusProfile"] = {
                        {"codec", "opus"}, {"container", "ogg"}, {"channels", 1},
                        {"inputSampleRate", selected.rate()}, {"outputSampleRate", 48000},
                        {"bitrateBps", OggOpusStreamEncoder::kBitrateBps},
                        {"frameDurationMs", OggOpusStreamEncoder::kFrameDurationMs},
                        {"timeline", "presentation_frames_after_preskip_excluding_end_padding"}
                    };
                }
#endif
                return descriptor;
            };
            const auto active_gen = profiles->active();
            const auto& active_live = active_gen->live;
            const auto& catalogs = *active_gen->catalogs;
            const auto& adaptive_live = catalogs.adaptive_live;
            Json live_desc = describe(*active_live, true);
            live_desc["recipePrecondition"] = true;
            Json result{{"apiVersion",1},{"maxTextCodePoints",max_text},{"live",std::move(live_desc)}};
            result["offline"]=nullptr;
            if (active_gen->offline) {
                result["offline"]=describe(*active_gen->offline);
                result["offline"].update(Json{{"cacheVersion",2},{"pauseMs",260},{"maxRequestBytes",2*1024*1024},
                                             {"maxChapters",256},{"maxBlocksPerChapter",1024},{"maxSegmentsPerBlock",16}});
            }
            if (addons.opds_catalog) {
                const auto& bp = addons.opds_catalog->base_path();
                Json opds_cap = {
                    {"version", 1},
                    {"catalog", bp + "/v1/opds/catalog.xml"},
                    {"mediaType", "application/atom+xml;profile=opds-catalog;kind=acquisition"},
                    {"readOnly", true}
                };
                if (!bp.empty()) {
                    opds_cap["basePath"] = bp;
                }
                result["opds"] = std::move(opds_cap);
            }
            if (addons.dictionary_service) {
                Json sources = Json::array();
                for (const auto& s : addons.dictionary_service->sources()) {
                    sources.push_back(Json{
                        {"id", s.id},
                        {"name", s.name},
                        {"sourceLang", s.source_lang},
                        {"targetLang", s.target_lang},
                        {"modes", s.modes},
                        {"license", s.license},
                        {"attribution", s.attribution},
                        {"version", s.version},
                        {"entryCount", s.entry_count},
                        {"localOnly", s.local_only},
                    });
                }
                Json pairs = Json::array();
                for (const auto& lp : addons.dictionary_service->language_pairs()) {
                    pairs.push_back(Json{
                        {"source", lp.source},
                        {"target", lp.target},
                        {"modes", lp.modes},
                    });
                }
                result["dictionary"] = Json{
                    {"version", 1},
                    {"endpoint", "/v1/dictionary/lookup"},
                    {"modes", addons.dictionary_service->modes()},
                    {"ownerScope", caller.id},
                    {"sourceId", addons.dictionary_service->source_id()},
                    {"sourceVersion", addons.dictionary_service->source_version()},
                    {"sources", std::move(sources)},
                    {"languagePairs", std::move(pairs)},
                    {"externalTransfer", false},
                    {"maxTextCodePoints", max_dictionary_text_code_points},
                    {"maxContextCodePoints", max_dictionary_context_code_points},
                    {"maxResultEntries", max_dictionary_result_entries},
                    {"maxResponseBytes", max_dictionary_response_bytes},
                    {"privacyPolicy", dictionary_privacy_policy},
                };
            }
            if (addons.search_store) {
                result["search"] = {
                    {"version", 1},
                    {"ownerScope", caller.id},
                    {"annotationIndexing", addons.search_store->annotation_indexing_enabled()},
                    {"booksEndpoint", "/v1/search/books"},
                    {"queryEndpoint", "/v1/search/query"},
                    {"statsEndpoint", "/v1/search/stats"},
                    {"maxQueryCodePoints", max_search_query_code_points},
                    {"maxLimit", max_search_limit},
                };
                result["annotationExport"] = {
                    {"version", 1},
                    {"ownerScope", caller.id},
                    {"localExportOnly", true},
                    {"annotationsEndpoint", "/v1/annotations"},
                    {"exportEndpoint", "/v1/annotations/export"},
                    {"formats", {"markdown", "json", "text", "html"}},
                };
            }
            if (addons.sync_store) {
                Json sync_doc = {
                    {"version", 1},
                    {"endpoint", "/v1/sync"},
                    {"ownerScope", (owners && owners->multi_owner()) ? "multi-owner-v1" : std::string(default_sync_owner_id)},
                    {"fields", {"position", "bookmarks", "annotations"}},
                    {"excludes", {"epub_bytes", "audio", "reading_stats"}},
                    {"maxEventsPerBatch", sync_max_events_per_batch},
                    {"maxRequestBytes", sync_max_request_bytes}
                };
                if (owners && owners->multi_owner()) sync_doc["ownerId"] = caller.id;
                result["sync"] = std::move(sync_doc);
            }
            if (addons.openai_speech_adapter) {
                Json models = Json::array({"holos-tts", "tts-1", "tts-1-hd"});
                if (!active_live->model_id().empty()) {
                    const std::string mid(active_live->model_id());
                    if (std::find(models.begin(), models.end(), mid) == models.end())
                        models.push_back(mid);
                }
                auto supports_opus_rate = [](int rate) -> bool {
#ifdef HOLOS_OGG_OPUS
                    return rate == 24000 || rate == 48000;
#else
                    (void)rate;
                    return false;
#endif
                };
                auto formats_for_rate = [&](int rate) -> Json {
                    Json fmts = Json::array({"wav", "pcm"});
                    if (supports_opus_rate(rate)) fmts.push_back("opus");
                    return fmts;
                };
                Json voices = Json::array({std::string(active_live->voice())});
                Json voice_formats = Json::object({{std::string(active_live->voice()), formats_for_rate(active_live->rate())}});
                bool all_voices_support_opus = supports_opus_rate(active_live->rate());
                for (const auto& alt : adaptive_live) {
                    const std::string vid(alt->voice());
                    if (std::find(voices.begin(), voices.end(), vid) == voices.end())
                        voices.push_back(vid);
                    if (!voice_formats.contains(vid)) {
                        voice_formats[vid] = formats_for_rate(alt->rate());
                        if (!supports_opus_rate(alt->rate())) all_voices_support_opus = false;
                    }
                }
                Json aliases = Json::object();
                for (const auto& [alias, canonical] : openai_voice_aliases(active_live->voice())) {
                    if (voice_formats.contains(canonical)) aliases[std::string(alias)] = canonical;
                }
                Json formats = Json::array({"wav", "pcm"});
                if (all_voices_support_opus) formats.push_back("opus");
                result["openaiSpeechAdapter"] = {
                    {"version", 1},
                    {"endpoint", "/v1/audio/speech"},
                    {"models", std::move(models)},
                    {"voices", std::move(voices)},
                    {"voiceAliases", std::move(aliases)},
                    {"voiceFormats", std::move(voice_formats)},
                    {"responseFormats", std::move(formats)},
                    {"defaultFormat", "wav"},
                    {"speedRange", {0.5, 2.5}},
                    {"maxInputCodePoints", max_text},
                    {"authRequired", static_cast<bool>(owners)},
                    {"inputProcessing", "raw_adapter_only"}
                };
            }
#ifdef HOLOS_CONTEXTUAL_STRESS
            if (addons.contextual_stress) {
                result["contextualStressPrepared"] = {{"version",1},{"profile",contextual_profile},
                    {"textMode",prepared_text_mode},{"recipe",addons.contextual_stress->recipe()}};
            }
#endif
            const auto [voice_opt_count,voice_opt]=request.header("x-holos-voice-enrollment");
            const bool enrollment=owners && addons.voice_enrollment && voice_opt_count==1 && voice_opt=="1";
            const auto voice_snapshot=enrollment ? addons.voice_enrollment->snapshot(caller.id) : PrivateVoiceCatalogSnapshot{};
            const auto private_live=private_profiles(catalogs,voice_snapshot.voices,false);
            const auto private_offline=private_profiles(catalogs,voice_snapshot.voices,true);
            if (enrollment) {
                Json enrollment_doc{
                    {"version",1},
                    {"ownerScope", owners->multi_owner() ? "multi-owner-v1" : "deployment-owner-v1"},
                    {"catalogGeneration", voice_snapshot.catalog_generation},
                    {"mediaType","audio/wav"},
                    {"encoding","pcm_s16le"},{"channels",1},{"maxBytes",voice_reference_max_bytes},
                    {"minSeconds",voice_reference_min_seconds},{"maxSeconds",voice_reference_max_seconds},
                    {"minSampleRate",voice_reference_min_rate},{"maxSampleRate",voice_reference_max_rate},
                    {"operations",{"enroll","list","delete"}}
                };
                if (owners->multi_owner()) enrollment_doc["ownerId"] = caller.id;
                result["voiceEnrollment"] = std::move(enrollment_doc);
            }
            if (!adaptive_live.empty() || !catalogs.adaptive_offline.empty()) {
                auto adaptive_descriptors=[&](const VoiceCatalog& catalog,const VoiceCatalog& private_entries={},bool is_live=false) {
                    Json result=Json::array();
                    for (const auto* entries:{&catalog,&private_entries}) for (const auto& voice:*entries) {
                        auto descriptor=describe(*voice, is_live);
                        descriptor["model"]=voice->model_id();
                        result.push_back(std::move(descriptor));
                    }
                    return result;
                };
                auto describe_catalog=[&](const VoiceCatalog& live,const VoiceCatalog& offline,const auto& recipe,
                                           const VoiceCatalog& enrolled_live={},const VoiceCatalog& enrolled_offline={}) {
                    Json descriptor{{"version",1},{"live",adaptive_descriptors(live,enrolled_live,true)},{"offline",adaptive_descriptors(offline,enrolled_offline,false)}};
                    if (!recipe.empty()) descriptor["offlineRecipe"]=recipe;
                    if (!offline.empty()) descriptor["voiceTransitionPauseMs"]=135;
                    return descriptor;
                };
                const bool extended=!catalogs.legacy_adaptive_live.empty();
                result["adaptiveVoices"]=extended
                    ? describe_catalog(catalogs.legacy_adaptive_live,catalogs.legacy_adaptive_offline,
                                       catalogs.legacy_adaptive_offline_recipe)
                    : describe_catalog(adaptive_live,catalogs.adaptive_offline,catalogs.adaptive_offline_recipe,
                                       private_live.dry,private_offline.dry);
                if (extended)
                    result["preparedVoiceCatalog"]=describe_catalog(adaptive_live,catalogs.adaptive_offline,
                        catalogs.adaptive_offline_recipe,private_live.dry,private_offline.dry);
                const auto [extension_count,extension]=request.header("x-holos-voice-catalog");
                if (extension_count==1 && extension=="mixed-pcm-v1" && !catalogs.mixed_offline.empty()) {
                    result["mixedVoiceCatalog"]=describe_catalog(catalogs.mixed_live,catalogs.mixed_offline,
                        catalogs.mixed_offline_recipe,private_live.mixed,private_offline.mixed);
                    if (!catalogs.mixed_flash_offline.empty())
                        result["mixedFlashVoiceCatalog"]=describe_catalog(catalogs.mixed_flash_live,catalogs.mixed_flash_offline,
                            catalogs.mixed_flash_offline_recipe,private_live.mixed_flash,private_offline.mixed_flash);
                }
                if (!catalogs.flash_adaptive_live.empty() || !catalogs.flash_adaptive_offline.empty()) {
                    Json combined{{"addons",{flashsr_addon_id}},{"live",adaptive_descriptors(catalogs.flash_adaptive_live,private_live.flash,true)},
                                  {"offline",adaptive_descriptors(catalogs.flash_adaptive_offline,private_offline.flash)}};
                    if (!catalogs.flash_adaptive_offline.empty()) {
                        combined["offlineRecipe"]=catalogs.flash_adaptive_offline_recipe;
                        combined["voiceTransitionPauseMs"]=135;
                    }
                    result["adaptiveVoices"]["audioAddons"]=Json::array({std::move(combined)});
                }
            }
            if (active_gen->flash_live || active_gen->flash_offline) {
                auto addon_descriptors=[&](const EngineHandle& engine, bool is_live) {
                    Json result=Json::array();
                    if (engine) {
                        auto descriptor=describe(*engine, is_live);
                        descriptor["model"]=engine->model_id();
                        descriptor["addons"]={flashsr_addon_id};
                        result.push_back(std::move(descriptor));
                    }
                    return result;
                };
                result["audioAddons"]={{"version",1},{"live",addon_descriptors(active_gen->flash_live,true)},
                    {"offline",addon_descriptors(active_gen->flash_offline,false)}};
            }
#ifdef HOLOS_EXPERIMENTAL_EMOTION
            if (addons.paragraph_pacing)
                result["emotionPacing"]={{"version",1},{"recipe",research::paragraph_pacing_recipe},
                    {"textMode",prepared_text_mode},{"scope","paragraph"},{"precision","int8"}};
            if (addons.emotion && addons.emotion->local() && addons.emotion->available()) {
                const auto& primary = research::experiment_voices[0];
                const auto has_voice = [](const VoiceCatalog& cat, std::string_view id, std::string_view recipe) {
                    return std::ranges::any_of(cat, [&](const EngineHandle& e) {
                        return e && e->voice() == id && e->recipe() == recipe &&
                               e->rate() == static_cast<int>(research::emotion_rate);
                    });
                };
                bool compatible = active_live && active_live->voice() == primary.id &&
                                  active_live->recipe() == primary.recipe &&
                                  active_live->rate() == static_cast<int>(research::emotion_rate);
                if (compatible && active_gen->offline) {
                    compatible = active_gen->offline->voice() == primary.id &&
                                 active_gen->offline->recipe() == primary.offline_recipe &&
                                 active_gen->offline->rate() == static_cast<int>(research::emotion_rate);
                }
                if (compatible && !adaptive_live.empty()) {
                    for (const auto& v : research::experiment_voices) {
                        if (!has_voice(adaptive_live, v.id, v.recipe)) { compatible = false; break; }
                    }
                }
                if (compatible && !catalogs.adaptive_offline.empty()) {
                    for (const auto& v : research::experiment_voices) {
                        if (!has_voice(catalogs.adaptive_offline, v.id, v.adaptive_offline_recipe)) {
                            compatible = false;
                            break;
                        }
                    }
                }
                if (compatible)
                    result["emotionPreparedBlock"] = research::emotion_descriptor(addons.emotion->live.recipe(), true);
            }
#endif
            return wire.json(200,result.dump());
        }
        if (request.path == "/v1/diagnostics/timings" && request.method == "GET") {
            if (!timings) return wire.error(404, "not_found");
            if (owners && caller.role != OwnerRole::operator_role)
                return wire.error(403, "operator_role_required");
            TimingRuntimeState runtime_state;
            runtime_state.active_play_slots = running.test(std::memory_order_relaxed) ? 1 : 0;
            runtime_state.max_play_slots = 1;
            runtime_state.active_download_slots = downloads.load(std::memory_order_relaxed);
            runtime_state.max_download_slots = 2;
            if (jobs) {
                std::lock_guard lock(jobs->mutex);
                jobs->fill_runtime_state(runtime_state);
            }
            const auto active_gen = profiles->active();
            const auto& active_live = active_gen->live;
            auto snapshot = timings->snapshot(runtime_state);
            snapshot["backend"] = active_live->backend();
            snapshot["device"] = bounded_device_label(active_live->device());
            if (const auto& active_off = active_gen->offline) {
                snapshot["offlineBackend"] = active_off->backend();
                snapshot["offlineDevice"] = bounded_device_label(active_off->device());
            }
            return wire.json(200, snapshot.dump());
        }
        if (request.path == "/v1/diagnostics/models" && request.method == "GET") {
            if (!timings) return wire.error(404, "not_found");
            if (owners && caller.role != OwnerRole::operator_role)
                return wire.error(403, "operator_role_required");
            std::size_t active_jobs = 0;
            if (jobs) {
                std::lock_guard lock(jobs->mutex);
                active_jobs = jobs->active_job_count();
            }
            const int active_play = running.test(std::memory_order_relaxed) ? 1 : 0;
            const auto snap = profiles->diagnostics([](const ProfileGeneration& gen) {
                return std::pair<std::string, std::string>{
                    gen.live ? std::string(gen.live->recipe()) : std::string{},
                    gen.offline ? std::string(gen.offline->recipe()) : std::string{}
                };
            });
            auto worker = [](const WorkerWarmup& w) -> nlohmann::json {
                if (!w.presets) return nullptr;
                return {{"presets", w.presets}, {"probes", w.probes},
                        {"warmed", w.probes != 0}, {"warmupMs", w.ms}};
            };
            nlohmann::json doc{
                {"generation", snap.generation},
                {"profileId", snap.profile_id},
                {"ready", snap.ready},
                {"warmed", snap.warmed},
                {"initMs", snap.init_ms},
                {"warmupMs", snap.warmup_ms},
                {"warmup", {
                    {"live", worker(snap.warmup.live)}, {"offline", worker(snap.warmup.offline)},
                    {"mixedLive", worker(snap.warmup.mixed_live)}, {"mixedOffline", worker(snap.warmup.mixed_offline)},
                    {"flashLive", worker(snap.warmup.flash_live)}, {"flashOffline", worker(snap.warmup.flash_offline)}
                }},
                {"liveRecipe", snap.live_recipe},
                {"offlineRecipe", snap.offline_recipe.empty() ? nlohmann::json(nullptr) : nlohmann::json(snap.offline_recipe)},
                {"activePlay", active_play},
                {"activeJobs", active_jobs},
                {"retiredPinnedGenerations", snap.retired_pinned_generations},
                {"failedActivations", snap.failed_activations},
                {"rssBytes", snap.rss_bytes},
                {"peakRssBytes", snap.peak_rss_bytes},
                {"memoryBudgetBytes", snap.memory_budget_bytes},
                {"withinBudget", snap.within_budget},
            };
            return wire.json(200, doc.dump());
        }
        if (request.path == "/v1/voices" && request.method == "GET") {
            const auto active_gen = profiles->active();
            const auto& active_live = active_gen->live;
            nlohmann::json voice{{"id",active_live->voice()},{"language","uk-UA"},{"sample_rate",active_live->rate()},
                                 {"format","pcm_s16le"},{"channels",1}};
            return wire.json(200,nlohmann::json{{"voices",{voice}}}.dump());
        }
        if (request.path == "/v1/audio/speech" && request.method == "POST") {
            if (!addons.openai_speech_adapter) return wire.error(404, "not_found");
            return openai_speech(request, wire);
        }
        if (request.path != "/v1/synthesize" || request.method != "POST")
            return wire.error(404, "not_found");
        const auto body = read_body(request, wire);
        if (!body) return;
        const auto active_gen = profiles->active();
        const auto& catalogs = *active_gen->catalogs;
        std::optional<Payload> parsed;
        try {
            const auto enrolled=owners ? private_profiles(catalogs,enrolled_voices(caller.id),false) : PrivateProfiles{};
            parsed=parse_payload(*body,active_gen->live,catalogs.adaptive_live,active_gen->flash_live,
                                 catalogs.flash_adaptive_live,catalogs.mixed_live,catalogs.mixed_flash_live,enrolled);
        }
        catch (const UnsupportedTextMode&) { return wire.error(422,"unsupported_text_mode"); }
        catch (const UnsupportedAdaptiveVoice&) { return wire.error(422,"adaptive_voice_unavailable"); }
        catch (const PrivateVoiceUnavailable&) { return wire.error(422,"private_voice_unavailable"); }
        catch (const UnsupportedAudioAddon&) { return wire.error(422,"audio_addon_unavailable"); }
        catch (const UnsupportedAudioFormat&) { return wire.error(422,"unsupported_audio_format"); }
        catch (const StaleRecipe&) { return wire.error(412,"recipe_changed"); }
        catch (const InvalidPreparedText&) { return wire.error(422,"invalid_prepared_text"); }
        catch (const UnsupportedNarrationControlsVersion&) { return wire.error(400,"unsupported_narration_controls_version"); }
        catch (const UnsupportedNarrationControl&) { return wire.error(400,"unsupported_narration_control"); }
        catch (const InvalidNarrationControl&) { return wire.error(400,"invalid_narration_control"); }
        catch (const UnsupportedLiveTimingVersion&) { return wire.error(400,"unsupported_live_timing_version"); }
        catch (...) { return wire.error(400,"invalid_synthesis_request"); }
        const auto accepted_at = timings ? clock_type::now() : clock_type::time_point{};
        if (running.test_and_set(std::memory_order_acquire)) {
            if (timings) {
                timings->record(TimingEvent{
                    .operation = TimingOperation::play,
                    .queued = false,
                    .outcome = TimingOutcome::rejected_busy,
                    .synthesis_status = TimingSynthesisStatus::not_started,
                    .delivery_status = TimingDeliveryStatus::not_started,
                    .queue_wait_ms = 0.0,
                    .server_first_pcm_ms = std::nullopt,
                    .synthesis_ms = 0.0,
                    .total_ms = duration_ms(clock_type::now() - accepted_at),
                    .pcm_frames = 0,
                    .sample_rate = parsed->engine->rate(),
                    .addons = TimingAddonStages{
                        .prepared_text = parsed->prepared,
                        .adaptive_voice = parsed->adaptive,
                        .flashsr = parsed->flashsr,
                        .ogg_opus = parsed->ogg_opus,
                    },
                });
            }
            return wire.error(503, "synthesis_busy", "Retry-After: 1\r\n");
        }
        struct ReleaseSlot {
            std::atomic_flag& flag;
            ~ReleaseSlot() { flag.clear(std::memory_order_release); }
        } release{running};
        const auto synth_started_at = timings ? clock_type::now() : clock_type::time_point{};
        std::optional<clock_type::time_point> first_pcm_at;
        std::uint64_t pcm_frames = 0;
        std::uint64_t speech_frames = 0;
        std::uint64_t break_frames = 0;
        bool in_break = false;
        const auto live_gran = parse_timing_granularity(parsed->engine->live_timing_granularity())
            .value_or(TimingGranularity::block);
        const std::string_view live_text_units = parsed->prepared ? "utf16_prepared" : "utf16_original";
        std::size_t emitted_span_count = 0;
        std::uint64_t last_span_end_frame = 0;
        std::vector<TimingSpan> pending_spans;
        bool started = false, failed = false, write_failed = false;
        const auto write_chunk = [&](const char* data, std::size_t len) -> bool {
            if (len == 0) return true;
            std::array<char, 32> length{};
            const auto encoded = std::to_chars(length.data(), length.data() + length.size(), len, 16);
            std::vector<char> chunk;
            chunk.reserve((encoded.ptr - length.data()) + 4 + len);
            chunk.insert(chunk.end(), length.data(), encoded.ptr);
            chunk.insert(chunk.end(), {'\r','\n'});
            chunk.insert(chunk.end(), data, data + len);
            chunk.insert(chunk.end(), {'\r','\n'});
            return wire.write({chunk.data(), chunk.size()});
        };
        const auto write_framed = [&](std::uint8_t frame_type, const char* data, std::size_t len) -> bool {
            if (len > 0xFFFFFFFFu) return false;
            std::vector<char> frame;
            frame.reserve(5 + len);
            frame.push_back(static_cast<char>(frame_type));
            frame.push_back(static_cast<char>((len >> 24) & 0xFFu));
            frame.push_back(static_cast<char>((len >> 16) & 0xFFu));
            frame.push_back(static_cast<char>((len >> 8) & 0xFFu));
            frame.push_back(static_cast<char>(len & 0xFFu));
            if (len > 0) frame.insert(frame.end(), data, data + len);
            return write_chunk(frame.data(), frame.size());
        };
        const auto emit_timing_span_frame = [&](const TimingSpan& sp) -> bool {
            if (sp.utf16_end <= sp.utf16_start || sp.end_frame <= sp.start_frame || sp.start_frame < last_span_end_frame) {
                return true;
            }
            const auto payload = live_timing_span_json(
                live_gran, live_text_units, static_cast<unsigned>(parsed->engine->rate()),
                parsed->input.leading_utf16 + sp.utf16_start, parsed->input.leading_utf16 + sp.utf16_end,
                sp.start_frame, sp.end_frame).dump();
            if (!write_framed(kLiveFrameTimingSpan, payload.data(), payload.size())) {
                write_failed = true;
                failed = true;
                return false;
            }
            last_span_end_frame = sp.end_frame;
            ++emitted_span_count;
            return true;
        };
        const auto flush_pending_spans = [&]() -> bool {
            for (const auto& sp : pending_spans) {
                if (!emit_timing_span_frame(sp)) {
                    pending_spans.clear();
                    return false;
                }
            }
            pending_spans.clear();
            return true;
        };
#ifdef HOLOS_OGG_OPUS
        std::unique_ptr<OggOpusStreamEncoder> opus_encoder;
        if (parsed->ogg_opus) {
            opus_encoder = std::make_unique<OggOpusStreamEncoder>(
                parsed->engine->rate(),
                [&](std::span<const std::uint8_t> page) {
                    if (failed) return false;
                    const bool ok = parsed->live_timing
                        ? write_framed(kLiveFrameAudio, reinterpret_cast<const char*>(page.data()), page.size())
                        : write_chunk(reinterpret_cast<const char*>(page.data()), page.size());
                    if (!ok) {
                        write_failed = true;
                        failed = true;
                        return false;
                    }
                    return true;
                });
        }
#endif
        PcmSink sink([&] { return stopped.load(std::memory_order_acquire) || wire.cancelled(); },
            [&](std::span<const std::int16_t> samples) {
                if (failed || samples.empty() || samples.size() > max_samples) {
                    failed = true;
                    return false;
                }
                if (in_break) break_frames += samples.size();
                else speech_frames += samples.size();
                if (timings) {
                    if (!first_pcm_at) first_pcm_at = clock_type::now();
                    pcm_frames += samples.size();
                }
                if (!started) {
                    started = true;
                    std::string header(pcm_header);
                    if (parsed->live_timing) {
                        header.replace(header.find("audio/pcm"), 9, std::string(kLiveTimedMediaType));
                        if (parsed->ogg_opus) {
                            header.replace(header.find("pcm_s16le"), 9, "ogg_opus");
                        }
                        header.insert(header.size()-2,"X-Holos-Timing-Version: "+std::to_string(kLiveTimingVersion)+"\r\n");
                        header.insert(header.size()-2,"X-Holos-Timing-Granularity: "+std::string(to_string(live_gran))+"\r\n");
                        header.insert(header.size()-2,"X-Holos-Timing-Text-Units: "+std::string(live_text_units)+"\r\n");
                    } else if (parsed->ogg_opus) {
                        header.replace(header.find("audio/pcm"), 9, "audio/ogg; codecs=opus");
                        header.replace(header.find("pcm_s16le"), 9, "ogg_opus");
                    }
                    header.replace(header.find("24000"),5,std::to_string(parsed->engine->rate()));
                    header.insert(header.size()-2,"X-Holos-Recipe: "+std::string(parsed->engine->recipe())+"\r\n");
                    if (parsed->adaptive || parsed->flashsr)
                        header.insert(header.size()-2,"X-Holos-Voice: "+std::string(parsed->engine->voice())+"\r\n");
                    if (parsed->flashsr)
                        header.insert(header.size()-2,"X-Holos-Audio-Addons: "+std::string(flashsr_addon_id)+"\r\n");
                    if (parsed->prepared)
                        header.insert(header.size()-2,"X-Holos-Text-Mode: "+std::string(prepared_text_mode)+"\r\n");
                    if (parsed->narration_control.active)
                        header.insert(header.size()-2,"X-Holos-Narration-Controls-Recipe: "+live_narration_control_recipe(parsed->narration_control)+"\r\n");
                    if (!wire.write(header)) { write_failed = true; failed = true; return false; }
                    if (parsed->live_timing && !flush_pending_spans()) return false;
                }
#ifdef HOLOS_OGG_OPUS
                if (opus_encoder) {
                    if (!opus_encoder->push_pcm(samples)) failed = true;
                    return !failed;
                }
#endif
                std::vector<char> pcm_bytes;
                pcm_bytes.reserve(samples.size_bytes());
                for (const auto sample : samples) {
                    const auto word = static_cast<std::uint16_t>(sample);
                    pcm_bytes.push_back(static_cast<char>(word & 255));
                    pcm_bytes.push_back(static_cast<char>(word >> 8));
                }
                const bool ok = parsed->live_timing
                    ? write_framed(kLiveFrameAudio, pcm_bytes.data(), pcm_bytes.size())
                    : write_chunk(pcm_bytes.data(), pcm_bytes.size());
                if (!ok) {
                    write_failed = true;
                    failed = true;
                }
                return !failed;
            },
            [&](TimingSpan sp) {
                if (!parsed->live_timing || failed || live_gran == TimingGranularity::block) return;
                if (!started) {
                    pending_spans.push_back(sp);
                } else {
                    emit_timing_span_frame(sp);
                }
            });
        EngineResult result = EngineResult::failed;
        try {
            if (!sink.cancelled()) {
                result = parsed->prepared ? parsed->engine->synthesize_prepared(parsed->input.text,parsed->speed,sink)
                                          : parsed->engine->synthesize(parsed->input.text,parsed->speed,sink);
                if (result == EngineResult::completed && started && !failed &&
                    parsed->narration_control.active && parsed->narration_control.has_break_ms &&
                    parsed->narration_control.break_ms > 0) {
                    in_break = true;
                    if (!emit_narration_break(parsed->narration_control.break_ms, parsed->engine->rate(),
                                              [&](auto pcm) { return sink.send(pcm); },
                                              [&] { return sink.cancelled(); })) {
                        result = sink.cancelled() ? EngineResult::cancelled : EngineResult::failed;
                    }
                }
            }
        } catch (...) {
            // An adapter exception may contain book text; never log it.
        }
        const auto synth_ended_at = timings ? clock_type::now() : clock_type::time_point{};
        const auto record_play = [&](TimingOutcome outcome,
                                     TimingSynthesisStatus synth_status,
                                     TimingDeliveryStatus delivery_status) {
            if (!timings) return;
            const auto ended = clock_type::now();
            std::optional<double> first_pcm_ms;
            if (first_pcm_at) first_pcm_ms = duration_ms(*first_pcm_at - accepted_at);
            timings->record(TimingEvent{
                .operation = TimingOperation::play,
                .queued = false,
                .outcome = outcome,
                .synthesis_status = synth_status,
                .delivery_status = delivery_status,
                .queue_wait_ms = 0.0,
                .server_first_pcm_ms = first_pcm_ms,
                .synthesis_ms = duration_ms(synth_ended_at - synth_started_at),
                .total_ms = duration_ms(ended - accepted_at),
                .pcm_frames = pcm_frames,
                .sample_rate = parsed->engine->rate(),
                .addons = TimingAddonStages{
                    .prepared_text = parsed->prepared,
                    .adaptive_voice = parsed->adaptive,
                    .flashsr = parsed->flashsr,
                    .ogg_opus = parsed->ogg_opus,
                },
            });
        };
        if (result == EngineResult::cancelled || (result != EngineResult::completed && sink.cancelled())) {
            record_play(TimingOutcome::cancelled, TimingSynthesisStatus::cancelled,
                        started ? TimingDeliveryStatus::failed : TimingDeliveryStatus::not_started);
            return;
        }
        if (failed || result != EngineResult::completed) {
            if (write_failed) {
                record_play(TimingOutcome::delivery_failed,
                            result == EngineResult::completed
                                ? TimingSynthesisStatus::succeeded
                                : TimingSynthesisStatus::failed,
                            TimingDeliveryStatus::failed);
            } else {
                record_play(TimingOutcome::failed, TimingSynthesisStatus::failed,
                            started ? TimingDeliveryStatus::failed : TimingDeliveryStatus::not_started);
            }
            if (!started) wire.error(500, "synthesis_failed");
        } else if (started) {
#ifdef HOLOS_OGG_OPUS
            if (opus_encoder && !opus_encoder->finish()) {
                if (write_failed) {
                    record_play(TimingOutcome::delivery_failed,
                                TimingSynthesisStatus::succeeded,
                                TimingDeliveryStatus::failed);
                } else {
                    record_play(TimingOutcome::failed,
                                TimingSynthesisStatus::failed,
                                TimingDeliveryStatus::failed);
                }
                return;
            }
#endif
            if (parsed->live_timing) {
                if (!flush_pending_spans()) {
                    record_play(TimingOutcome::delivery_failed,
                                TimingSynthesisStatus::succeeded,
                                TimingDeliveryStatus::failed);
                    return;
                }
                std::optional<std::uint16_t> opus_pre_skip;
#ifdef HOLOS_OGG_OPUS
                if (opus_encoder) opus_pre_skip = opus_encoder->pre_skip_48k();
#endif
                const auto end_payload = live_timing_end_json(
                    live_gran, live_text_units, static_cast<unsigned>(parsed->engine->rate()),
                    speech_frames, break_frames, emitted_span_count, opus_pre_skip).dump();
                if (!write_framed(kLiveFrameTimingEnd, end_payload.data(), end_payload.size())) {
                    record_play(TimingOutcome::delivery_failed,
                                TimingSynthesisStatus::succeeded,
                                TimingDeliveryStatus::failed);
                    return;
                }
            }
            if (wire.cancelled() || !wire.write("0\r\n\r\n")) {
                record_play(TimingOutcome::delivery_failed,
                            TimingSynthesisStatus::succeeded,
                            TimingDeliveryStatus::failed);
                return;
            }
            record_play(TimingOutcome::completed,
                        TimingSynthesisStatus::succeeded,
                        TimingDeliveryStatus::succeeded);
        } else {
            record_play(TimingOutcome::no_speech,
                        TimingSynthesisStatus::no_speech,
                        TimingDeliveryStatus::not_started);
            wire.error(422, "no_speech");
        }
    }
};


PcmSink::PcmSink(std::function<bool()> cancelled, std::function<bool(std::span<const std::int16_t>)> send,
                 std::function<void(TimingSpan)> on_span)
    : cancelled_(std::move(cancelled)), send_(std::move(send)), on_span_(std::move(on_span)) {}
bool PcmSink::cancelled() const { return cancelled_(); }
bool PcmSink::send(std::span<const std::int16_t> samples) {
    return !cancelled() && send_(samples);
}
void PcmSink::emit_span(TimingSpan span) {
    if (on_span_ && !cancelled()) on_span_(span);
}

ProfileCatalogs::ProfileCatalogs(const ProfileGeneration& profile)
    : adaptive_live(make_voice_catalog(profile.live,profile.adaptive.live)),
      adaptive_offline(make_voice_catalog(profile.offline,profile.adaptive.offline)) {
    const auto legacy_catalog=[](const VoiceCatalog& catalog,const EngineHandle& primary) {
        VoiceCatalog legacy;
        if (primary) {
            std::copy_if(catalog.begin(),catalog.end(),std::back_inserter(legacy),[&](const auto& voice) {
                return voice->rate()==primary->rate() && voice->model_id()==primary->model_id();
            });
        }
        return legacy;
    };
    if (auto legacy=legacy_catalog(adaptive_live,profile.live); legacy.size()!=adaptive_live.size()) {
        legacy_adaptive_live=std::move(legacy);
        legacy_adaptive_offline=legacy_catalog(adaptive_offline,profile.offline);
    }
    check_addon_catalog(profile.live,profile.flash_live);
    check_addon_catalog(profile.offline,profile.flash_offline);
    flash_adaptive_live=make_flash_adaptive(adaptive_live,profile.flash_live,profile.flash_adaptive.live);
    flash_adaptive_offline=make_flash_adaptive(adaptive_offline,profile.flash_offline,profile.flash_adaptive.offline);
    if (!flash_adaptive_live.empty() && !flash_adaptive_offline.empty()) {
        const auto matches=[](const auto& live,const auto& saved) {
            return live->voice()==saved->voice() && live->recipe()==saved->recipe() &&
                   live->rate()==saved->rate() && live->model_id()==saved->model_id() &&
                   live->backend()==saved->backend();
        };
        if (!std::equal(flash_adaptive_live.begin(),flash_adaptive_live.end(),
                        flash_adaptive_offline.begin(),flash_adaptive_offline.end(),matches))
            throw std::invalid_argument("flashsr adaptive live/offline profiles differ");
    }
    if (!legacy_adaptive_live.empty() && !adaptive_offline.empty()) {
        mixed_live=make_pcm48_catalog(adaptive_live);
        mixed_offline=make_pcm48_catalog(adaptive_offline);
        if (!flash_adaptive_live.empty() && !flash_adaptive_offline.empty()) {
            mixed_flash_live=make_pcm48_catalog(adaptive_live,flash_adaptive_live);
            mixed_flash_offline=make_pcm48_catalog(adaptive_offline,flash_adaptive_offline);
        }
    }
    const auto finalize=[](VoiceCatalog& catalog, bool flash=false) {
        catalog=wrap_adaptive_offline_catalog(catalog);
        return adaptive_recipe(catalog,flash);
    };
    adaptive_offline_recipe=finalize(adaptive_offline);
    legacy_adaptive_offline_recipe=finalize(legacy_adaptive_offline);
    flash_adaptive_offline_recipe=finalize(flash_adaptive_offline,true);
    mixed_offline_recipe=finalize(mixed_offline);
    mixed_flash_offline_recipe=finalize(mixed_flash_offline,true);
}

Gateway::Gateway(std::string_view bind, std::uint16_t port, std::string_view token, std::shared_ptr<Engine> engine, std::shared_ptr<Engine> offline,
                 AdaptiveEngines adaptive, AudioAddonEngines addons)
    : state_(std::make_shared<GatewayState>()) {
    if (!engine) throw std::invalid_argument("engine is required");
    state_->addons=std::move(addons);
    if (bind.empty() || bind.find('\0') != std::string_view::npos) throw std::invalid_argument("numeric bind required");
    const std::string literal(bind);
    sockaddr_in ipv4{};
    sockaddr_in6 ipv6{};
    int family;
    bool loopback;
    if (inet_pton(AF_INET, literal.c_str(), &ipv4.sin_addr) == 1) {
        family = AF_INET;
        ipv4.sin_family = AF_INET;
        ipv4.sin_port = htons(port);
        loopback = (ntohl(ipv4.sin_addr.s_addr) & 0xff000000U) == 0x7f000000U;
    } else if (inet_pton(AF_INET6, literal.c_str(), &ipv6.sin6_addr) == 1) {
        family = AF_INET6;
        ipv6.sin6_family = AF_INET6;
        ipv6.sin6_port = htons(port);
        loopback = IN6_IS_ADDR_LOOPBACK(&ipv6.sin6_addr);
        // Restrict new IPv6 support to loopback or locally assigned ULA space.
        // Unspecified, public, mapped IPv4 and scoped/link-local never bind here.
        if (!loopback && ipv6.sin6_addr.s6_addr[0] != 0xfd)
            throw std::invalid_argument("IPv6 bind requires loopback or locally assigned ULA");
    } else throw std::invalid_argument("numeric bind required");
    if (state_->addons.owners) {
        if (!token.empty()) throw std::invalid_argument("cannot combine single token with owner registry");
        state_->owners = std::move(state_->addons.owners);
    } else if (!token.empty()) {
        state_->owners = OwnerRegistry::single_owner(token);
    }
    if (state_->addons.paragraph_pacing) {
#ifdef HOLOS_EXPERIMENTAL_EMOTION
        if (!loopback || !state_->owners || !offline || !engine->supports_prepared_text() ||
            !offline->supports_prepared_text())
            throw std::invalid_argument("paragraph pacing requires authenticated loopback prepared narration");
#else
        throw std::invalid_argument("paragraph pacing support is disabled");
#endif
    }
    if (state_->addons.emotion) {
#ifdef HOLOS_EXPERIMENTAL_EMOTION
        if(!loopback || !state_->owners || !offline)
            throw std::invalid_argument("emotion research requires authenticated loopback jobs");
#else
        throw std::invalid_argument("emotion research requires the separate laboratory binary");
#endif
    }
    if (state_->addons.contextual_stress) {
#ifdef HOLOS_CONTEXTUAL_STRESS
        if (!loopback || !state_->owners || !offline || !engine->supports_prepared_text() ||
            !offline->supports_prepared_text())
            throw std::invalid_argument("contextual stress requires authenticated loopback prepared narration");
#else
        throw std::invalid_argument("contextual stress support is disabled");
#endif
    }
    if (!loopback && !state_->owners) throw std::invalid_argument("non-loopback bind requires bearer token");
    if (!state_->owners && (!adaptive.offline.empty() || state_->addons.flash_offline))
        throw std::invalid_argument("optional jobs require auth");
    if (!state_->owners && state_->addons.search_store)
        throw std::invalid_argument("search store requires auth");
    if (!state_->owners && state_->addons.dictionary_service)
        throw std::invalid_argument("dictionary service requires auth");
    if (state_->addons.timing_diagnostics) state_->timings = std::make_shared<TimingDiagnostics>();
    ProfileGeneration initial_profile;
    initial_profile.profile_id = state_->addons.profile_id.empty()
        ? std::string(engine->recipe())
        : state_->addons.profile_id;
    initial_profile.live = std::move(engine);
    initial_profile.offline = (offline && state_->owners) ? offline : nullptr;
    initial_profile.adaptive = std::move(adaptive);
    initial_profile.flash_live = std::move(state_->addons.flash_live);
    initial_profile.flash_offline = std::move(state_->addons.flash_offline);
    initial_profile.flash_adaptive = std::move(state_->addons.flash_adaptive);
    initial_profile.catalogs = std::make_shared<const ProfileCatalogs>(initial_profile);
    initial_profile.warmed = state_->addons.warmed;
    initial_profile.init_ms = state_->addons.init_ms;
    initial_profile.warmup_ms = state_->addons.warmup_ms;
    initial_profile.warmup = state_->addons.warmup;
    ProfileBudgetPolicy budget_policy;
    budget_policy.memory_budget_bytes = state_->addons.memory_budget_bytes;
    budget_policy.memory_reader = state_->addons.memory_reader;
    state_->profiles = std::make_unique<ProfileRegistry>(std::move(initial_profile), std::move(budget_policy));
    if (offline && state_->owners) {
        const std::size_t max_total_jobs = state_->owners->multi_owner()
            ? std::min<std::size_t>(64, std::max<std::size_t>(
                  default_owner_max_active_jobs,
                  state_->owners->owner_count() * default_owner_max_active_jobs))
            : default_owner_max_active_jobs;
        state_->jobs = std::make_unique<Jobs>(state_->timings, std::move(state_->addons.jobs_clock), max_total_jobs);
    }
    Fd fd(::socket(family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    if (fd.get() < 0) throw std::system_error(errno, std::generic_category(), "socket setup failed");
    int yes = 1;
    ::setsockopt(fd.get(), SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    if (family == AF_INET6 && ::setsockopt(fd.get(), IPPROTO_IPV6, IPV6_V6ONLY, &yes, sizeof(yes)) != 0)
        throw std::system_error(errno, std::generic_category(), "IPv6-only socket setup failed");
    auto* address = family == AF_INET6 ? reinterpret_cast<sockaddr*>(&ipv6) : reinterpret_cast<sockaddr*>(&ipv4);
    socklen_t address_size = family == AF_INET6 ? sizeof(ipv6) : sizeof(ipv4);
    if (::bind(fd.get(), address, address_size) != 0 ||
        ::listen(fd.get(), static_cast<int>(max_connections)) != 0 ||
        ::getsockname(fd.get(), address, &address_size) != 0)
        throw std::system_error(errno, std::generic_category(), "listener setup failed");
    port_ = ntohs(family == AF_INET6 ? ipv6.sin6_port : ipv4.sin_port);
    listener_ = fd.release();
}

Gateway::~Gateway() {
    stop();
    if (listener_ >= 0) ::close(listener_);
}

std::uint16_t Gateway::port() const noexcept { return port_; }
void Gateway::stop() noexcept {
    state_->stopped.store(true, std::memory_order_release);
}

std::shared_ptr<const ProfileGeneration> Gateway::active_profile() const {
    return state_->profiles->active();
}

std::shared_ptr<const ProfileGeneration> Gateway::stage_and_activate(
    std::function<ProfileGeneration()> loader) {
    return state_->profiles->stage_and_activate([&] {
        if (!loader) throw RuntimeError("invalid_profile_loader");
        auto candidate = loader();
        if (!candidate.live) throw RuntimeError("invalid_profile_generation");
        // The authenticated spool and these model-bound services have gateway
        // lifetimes. Never publish a profile they cannot serve consistently.
        const auto& addons = state_->addons;
        if (static_cast<bool>(candidate.offline) != static_cast<bool>(state_->jobs) ||
            addons.private_voice || addons.emotion ||
            ((addons.paragraph_pacing || addons.contextual_stress) &&
             (!candidate.live->supports_prepared_text() || !candidate.offline->supports_prepared_text())))
            throw RuntimeError("incompatible_profile_generation");
        try {
            candidate.catalogs = std::make_shared<const ProfileCatalogs>(candidate);
        } catch (const std::invalid_argument&) {
            throw RuntimeError("invalid_profile_catalog");
        }
        return candidate;
    });
}

std::size_t Gateway::retire_under_pressure() {
    if (state_->jobs) state_->jobs->purge_expired();
    return state_->profiles->retire_under_pressure();
}

ProfileDiagnosticsSnapshot Gateway::profile_diagnostics() const {
    return state_->profiles->diagnostics([](const ProfileGeneration& gen) {
        return std::pair<std::string, std::string>{
            gen.live ? std::string(gen.live->recipe()) : std::string{},
            gen.offline ? std::string(gen.offline->recipe()) : std::string{}
        };
    });
}

std::shared_ptr<OwnerRegistry> Gateway::owner_registry() const noexcept {
    return state_->owners;
}

void Gateway::serve() {
    while (!state_->stopped.load(std::memory_order_acquire)) {
        if (!wait_for(listener_, POLLIN, clock_type::now() + 250ms)) continue;
        Fd socket(::accept4(listener_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC));
        if (socket.get() < 0) continue;
        const int fd = socket.get();
        int yes = 1;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
        if (state_->connections.fetch_add(1, std::memory_order_acq_rel) >= max_connections) {
            state_->connections.fetch_sub(1, std::memory_order_acq_rel);
            constexpr std::string_view unavailable =
                "HTTP/1.1 503 Service Unavailable\r\nConnection: close\r\nContent-Length: 0\r\nRetry-After: 1\r\n\r\n";
            ::send(fd, unavailable.data(), unavailable.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
            continue;
        }
        try {
            std::thread([state = state_, socket = std::move(socket)]() mutable {
                {
                    Fd connection_socket(std::move(socket));
                    try { state->connection(connection_socket.get()); } catch (...) { /* No content logging. */ }
                }
                state->connections.fetch_sub(1, std::memory_order_acq_rel);
                state->connections.notify_one();
            }).detach();
        } catch (...) {
            state_->connections.fetch_sub(1, std::memory_order_acq_rel);
        }
    }
    // The executable must not exit while a connection is still unwinding.
    auto remaining = state_->connections.load(std::memory_order_acquire);
    while (remaining != 0) {
        state_->connections.wait(remaining, std::memory_order_acquire);
        remaining = state_->connections.load(std::memory_order_acquire);
    }
}

} // namespace holos
