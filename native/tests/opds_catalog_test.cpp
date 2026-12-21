#include "holos/gateway.hpp"
#include "holos/opds_catalog.hpp"
#include <nlohmann/json.hpp>
#include <openssl/evp.h>
#include <openssl/sha.h>
#include <zlib.h>

#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {
constexpr std::string_view kToken = "OPDS_TEST_TOKEN_0123456789ABCDEF0123456789";

void require(bool cond, std::string_view msg) {
    if (!cond) throw std::runtime_error(std::string(msg));
}

class FakeEngine final : public holos::Engine {
public:
    std::string_view backend() const noexcept override { return "onnx-test"; }
    holos::EngineResult synthesize(std::string_view, float, holos::PcmSink& sink) override {
        return sink.send(std::array<std::int16_t, 4>{10, -10, 20, -20})
            ? holos::EngineResult::completed : holos::EngineResult::cancelled;
    }
};

struct TestServer {
    std::shared_ptr<FakeEngine> engine = std::make_shared<FakeEngine>();
    holos::Gateway gateway;
    std::thread worker;
    TestServer(std::string_view token, holos::AudioAddonEngines addons = {})
        : gateway("127.0.0.1", 0, token, engine, {}, {}, std::move(addons)),
          worker([this] { gateway.serve(); }) {}
    ~TestServer() {
        gateway.stop();
        worker.join();
    }
};

std::string http_exchange(std::uint16_t port, std::string_view req) {
    int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    require(fd >= 0, "socket");
    timeval tv{5, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    require(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0, "connect");
    while (!req.empty()) {
        const auto n = ::send(fd, req.data(), req.size(), MSG_NOSIGNAL);
        require(n > 0, "send");
        req.remove_prefix(static_cast<std::size_t>(n));
    }
    std::string resp;
    std::array<char, 8192> buf{};
    for (;;) {
        const auto n = ::recv(fd, buf.data(), buf.size(), 0);
        if (n == 0 || (n < 0 && errno == ECONNRESET)) break;
        require(n > 0, "recv");
        resp.append(buf.data(), static_cast<std::size_t>(n));
    }
    ::close(fd);
    return resp;
}

std::string base64_encode(std::string_view in) {
    std::string out(((in.size() + 2) / 3) * 4, '\0');
    const int n = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(out.data()),
                                  reinterpret_cast<const unsigned char*>(in.data()),
                                  static_cast<int>(in.size()));
    require(n >= 0, "base64");
    out.resize(static_cast<std::size_t>(n));
    return out;
}

std::string sha256_hex(std::string_view data) {
    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(data.data()), data.size(), digest);
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (unsigned char b : digest) { out.push_back(kHex[b >> 4]); out.push_back(kHex[b & 0x0f]); }
    return out;
}

std::pair<std::string, std::string> split_http(const std::string& resp) {
    const auto sep = resp.find("\r\n\r\n");
    require(sep != std::string::npos, "http header separator");
    return {resp.substr(0, sep), resp.substr(sep + 4)};
}

void wr16(std::string& out, std::uint16_t v) {
    out.push_back(static_cast<char>(v & 0xff));
    out.push_back(static_cast<char>((v >> 8) & 0xff));
}
void wr32(std::string& out, std::uint32_t v) {
    out.push_back(static_cast<char>(v & 0xff));
    out.push_back(static_cast<char>((v >> 8) & 0xff));
    out.push_back(static_cast<char>((v >> 16) & 0xff));
    out.push_back(static_cast<char>((v >> 24) & 0xff));
}

std::string deflate_raw(std::string_view input) {
    z_stream zs{};
    require(deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) == Z_OK, "deflateInit2");
    zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data()));
    zs.avail_in = static_cast<uInt>(input.size());
    std::string out;
    std::array<unsigned char, 4096> chunk{};
    int rc = Z_OK;
    while (rc != Z_STREAM_END) {
        zs.next_out = chunk.data();
        zs.avail_out = static_cast<uInt>(chunk.size());
        rc = deflate(&zs, Z_FINISH);
        require(rc == Z_OK || rc == Z_STREAM_END, "deflate");
        out.append(reinterpret_cast<const char*>(chunk.data()), chunk.size() - zs.avail_out);
    }
    deflateEnd(&zs);
    return out;
}

struct ZipInput { std::string name; std::string data; bool compress = true; };

std::string make_zip(const std::vector<ZipInput>& files) {
    std::string out, cd;
    for (const auto& f : files) {
        const std::uint32_t crc = static_cast<std::uint32_t>(
            crc32(0L, reinterpret_cast<const Bytef*>(f.data.data()), static_cast<uInt>(f.data.size())));
        const std::string payload = f.compress ? deflate_raw(f.data) : f.data;
        const std::uint16_t method = f.compress ? 8 : 0;
        const std::uint32_t local_off = static_cast<std::uint32_t>(out.size());
        wr32(out, 0x04034b50U); wr16(out, 20); wr16(out, 0); wr16(out, method);
        wr16(out, 0); wr16(out, 0); wr32(out, crc);
        wr32(out, static_cast<std::uint32_t>(payload.size()));
        wr32(out, static_cast<std::uint32_t>(f.data.size()));
        wr16(out, static_cast<std::uint16_t>(f.name.size())); wr16(out, 0);
        out += f.name; out += payload;

        wr32(cd, 0x02014b50U); wr16(cd, 20); wr16(cd, 20); wr16(cd, 0); wr16(cd, method);
        wr16(cd, 0); wr16(cd, 0); wr32(cd, crc);
        wr32(cd, static_cast<std::uint32_t>(payload.size()));
        wr32(cd, static_cast<std::uint32_t>(f.data.size()));
        wr16(cd, static_cast<std::uint16_t>(f.name.size())); wr16(cd, 0); wr16(cd, 0);
        wr16(cd, 0); wr16(cd, 0); wr32(cd, 0); wr32(cd, local_off);
        cd += f.name;
    }
    const std::uint32_t cd_off = static_cast<std::uint32_t>(out.size());
    out += cd;
    wr32(out, 0x06054b50U); wr16(out, 0); wr16(out, 0);
    wr16(out, static_cast<std::uint16_t>(files.size()));
    wr16(out, static_cast<std::uint16_t>(files.size()));
    wr32(out, static_cast<std::uint32_t>(cd.size())); wr32(out, cd_off); wr16(out, 0);
    return out;
}

void write_bytes(const std::filesystem::path& p, const std::string& bytes) {
    std::filesystem::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary);
    require(static_cast<bool>(f), "open write");
    f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    require(static_cast<bool>(f), "write bytes");
}

std::string extract_between(const std::string& s, std::string_view open, std::string_view close, std::size_t from = 0) {
    const auto a = s.find(open, from);
    if (a == std::string::npos) return {};
    const auto b = s.find(close, a + open.size());
    if (b == std::string::npos) return {};
    return s.substr(a + open.size(), b - (a + open.size()));
}

std::size_t count_occurrences(const std::string& s, std::string_view needle) {
    std::size_t count = 0, pos = 0;
    while ((pos = s.find(needle, pos)) != std::string::npos) { ++count; pos += needle.size(); }
    return count;
}

} // namespace

std::string make_epub(const std::string& title, const std::string& author, const std::string& lang,
                      const std::string& id, const std::string& cover_name, const std::string& cover_mime,
                      const std::string& cover_bytes, bool epub3_cover = true, std::size_t stored_bytes = 0) {
    std::vector<ZipInput> files;
    files.push_back({"mimetype", "application/epub+zip", false});
    files.push_back({"META-INF/container.xml",
        "<?xml version=\"1.0\"?><container version=\"1.0\" xmlns=\"urn:oasis:names:tc:opendocument:xmlns:container\">"
        "<rootfiles><rootfile full-path=\"OEBPS/content.opf\" media-type=\"application/oebps-package+xml\"/></rootfiles>"
        "</container>", true});
    std::string opf = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<package xmlns=\"http://www.idpf.org/2007/opf\" version=\"3.0\">"
        "<metadata xmlns:dc=\"http://purl.org/dc/elements/1.1/\">";
    if (!title.empty()) opf += "<dc:title>" + title + "</dc:title>";
    if (!author.empty()) opf += "<dc:creator>" + author + "</dc:creator>";
    if (!lang.empty()) opf += "<dc:language>" + lang + "</dc:language>";
    if (!id.empty()) opf += "<dc:identifier>" + id + "</dc:identifier>";
    if (!cover_name.empty() && !epub3_cover) opf += "<meta name=\"cover\" content=\"cov-item\"/>";
    opf += "</metadata><manifest><item id=\"ch1\" href=\"ch1.xhtml\" media-type=\"application/xhtml+xml\"/>";
    if (!cover_name.empty()) {
        opf += "<item id=\"cov-item\" href=\"" + cover_name + "\" media-type=\"" + cover_mime + "\"";
        if (epub3_cover) opf += " properties=\"cover-image\"";
        opf += "/>";
        files.push_back({"OEBPS/" + cover_name, cover_bytes, true});
    }
    opf += "</manifest><spine><itemref idref=\"ch1\"/></spine></package>";
    files.push_back({"OEBPS/content.opf", opf, true});
    files.push_back({"OEBPS/ch1.xhtml", "<html xmlns=\"http://www.w3.org/1999/xhtml\"><body><p>Hello world.</p></body></html>", true});
    if (stored_bytes != 0) files.push_back({"OEBPS/padding.bin", std::string(stored_bytes, 'x'), false});
    return make_zip(files);
}

#ifdef __linux__
std::uint64_t logical_bytes_read() {
    std::ifstream io("/proc/self/io");
    std::string key;
    std::uint64_t value = 0;
    require(static_cast<bool>(io >> key >> value) && key == "rchar:", "Linux rchar counter");
    return value;
}
#endif

int main() {
    const std::string bearer_hdr = "Authorization: Bearer " + std::string(kToken) + "\r\n";
    const std::string basic_hdr = "Authorization: Basic " + base64_encode("reader:" + std::string(kToken)) + "\r\n";

    // 1. Disabled by default -> 404 when off, capabilities omits "opds"
    {
        TestServer srv(kToken);
        const auto [h1, b1] = split_http(http_exchange(srv.gateway.port(),
            "GET /v1/opds/catalog.xml HTTP/1.1\r\nHost: 127.0.0.1\r\n" + bearer_hdr + "\r\n"));
        require(h1.find("404 Not Found") != std::string::npos, "disabled catalog must return 404");

        const auto [h2, b2] = split_http(http_exchange(srv.gateway.port(),
            "GET /v1/opds/catalog.xml HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n"));
        require(h2.find("401 Unauthorized") != std::string::npos, "unauth disabled catalog must return 401");

        const auto [hc, bc] = split_http(http_exchange(srv.gateway.port(),
            "GET /v1/capabilities HTTP/1.1\r\nHost: 127.0.0.1\r\n" + bearer_hdr + "\r\n"));
        require(hc.find("200 OK") != std::string::npos, "capabilities 200");
        const auto caps = nlohmann::json::parse(bc);
        require(!caps.contains("opds"), "disabled capabilities must omit opds");
    }

    const auto temp_root = std::filesystem::temp_directory_path() /
        ("holos_opds_test_" + std::to_string(::getpid()));
    struct Cleanup {
        std::filesystem::path p;
        ~Cleanup() { std::error_code ec; std::filesystem::remove_all(p, ec); }
    } cleanup{temp_root};
    const auto empty_dir = temp_root / "empty";
    const auto lib_dir = temp_root / "library";
    const auto outside_dir = temp_root / "outside";
    std::filesystem::create_directories(empty_dir);
    std::filesystem::create_directories(lib_dir);
    std::filesystem::create_directories(outside_dir);

    // 2. Empty directory -> valid Atom 1.2 feed with 0 entries
    {
        holos::AudioAddonEngines addons;
        addons.opds_catalog = std::make_shared<holos::OpdsCatalog>(empty_dir);
        TestServer srv(kToken, std::move(addons));
        const auto [h, b] = split_http(http_exchange(srv.gateway.port(),
            "GET /v1/opds/catalog.xml HTTP/1.1\r\nHost: 127.0.0.1\r\n" + bearer_hdr + "\r\n"));
        require(h.find("200 OK") != std::string::npos, "empty catalog 200");
        require(h.find("application/atom+xml") != std::string::npos, "atom content type");
        require(b.find("<feed xmlns=\"http://www.w3.org/2005/Atom\"") != std::string::npos, "atom root");
        require(count_occurrences(b, "<entry>") == 0, "empty catalog 0 entries");
        require(b.find("rel=\"next\"") == std::string::npos, "empty catalog no next");
        require(b.find("rel=\"previous\"") == std::string::npos, "empty catalog no prev");
    }

    // Populate synthetic library:
    // - Book A: full metadata + EPUB3 PNG cover
    // - Book B: duplicate title ("Shared Novel"), edition 1 + EPUB2 JPEG cover
    // - Book C: duplicate title ("Shared Novel"), edition 2 (no cover)
    // - Book D: missing metadata (no OPF) -> filename fallback "fallback_book"
    // - Symlink escaping root -> must be skipped
    const std::string png_bytes = std::string("\x89PNG\r\n\x1a\nFAKEPNGDATA", 19);
    const std::string jpg_bytes = std::string("\xff\xd8\xff\xe0" "FAKEJPGDATA\xff\xd9", 17);
    const std::string epub_a = make_epub("Alpha &amp; Omega", "Lesya Ukrainka", "uk", "urn:isbn:1111", "cover.png", "image/png", png_bytes, true);
    const std::string epub_b = make_epub("Shared Novel", "Author One", "en", "urn:ed:1999", "cover.jpg", "image/jpeg", jpg_bytes, false);
    const std::string epub_c = make_epub("Shared Novel", "Author One", "en", "urn:ed:2024", "", "", "");
    const std::string epub_d = make_zip({{"mimetype", "application/epub+zip", false}, {"note.txt", "no opf here", true}});
    const std::string epub_out = make_epub("Escaped Secret", "Hacker", "en", "urn:secret", "", "", "");

    write_bytes(lib_dir / "alpha.epub", epub_a);
    write_bytes(lib_dir / "ed1" / "shared.epub", epub_b);
    write_bytes(lib_dir / "ed2" / "shared.epub", epub_c);
    write_bytes(lib_dir / "fallback_book.epub", epub_d);
    write_bytes(outside_dir / "secret.epub", epub_out);
    std::filesystem::create_symlink(outside_dir / "secret.epub", lib_dir / "escape.epub");

    holos::AudioAddonEngines addons;
    addons.opds_catalog = std::make_shared<holos::OpdsCatalog>(lib_dir);
    TestServer srv(kToken, std::move(addons));
    const auto port = srv.gateway.port();

    // 3. Auth boundary: missing auth -> 401, wrong Bearer/Basic -> 401, valid Bearer & Basic -> 200,
    //    and non-OPDS endpoint rejects Basic auth.
    {
        const auto [h_no, b_no] = split_http(http_exchange(port, "GET /v1/opds/catalog.xml HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n"));
        require(h_no.find("401 Unauthorized") != std::string::npos, "missing auth -> 401");
        require(h_no.find("application/opds-authentication+json") != std::string::npos, "401 returns OPDS auth doc mime");
        require(h_no.find("Basic realm=") != std::string::npos, "www-authenticate advertises Basic");
        require(b_no.find("http://opds-spec.org/auth/basic") != std::string::npos, "401 body advertises basic auth flow");

        const auto [h_bad, _2] = split_http(http_exchange(port,
            "GET /v1/opds/catalog.xml HTTP/1.1\r\nHost: 127.0.0.1\r\nAuthorization: Basic " +
            base64_encode("reader:WRONG_PASSWORD") + "\r\n\r\n"));
        require(h_bad.find("401 Unauthorized") != std::string::npos, "wrong Basic password -> 401");

        const auto [h_basic_ok, b_basic_ok] = split_http(http_exchange(port,
            "GET /v1/opds/catalog.xml HTTP/1.1\r\nHost: 127.0.0.1\r\n" + basic_hdr + "\r\n"));
        require(h_basic_ok.find("200 OK") != std::string::npos, "valid Basic auth -> 200 on OPDS");
        require(b_basic_ok.find("Escaped Secret") == std::string::npos, "escaping symlink must be ignored");

        const auto [h_cap_basic, _3] = split_http(http_exchange(port,
            "GET /v1/capabilities HTTP/1.1\r\nHost: 127.0.0.1\r\n" + basic_hdr + "\r\n"));
        require(h_cap_basic.find("401 Unauthorized") != std::string::npos, "non-OPDS endpoint must reject Basic");
    }

    // 4. 2-page pagination (4 books total, page_size=2 -> 2 pages)
    const auto [hp1, p1] = split_http(http_exchange(port,
        "GET /v1/opds/catalog.xml?page=1&page_size=2 HTTP/1.1\r\nHost: 127.0.0.1\r\n" + bearer_hdr + "\r\n"));
    require(hp1.find("200 OK") != std::string::npos, "page 1 200");
    require(count_occurrences(p1, "<entry>") == 2, "page 1 has 2 entries");
    require(p1.find("rel=\"next\"") != std::string::npos && p1.find("page=2") != std::string::npos, "page 1 has next");
    require(p1.find("rel=\"previous\"") == std::string::npos, "page 1 has no previous");
    require(p1.find("<title>Alpha &amp; Omega</title>") != std::string::npos, "alpha title escaped");
    require(p1.find("<author><name>Lesya Ukrainka</name></author>") != std::string::npos, "alpha author");
    require(p1.find("<dc:language>uk</dc:language>") != std::string::npos, "alpha language");
    require(p1.find("<dc:identifier>urn:isbn:1111</dc:identifier>") != std::string::npos, "alpha identifier");
    require(p1.find("<title>fallback_book</title>") != std::string::npos, "missing metadata fallback title");

    const auto [hp2, p2] = split_http(http_exchange(port,
        "GET /v1/opds/catalog.xml?page=2&page_size=2 HTTP/1.1\r\nHost: 127.0.0.1\r\n" + bearer_hdr + "\r\n"));
    require(hp2.find("200 OK") != std::string::npos, "page 2 200");
    require(count_occurrences(p2, "<entry>") == 2, "page 2 has 2 entries");
    require(p2.find("rel=\"previous\"") != std::string::npos && p2.find("page=1") != std::string::npos, "page 2 has previous");
    require(p2.find("rel=\"next\"") == std::string::npos, "page 2 has no next");

    // 5. Duplicate title / different edition handling on page 2
    require(count_occurrences(p2, "<title>Shared Novel</title>") == 2, "both duplicate title editions present");
    require(p2.find("Edition: urn:ed:1999") != std::string::npos, "edition 1999 disambiguated");
    require(p2.find("Edition: urn:ed:2024") != std::string::npos, "edition 2024 disambiguated");
    const auto ed1_pos = p2.find("urn:ed:1999");
    const auto ed2_pos = p2.find("urn:ed:2024");
    const auto ed1_dl = extract_between(p2, "rel=\"http://opds-spec.org/acquisition\" href=\"", "\"", ed1_pos);
    const auto ed2_dl = extract_between(p2, "rel=\"http://opds-spec.org/acquisition\" href=\"", "\"", ed2_pos);
    require(!ed1_dl.empty() && !ed2_dl.empty() && ed1_dl != ed2_dl, "duplicate editions have distinct acquisition URLs");

    const auto [hd1, bd1] = split_http(http_exchange(port, "GET " + ed1_dl + " HTTP/1.1\r\nHost: 127.0.0.1\r\n" + basic_hdr + "\r\n"));
    const auto [hd2, bd2] = split_http(http_exchange(port, "GET " + ed2_dl + " HTTP/1.1\r\nHost: 127.0.0.1\r\n" + basic_hdr + "\r\n"));
    require(hd1.find("200 OK") != std::string::npos && hd1.find("application/epub+zip") != std::string::npos, "ed1 download 200");
    require(bd1 == epub_b, "ed1 exact EPUB bytes");
    require(hd1.find("X-Holos-Content-SHA256: " + sha256_hex(epub_b)) != std::string::npos, "ed1 sha256 header");
    require(hd2.find("200 OK") != std::string::npos && bd2 == epub_c, "ed2 exact EPUB bytes");

    // 6. Cover endpoints (PNG for Alpha, JPEG for ed1, 404 for fallback_book without cover)
    const auto alpha_cov = extract_between(p1, "rel=\"http://opds-spec.org/image\" href=\"", "\"");
    require(!alpha_cov.empty(), "alpha cover link present");
    const auto [hcov1, bcov1] = split_http(http_exchange(port, "GET " + alpha_cov + " HTTP/1.1\r\nHost: 127.0.0.1\r\n" + bearer_hdr + "\r\n"));
    require(hcov1.find("200 OK") != std::string::npos && hcov1.find("Content-Type: image/png") != std::string::npos, "alpha PNG cover 200");
    require(bcov1 == png_bytes, "alpha PNG bytes exact");

    const auto ed1_cov = extract_between(p2, "rel=\"http://opds-spec.org/image\" href=\"", "\"");
    require(!ed1_cov.empty(), "ed1 cover link present");
    const auto [hcov2, bcov2] = split_http(http_exchange(port, "GET " + ed1_cov + " HTTP/1.1\r\nHost: 127.0.0.1\r\n" + bearer_hdr + "\r\n"));
    require(hcov2.find("200 OK") != std::string::npos && hcov2.find("Content-Type: image/jpeg") != std::string::npos, "ed1 JPEG cover 200");
    require(bcov2 == jpg_bytes, "ed1 JPEG bytes exact");

    const auto fb_pos = p1.find("fallback_book");
    const auto fb_id = extract_between(p1, "href=\"/v1/opds/books/", "/download", fb_pos);
    require(!fb_id.empty(), "fallback book id");
    const auto [hcov_miss, _4] = split_http(http_exchange(port,
        "GET /v1/opds/books/" + fb_id + "/cover HTTP/1.1\r\nHost: 127.0.0.1\r\n" + bearer_hdr + "\r\n"));
    require(hcov_miss.find("404 Not Found") != std::string::npos, "missing cover returns 404");

    // 7. Path traversal & invalid query rejection
    const auto [htrav, _5] = split_http(http_exchange(port,
        "GET /v1/opds/books/..%2F..%2Fetc%2Fpasswd/download HTTP/1.1\r\nHost: 127.0.0.1\r\n" + bearer_hdr + "\r\n"));
    require(htrav.find("404 Not Found") != std::string::npos, "path traversal returns 404");
    const auto [hbadq, _6] = split_http(http_exchange(port,
        "GET /v1/opds/catalog.xml?page=0 HTTP/1.1\r\nHost: 127.0.0.1\r\n" + bearer_hdr + "\r\n"));
    require(hbadq.find("400 Bad Request") != std::string::npos, "page=0 returns 400");

    // 8. Legacy TTS endpoints & capabilities opds descriptor
    const auto [hcap, bcap] = split_http(http_exchange(port,
        "GET /v1/capabilities HTTP/1.1\r\nHost: 127.0.0.1\r\n" + bearer_hdr + "\r\n"));
    require(hcap.find("200 OK") != std::string::npos, "capabilities 200");
    const auto caps = nlohmann::json::parse(bcap);
    require(caps["opds"]["catalog"] == "/v1/opds/catalog.xml", "capabilities advertises opds");
    const std::string synth_body = "{\"text\":\"Привіт\"}";
    const auto [hsyn, _7] = split_http(http_exchange(port,
        "POST /v1/synthesize HTTP/1.1\r\nHost: 127.0.0.1\r\n" + bearer_hdr +
        "Content-Type: application/json\r\nContent-Length: " + std::to_string(synth_body.size()) +
        "\r\n\r\n" + synth_body));
    require(hsyn.find("200 OK") != std::string::npos && hsyn.find("audio/pcm") != std::string::npos, "legacy synthesize unaffected");


    // 9. S81, S82, S85, S87, S95, S100 regression coverage
    {
        const auto tmp = std::filesystem::temp_directory_path() / ("holos-opds-reg-" + std::to_string(::getpid()));
        std::filesystem::remove_all(tmp);
        std::filesystem::create_directories(tmp);
        auto write_bytes = [](const std::filesystem::path& f, const std::string& b) {
            std::ofstream out(f, std::ios::binary);
            out.write(b.data(), static_cast<std::streamsize>(b.size()));
        };
        auto build_epub = [&](const std::string& title, const std::string& extra_ids,
                              const std::string& cover_href = "", const std::string& cover_zip = "",
                              const std::string& cover_data = "") {
            const std::string container =
                "<?xml version=\"1.0\"?><container version=\"1.0\" xmlns=\"urn:oasis:names:tc:opendocument:xmlns:container\">"
                "<rootfiles><rootfile full-path=\"OEBPS/content.opf\" media-type=\"application/oebps-package+xml\"/></rootfiles></container>";
            std::string manifest_cover;
            if (!cover_href.empty()) {
                manifest_cover = "<item id=\"cov\" href=\"" + cover_href + "\" media-type=\"image/png\" properties=\"cover-image\"/>";
            }
            const std::string opf =
                "<?xml version=\"1.0\"?><package version=\"3.0\" unique-identifier=\"pub\" xmlns=\"http://www.idpf.org/2007/opf\">"
                "<metadata xmlns:dc=\"http://purl.org/dc/elements/1.1/\">"
                "<dc:title>" + title + "</dc:title>" + extra_ids + "</metadata>"
                "<manifest>" + manifest_cover + "</manifest><spine/></package>";
            std::vector<ZipInput> files{
                {"META-INF/container.xml", container, false},
                {"OEBPS/content.opf", opf, false},
            };
            if (!cover_zip.empty()) files.push_back({cover_zip, cover_data, false});
            return make_zip(files);
        };

        // S85: unique-identifier selects primary dc:identifier even when secondary comes first
        write_bytes(tmp / "ed_a.epub", build_epub("Shared Book",
            "<dc:identifier id=\"series\">urn:example:shared</dc:identifier><dc:identifier id=\"pub\">urn:example:ed-a</dc:identifier>"));
        write_bytes(tmp / "ed_b.epub", build_epub("Shared Book",
            "<dc:identifier id=\"series\">urn:example:shared</dc:identifier><dc:identifier id=\"pub\">urn:example:ed-b</dc:identifier>"));

        // S100: literal '#' and '%20' in cover ZIP member names
        const std::string png_bytes = "\x89PNG\r\n\x1a\nLITERALCOVER";
        write_bytes(tmp / "cov_hash.epub", build_epub("Cover Hash",
            "<dc:identifier id=\"pub\">urn:cov:hash</dc:identifier>",
            "art/cover%20%231.png", "OEBPS/art/cover #1.png", png_bytes));
        write_bytes(tmp / "cov_pct.epub", build_epub("Cover Pct",
            "<dc:identifier id=\"pub\">urn:cov:pct</dc:identifier>",
            "art/cover%2520art.png", "OEBPS/art/cover%20art.png", png_bytes));

        holos::OpdsCatalog cat(tmp);
        const std::string feed1 = cat.render_feed(1, 20);
        require(feed1.find("Edition: urn:example:ed-a") != std::string::npos, "S85 primary id ed-a");
        require(feed1.find("Edition: urn:example:ed-b") != std::string::npos, "S85 primary id ed-b");
        require(feed1.find("Edition: urn:example:shared") == std::string::npos, "S85 must not use secondary id");

        const auto hash_pos = feed1.find("Cover Hash");
        const auto hash_id = extract_between(feed1, "href=\"/v1/opds/books/", "/cover?edition=", hash_pos);
        require(!hash_id.empty(), "S100 hash cover link advertised");
        const auto hash_cov = cat.read_cover(hash_id);
        require(hash_cov && hash_cov->bytes == png_bytes, "S100 hash cover bytes match");

        const auto pct_pos = feed1.find("Cover Pct");
        const auto pct_id = extract_between(feed1, "href=\"/v1/opds/books/", "/cover?edition=", pct_pos);
        require(!pct_id.empty(), "S100 percent cover link advertised");
        const auto pct_cov = cat.read_cover(pct_id);
        require(pct_cov && pct_cov->bytes == png_bytes, "S100 percent cover bytes match");

        // S82 & S95: same-second, same-size atomic replacement invalidates metadata cache AND keeps open-fd download consistent
        const auto rep_path = tmp / "replace_me.epub";
        const std::string epub_v1 = build_epub("Edition AAA", "<dc:identifier id=\"pub\">urn:rep:1</dc:identifier>");
        const std::string epub_v2 = build_epub("Edition BBB", "<dc:identifier id=\"pub\">urn:rep:2</dc:identifier>");
        require(epub_v1.size() == epub_v2.size(), "S82/S95 equal-size fixture");
        write_bytes(rep_path, epub_v1);
        const std::string f_before = cat.render_feed(1, 20);
        require(f_before.find("Edition AAA") != std::string::npos, "S82 initial Edition AAA");
        const auto rep_pos = f_before.find("Edition AAA");
        const auto rep_id = extract_between(f_before, "href=\"/v1/opds/books/", "/download", rep_pos);
        const auto dl_v1 = cat.resolve_download(rep_id);
        require(dl_v1 && dl_v1->open_fd && *dl_v1->open_fd >= 0, "S95 open_fd snapshot");

        // Atomically replace file on disk AFTER resolve_download!
        write_bytes(tmp / ".replace_me.tmp", epub_v2);
        std::filesystem::rename(tmp / ".replace_me.tmp", rep_path);

        // S95: reading from dl_v1->open_fd MUST still yield epub_v1 bytes matching dl_v1->sha256_hex!
        std::string streamed(dl_v1->file_size, '\0');
        std::size_t off = 0;
        while (off < streamed.size()) {
            const ssize_t n = ::read(*dl_v1->open_fd, streamed.data() + off, streamed.size() - off);
            require(n > 0, "S95 read snapshot fd");
            off += static_cast<std::size_t>(n);
        }
        require(streamed == epub_v1, "S95 open_fd streamed bytes match resolved snapshot");

        // S82: next feed scan on same OpdsCatalog immediately sees Edition BBB despite equal size & same second!
        const std::string f_after = cat.render_feed(1, 20);
        require(f_after.find("Edition BBB") != std::string::npos, "S82 cache invalidated on atomic replacement");
        require(f_after.find("Edition AAA") == std::string::npos, "S82 stale title evicted");

        // S87: snapshot-pinned pagination stays consistent across mid-browse removal
        const auto tmp87 = std::filesystem::temp_directory_path() / ("holos-opds-s87-" + std::to_string(::getpid()));
        std::filesystem::remove_all(tmp87);
        std::filesystem::create_directories(tmp87);
        for (int i = 1; i <= 41; ++i) {
            char buf[32];
            std::snprintf(buf, sizeof(buf), "Book %02d", i);
            write_bytes(tmp87 / (std::string("b") + std::to_string(i) + ".epub"),
                        build_epub(buf, "<dc:identifier id=\"pub\">urn:b:" + std::to_string(i) + "</dc:identifier>"));
        }
        holos::OpdsCatalog cat87(tmp87);
        const std::string fp1 = cat87.render_feed(1, 20);
        const std::string rev = extract_between(fp1, "&amp;rev=", "\"", fp1.find("rel=\"next\""));
        require(rev.size() == 16, "S87 next link carries 16-hex rev");
        // Remove Book 01 between page 1 and page 2
        std::filesystem::remove(tmp87 / "b1.epub");
        const auto fp2 = cat87.render_feed_revision(2, 20, rev);
        require(fp2.has_value(), "S87 page 2 with rev succeeds");
        require(fp2->find("Book 21") != std::string::npos, "S87 Book 21 is NOT skipped after removing Book 01");
        require(fp2->find("rel=\"next\"") != std::string::npos, "S87 page 3 still linked");
        require(!cat87.render_feed_revision(2, 20, "0000000000000000").has_value(), "S87 unknown rev rejected");

        // S107: Recreating OpdsCatalog (restart) with the same book count must NEVER reuse a pre-restart rev token
        {
            holos::OpdsCatalog cat107_before(tmp87);
            const std::string before_p1 = cat107_before.render_feed(1, 20);
            const std::string before_rev = extract_between(before_p1, "&amp;rev=", "\"", before_p1.find("rel=\"next\""));
            require(before_rev.size() == 16, "S107 pre-restart rev present");

            holos::OpdsCatalog cat107_after(tmp87);
            const std::string after_p1 = cat107_after.render_feed(1, 20);
            const std::string after_rev = extract_between(after_p1, "&amp;rev=", "\"", after_p1.find("rel=\"next\""));
            require(after_rev.size() == 16, "S107 post-restart rev present");
            require(before_rev != after_rev, "S107 restarted catalog must generate distinct rev token");
            require(!cat107_after.render_feed_revision(2, 20, before_rev).has_value(),
                    "S107 pre-restart rev stays expired (410) even after fresh page 1 visit");
            require(cat107_after.render_feed_revision(2, 20, after_rev).has_value(),
                    "S107 post-restart rev remains usable");
        }

        // S109: Pinned OPDS snapshot acquisitions bind to the advertised EPUB edition over HTTP
        {
            const auto tmp109 = std::filesystem::temp_directory_path() / ("holos-opds-s109-" + std::to_string(::getpid()));
            std::filesystem::remove_all(tmp109);
            std::filesystem::create_directories(tmp109);
            const std::string book_a = build_epub("Alpha First", "<dc:identifier id=\"pub\">urn:s109:a</dc:identifier>");
            const std::string epub_ed_a = build_epub("Zeta Edition A", "<dc:identifier id=\"pub\">urn:s109:ed:a</dc:identifier>",
                "cover.png", "OEBPS/cover.png", png_bytes);
            const std::string epub_ed_b = build_epub("Zeta Edition B Longer Title", "<dc:identifier id=\"pub\">urn:s109:ed:b-longer</dc:identifier>");
            const std::string epub_ed_c = build_epub("Zeta Edition C Longer Title", "<dc:identifier id=\"pub\">urn:s109:ed:c-longer</dc:identifier>");
            require(epub_ed_a.size() != epub_ed_b.size(), "S109 different-length fixture");
            require(epub_ed_b.size() == epub_ed_c.size(), "S109 identical-length fixture");

            write_bytes(tmp109 / "alpha.epub", book_a);
            const auto zeta_path = tmp109 / "zeta.epub";
            write_bytes(zeta_path, epub_ed_a);

            holos::AudioAddonEngines addons109;
            addons109.opds_catalog = std::make_shared<holos::OpdsCatalog>(tmp109);
            const std::string tok109 = "s109-opds-edition-token-0123456789abcdef";
            TestServer srv109(tok109, std::move(addons109));
            const std::uint16_t port109 = srv109.gateway.port();
            const std::string auth109 = "Authorization: Bearer " + tok109 + "\r\n";

            // 1. Open page 1 (page_size=1) and grab pinned next link
            const auto [hp1, bp1] = split_http(http_exchange(port109,
                "GET /v1/opds/catalog.xml?page=1&page_size=1 HTTP/1.1\r\nHost: 127.0.0.1\r\n" + auth109 + "\r\n"));
            require(hp1.find("200 OK") != std::string::npos, "S109 page 1 200");
            std::string next_href = extract_between(bp1, "rel=\"next\" href=\"", "\"");
            for (std::size_t pos = 0; (pos = next_href.find("&amp;", pos)) != std::string::npos;) {
                next_href.replace(pos, 5, "&");
            }
            require(!next_href.empty(), "S109 pinned next link present");

            // 2. Replace zeta.epub with different-length Edition B before following pinned next link
            write_bytes(tmp109 / ".zeta.tmp", epub_ed_b);
            std::filesystem::rename(tmp109 / ".zeta.tmp", zeta_path);

            const auto [hp2, bp2] = split_http(http_exchange(port109,
                "GET " + next_href + " HTTP/1.1\r\nHost: 127.0.0.1\r\n" + auth109 + "\r\n"));
            require(hp2.find("200 OK") != std::string::npos, "S109 pinned page 2 200");
            require(bp2.find("Zeta Edition A") != std::string::npos, "S109 pinned page 2 advertises Edition A");
            const std::string acq_a = extract_between(bp2, "rel=\"http://opds-spec.org/acquisition\" href=\"", "\"");
            const auto old_cover = extract_between(bp2, "rel=\"http://opds-spec.org/image\" href=\"", "\"");
            const auto old_edition = extract_between(bp2, "/cover?edition=", "\"");
            require(holos::OpdsCatalog::valid_sha256_hex(old_edition) &&
                    acq_a.ends_with("?edition=" + old_edition), "unread stale edition advertises no replacement digest");
            const auto [hc_stale_a, bc_stale_a] = split_http(http_exchange(port109,
                "GET " + old_cover + " HTTP/1.1\r\nHost: 127.0.0.1\r\n" + auth109 + "\r\n"));
            require(hc_stale_a.find("410 Gone") != std::string::npos &&
                    bc_stale_a.find("opds_edition_changed") != std::string::npos, "unread stale artwork is unavailable");

            // 3. Downloading stale Edition A URL MUST return 410 opds_edition_changed
            const auto [hd_stale_a, bd_stale_a] = split_http(http_exchange(port109,
                "GET " + acq_a + " HTTP/1.1\r\nHost: 127.0.0.1\r\n" + auth109 + "\r\n"));
            require(hd_stale_a.find("410 Gone") != std::string::npos, "S109 stale different-length acquisition returns 410");
            require(bd_stale_a.find("opds_edition_changed") != std::string::npos, "S109 stale error code opds_edition_changed");

            // 4. Refresh feed to get Edition B's acquisition URL, then replace with identical-length Edition C
            const auto [hf_b, bf_b] = split_http(http_exchange(port109,
                "GET /v1/opds/catalog.xml?page=1&page_size=20 HTTP/1.1\r\nHost: 127.0.0.1\r\n" + auth109 + "\r\n"));
            require(hf_b.find("200 OK") != std::string::npos && bf_b.find("Zeta Edition B") != std::string::npos, "S109 refreshed feed shows Edition B");
            const std::string acq_b = extract_between(bf_b, "rel=\"http://opds-spec.org/acquisition\" href=\"", "\"", bf_b.find("Zeta Edition B"));
            require(acq_b.ends_with("?sha256=" + sha256_hex(epub_ed_b)), "current edition advertises its EPUB digest");

            write_bytes(tmp109 / ".zeta.tmp", epub_ed_c);
            std::filesystem::rename(tmp109 / ".zeta.tmp", zeta_path);

            const auto [hd_stale_b, bd_stale_b] = split_http(http_exchange(port109,
                "GET " + acq_b + " HTTP/1.1\r\nHost: 127.0.0.1\r\n" + auth109 + "\r\n"));
            require(hd_stale_b.find("410 Gone") != std::string::npos, "S109 stale identical-length acquisition returns 410");
            require(bd_stale_b.find("opds_edition_changed") != std::string::npos, "S109 identical-length stale error code");

            // 5. Refresh feed and acquire Edition C normally
            const auto [hf_c, bf_c] = split_http(http_exchange(port109,
                "GET /v1/opds/catalog.xml?page=1&page_size=20 HTTP/1.1\r\nHost: 127.0.0.1\r\n" + auth109 + "\r\n"));
            require(hf_c.find("200 OK") != std::string::npos && bf_c.find("Zeta Edition C") != std::string::npos, "S109 refreshed feed shows Edition C");
            const std::string acq_c = extract_between(bf_c, "rel=\"http://opds-spec.org/acquisition\" href=\"", "\"", bf_c.find("Zeta Edition C"));
            require(acq_c.ends_with("?sha256=" + sha256_hex(epub_ed_c)), "refresh advertises replacement EPUB digest");
            const auto [hd_c, bd_c] = split_http(http_exchange(port109,
                "GET " + acq_c + " HTTP/1.1\r\nHost: 127.0.0.1\r\n" + auth109 + "\r\n"));
            require(hd_c.find("200 OK") != std::string::npos && bd_c == epub_ed_c, "S109 refreshed Edition C downloads cleanly");

            // 6. Backward-compatible unpinned /download (no sha256 query) still streams current Edition C
            const std::string unpinned = acq_c.substr(0, acq_c.find('?'));
            const auto [hd_unp, bd_unp] = split_http(http_exchange(port109,
                "GET " + unpinned + " HTTP/1.1\r\nHost: 127.0.0.1\r\n" + auth109 + "\r\n"));
            require(hd_unp.find("200 OK") != std::string::npos && bd_unp == epub_ed_c, "S109 unpinned download serves current edition");

            // 7. Malformed sha256 query returns 400
            const auto [hd_bad, _bad] = split_http(http_exchange(port109,
                "GET " + unpinned + "?sha256=not-a-hex-digest HTTP/1.1\r\nHost: 127.0.0.1\r\n" + auth109 + "\r\n"));
            require(hd_bad.find("400 Bad Request") != std::string::npos, "S109 malformed sha256 returns 400");

            std::filesystem::remove_all(tmp109);
        }
        // S81: 501-book library exposes all 501 books across pages
        const auto tmp81 = std::filesystem::temp_directory_path() / ("holos-opds-s81-" + std::to_string(::getpid()));
        std::filesystem::remove_all(tmp81);
        std::filesystem::create_directories(tmp81);
        const std::string tiny_epub = build_epub("T", "<dc:identifier id=\"pub\">urn:t</dc:identifier>");
        for (int i = 1; i <= 501; ++i) {
            char fname[32];
            std::snprintf(fname, sizeof(fname), "book_%03d.epub", i);
            write_bytes(tmp81 / fname, tiny_epub);
        }
        holos::OpdsCatalog cat81(tmp81);
        const std::string p5 = cat81.render_feed(5, 100);
        require(p5.find("rel=\"next\"") != std::string::npos, "S81 page 5 of 501 has next link");
        const std::string p6 = cat81.render_feed(6, 100);
        require(p6.find("<entry>") != std::string::npos, "S81 page 6 has 501st entry");

        std::filesystem::remove_all(tmp);
        std::filesystem::remove_all(tmp87);
        std::filesystem::remove_all(tmp81);
    }

    // The full-size and thumbnail URLs stay bound to already observed pages even for a
    // same-size, same-title replacement with the exact same last-write timestamp.
    {
        const auto covers = temp_root / "cover-editions";
        const auto path = covers / "zulu.epub";
        const std::string art_a = "\x89PNG\r\n\x1a\nAAAA";
        const std::string art_b = "\x89PNG\r\n\x1a\nZZZZ";
        const auto book_a = make_epub("Zulu", "", "", "edition", "art.png", "image/png", art_a);
        const auto book_b = make_epub("Zulu", "", "", "edition", "art.png", "image/png", art_b);
        require(book_a.size() == book_b.size() && book_a != book_b, "same-size artwork fixture");
        write_bytes(covers / "alpha.epub", epub_a);
        write_bytes(path, book_a);
        const auto time = std::filesystem::last_write_time(path);

        holos::AudioAddonEngines cover_addons;
        auto catalog = std::make_shared<holos::OpdsCatalog>(covers);
        cover_addons.opds_catalog = catalog;
        TestServer cover_server(kToken, std::move(cover_addons));
        const auto request = [&](const std::string& href) {
            return split_http(http_exchange(cover_server.gateway.port(),
                "GET " + href + " HTTP/1.1\r\nHost: 127.0.0.1\r\n" + bearer_hdr + "\r\n"));
        };
        const auto page1 = catalog->render_feed(1, 1);
        const auto rev = extract_between(page1, "&amp;rev=", "\"", page1.find("rel=\"next\""));
        const auto old_page = catalog->render_feed_revision(2, 1, rev);
        require(old_page.has_value(), "original cover page available");
        const auto image = [](const std::string& page) {
            return extract_between(page, "rel=\"http://opds-spec.org/image\" href=\"", "\"");
        };
        const auto thumbnail = [](const std::string& page) {
            return extract_between(page, "rel=\"http://opds-spec.org/image/thumbnail\" href=\"", "\"");
        };
        const auto download = [](const std::string& page) {
            return extract_between(page, "rel=\"http://opds-spec.org/acquisition\" href=\"", "\"");
        };
        const auto old_image = image(*old_page);
        const auto old_download = download(*old_page);
        require(old_image == thumbnail(*old_page) && old_image.find("/cover?edition=") != std::string::npos,
                "full-size and thumbnail links use the same edition-bound artwork");
        require(old_download.ends_with("?sha256=" + sha256_hex(book_a)), "observed page advertises original EPUB digest");
        const auto [before_head, before_body] = request(old_image);
        require(before_head.find("200 OK") != std::string::npos && before_body == art_a, "original artwork bytes");

        const auto replacement = covers / ".replacement";
        write_bytes(replacement, book_b);
        std::filesystem::last_write_time(replacement, time);
        std::filesystem::rename(replacement, path);
        require(std::filesystem::last_write_time(path) == time, "replacement preserves the exact timestamp");

        const auto new_page = catalog->render_feed(2, 1);
        const auto new_image = image(new_page);
        require(new_page.find("<title>Zulu</title>") != std::string::npos && new_image != old_image,
                "same-title refresh advertises a different artwork URL");
        require(catalog->render_feed_revision(2, 1, rev) == old_page, "observed page keeps its original links");
        const auto [stale_head, stale_body] = request(old_image);
        require(stale_head.find("410 Gone") != std::string::npos &&
                stale_body.find("opds_edition_changed") != std::string::npos, "old artwork never serves replacement bytes");
        const auto [stale_dl_head, stale_dl_body] = request(old_download);
        require(stale_dl_head.find("410 Gone") != std::string::npos &&
                stale_dl_body.find("opds_edition_changed") != std::string::npos, "observed acquisition stays stale");
        const auto [new_head, new_body] = request(new_image);
        require(new_head.find("200 OK") != std::string::npos && new_body == art_b, "fresh artwork shows the replacement");

        const auto legacy = new_image.substr(0, new_image.find('?'));
        const auto [legacy_head, legacy_body] = request(legacy);
        require(legacy_head.find("200 OK") != std::string::npos && legacy_body == art_b, "legacy artwork serves current cover");
        const auto token = extract_between(new_page, "/cover?edition=", "\"");
        require(request(legacy + "?edition=bad").first.find("400 Bad Request") != std::string::npos,
                "cover rejects malformed edition");
        require(request(new_image + "&edition=" + token).first.find("400 Bad Request") != std::string::npos,
                "cover rejects duplicate edition");
        require(request(download(new_page) + "&edition=" + token).first.find("400 Bad Request") != std::string::npos,
                "download rejects mixed digest and edition validators");
    }

    // An alias must not occupy a page or displace a real, same-title edition.
    {
        const auto aliases = temp_root / "aliases";
        write_bytes(aliases / "a.epub", epub_b);
        write_bytes(aliases / "b.epub", epub_c);
        auto deep_dir = aliases;
        for (std::size_t depth = 0; depth <= holos::OpdsCatalog::kMaxScanDepth; ++depth) deep_dir /= "deep";
        write_bytes(deep_dir / "hidden.epub", epub_out);
        std::filesystem::create_directory_symlink(deep_dir, aliases / "short");
        std::filesystem::create_symlink(outside_dir / "secret.epub", aliases / "outside.epub");

        const auto acquisition = [](const std::string& feed) {
            return extract_between(feed, "rel=\"http://opds-spec.org/acquisition\" href=\"", "\"");
        };
        holos::OpdsCatalog catalog(aliases);
        const auto original_a = acquisition(catalog.render_feed(1, 1));
        const auto original_b = acquisition(catalog.render_feed(2, 1));
        require(original_a.ends_with("?sha256=" + sha256_hex(epub_b)) &&
                original_b.ends_with("?sha256=" + sha256_hex(epub_c)), "same-title editions have distinct acquisitions");

        const auto alias = aliases / "favorites" / "alias.epub";
        std::filesystem::create_directory(alias.parent_path());
        std::filesystem::create_symlink("../a.epub", alias);
        const auto first = catalog.render_feed(1, 1);
        const auto rev = extract_between(first, "&amp;rev=", "\"", first.find("rel=\"next\""));
        require(acquisition(first) == original_a && !rev.empty(), "alias does not change canonical acquisition");

        std::filesystem::remove(alias);
        const auto second = catalog.render_feed_revision(2, 1, rev);
        require(second && acquisition(*second) == original_b && second->find("rel=\"next\"") == std::string::npos,
                "alias and directory symlinks add no pinned slots");
        require(acquisition(catalog.render_feed(2, 1)) == original_b &&
                count_occurrences(catalog.render_feed(1, 10), "<entry>") == 2,
                "removing alias leaves the same two selectable editions");
    }

#ifdef __linux__
    // rchar measures logical reads independently of page-cache warmth or storage speed.
    {
        constexpr std::size_t payload_size = 2 * 1024 * 1024;
        const auto budget = temp_root / "read-budget";
        std::string first_digest, second_digest;
        for (int i = 0; i < 8; ++i) {
            const auto volume = std::to_string(i);
            auto epub = make_epub("Volume " + volume, "", "", "volume:" + volume,
                "art.png", "image/png", png_bytes, true, payload_size);
            write_bytes(budget / (volume + ".epub"), epub);
            if (i == 0) first_digest = sha256_hex(epub);
            if (i == 1) second_digest = sha256_hex(epub);
        }

        holos::OpdsCatalog catalog(budget);
        auto before = logical_bytes_read();
        const auto first = catalog.render_feed(1, 1);
        auto read = logical_bytes_read() - before;
        require(read < 3 * 1024 * 1024, "cold first page reads at most one large EPUB body plus metadata");
        require(extract_between(first, "/download?sha256=", "\"") == first_digest,
                "cold page hashes the EPUB it actually advertises");
        const auto rev = extract_between(first, "&amp;rev=", "\"", first.find("rel=\"next\""));

        before = logical_bytes_read();
        const auto warm = catalog.render_feed(1, 1);
        read = logical_bytes_read() - before;
        require(read < 64 * 1024 && extract_between(warm, "/download?sha256=", "\"") == first_digest,
                "warm first page reuses the content digest");
        const auto later = catalog.render_feed_revision(2, 1, rev);
        require(later && later->find("Volume 1") != std::string::npos &&
                extract_between(*later, "/download?sha256=", "\"") == second_digest,
                "unchanged later page gets a content digest when requested");

        const auto id = extract_between(first, "urn:holos:opds:book:", "</id>");
        const auto edition = extract_between(first, "/cover?edition=", "\"");
        require(holos::OpdsCatalog::valid_book_id(id) && holos::OpdsCatalog::valid_sha256_hex(edition),
                "first page advertises an edition-bound cover");
        const holos::OpdsCatalog cover_only(budget);
        for (int i = 0; i < 2; ++i) {
            before = logical_bytes_read();
            const auto cover = cover_only.read_cover(id, edition);
            read = logical_bytes_read() - before;
            require(cover && cover->bytes == png_bytes && read < 256 * 1024,
                    "cold and warm cover requests read only the target ZIP metadata and artwork");
        }
    }

    // #125: Cold first-page render skips off-page cover payloads, handles oversized/corrupt covers,
    // and preserves EPUB 2 cover selection and stale-edition rejection.
    {
        const auto covers_budget = temp_root / "cover-read-budget";
        std::string large_cover = png_bytes;
        large_cover.resize(787508, 'C');
        std::string first_digest;
        for (int i = 1; i <= 64; ++i) {
            char fname[32];
            char title[32];
            std::snprintf(fname, sizeof(fname), "b%02d.epub", i);
            std::snprintf(title, sizeof(title), "Cover Book %02d", i);
            auto epub = make_epub(title, "", "", std::string("cov:") + std::to_string(i),
                "art.png", "image/png", large_cover, (i % 2 == 1), 0);
            write_bytes(covers_budget / fname, epub);
            if (i == 1) first_digest = sha256_hex(epub);
        }

        const holos::OpdsCatalog cold_covers(covers_budget);
        const auto before = logical_bytes_read();
        const auto page1 = cold_covers.render_feed(1, 1);
        const auto read = logical_bytes_read() - before;
        // 64 off-page 787 KB covers would exceed 50 MB if read; cold 1-entry page must stay tiny.
        require(read < 4 * 1024 * 1024, "#125 cold 1-entry page skips off-page cover payloads");
        require(extract_between(page1, "/download?sha256=", "\"") == first_digest,
                "#125 visible entry keeps exact acquisition digest");
        const auto id1 = extract_between(page1, "urn:holos:opds:book:", "</id>");
        const auto ed1 = extract_between(page1, "/cover?edition=", "\"");
        require(holos::OpdsCatalog::valid_sha256_hex(ed1), "#125 visible entry advertises edition-pinned cover");
        const auto cov1 = cold_covers.read_cover(id1, ed1);
        require(cov1 && cov1->bytes == large_cover, "#125 visible entry fetches exact cover");

        // EPUB 2 fallback, oversized cover exclusion, and corrupt cover handling.
        const auto edge_covers = temp_root / "cover-edge-cases";
        const std::string epub2_ok = make_epub("Epub2 Cover", "", "", "e2", "c2.png", "image/png", png_bytes, false);
        write_bytes(edge_covers / "e2.epub", epub2_ok);

        std::string oversized_cover = png_bytes;
        oversized_cover.resize(holos::OpdsCatalog::kMaxCoverBytes + 1, 'X');
        const std::string epub_oversized = make_epub("Oversized Cover", "", "", "e_big",
            "big.png", "image/png", oversized_cover, true);
        write_bytes(edge_covers / "big.epub", epub_oversized);

        // Build an EPUB whose cover entry has valid ZIP central directory bounds but corrupt deflate bytes.
        const std::string container =
            "<?xml version=\"1.0\"?><container version=\"1.0\" xmlns=\"urn:oasis:names:tc:opendocument:xmlns:container\">"
            "<rootfiles><rootfile full-path=\"OEBPS/content.opf\" media-type=\"application/oebps-package+xml\"/></rootfiles></container>";
        const std::string opf =
            "<?xml version=\"1.0\"?><package version=\"3.0\" xmlns=\"http://www.idpf.org/2007/opf\">"
            "<metadata xmlns:dc=\"http://purl.org/dc/elements/1.1/\"><dc:title>Corrupt Cover</dc:title></metadata>"
            "<manifest><item id=\"cov\" href=\"bad.png\" media-type=\"image/png\" properties=\"cover-image\"/></manifest>"
            "<spine/></package>";
        std::string corrupt_epub = make_zip({
            {"mimetype", "application/epub+zip", false},
            {"META-INF/container.xml", container, true},
            {"OEBPS/content.opf", opf, true},
            {"OEBPS/bad.png", "not-actually-deflate-payload-1234567890", true},
        });
        // Corrupt the stored payload bytes inside bad.png while keeping Central Directory intact.
        const auto bad_pos = corrupt_epub.find("OEBPS/bad.png");
        require(bad_pos != std::string::npos, "locate corrupt cover entry");
        const auto payload_pos = bad_pos + std::string("OEBPS/bad.png").size();
        corrupt_epub[payload_pos] ^= '\xff';
        corrupt_epub[payload_pos + 1] ^= '\xff';
        write_bytes(edge_covers / "corrupt.epub", corrupt_epub);

        const holos::OpdsCatalog edge_cat(edge_covers);
        const auto edge_feed = edge_cat.render_feed(1, 10);
        require(edge_feed.find("Epub2 Cover") != std::string::npos, "EPUB 2 book listed");
        const auto e2_pos = edge_feed.find("Epub2 Cover");
        require(edge_feed.find("/cover?edition=", e2_pos) < edge_feed.find("</entry>", e2_pos),
                "EPUB 2 cover link advertised");
        const auto big_pos = edge_feed.find("Oversized Cover");
        require(edge_feed.find("rel=\"http://opds-spec.org/image\"", big_pos) > edge_feed.find("</entry>", big_pos),
                "oversized cover omitted from feed");
        const auto cor_pos = edge_feed.find("Corrupt Cover");
        require(edge_feed.find("rel=\"http://opds-spec.org/image\"", cor_pos) > edge_feed.find("</entry>", cor_pos),
                "corrupt cover omitted from feed");
        const auto cor_entry = edge_feed.rfind("<entry>", cor_pos);
        require(cor_entry != std::string::npos, "locate corrupt entry start");
        const auto cor_id = extract_between(edge_feed, "urn:holos:opds:book:", "</id>", cor_entry);
        require(!edge_cat.read_cover(cor_id).has_value(), "corrupt cover route returns nullopt");
    }
#endif

    // #127: Unchanged unpinned visits reuse the active revision slot so concurrent or repeated
    // browses do not prematurely expire active pagination links, while real edits publish new revisions.
    {
        const auto rev_dir = temp_root / "revision-reuse";
        for (int i = 1; i <= 21; ++i) {
            char fname[32];
            char title[32];
            std::snprintf(fname, sizeof(fname), "book_%02d.epub", i);
            std::snprintf(title, sizeof(title), "Rev Book %02d", i);
            write_bytes(rev_dir / fname, make_epub(title, "", "", std::string("rev:") + std::to_string(i), "", "", ""));
        }

        holos::OpdsCatalog catalog(rev_dir);
        const auto first = catalog.render_feed(1, 20);
        const auto rev1 = extract_between(first, "&amp;rev=", "\"", first.find("rel=\"next\""));
        require(rev1.size() == 16, "#127 initial rev present");

        // 20 sequential unpinned visits without edits must all reuse rev1.
        for (int i = 0; i < 20; ++i) {
            const auto again = catalog.render_feed(1, 20);
            const auto next_rev = extract_between(again, "&amp;rev=", "\"", again.find("rel=\"next\""));
            require(next_rev == rev1, "#127 repeated unpinned visit reuses rev1");
        }
        // Concurrent first-page fetches must also share rev1.
        std::vector<std::string> concurrent_revs(8);
        std::vector<std::thread> workers;
        for (std::size_t t = 0; t < concurrent_revs.size(); ++t) {
            workers.emplace_back([&, t] {
                const auto xml = catalog.render_feed(1, 20);
                concurrent_revs[t] = extract_between(xml, "&amp;rev=", "\"", xml.find("rel=\"next\""));
            });
        }
        for (auto& w : workers) w.join();
        for (const auto& r : concurrent_revs) {
            require(r == rev1, "#127 concurrent unpinned visits share rev1");
        }

        const auto p2_still_live = catalog.render_feed_revision(2, 20, rev1);
        require(p2_still_live && p2_still_live->find("Rev Book 21") != std::string::npos,
                "#127 original Next link stays live after >16 unchanged visits");

        // Real catalog membership change must publish a distinct revision while preserving rev1's order.
        write_bytes(rev_dir / "book_00.epub", make_epub("Rev Book 00", "", "", "rev:0", "", "", ""));
        const auto after_add = catalog.render_feed(1, 20);
        const auto rev2 = extract_between(after_add, "&amp;rev=", "\"", after_add.find("rel=\"next\""));
        require(rev2 != rev1 && after_add.find("Rev Book 00") != std::string::npos,
                "#127 real membership edit publishes a distinct rev2");
        const auto p2_old = catalog.render_feed_revision(2, 20, rev1);
        const auto p2_new = catalog.render_feed_revision(2, 20, rev2);
        require(p2_old && p2_old->find("Rev Book 21") != std::string::npos &&
                p2_old->find("Rev Book 20") == std::string::npos,
                "#127 old rev1 keeps original page 2 membership");
        require(p2_new && p2_new->find("Rev Book 20") != std::string::npos &&
                p2_new->find("Rev Book 21") != std::string::npos,
                "#127 new rev2 reflects shifted page 2 membership");

        // Real in-place edition replacement also publishes a distinct revision.
        write_bytes(rev_dir / ".book_01.tmp", make_epub("Rev Book 01 Updated", "", "", "rev:1b", "", "", ""));
        std::filesystem::rename(rev_dir / ".book_01.tmp", rev_dir / "book_01.epub");
        const auto after_edit = catalog.render_feed(1, 20);
        const auto rev3 = extract_between(after_edit, "&amp;rev=", "\"", after_edit.find("rel=\"next\""));
        require(rev3 != rev2 && rev3 != rev1 && after_edit.find("Rev Book 01 Updated") != std::string::npos,
                "#127 real edition edit publishes rev3");

        // Restart still invalidates prior revisions.
        holos::OpdsCatalog restarted(rev_dir);
        const auto post_restart = restarted.render_feed(1, 20);
        const auto rev_restart = extract_between(post_restart, "&amp;rev=", "\"", post_restart.find("rel=\"next\""));
        require(rev_restart != rev1 && rev_restart != rev2 && rev_restart != rev3,
                "#127 restart mints a fresh revision");
        require(!restarted.render_feed_revision(2, 20, rev1).has_value() &&
                !restarted.render_feed_revision(2, 20, rev3).has_value(),
                "#127 pre-restart revisions expire after restart");
    }

    // #131: Keep generated OPDS pages within Reader's 2 MiB feed limit while preserving
    // UTF-8 validity, full book IDs, revision tokens, acquisition hashes, and cover links.
    {
        const auto big_meta_dir = temp_root / "feed-byte-limit";
        const std::string creator_prefix(6700, 'A');
        const std::string utf8_creator = creator_prefix + "ЇїЄє😀";
        auto make_heavy_epub = [&](const std::string& title, const std::string& id_str, const std::string& cover_bytes) {
            const std::string container =
                "<?xml version=\"1.0\"?><container version=\"1.0\" xmlns=\"urn:oasis:names:tc:opendocument:xmlns:container\">"
                "<rootfiles><rootfile full-path=\"OEBPS/content.opf\" media-type=\"application/oebps-package+xml\"/></rootfiles></container>";
            std::string opf =
                "<?xml version=\"1.0\" encoding=\"UTF-8\"?><package version=\"3.0\" xmlns=\"http://www.idpf.org/opf\">"
                "<metadata xmlns:dc=\"http://purl.org/dc/elements/1.1/\">"
                "<dc:title>" + title + "</dc:title>"
                "<dc:identifier id=\"pub\">" + id_str + "</dc:identifier>";
            for (int c = 0; c < 16; ++c) {
                opf += "<dc:creator>" + utf8_creator + "</dc:creator>";
            }
            opf += "</metadata><manifest>"
                   "<item id=\"cov\" href=\"art.png\" media-type=\"image/png\" properties=\"cover-image\"/>"
                   "</manifest><spine/></package>";
            return make_zip({
                {"mimetype", "application/epub+zip", false},
                {"META-INF/container.xml", container, true},
                {"OEBPS/content.opf", opf, true},
                {"OEBPS/art.png", cover_bytes, true},
            });
        };

        std::vector<std::string> digests;
        for (int i = 1; i <= 21; ++i) {
            char fname[32];
            char title[32];
            std::snprintf(fname, sizeof(fname), "heavy_%02d.epub", i);
            std::snprintf(title, sizeof(title), "Heavy Book %02d", i);
            auto epub = make_heavy_epub(title, std::string("urn:heavy:") + std::to_string(i), png_bytes);
            digests.push_back(sha256_hex(epub));
            write_bytes(big_meta_dir / fname, epub);
        }

        auto heavy_catalog = std::make_shared<holos::OpdsCatalog>(big_meta_dir);
        holos::AudioAddonEngines heavy_addons;
        heavy_addons.opds_catalog = heavy_catalog;
        TestServer heavy_server(kToken, std::move(heavy_addons));

        // Default page_size=20 must stay <= 2 MiB and reach all 21 books across Next/Previous.
        const auto [h1, b1] = split_http(http_exchange(heavy_server.gateway.port(),
            "GET /v1/opds/catalog.xml HTTP/1.1\r\nHost: 127.0.0.1\r\n" + bearer_hdr + "\r\n"));
        require(h1.find("200 OK") != std::string::npos, "#131 default page returns 200");
        require(b1.size() <= holos::OpdsCatalog::kMaxXmlBytes, "#131 default page fits within 2 MiB limit");
        require(count_occurrences(b1, "<entry>") == 20, "#131 default page has all 20 entries");
        require(count_occurrences(b1, "/download?sha256=") == 20, "#131 all 20 entries keep acquisition hashes");
        require(count_occurrences(b1, "/cover?edition=") == 40, "#131 all 20 entries keep full+thumb cover links");
        require(b1.find("</feed>") != std::string::npos, "#131 feed XML terminates cleanly");

        const auto next_href = extract_between(b1, "rel=\"next\" href=\"", "\"");
        const auto amp_pos = next_href.find("&amp;");
        std::string next_req = next_href;
        while (true) {
            const auto p = next_req.find("&amp;");
            if (p == std::string::npos) break;
            next_req.replace(p, 5, "&");
        }
        (void)amp_pos;
        const auto [h2, b2] = split_http(http_exchange(heavy_server.gateway.port(),
            "GET " + next_req + " HTTP/1.1\r\nHost: 127.0.0.1\r\n" + bearer_hdr + "\r\n"));
        require(h2.find("200 OK") != std::string::npos && b2.size() <= holos::OpdsCatalog::kMaxXmlBytes,
                "#131 page 2 fits within 2 MiB");
        require(count_occurrences(b2, "<entry>") == 1 && b2.find("Heavy Book 21") != std::string::npos,
                "#131 page 2 reaches Heavy Book 21");

        // Maximum supported page_size=100 must also stay <= 2 MiB.
        const auto pmax = heavy_catalog->render_feed(1, holos::OpdsCatalog::kMaxPageSize);
        require(pmax.size() <= holos::OpdsCatalog::kMaxXmlBytes && count_occurrences(pmax, "<entry>") == 21,
                "#131 max page_size fits within 2 MiB with all 21 entries");

        // Verify valid UTF-8 (no split multi-byte sequence from truncation).
        for (const std::string* xml_ptr : {&b1, &b2, &pmax}) {
            const std::string& xml_s = *xml_ptr;
            for (std::size_t i = 0; i < xml_s.size();) {
                const unsigned char c = static_cast<unsigned char>(xml_s[i]);
                std::size_t len = 1;
                if (c < 0x80) len = 1;
                else if ((c & 0xE0) == 0xC0) len = 2;
                else if ((c & 0xF0) == 0xE0) len = 3;
                else if ((c & 0xF8) == 0xF0) len = 4;
                else require(false, "#131 invalid UTF-8 lead byte in feed");
                require(i + len <= xml_s.size(), "#131 truncated UTF-8 sequence in feed");
                for (std::size_t k = 1; k < len; ++k) {
                    require((static_cast<unsigned char>(xml_s[i + k]) & 0xC0) == 0x80,
                            "#131 invalid UTF-8 continuation byte in feed");
                }
                i += len;
            }
        }
    }

    // S158: Mixed XML character data across comments/PIs, literal CDATA, single entity decode.
    {
        const auto s158_dir = temp_root / "s158_xml_mixed";
        std::filesystem::create_directories(s158_dir);
        const std::string container =
            R"(<?xml version="1.0"?><container version="1.0" xmlns="urn:oasis:names:tc:opendocument:xmlns:container"><rootfiles><rootfile full-path="OEBPS/content.opf" media-type="application/oebps-package+xml"/></rootfiles></container>)";
        auto write_custom_opf = [&](const std::string& filename, const std::string& metadata_inner) {
            const std::string opf =
                R"(<?xml version="1.0" encoding="UTF-8"?>)"
                R"(<package xmlns="http://www.idpf.org/2007/opf" unique-identifier="uid" version="3.0">)"
                R"(<metadata xmlns:dc="http://purl.org/dc/elements/1.1/">)" + metadata_inner +
                R"(</metadata><manifest><item id="c1" href="ch1.xhtml" media-type="application/xhtml+xml"/></manifest><spine><itemref idref="c1"/></spine></package>)";
            const std::string epub = make_zip({
                {"mimetype", "application/epub+zip", false},
                {"META-INF/container.xml", container, true},
                {"OEBPS/content.opf", opf, true},
                {"OEBPS/ch1.xhtml", "<html xmlns=\"http://www.w3.org/1999/xhtml\"><body><p>hi</p></body></html>", true},
            });
            write_bytes(s158_dir / filename, epub);
            return sha256_hex(epub);
        };

        const std::string h1 = write_custom_opf("01_comment.epub",
            "<dc:identifier id=\"uid\">urn:s158:1</dc:identifier>"
            "<dc:title>Before<!--editor note--> After</dc:title>"
            "<dc:creator>Іван<!--editor note--> Петренко</dc:creator>");
        write_custom_opf("02_pi.epub",
            "<dc:identifier id=\"uid\">urn:s158:2</dc:identifier>"
            "<dc:title>One<?edition number=\"2\"?> Two</dc:title>");
        write_custom_opf("03_cdata_entities.epub",
            "<dc:identifier id=\"uid\">urn:s158:3</dc:identifier>"
            "<dc:title><![CDATA[XML &lt;Tag&gt;]]></dc:title>");
        write_custom_opf("04_plain_entities.epub",
            "<dc:identifier id=\"uid\">urn:s158:4</dc:identifier>"
            "<dc:title>XML &lt;Tag&gt;</dc:title>");
        write_custom_opf("05_cdata_numref.epub",
            "<dc:identifier id=\"uid\">urn:s158:5</dc:identifier>"
            "<dc:title>Letters <![CDATA[&#65;]]></dc:title>");
        write_custom_opf("06_mixed_amp_cdata.epub",
            "<dc:identifier id=\"uid\">urn:s158:6</dc:identifier>"
            "<dc:title>Book &amp; <![CDATA[Rock & Roll]]></dc:title>");

        holos::OpdsCatalog s158_cat(s158_dir);
        const std::string xml = s158_cat.render_feed(1, 20);
        require(xml.size() <= holos::OpdsCatalog::kMaxXmlBytes, "#158 feed fits within 2 MiB");
        require(xml.find("<title>Before After</title>") != std::string::npos,
                "#158 comment inside dc:title preserved full text");
        require(xml.find("<name>Іван Петренко</name>") != std::string::npos,
                "#158 comment inside dc:creator preserved full text");
        require(xml.find("<title>One Two</title>") != std::string::npos,
                "#158 PI inside dc:title preserved full text");
        require(xml.find("<title>XML &amp;lt;Tag&amp;gt;</title>") != std::string::npos,
                "#158 CDATA entity text stayed literal and double-escaped on Atom render");
        require(xml.find("<title>XML &lt;Tag&gt;</title>") != std::string::npos,
                "#158 ordinary entity text decoded once and re-escaped on Atom render");
        require(xml.find("<title>Letters &amp;#65;</title>") != std::string::npos,
                "#158 numeric char ref inside CDATA stayed literal");
        require(xml.find("<title>Book &amp; Rock &amp; Roll</title>") != std::string::npos,
                "#158 mixed ordinary entity + literal CDATA rendered cleanly");
        require(xml.find("sha256=" + h1) != std::string::npos,
                "#158 acquisition sha256 link preserved");
    }

    // S164: Order-independent EPUB 3 refines for title-type=main and collection-type=series (excluding set).
    {
        const auto s164_dir = temp_root / "s164_epub3_refines";
        std::filesystem::create_directories(s164_dir);
        const std::string container =
            R"(<?xml version="1.0"?><container version="1.0" xmlns="urn:oasis:names:tc:opendocument:xmlns:container"><rootfiles><rootfile full-path="OEBPS/content.opf" media-type="application/oebps-package+xml"/></rootfiles></container>)";
        auto write_s164_epub = [&](const std::string& filename, const std::string& metadata_inner) {
            const std::string opf =
                R"(<?xml version="1.0" encoding="UTF-8"?>)"
                R"(<package xmlns="http://www.idpf.org/2007/opf" unique-identifier="uid" version="3.0">)"
                R"(<metadata xmlns:dc="http://purl.org/dc/elements/1.1/">)" + metadata_inner +
                R"(</metadata><manifest><item id="c1" href="ch1.xhtml" media-type="application/xhtml+xml"/></manifest><spine><itemref idref="c1"/></spine></package>)";
            const std::string epub = make_zip({
                {"mimetype", "application/epub+zip", false},
                {"META-INF/container.xml", container, true},
                {"OEBPS/content.opf", opf, true},
                {"OEBPS/ch1.xhtml", "<html xmlns=\"http://www.w3.org/1999/xhtml\"><body><p>hi</p></body></html>", true},
            });
            write_bytes(s164_dir / filename, epub);
        };

        // 1. Subtitle before main title; set before series (refines after targets).
        write_s164_epub("01_refines_after.epub",
            "<dc:identifier id=\"uid\">urn:s164:1</dc:identifier>"
            "<dc:title id=\"t1\">Northern Nights</dc:title>"
            "<meta refines=\"#t1\" property=\"title-type\">subtitle</meta>"
            "<dc:title id=\"t2\">The Glass Sea</dc:title>"
            "<meta refines=\"#t2\" property=\"title-type\">main</meta>"
            "<meta id=\"c1\" property=\"belongs-to-collection\">Blue Editions</meta>"
            "<meta refines=\"#c1\" property=\"collection-type\">set</meta>"
            "<meta id=\"c2\" property=\"belongs-to-collection\">Tide Cycle</meta>"
            "<meta refines=\"#c2\" property=\"collection-type\">series</meta>");

        // 2. Refines BEFORE their targets (order-independent).
        write_s164_epub("02_refines_before.epub",
            "<dc:identifier id=\"uid\">urn:s164:2</dc:identifier>"
            "<meta refines=\"#t_main\" property=\"title-type\">main</meta>"
            "<meta refines=\"#t_sub\" property=\"title-type\">subtitle</meta>"
            "<meta refines=\"#c_set\" property=\"collection-type\">set</meta>"
            "<meta refines=\"#c_ser\" property=\"collection-type\">series</meta>"
            "<dc:title id=\"t_sub\">A Prologue</dc:title>"
            "<dc:title id=\"t_main\">Starlight Harbor</dc:title>"
            "<meta id=\"c_set\" property=\"belongs-to-collection\">Collector Box</meta>"
            "<meta id=\"c_ser\" property=\"belongs-to-collection\">Harbor Chronicles</meta>");

        // 3. Only collection-type=set -> series must be omitted (not Blue Box).
        write_s164_epub("03_set_only.epub",
            "<dc:identifier id=\"uid\">urn:s164:3</dc:identifier>"
            "<dc:title id=\"t1\">Standalone Novel</dc:title>"
            "<meta id=\"c1\" property=\"belongs-to-collection\">Blue Box</meta>"
            "<meta refines=\"#c1\" property=\"collection-type\">set</meta>");

        // 4. Dangling refines -> fallback to first dc:title and first unrefined collection.
        write_s164_epub("04_dangling_fallback.epub",
            "<dc:identifier id=\"uid\">urn:s164:4</dc:identifier>"
            "<meta refines=\"#missing_t\" property=\"title-type\">main</meta>"
            "<meta refines=\"#missing_c\" property=\"collection-type\">series</meta>"
            "<dc:title id=\"t1\">Fallback Main</dc:title>"
            "<dc:title id=\"t2\">Second Title</dc:title>"
            "<meta id=\"c1\" property=\"belongs-to-collection\">Unrefined Saga</meta>");

        // 5. EPUB 2 / Calibre series control.
        write_s164_epub("05_calibre.epub",
            "<dc:identifier id=\"uid\">urn:s164:5</dc:identifier>"
            "<dc:title>Classic Book</dc:title>"
            "<meta name=\"calibre:series\" content=\"Calibre Trilogy\"/>");

        holos::OpdsCatalog s164_cat(s164_dir);
        const std::string xml = s164_cat.render_feed(1, 20);
        require(xml.find("<title>The Glass Sea</title>") != std::string::npos,
                "#164 selected title-type=main over earlier subtitle");
        require(xml.find("<title>Northern Nights</title>") == std::string::npos,
                "#164 did not select subtitle as main title");
        require(xml.find("<dc:isPartOf>Tide Cycle</dc:isPartOf>") != std::string::npos,
                "#164 selected collection-type=series over earlier set");
        require(xml.find("Blue Editions") == std::string::npos,
                "#164 did not emit collection-type=set as series");
        require(xml.find("<title>Starlight Harbor</title>") != std::string::npos,
                "#164 order-independent refines before title worked");
        require(xml.find("<dc:isPartOf>Harbor Chronicles</dc:isPartOf>") != std::string::npos,
                "#164 order-independent refines before collection worked");
        require(xml.find("Collector Box") == std::string::npos,
                "#164 order-independent set excluded");
        require(xml.find("<title>Standalone Novel</title>") != std::string::npos &&
                xml.find("Blue Box") == std::string::npos,
                "#164 set-only collection omitted");
        require(xml.find("<title>Fallback Main</title>") != std::string::npos &&
                xml.find("<dc:isPartOf>Unrefined Saga</dc:isPartOf>") != std::string::npos,
                "#164 dangling refines fell back cleanly");
        require(xml.find("<title>Classic Book</title>") != std::string::npos &&
                xml.find("<dc:isPartOf>Calibre Trilogy</dc:isPartOf>") != std::string::npos,
                "#164 calibre:series control preserved");
    }

    // S171: Explicit trusted base/mount path for OPDS links without trusting forwarded headers.
    {
        // 1. Base path normalization & validation.
        require(holos::OpdsCatalog::normalize_base_path("").empty(), "#171 empty base path -> root");
        require(holos::OpdsCatalog::normalize_base_path("/").empty(), "#171 slash base path -> root");
        require(holos::OpdsCatalog::normalize_base_path("/shelf") == "/shelf", "#171 /shelf preserved");
        require(holos::OpdsCatalog::normalize_base_path("/shelf/") == "/shelf", "#171 /shelf/ trimmed");
        require(holos::OpdsCatalog::normalize_base_path("/a/b-c_1.2~x/") == "/a/b-c_1.2~x", "#171 nested base path");
        const std::vector<std::string> bad_bases = {
            "shelf", "//shelf", "/shelf//sub", "/shelf/../x", "/shelf/./x",
            "/shelf?a=1", "/shelf#frag", "/shelf space", "/" + std::string(260, 'a')
        };
        for (const auto& bad : bad_bases) {
            bool threw = false;
            try {
                (void)holos::OpdsCatalog::normalize_base_path(bad);
            } catch (const std::exception&) {
                threw = true;
            }
            require(threw, "#171 invalid base path rejected: " + bad);
        }

        // 2. Mounted catalog under /shelf/ with 21 books (pagination + cover + download).
        const auto s171_dir = temp_root / "s171_base_path";
        std::filesystem::create_directories(s171_dir);
        const std::string container =
            R"(<?xml version="1.0"?><container version="1.0" xmlns="urn:oasis:names:tc:opendocument:xmlns:container"><rootfiles><rootfile full-path="OEBPS/content.opf" media-type="application/oebps-package+xml"/></rootfiles></container>)";
        const std::string fake_png = "\x89PNG\r\n\x1a\n" + std::string(32, 'P');
        std::string book1_sha;
        for (int idx = 1; idx <= 21; ++idx) {
            char num[8];
            std::snprintf(num, sizeof(num), "%02d", idx);
            const std::string id_str = std::string("urn:s171:") + num;
            const std::string title = std::string("Shelf Book ") + num;
            std::string opf =
                R"(<?xml version="1.0" encoding="UTF-8"?>)"
                R"(<package xmlns="http://www.idpf.org/2007/opf" unique-identifier="uid" version="3.0">)"
                R"(<metadata xmlns:dc="http://purl.org/dc/elements/1.1/">)"
                "<dc:identifier id=\"uid\">" + id_str + "</dc:identifier>"
                "<dc:title>" + title + "</dc:title>"
                "</metadata><manifest>"
                "<item id=\"c1\" href=\"ch1.xhtml\" media-type=\"application/xhtml+xml\"/>";
            std::vector<ZipInput> files = {
                {"mimetype", "application/epub+zip", false},
                {"META-INF/container.xml", container, true},
                {"OEBPS/ch1.xhtml", "<html xmlns=\"http://www.w3.org/1999/xhtml\"><body><p>hi</p></body></html>", true},
            };
            if (idx == 1) {
                opf += "<item id=\"cov\" href=\"cover.png\" media-type=\"image/png\" properties=\"cover-image\"/>";
                files.push_back({"OEBPS/cover.png", fake_png, false});
            }
            opf += "</manifest><spine><itemref idref=\"c1\"/></spine></package>";
            files.push_back({"OEBPS/content.opf", opf, true});
            const std::string epub = make_zip(files);
            write_bytes(s171_dir / (std::string("book_") + num + ".epub"), epub);
            if (idx == 1) book1_sha = sha256_hex(epub);
        }

        auto mounted_cat = std::make_shared<holos::OpdsCatalog>(s171_dir, "/shelf/");
        holos::AudioAddonEngines mounted_addons;
        mounted_addons.opds_catalog = mounted_cat;
        TestServer mounted_server(kToken, mounted_addons);
        const std::string bearer_hdr = "Authorization: Bearer " + std::string(kToken) + "\r\n";
        const std::string basic_hdr = "Authorization: Basic " + base64_encode("reader:" + std::string(kToken)) + "\r\n";

        // Capabilities advertise /shelf/v1/opds/catalog.xml and basePath=/shelf.
        {
            const auto [hc, bc] = split_http(http_exchange(mounted_server.gateway.port(),
                "GET /v1/capabilities HTTP/1.1\r\nHost: 127.0.0.1\r\n" + bearer_hdr + "\r\n"));
            require(hc.find("200 OK") != std::string::npos, "#171 capabilities 200");
            const auto jc = nlohmann::json::parse(bc);
            require(jc["opds"]["catalog"] == "/shelf/v1/opds/catalog.xml", "#171 capabilities opds.catalog");
            require(jc["opds"]["basePath"] == "/shelf", "#171 capabilities opds.basePath");
        }

        // All catalog aliases work in both strip-prefix and pass-through forms, ignoring X-Forwarded-Prefix.
        std::string page1_xml;
        for (const std::string& p : {"/v1/opds", "/v1/opds/", "/v1/opds/catalog.xml",
                                     "/shelf/v1/opds", "/shelf/v1/opds/", "/shelf/v1/opds/catalog.xml"}) {
            const auto [hp, bp] = split_http(http_exchange(mounted_server.gateway.port(),
                "GET " + p + " HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                "X-Forwarded-Prefix: /evil\r\nX-Forwarded-Host: evil.example\r\n" + bearer_hdr + "\r\n"));
            require(hp.find("200 OK") != std::string::npos, "#171 alias 200: " + p);
            require(bp.find("href=\"/shelf/v1/opds/catalog.xml?page=1&amp;page_size=20&amp;rev=") != std::string::npos,
                    "#171 self link prefixed with /shelf");
            require(bp.find("href=\"/shelf/v1/opds/catalog.xml\"") != std::string::npos,
                    "#171 start link prefixed with /shelf");
            require(bp.find("/evil") == std::string::npos, "#171 spoofed X-Forwarded-Prefix ignored");
            if (p == "/shelf/v1/opds/catalog.xml") page1_xml = bp;
        }

        auto unescape_amp = [](std::string s) {
            for (;;) {
                const auto p = s.find("&amp;");
                if (p == std::string::npos) break;
                s.replace(p, 5, "&");
            }
            return s;
        };

        // Follow emitted next link directly against gateway -> page 2 with prefixed previous link.
        const std::string next_href = unescape_amp(extract_between(page1_xml, "rel=\"next\" href=\"", "\""));
        require(next_href.starts_with("/shelf/v1/opds/catalog.xml?page=2&page_size=20&rev="),
                "#171 next link prefixed with /shelf");
        {
            const auto [h2, b2] = split_http(http_exchange(mounted_server.gateway.port(),
                "GET " + next_href + " HTTP/1.1\r\nHost: 127.0.0.1\r\n" + bearer_hdr + "\r\n"));
            require(h2.find("200 OK") != std::string::npos, "#171 page 2 via /shelf next link");
            require(b2.find("Shelf Book 21") != std::string::npos, "#171 page 2 contains book 21");
            require(b2.find("rel=\"previous\" href=\"/shelf/v1/opds/catalog.xml?page=1&amp;page_size=20&amp;rev=") != std::string::npos,
                    "#171 page 2 previous link prefixed with /shelf");
        }

        // Follow emitted cover and acquisition links directly (with Bearer and Basic auth).
        const std::string cover_href = unescape_amp(extract_between(page1_xml, "rel=\"http://opds-spec.org/image\" href=\"", "\""));
        const std::string thumb_href = unescape_amp(extract_between(page1_xml, "rel=\"http://opds-spec.org/image/thumbnail\" href=\"", "\""));
        const std::string acq_href = unescape_amp(extract_between(page1_xml, "rel=\"http://opds-spec.org/acquisition\" href=\"", "\""));
        require(cover_href.starts_with("/shelf/v1/opds/books/") && cover_href.find("/cover?edition=") != std::string::npos,
                "#171 image link prefixed with /shelf");
        require(thumb_href == cover_href, "#171 thumbnail link prefixed with /shelf");
        require(acq_href.starts_with("/shelf/v1/opds/books/") && acq_href.find("/download?sha256=" + book1_sha) != std::string::npos,
                "#171 acquisition link prefixed with /shelf and sha256");

        // Unauthenticated request on mounted OPDS route -> 401 OPDS auth doc.
        {
            const auto [hu, bu] = split_http(http_exchange(mounted_server.gateway.port(),
                "GET " + acq_href + " HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n"));
            require(hu.find("401 Unauthorized") != std::string::npos &&
                    hu.find("application/opds-authentication+json") != std::string::npos,
                    "#171 unauth on mounted path returns 401 OPDS auth doc");
        }
        // Authenticated cover fetch (Basic auth) -> 200 PNG.
        {
            const auto [hcov, bcov] = split_http(http_exchange(mounted_server.gateway.port(),
                "GET " + cover_href + " HTTP/1.1\r\nHost: 127.0.0.1\r\n" + basic_hdr + "\r\n"));
            require(hcov.find("200 OK") != std::string::npos && bcov == fake_png,
                    "#171 mounted cover fetch with Basic auth");
        }
        // Authenticated download fetch (Bearer auth) -> 200 EPUB with exact SHA-256.
        {
            const auto [hdl, bdl] = split_http(http_exchange(mounted_server.gateway.port(),
                "GET " + acq_href + " HTTP/1.1\r\nHost: 127.0.0.1\r\n" + bearer_hdr + "\r\n"));
            require(hdl.find("200 OK") != std::string::npos &&
                    hdl.find("X-Holos-Content-SHA256: " + book1_sha) != std::string::npos &&
                    sha256_hex(bdl) == book1_sha,
                    "#171 mounted download fetch verifies SHA-256");
        }
        // Wrong sha256 on mounted download -> 410 opds_edition_changed (digest check unweakened).
        {
            const auto qpos = acq_href.find("?sha256=");
            const std::string bad_acq = acq_href.substr(0, qpos) + "?sha256=" + std::string(64, '0');
            const auto [hb, bb] = split_http(http_exchange(mounted_server.gateway.port(),
                "GET " + bad_acq + " HTTP/1.1\r\nHost: 127.0.0.1\r\n" + bearer_hdr + "\r\n"));
            require(hb.find("410 ") != std::string::npos && bb.find("opds_edition_changed") != std::string::npos,
                    "#171 wrong sha256 on mounted path still returns 410");
        }
        // Invalid book ID on mounted path -> 404.
        {
            const auto [hi, bi] = split_http(http_exchange(mounted_server.gateway.port(),
                "GET /shelf/v1/opds/books/not-a-valid-id!/download HTTP/1.1\r\nHost: 127.0.0.1\r\n" + bearer_hdr + "\r\n"));
            require(hi.find("404 ") != std::string::npos, "#171 invalid book id on mounted path returns 404");
        }

        // Root mount control: opds.basePath omitted, X-Forwarded-Prefix ignored.
        {
            auto root_cat = std::make_shared<holos::OpdsCatalog>(s171_dir);
            holos::AudioAddonEngines root_addons;
            root_addons.opds_catalog = root_cat;
            TestServer root_server(kToken, root_addons);
            const auto [hc, bc] = split_http(http_exchange(root_server.gateway.port(),
                "GET /v1/capabilities HTTP/1.1\r\nHost: 127.0.0.1\r\n" + bearer_hdr + "\r\n"));
            const auto jc = nlohmann::json::parse(bc);
            require(jc["opds"]["catalog"] == "/v1/opds/catalog.xml", "#171 root capabilities opds.catalog");
            require(!jc["opds"].contains("basePath"), "#171 root capabilities omits basePath");

            const auto [hf, bf] = split_http(http_exchange(root_server.gateway.port(),
                "GET /v1/opds/catalog.xml HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                "X-Forwarded-Prefix: /evil\r\n" + bearer_hdr + "\r\n"));
            require(hf.find("200 OK") != std::string::npos && bf.find("/evil") == std::string::npos &&
                    bf.find("href=\"/v1/opds/catalog.xml\"") != std::string::npos,
                    "#171 root mount ignores X-Forwarded-Prefix");
        }
    }

    // S174: UTF-16LE/BE OPF and container.xml decode cleanly to UTF-8 with supplementary chars and graceful truncation fallback.
    {
        auto encode_utf16 = [](std::string_view utf8, bool little_endian, bool with_bom) -> std::string {
            std::string out;
            if (with_bom) {
                out.push_back(static_cast<char>(little_endian ? 0xFF : 0xFE));
                out.push_back(static_cast<char>(little_endian ? 0xFE : 0xFF));
            }
            auto emit_u16 = [&](std::uint16_t u) {
                if (little_endian) {
                    out.push_back(static_cast<char>(u & 0xFFu));
                    out.push_back(static_cast<char>((u >> 8) & 0xFFu));
                } else {
                    out.push_back(static_cast<char>((u >> 8) & 0xFFu));
                    out.push_back(static_cast<char>(u & 0xFFu));
                }
            };
            std::size_t i = 0;
            while (i < utf8.size()) {
                std::uint32_t cp = 0;
                const auto c0 = static_cast<unsigned char>(utf8[i]);
                if (c0 < 0x80u) { cp = c0; i += 1; }
                else if ((c0 & 0xE0u) == 0xC0u) {
                    cp = ((c0 & 0x1Fu) << 6) | (static_cast<unsigned char>(utf8[i + 1]) & 0x3Fu);
                    i += 2;
                } else if ((c0 & 0xF0u) == 0xE0u) {
                    cp = ((c0 & 0x0Fu) << 12) |
                         ((static_cast<unsigned char>(utf8[i + 1]) & 0x3Fu) << 6) |
                         (static_cast<unsigned char>(utf8[i + 2]) & 0x3Fu);
                    i += 3;
                } else {
                    cp = ((c0 & 0x07u) << 18) |
                         ((static_cast<unsigned char>(utf8[i + 1]) & 0x3Fu) << 12) |
                         ((static_cast<unsigned char>(utf8[i + 2]) & 0x3Fu) << 6) |
                         (static_cast<unsigned char>(utf8[i + 3]) & 0x3Fu);
                    i += 4;
                }
                if (cp <= 0xFFFFu) {
                    emit_u16(static_cast<std::uint16_t>(cp));
                } else {
                    cp -= 0x10000u;
                    emit_u16(static_cast<std::uint16_t>(0xD800u + (cp >> 10)));
                    emit_u16(static_cast<std::uint16_t>(0xDC00u + (cp & 0x3FFu)));
                }
            }
            return out;
        };

        const std::string container_utf8 =
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<container version=\"1.0\" xmlns=\"urn:oasis:names:tc:opendocument:xmlns:container\">"
            "<rootfiles><rootfile full-path=\"book.opf\" media-type=\"application/oebps-package+xml\"/></rootfiles>"
            "</container>";
        const std::string opf_utf8 =
            "<?xml version=\"1.0\" encoding=\"UTF-16\"?>"
            "<package xmlns=\"http://www.idpf.org/2007/opf\" version=\"3.0\">"
            "<metadata xmlns:dc=\"http://purl.org/dc/elements/1.1/\">"
            "<dc:title>Київські історії \xF0\x9D\x84\x9E</dc:title>"
            "<dc:creator>Леся Українка</dc:creator>"
            "<dc:language>uk</dc:language>"
            "<dc:identifier>urn:holos:s174</dc:identifier>"
            "</metadata><manifest>"
            "<item id=\"c1\" href=\"ch1.xhtml\" media-type=\"application/xhtml+xml\"/>"
            "<item id=\"cov\" href=\"cover.png\" media-type=\"image/png\" properties=\"cover-image\"/>"
            "</manifest><spine><itemref idref=\"c1\"/></spine></package>";

        auto make_utf16_case = [&](const std::string& container_bytes, const std::string& opf_bytes) {
            return make_zip({
                {"mimetype", "application/epub+zip", false},
                {"META-INF/container.xml", container_bytes, true},
                {"book.opf", opf_bytes, true},
                {"cover.png", png_bytes, true},
                {"ch1.xhtml", "<html xmlns=\"http://www.w3.org/1999/xhtml\"><body><p>Текст</p></body></html>", true},
            });
        };

        const std::filesystem::path s174_dir = temp_root / "s174_utf16";
        const std::vector<std::pair<std::string, std::string>> cases = {
            {"utf8", make_utf16_case(container_utf8, opf_utf8)},
            {"utf16le_opf", make_utf16_case(container_utf8, encode_utf16(opf_utf8, true, true))},
            {"utf16be_opf", make_utf16_case(container_utf8, encode_utf16(opf_utf8, false, true))},
            {"utf16le_container", make_utf16_case(encode_utf16(container_utf8, true, true), opf_utf8)},
        };
        for (const auto& [name, epub_bytes] : cases) {
            const auto d = s174_dir / name;
            write_bytes(d / "001.epub", epub_bytes);
            const std::string expected_sha = sha256_hex(epub_bytes);
            holos::OpdsCatalog cat(d);
            const std::string body = cat.render_feed(1, 50);
            require(body.find("<title>Київські історії \xF0\x9D\x84\x9E</title>") != std::string::npos,
                    "#174 " + name + " preserves title + supplementary char");
            require(body.find("<name>Леся Українка</name>") != std::string::npos,
                    "#174 " + name + " preserves author");
            require(body.find("<dc:language>uk</dc:language>") != std::string::npos,
                    "#174 " + name + " preserves language");
            require(body.find("urn:holos:s174") != std::string::npos,
                    "#174 " + name + " preserves identifier");
            require(body.find("rel=\"http://opds-spec.org/image\"") != std::string::npos,
                    "#174 " + name + " preserves cover link");
            require(body.find("?sha256=" + expected_sha) != std::string::npos,
                    "#174 " + name + " preserves original-file sha256");
        }

        // Truncated UTF-16 OPF (odd byte count) falls back gracefully to filename "001".
        {
            std::string trunc = encode_utf16(opf_utf8, true, true);
            trunc.pop_back();
            const auto d = s174_dir / "truncated";
            const auto epub_bytes = make_utf16_case(container_utf8, trunc);
            write_bytes(d / "001.epub", epub_bytes);
            holos::OpdsCatalog cat(d);
            const std::string body = cat.render_feed(1, 50);
            require(body.find("<title>001</title>") != std::string::npos,
                    "#174 truncated UTF-16 fails gracefully to filename fallback");
        }
    }

    // S#176: Route pass-through OPDS paths when configured mount starts with /v1/opds
    {
        const auto s176_dir = temp_root / "s176_overlap_mount";
        std::filesystem::create_directories(s176_dir);
        const std::string container =
            R"(<?xml version="1.0"?><container version="1.0" xmlns="urn:oasis:names:tc:opendocument:xmlns:container"><rootfiles><rootfile full-path="OEBPS/content.opf" media-type="application/oebps-package+xml"/></rootfiles></container>)";
        const std::string fake_png = "\x89PNG\r\n\x1a\n" + std::string(32, 'Q');
        for (int idx = 1; idx <= 21; ++idx) {
            char num[8];
            std::snprintf(num, sizeof(num), "%02d", idx);
            std::string opf =
                R"(<?xml version="1.0" encoding="UTF-8"?>)"
                R"(<package xmlns="http://www.idpf.org/2007/opf" unique-identifier="uid" version="3.0">)"
                R"(<metadata xmlns:dc="http://purl.org/dc/elements/1.1/">)"
                "<dc:identifier id=\"uid\">urn:s176:" + std::string(num) + "</dc:identifier>"
                "<dc:title>Overlap Book " + std::string(num) + "</dc:title>"
                "</metadata><manifest>"
                "<item id=\"c1\" href=\"ch1.xhtml\" media-type=\"application/xhtml+xml\"/>";
            std::vector<ZipInput> files = {
                {"mimetype", "application/epub+zip", false},
                {"META-INF/container.xml", container, true},
                {"OEBPS/ch1.xhtml", "<html xmlns=\"http://www.w3.org/1999/xhtml\"><body><p>ok</p></body></html>", true},
            };
            if (idx == 1) {
                opf += "<item id=\"cov\" href=\"cover.png\" media-type=\"image/png\" properties=\"cover-image\"/>";
                files.push_back({"OEBPS/cover.png", fake_png, false});
            }
            opf += "</manifest><spine><itemref idref=\"c1\"/></spine></package>";
            files.push_back({"OEBPS/content.opf", opf, true});
            write_bytes(s176_dir / (std::string("b_") + num + ".epub"), make_zip(files));
        }

        auto cat = std::make_shared<holos::OpdsCatalog>(s176_dir, "/v1/opds/shelf");
        holos::AudioAddonEngines addons;
        addons.opds_catalog = cat;
        TestServer srv(kToken, addons);
        const std::string bearer_hdr = "Authorization: Bearer " + std::string(kToken) + "\r\n";
        const std::string basic_hdr = "Authorization: Basic " + base64_encode("reader:" + std::string(kToken)) + "\r\n";

        // Capabilities advertise /v1/opds/shelf/v1/opds/catalog.xml
        const auto [hc, bc] = split_http(http_exchange(srv.gateway.port(),
            "GET /v1/capabilities HTTP/1.1\r\nHost: 127.0.0.1\r\n" + bearer_hdr + "\r\n"));
        require(hc.find("200 OK") != std::string::npos, "#176 capabilities 200");
        const auto jc = nlohmann::json::parse(bc);
        const std::string advertised = jc["opds"]["catalog"].get<std::string>();
        require(advertised == "/v1/opds/shelf/v1/opds/catalog.xml", "#176 advertised overlapping catalog path");

        // Both pass-through (/v1/opds/shelf/v1/opds/...) and strip-prefix (/v1/opds/...) work
        const auto [hp1, bp1] = split_http(http_exchange(srv.gateway.port(),
            "GET " + advertised + " HTTP/1.1\r\nHost: 127.0.0.1\r\n" + basic_hdr + "\r\n"));
        require(hp1.find("200 OK") != std::string::npos, "#176 pass-through catalog 200");
        const auto [hs1, bs1] = split_http(http_exchange(srv.gateway.port(),
            "GET /v1/opds/catalog.xml HTTP/1.1\r\nHost: 127.0.0.1\r\n" + bearer_hdr + "\r\n"));
        require(hs1.find("200 OK") != std::string::npos, "#176 strip-prefix catalog 200");

        auto unescape_amp = [](std::string s) {
            for (;;) {
                const auto p = s.find("&amp;");
                if (p == std::string::npos) break;
                s.replace(p, 5, "&");
            }
            return s;
        };
        const std::string next_href = unescape_amp(extract_between(bp1, "rel=\"next\" href=\"", "\""));
        const std::string cover_href = unescape_amp(extract_between(bp1, "rel=\"http://opds-spec.org/image\" href=\"", "\""));
        const std::string acq_href = unescape_amp(extract_between(bp1, "rel=\"http://opds-spec.org/acquisition\" href=\"", "\""));
        require(next_href.starts_with("/v1/opds/shelf/v1/opds/"), "#176 next link prefixed");
        require(cover_href.starts_with("/v1/opds/shelf/v1/opds/"), "#176 cover link prefixed");
        require(acq_href.starts_with("/v1/opds/shelf/v1/opds/"), "#176 acq link prefixed");

        for (const auto& [label, href] : std::vector<std::pair<std::string, std::string>>{
                 {"next", next_href}, {"cover", cover_href}, {"acq", acq_href}}) {
            const auto [h_pass, _b1] = split_http(http_exchange(srv.gateway.port(),
                "GET " + href + " HTTP/1.1\r\nHost: 127.0.0.1\r\n" + bearer_hdr + "\r\n"));
            require(h_pass.find("200 OK") != std::string::npos, "#176 pass-through " + label + " 200");
            const std::string stripped = href.substr(std::string("/v1/opds/shelf").size());
            const auto [h_strip, _b2] = split_http(http_exchange(srv.gateway.port(),
                "GET " + stripped + " HTTP/1.1\r\nHost: 127.0.0.1\r\n" + basic_hdr + "\r\n"));
            require(h_strip.find("200 OK") != std::string::npos, "#176 strip-prefix " + label + " 200");
        }
    }

    // S#177: Show OPDS edition labels when Ukrainian titles differ only by Unicode normalization
    {
        const auto s177_dir = temp_root / "s177_nfc_editions";
        const std::string container =
            R"(<?xml version="1.0"?><container version="1.0" xmlns="urn:oasis:names:tc:opendocument:xmlns:container"><rootfiles><rootfile full-path="book.opf" media-type="application/oebps-package+xml"/></rootfiles></container>)";
        auto make_uk_epub = [&](const std::string& title, const std::string& id, const std::string& body_text) {
            const std::string opf =
                "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
                "<package xmlns=\"http://www.idpf.org/2007/opf\" version=\"3.0\">"
                "<metadata xmlns:dc=\"http://purl.org/dc/elements/1.1/\">"
                "<dc:title>" + title + "</dc:title>"
                "<dc:creator>Леся</dc:creator>"
                "<dc:language>uk</dc:language>"
                "<dc:identifier>" + id + "</dc:identifier>"
                "</metadata><manifest>"
                "<item id=\"c1\" href=\"ch1.xhtml\" media-type=\"application/xhtml+xml\"/>"
                "</manifest><spine><itemref idref=\"c1\"/></spine></package>";
            return make_zip({
                {"mimetype", "application/epub+zip", false},
                {"META-INF/container.xml", container, true},
                {"book.opf", opf, true},
                {"ch1.xhtml", "<html xmlns=\"http://www.w3.org/1999/xhtml\"><body><p>" + body_text + "</p></body></html>", true},
            });
        };

        // Case 1: NFC Їжак + NFD І\u0308жак -> both get edition labels across page boundary (page_size=1)
        const auto d_equiv = s177_dir / "equiv";
        write_bytes(d_equiv / "a.epub", make_uk_epub("Їжак", "urn:book:1", "Перший"));
        write_bytes(d_equiv / "b.epub", make_uk_epub("І\xCC\x88жак", "urn:book:2", "Другий"));
        holos::OpdsCatalog cat_equiv(d_equiv);
        const std::string p1 = cat_equiv.render_feed(1, 1);
        const std::string p2 = cat_equiv.render_feed(2, 1);
        require(p1.find("<summary>Edition: ") != std::string::npos, "#177 page 1 NFC/NFD gets edition label");
        require(p2.find("<summary>Edition: ") != std::string::npos, "#177 page 2 NFC/NFD gets edition label");
        const std::string all_equiv = cat_equiv.render_feed(1, 10);
        require(all_equiv.find("urn:book:1") != std::string::npos && all_equiv.find("urn:book:2") != std::string::npos,
                "#177 both edition identifiers appear in feed");
        require(all_equiv.find("<title>Їжак</title>") != std::string::npos &&
                all_equiv.find("<title>І\xCC\x88жак</title>") != std::string::npos,
                "#177 original spelling and combining marks preserved");

        // Case 2: Distinct letters Їжак vs Іжак -> NOT collapsed as duplicate titles
        const auto d_distinct = s177_dir / "distinct";
        write_bytes(d_distinct / "a.epub", make_uk_epub("Їжак", "urn:book:1", "Перший"));
        write_bytes(d_distinct / "b.epub", make_uk_epub("Іжак", "urn:book:2", "Другий"));
        holos::OpdsCatalog cat_distinct(d_distinct);
        const std::string all_distinct = cat_distinct.render_feed(1, 10);
        require(all_distinct.find("<summary>Edition: ") == std::string::npos,
                "#177 distinct Їжак vs Іжак do not get spurious edition labels");
    }

    // S#179: Honor EPUB creator roles (EPUB 3 role refinements + EPUB 2 opf:role) before author limit
    {
        const auto s179_dir = temp_root / "s179_creator_roles";
        const std::string container =
            R"(<?xml version="1.0"?><container version="1.0" xmlns="urn:oasis:names:tc:opendocument:xmlns:container"><rootfiles><rootfile full-path="book.opf" media-type="application/oebps-package+xml"/></rootfiles></container>)";
        auto make_role_epub = [&](const std::string& meta_xml) {
            const std::string opf =
                "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
                "<package xmlns=\"http://www.idpf.org/2007/opf\" version=\"3.0\">"
                "<metadata xmlns:dc=\"http://purl.org/dc/elements/1.1/\" xmlns:opf=\"http://www.idpf.org/2007/opf\">"
                + meta_xml +
                "</metadata><manifest>"
                "<item id=\"c1\" href=\"ch1.xhtml\" media-type=\"application/xhtml+xml\"/>"
                "</manifest><spine><itemref idref=\"c1\"/></spine></package>";
            return make_zip({
                {"mimetype", "application/epub+zip", false},
                {"META-INF/container.xml", container, true},
                {"book.opf", opf, true},
                {"ch1.xhtml", "<html xmlns=\"http://www.w3.org/1999/xhtml\"><body><p>ok</p></body></html>", true},
            });
        };

        // 1. EPUB 3 role refinements (refinement before & after creator)
        write_bytes(s179_dir / "epub3" / "b.epub", make_role_epub(
            "<dc:title>Refined Roles</dc:title>"
            "<meta refines=\"#translator\" property=\"role\" scheme=\"marc:relators\">trl</meta>"
            "<dc:creator id=\"translator\">Dana Translator</dc:creator>"
            "<dc:creator id=\"writer\">Ari Writer</dc:creator>"
            "<meta refines=\"#writer\" property=\"role\" scheme=\"marc:relators\">aut</meta>"));
        {
            holos::OpdsCatalog cat(s179_dir / "epub3");
            const std::string feed = cat.render_feed(1, 10);
            require(feed.find("<name>Ari Writer</name>") != std::string::npos, "#179 EPUB 3 aut included");
            require(feed.find("Dana Translator") == std::string::npos, "#179 EPUB 3 trl excluded");
        }

        // 2. EPUB 2 opf:role attribute
        write_bytes(s179_dir / "epub2" / "b.epub", make_role_epub(
            "<dc:title>EPUB2 Roles</dc:title>"
            "<dc:creator opf:role=\"trl\">Dana Translator</dc:creator>"
            "<dc:creator opf:role=\"aut\">Ari Writer</dc:creator>"));
        {
            holos::OpdsCatalog cat(s179_dir / "epub2");
            const std::string feed = cat.render_feed(1, 10);
            require(feed.find("<name>Ari Writer</name>") != std::string::npos, "#179 EPUB 2 aut included");
            require(feed.find("Dana Translator") == std::string::npos, "#179 EPUB 2 trl excluded");
        }

        // 3. 16 illustrators before explicit author -> Ari Writer still selected, illustrators excluded
        std::string many_ill = "<dc:title>Many Illustrators</dc:title>";
        for (int i = 1; i <= 16; ++i) {
            const std::string cid = "ill" + std::to_string(i);
            many_ill += "<dc:creator id=\"" + cid + "\">Contributor " + std::to_string(i) + "</dc:creator>";
            many_ill += "<meta refines=\"#" + cid + "\" property=\"role\">ill</meta>";
        }
        many_ill += "<dc:creator id=\"writer\">Ari Writer</dc:creator>"
                    "<meta refines=\"#writer\" property=\"role\">aut</meta>";
        write_bytes(s179_dir / "many" / "b.epub", make_role_epub(many_ill));
        {
            holos::OpdsCatalog cat(s179_dir / "many");
            const std::string feed = cat.render_feed(1, 10);
            require(feed.find("<name>Ari Writer</name>") != std::string::npos, "#179 author after 16 ill included");
            require(feed.find("Contributor 1") == std::string::npos, "#179 illustrators excluded");
        }

        // 4. Control: unqualified creator preserved
        write_bytes(s179_dir / "unqual" / "b.epub", make_role_epub(
            "<dc:title>Plain Creator</dc:title><dc:creator>Sam Creator</dc:creator>"));
        {
            holos::OpdsCatalog cat(s179_dir / "unqual");
            const std::string feed = cat.render_feed(1, 10);
            require(feed.find("<name>Sam Creator</name>") != std::string::npos, "#179 unqualified creator preserved");
        }
    }

    // S195: Match Reader's first existing eligible OPF rootfile (omitted or application/oebps-package+xml)
    {
        const auto s195_dir = temp_root / "s195_rootfiles";
        const std::string blue_cover = std::string(png_bytes) + "BLUE";
        const std::string first_cover = std::string(png_bytes) + "FIRST";
        const std::string book_opf =
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?><package version=\"3.0\" xmlns=\"http://www.idpf.org/2007/opf\">"
            "<metadata xmlns:dc=\"http://purl.org/dc/elements/1.1/\">"
            "<dc:title>Blue River</dc:title><dc:creator>Lee</dc:creator>"
            "<dc:identifier>urn:s195:blue</dc:identifier></metadata>"
            "<manifest><item id=\"cov\" href=\"covers/blue.png\" media-type=\"image/png\" properties=\"cover-image\"/></manifest>"
            "<spine/></package>";
        const std::string earlier_opf =
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?><package version=\"3.0\" xmlns=\"http://www.idpf.org/2007/opf\">"
            "<metadata xmlns:dc=\"http://purl.org/dc/elements/1.1/\">"
            "<dc:title>First Title</dc:title><dc:creator>Kim</dc:creator>"
            "<dc:identifier>urn:s195:first</dc:identifier></metadata>"
            "<manifest><item id=\"cov\" href=\"first.png\" media-type=\"image/png\" properties=\"cover-image\"/></manifest>"
            "<spine/></package>";
        const std::string docbook_xml =
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?><book><title>Other Title</title></book>";

        auto build_s195_epub = [&](const std::string& rootfiles_xml, bool include_earlier, bool include_book) {
            std::vector<ZipInput> files;
            files.push_back({"mimetype", "application/epub+zip", false});
            files.push_back({"META-INF/container.xml",
                "<?xml version=\"1.0\"?><container version=\"1.0\" xmlns=\"urn:oasis:names:tc:opendocument:xmlns:container\">"
                "<rootfiles>" + rootfiles_xml + "</rootfiles></container>", true});
            files.push_back({"other.xml", docbook_xml, true});
            if (include_earlier) {
                files.push_back({"alt/earlier.opf", earlier_opf, true});
                files.push_back({"alt/first.png", first_cover, true});
            }
            if (include_book) {
                files.push_back({"pkg/book.opf", book_opf, true});
                files.push_back({"pkg/covers/blue.png", blue_cover, true});
            }
            return make_zip(files);
        };

        auto check_s195 = [&](const std::string& name, const std::string& epub,
                              const std::string& expected_title,
                              const std::string& expected_author,
                              const std::string& expected_cover) {
            const auto d = s195_dir / name;
            write_bytes(d / "scan-42.epub", epub);
            holos::OpdsCatalog cat(d);
            const std::string feed = cat.render_feed(1, 10);
            require(feed.find("<title>" + expected_title + "</title>") != std::string::npos,
                    "#195 " + name + " expected title " + expected_title);
            if (!expected_author.empty()) {
                require(feed.find("<name>" + expected_author + "</name>") != std::string::npos,
                        "#195 " + name + " expected author " + expected_author);
            } else {
                require(feed.find("<author>") == std::string::npos,
                        "#195 " + name + " expected no author");
            }
            const auto cov_pos = feed.find("/books/");
            if (!expected_cover.empty()) {
                require(cov_pos != std::string::npos, "#195 " + name + " has /books/ link");
                const auto id_end = feed.find('/', cov_pos + 7);
                const auto book_id = feed.substr(cov_pos + 7, id_end - (cov_pos + 7));
                const auto ed_str = extract_between(feed, "/cover?edition=", "\"");
                const auto cov = cat.read_cover(book_id, ed_str);
                require(cov.has_value() && cov->bytes == expected_cover,
                        "#195 " + name + " cover resolved relative to selected OPF");
            } else {
                require(feed.find("/cover?edition=") == std::string::npos,
                        "#195 " + name + " expected no cover link");
            }
        };

        // 1. book.opf alone
        check_s195("single",
            build_s195_epub("<rootfile full-path=\"pkg/book.opf\" media-type=\"application/oebps-package+xml\"/>", false, true),
            "Blue River", "Lee", blue_cover);
        // 2. Non-OPF DocBook rootfile before book.opf -> Blue River / Lee wins
        check_s195("docbook_first",
            build_s195_epub(
                "<rootfile full-path=\"other.xml\" media-type=\"application/docbook+xml\"/>"
                "<rootfile full-path=\"pkg/book.opf\" media-type=\"application/oebps-package+xml\"/>", false, true),
            "Blue River", "Lee", blue_cover);
        // 3. Missing OPF rootfile before book.opf -> Blue River / Lee wins
        check_s195("missing_first",
            build_s195_epub(
                "<rootfile full-path=\"absent.opf\" media-type=\"application/oebps-package+xml\"/>"
                "<rootfile full-path=\"pkg/book.opf\" media-type=\"application/oebps-package+xml\"/>", false, true),
            "Blue River", "Lee", blue_cover);
        // 4. Real earlier OPF before book.opf -> First Title / Kim wins
        check_s195("earlier_opf",
            build_s195_epub(
                "<rootfile full-path=\"alt/earlier.opf\" media-type=\"application/oebps-package+xml\"/>"
                "<rootfile full-path=\"pkg/book.opf\" media-type=\"application/oebps-package+xml\"/>", true, true),
            "First Title", "Kim", first_cover);
        // 5. Single OPF with omitted media-type -> Blue River / Lee
        check_s195("omitted_type",
            build_s195_epub("<rootfile full-path=\"pkg/book.opf\"/>", false, true),
            "Blue River", "Lee", blue_cover);
        // 6. All missing / non-OPF only -> safe filename-stem fallback
        check_s195("all_missing",
            build_s195_epub(
                "<rootfile full-path=\"other.xml\" media-type=\"application/docbook+xml\"/>"
                "<rootfile full-path=\"absent.opf\" media-type=\"application/oebps-package+xml\"/>", false, false),
            "scan-42", "", "");
    }

    // S183: Preserve EPUB 3 title, series, and author refinements with long (non-SSO) IDs.
    {
        const auto s183_dir = temp_root / "s183_long_refines";
        auto make_s183_epub = [&](const std::string& suffix, bool refines_before, bool with_missing) {
            const std::string t_sub = "alt" + suffix;
            const std::string t_main = "t" + suffix;
            const std::string c_trl = "x" + suffix;
            const std::string c_aut = "a" + suffix;
            const std::string col_set = "c" + suffix;
            const std::string col_ser = "d" + suffix;
            const std::string decls =
                "<dc:title id=\"" + t_sub + "\">Subtitle long</dc:title>"
                "<dc:title id=\"" + t_main + "\">Main long</dc:title>"
                "<dc:creator id=\"" + c_trl + "\">Translator</dc:creator>"
                "<dc:creator id=\"" + c_aut + "\">Writer</dc:creator>"
                "<meta id=\"" + col_set + "\" property=\"belongs-to-collection\">Set</meta>"
                "<meta id=\"" + col_ser + "\" property=\"belongs-to-collection\">Series</meta>";
            std::string refs =
                "<meta refines=\"#" + t_sub + "\" property=\"title-type\">subtitle</meta>"
                "<meta refines=\"  # " + t_main + "  \" property=\"title-type\">main</meta>"
                "<meta refines=\"#" + c_trl + "\" property=\"role\">trl</meta>"
                "<meta refines=\"#" + c_aut + "\" property=\"role\">aut</meta>"
                "<meta refines=\"#" + col_set + "\" property=\"collection-type\">set</meta>"
                "<meta refines=\"#" + col_ser + "\" property=\"collection-type\">series</meta>";
            if (with_missing) {
                refs += "<meta refines=\"#missing-long-target-identifier-9999\" property=\"title-type\">main</meta>"
                        "<meta refines=\"#missing-long-target-creator-9999\" property=\"role\">aut</meta>"
                        "<meta refines=\"#missing-long-target-collection-9999\" property=\"collection-type\">series</meta>";
            }
            const std::string meta_body =
                "<dc:identifier id=\"uid\">urn:s183:" + suffix + "</dc:identifier>" +
                (refines_before ? (refs + decls) : (decls + refs));
            const std::string container =
                "<?xml version=\"1.0\"?><container version=\"1.0\" xmlns=\"urn:oasis:names:tc:opendocument:xmlns:container\">"
                "<rootfiles><rootfile full-path=\"OEBPS/content.opf\" media-type=\"application/oebps-package+xml\"/></rootfiles></container>";
            const std::string opf =
                "<?xml version=\"1.0\" encoding=\"UTF-8\"?><package version=\"3.0\" xmlns=\"http://www.idpf.org/2007/opf\">"
                "<metadata xmlns:dc=\"http://purl.org/dc/elements/1.1/\">" + meta_body + "</metadata>"
                "<manifest/><spine/></package>";
            return make_zip({
                {"mimetype", "application/epub+zip", false},
                {"META-INF/container.xml", container, true},
                {"OEBPS/content.opf", opf, true},
            });
        };

        const struct Case {
            const char* name;
            const char* suffix;
            bool refines_before;
            bool with_missing;
        } cases[] = {
            {"short_after", "2", false, false},
            {"long_after", "-publication-credit-3919", false, false},
            {"short_before", "2", true, false},
            {"long_before", "-publication-credit-3919", true, false},
            {"long_after_missing", "-publication-credit-3919", false, true},
            {"long_before_missing", "-publication-credit-3919", true, true},
        };
        for (const auto& c : cases) {
            const auto d = s183_dir / c.name;
            write_bytes(d / "book.epub", make_s183_epub(c.suffix, c.refines_before, c.with_missing));
            holos::OpdsCatalog cat(d);
            const std::string feed = cat.render_feed(1, 10);
            const std::string entry = extract_between(feed, "<entry>", "</entry>");
            require(entry.find("<title>Main long</title>") != std::string::npos,
                    std::string("#183 ") + c.name + " selects Main long");
            require(entry.find("Subtitle long") == std::string::npos,
                    std::string("#183 ") + c.name + " excludes Subtitle long");
            require(entry.find("<name>Writer</name>") != std::string::npos,
                    std::string("#183 ") + c.name + " selects Writer");
            require(entry.find("Translator") == std::string::npos,
                    std::string("#183 ") + c.name + " excludes Translator");
            require(entry.find("Series") != std::string::npos,
                    std::string("#183 ") + c.name + " selects Series");
            require(entry.find("label=\"Set\"") == std::string::npos &&
                    entry.find(">Set<") == std::string::npos &&
                    entry.find("term=\"Set\"") == std::string::npos,
                    std::string("#183 ") + c.name + " excludes Set");
        }
    }

    // S180: Multiple role refinements per creator (ill+aut, aut+ill, trl+aut, duplicate aut, forward ref).
    {
        const auto s180_dir = std::filesystem::temp_directory_path() / "s180_multi_role";
        auto make_s180_epub = [](const std::string& extra_roles_before, const std::string& extra_roles_after, bool with_sam, bool sole_ill) {
            const std::string container =
                "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
                "<container version=\"1.0\" xmlns=\"urn:oasis:names:tc:opendocument:xmlns:container\">"
                "<rootfiles><rootfile full-path=\"OEBPS/content.opf\" media-type=\"application/oebps-package+xml\"/></rootfiles>"
                "</container>";
            std::string creators = "<dc:creator id=\"c1\">Ari</dc:creator>";
            if (with_sam) creators += "<dc:creator id=\"c2\">Sam</dc:creator>";
            if (sole_ill) creators = "<dc:creator id=\"c1\">Ari</dc:creator>";
            const std::string opf =
                "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
                "<package xmlns=\"http://www.idpf.org/2007/opf\" version=\"3.0\" unique-identifier=\"id1\">"
                "<metadata xmlns:dc=\"http://purl.org/dc/elements/1.1/\">"
                "<dc:identifier id=\"id1\">urn:uuid:s180</dc:identifier>"
                "<dc:title>Tale</dc:title>"
                "<dc:language>uk</dc:language>"
                + extra_roles_before + creators + extra_roles_after +
                "</metadata>"
                "<manifest><item id=\"n\" href=\"nav.xhtml\" media-type=\"application/xhtml+xml\" properties=\"nav\"/></manifest>"
                "<spine><itemref idref=\"n\"/></spine>"
                "</package>";
            return make_zip({
                {"mimetype", "application/epub+zip", false},
                {"META-INF/container.xml", container, true},
                {"OEBPS/content.opf", opf, true},
            });
        };
        auto count_occ = [](const std::string& hay, const std::string& needle) {
            std::size_t n = 0, pos = 0;
            while ((pos = hay.find(needle, pos)) != std::string::npos) { ++n; pos += needle.size(); }
            return n;
        };
        const struct Case { const char* name; const char* before; const char* after; bool sam; bool sole_ill; bool expect_ari; bool expect_sam; } cases[] = {
            {"ill_aut_after", "", "<meta refines=\"#c1\" property=\"role\">ill</meta><meta refines=\"#c1\" property=\"role\">aut</meta>", true, false, true, false},
            {"aut_ill_after", "", "<meta refines=\"#c1\" property=\"role\">aut</meta><meta refines=\"#c1\" property=\"role\">ill</meta>", true, false, true, false},
            {"trl_aut_before", "<meta refines=\"#c1\" property=\"role\">trl</meta><meta refines=\"#c1\" property=\"role\">aut</meta>", "", true, false, true, false},
            {"dup_aut", "", "<meta refines=\"#c1\" property=\"role\">aut</meta><meta refines=\"#c1\" property=\"role\">aut</meta>", false, false, true, false},
            {"sole_ill_with_sam", "", "<meta refines=\"#c1\" property=\"role\">ill</meta>", true, false, false, true},
            {"sole_ill_only", "", "<meta refines=\"#c1\" property=\"role\">ill</meta>", false, true, false, false},
        };
        for (const auto& c : cases) {
            const auto d = s180_dir / c.name;
            write_bytes(d / "book.epub", make_s180_epub(c.before, c.after, c.sam, c.sole_ill));
            holos::OpdsCatalog cat(d);
            const std::string entry = extract_between(cat.render_feed(1, 10), "<entry>", "</entry>");
            require(count_occ(entry, "<name>Ari</name>") == (c.expect_ari ? 1u : 0u),
                    std::string("#180 ") + c.name + " Ari author count");
            require(count_occ(entry, "<name>Sam</name>") == (c.expect_sam ? 1u : 0u),
                    std::string("#180 ") + c.name + " Sam fallback count");
        }
    }

    // S185: Publish EPUB 3 group-position / matching calibre:series_index without borrowing from boxed sets.
    {
        const auto s185_dir = std::filesystem::temp_directory_path() / "s185_series_index";
        auto make_s185_epub = [](const std::string& meta_inner) {
            const std::string container =
                "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
                "<container version=\"1.0\" xmlns=\"urn:oasis:names:tc:opendocument:xmlns:container\">"
                "<rootfiles><rootfile full-path=\"OEBPS/content.opf\" media-type=\"application/oebps-package+xml\"/></rootfiles>"
                "</container>";
            const std::string opf =
                "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
                "<package xmlns=\"http://www.idpf.org/2007/opf\" version=\"3.0\" unique-identifier=\"id1\">"
                "<metadata xmlns:dc=\"http://purl.org/dc/elements/1.1/\">"
                "<dc:identifier id=\"id1\">urn:uuid:s185</dc:identifier>"
                "<dc:language>uk</dc:language>"
                + meta_inner +
                "</metadata>"
                "<manifest><item id=\"n\" href=\"nav.xhtml\" media-type=\"application/xhtml+xml\" properties=\"nav\"/></manifest>"
                "<spine><itemref idref=\"n\"/></spine>"
                "</package>";
            return make_zip({
                {"mimetype", "application/epub+zip", false},
                {"META-INF/container.xml", container, true},
                {"OEBPS/content.opf", opf, true},
            });
        };
        // EPUB 3 series with fractional position 1.5, plus a boxed set with position 9 and unrelated calibre:series_index 99.
        write_bytes(s185_dir / "mirror.epub", make_s185_epub(
            "<dc:title>Mirror</dc:title>"
            "<meta property=\"belongs-to-collection\" id=\"s_set\">Boxed Set</meta>"
            "<meta refines=\"#s_set\" property=\"collection-type\">set</meta>"
            "<meta refines=\"#s_set\" property=\"group-position\">9</meta>"
            "<meta property=\"belongs-to-collection\" id=\"s_main\">Tide Cycle</meta>"
            "<meta refines=\"#s_main\" property=\"collection-type\">series</meta>"
            "<meta refines=\"#s_main\" property=\"group-position\">1.5</meta>"
            "<meta name=\"calibre:series\" content=\"Other\"/>"
            "<meta name=\"calibre:series_index\" content=\"99\"/>"
        ));
        // EPUB 3 series without position (must keep name visible and NOT borrow calibre:series_index or synthesize 0).
        write_bytes(s185_dir / "nopos.epub", make_s185_epub(
            "<dc:title>NoPos</dc:title>"
            "<meta property=\"belongs-to-collection\" id=\"s_main\">Tide Cycle</meta>"
            "<meta refines=\"#s_main\" property=\"collection-type\">series</meta>"
            "<meta name=\"calibre:series\" content=\"Other\"/>"
            "<meta name=\"calibre:series_index\" content=\"7\"/>"
        ));
        holos::OpdsCatalog cat(s185_dir);
        const std::string feed = cat.render_feed(1, 10);
        require(feed.find("xmlns:calibre=\"http://calibre.kovidgoyal.net/2009/metadata\"") != std::string::npos,
                "#185 feed declares calibre namespace");
        // Verify Mirror entry
        const auto mpos = feed.find("<title>Mirror</title>");
        require(mpos != std::string::npos, "#185 Mirror present");
        const auto mentry = feed.substr(mpos, feed.find("</entry>", mpos) - mpos);
        require(mentry.find("<dc:isPartOf>Tide Cycle</dc:isPartOf>") != std::string::npos, "#185 Mirror series");
        require(mentry.find("<calibre:series_index>1.5</calibre:series_index>") != std::string::npos, "#185 Mirror preserves 1.5");
        // Verify NoPos entry
        const auto npos = feed.find("<title>NoPos</title>");
        require(npos != std::string::npos, "#185 NoPos present");
        const auto nentry = feed.substr(npos, feed.find("</entry>", npos) - npos);
        require(nentry.find("<dc:isPartOf>Tide Cycle</dc:isPartOf>") != std::string::npos, "#185 NoPos series visible");
        require(nentry.find("<calibre:series_index>") == std::string::npos, "#185 NoPos does not borrow/synthesize index");
    }


    // S199: EPUB 3 <collection role="index"><metadata>...</metadata></collection> must NOT override book title/author.
    {
        const auto s199_dir = std::filesystem::temp_directory_path() / ("holos_opds_s199_" + std::to_string(getpid()));
        std::filesystem::remove_all(s199_dir);
        std::filesystem::create_directories(s199_dir);
        auto make_s199_epub = [](const std::string& collection_xml) {
            const std::string container =
                "<?xml version=\"1.0\"?><container version=\"1.0\" xmlns=\"urn:oasis:names:tc:opendocument:xmlns:container\">"
                "<rootfiles><rootfile full-path=\"OEBPS/content.opf\" media-type=\"application/oebps-package+xml\"/></rootfiles></container>";
            const std::string opf =
                "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
                "<package xmlns=\"http://www.idpf.org/2007/opf\" xmlns:dc=\"http://purl.org/dc/elements/1.1/\" version=\"3.0\" unique-identifier=\"uid\">"
                "<metadata><dc:identifier id=\"uid\">urn:uuid:s199-test</dc:identifier>"
                "<dc:title>Moonrise</dc:title><dc:creator>Taylor</dc:creator><dc:language>en</dc:language></metadata>"
                "<manifest><item id=\"c1\" href=\"ch1.xhtml\" media-type=\"application/xhtml+xml\"/>"
                "<item id=\"idx\" href=\"index.xhtml\" media-type=\"application/xhtml+xml\"/></manifest>"
                "<spine><itemref idref=\"c1\"/></spine>"
                + collection_xml +
                "</package>";
            return make_zip({
                {"META-INF/container.xml", container},
                {"OEBPS/content.opf", opf},
                {"OEBPS/ch1.xhtml", "<html xmlns=\"http://www.w3.org/1999/xhtml\"><body><p>Hello</p></body></html>"},
                {"OEBPS/index.xhtml", "<html xmlns=\"http://www.w3.org/1999/xhtml\"><body><p>Index</p></body></html>"},
            });
        };
        const std::string col_both =
            "<collection role=\"index\"><metadata>"
            "<dc:title id=\"t\">Glossary Index</dc:title><meta refines=\"#t\" property=\"title-type\">main</meta>"
            "<dc:creator id=\"c\">Blair</dc:creator><meta refines=\"#c\" property=\"role\" scheme=\"marc:relators\">aut</meta>"
            "</metadata><link href=\"index.xhtml\"/></collection>";
        write_bytes(s199_dir / "book.epub", make_s199_epub(col_both));
        holos::OpdsCatalog cat(s199_dir);
        const std::string feed = cat.render_feed(1, 10);
        require(feed.find("<title>Moonrise</title>") != std::string::npos, "#199 book title Moonrise preserved");
        require(feed.find("<name>Taylor</name>") != std::string::npos, "#199 book author Taylor preserved");
        require(feed.find("Glossary Index") == std::string::npos, "#199 index title excluded");
        require(feed.find("Blair") == std::string::npos, "#199 index creator excluded");
    }

    std::cout << "opds_catalog_contract: PASS\n";
    return 0;
}
