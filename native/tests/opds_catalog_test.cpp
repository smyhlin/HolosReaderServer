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
                      const std::string& cover_bytes, bool epub3_cover = true) {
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
    return make_zip(files);
}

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
    const auto fb_id = extract_between(p1, "href=\"/v1/opds/books/", "/download\"", fb_pos);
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

    std::cout << "opds_catalog_contract: PASS\n";
    return 0;
}
