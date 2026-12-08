#undef NDEBUG
#include "holos/dictionary_service.hpp"
#include "holos/gateway.hpp"
#include "holos/runtime.hpp"

#include "json.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cassert>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using Json = nlohmann::json;

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(std::string_view prefix) {
        const auto base = std::filesystem::temp_directory_path();
        const auto uniq = std::to_string(::getpid()) + "_" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        path = base / (std::string(prefix) + "_" + uniq);
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

class DummyEngine final : public holos::Engine {
public:
    std::string_view backend() const noexcept override { return "test-dummy"; }
    holos::EngineResult synthesize(std::string_view, float, holos::PcmSink& sink) override {
        const std::vector<std::int16_t> samples(240, 1000);
        return sink.send(samples) ? holos::EngineResult::completed : holos::EngineResult::cancelled;
    }
};

struct HttpResponse {
    int status = 0;
    std::string headers;
    std::string body;
};

HttpResponse http_request(
    std::uint16_t port,
    std::string_view method,
    std::string_view path,
    std::string_view token = {},
    std::string_view body = {},
    std::string_view content_type = "application/json") {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    assert(::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);
    assert(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);

    std::string req;
    req += std::string(method) + " " + std::string(path) + " HTTP/1.1\r\n";
    req += "Host: 127.0.0.1:" + std::to_string(port) + "\r\n";
    if (!token.empty()) {
        req += "Authorization: Bearer " + std::string(token) + "\r\n";
    }
    if (!body.empty()) {
        req += "Content-Type: " + std::string(content_type) + "\r\n";
        req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    }
    req += "Connection: close\r\n\r\n";
    req.append(body.data(), body.size());

    std::size_t sent = 0;
    while (sent < req.size()) {
        const ssize_t n = ::send(fd, req.data() + sent, req.size() - sent, 0);
        assert(n > 0);
        sent += static_cast<std::size_t>(n);
    }

    std::string raw;
    char buf[4096];
    for (;;) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        raw.append(buf, static_cast<std::size_t>(n));
    }
    ::close(fd);

    const auto sep = raw.find("\r\n\r\n");
    assert(sep != std::string::npos);
    HttpResponse resp;
    resp.headers = raw.substr(0, sep);
    resp.body = raw.substr(sep + 4);
    const auto sp1 = resp.headers.find(' ');
    assert(sp1 != std::string::npos);
    resp.status = std::stoi(resp.headers.substr(sp1 + 1, 3));
    return resp;
}

void test_disabled_by_default() {
    auto engine = std::make_shared<DummyEngine>();
    holos::Gateway gw("127.0.0.1", 0, "tok-default-0123456789abcdef01234567", engine);
    std::thread server([&] { gw.serve(); });

    const auto caps = http_request(gw.port(), "GET", "/v1/capabilities", "tok-default-0123456789abcdef01234567");
    assert(caps.status == 200);
    const auto caps_json = Json::parse(caps.body);
    assert(!caps_json.contains("dictionary"));

    const auto lookup = http_request(
        gw.port(), "POST", "/v1/dictionary/lookup", "tok-default-0123456789abcdef01234567",
        R"({"text":"книжка","source_lang":"uk","target_lang":"en"})");
    assert(lookup.status == 404);

    gw.stop();
    server.join();
}

void test_requires_auth(const std::filesystem::path& fixtures_dir) {
    auto engine = std::make_shared<DummyEngine>();
    holos::AudioAddonEngines addons;
    addons.dictionary_service = std::make_shared<holos::DictionaryService>(fixtures_dir);

    bool threw = false;
    try {
        holos::Gateway gw("127.0.0.1", 0, "", engine, {}, {}, addons);
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    assert(threw);
}

void test_dictionary_and_translation_contract(const std::filesystem::path& fixtures_dir) {
    auto engine = std::make_shared<DummyEngine>();
    holos::AudioAddonEngines addons;
    addons.dictionary_service = std::make_shared<holos::DictionaryService>(fixtures_dir);

    // Capture stderr during requests to verify zero private passage retention in logs.
    std::ostringstream captured_err;
    auto* old_cerr = std::cerr.rdbuf(captured_err.rdbuf());

    holos::Gateway gw("127.0.0.1", 0, "dict-secret-token-0123456789abcdef01", engine, {}, {}, addons);
    std::thread server([&] { gw.serve(); });

    // 1. Auth enforcement: missing & wrong token rejected with 401.
    const auto unauth = http_request(
        gw.port(), "POST", "/v1/dictionary/lookup", "",
        R"({"text":"книжка","source_lang":"uk","target_lang":"en"})");
    assert(unauth.status == 401);
    const auto bad_tok = http_request(
        gw.port(), "POST", "/v1/dictionary/lookup", "wrong-token",
        R"({"text":"книжка","source_lang":"uk","target_lang":"en"})");
    assert(bad_tok.status == 401);

    // 2. Capabilities advertisement.
    const auto caps = http_request(gw.port(), "GET", "/v1/capabilities", "dict-secret-token-0123456789abcdef01");
    assert(caps.status == 200);
    const auto caps_json = Json::parse(caps.body);
    assert(caps_json.contains("dictionary"));
    const auto& dict_cap = caps_json["dictionary"];
    assert(dict_cap["version"] == 1);
    assert(dict_cap["endpoint"] == "/v1/dictionary/lookup");
    assert(dict_cap["externalTransfer"] == false);
    assert(dict_cap["privacyPolicy"] == "no_retention_local_only");
    assert(!dict_cap["sourceId"].get<std::string>().empty());
    assert(dict_cap["sourceVersion"].get<std::string>().starts_with("sha256:"));
    assert(dict_cap["sources"].size() >= 2);
    assert(dict_cap["languagePairs"].size() >= 3);

    // 3. Inflected Ukrainian + curly apostrophe: м’ячем -> м'яч (lookup mode).
    const auto ball = http_request(
        gw.port(), "POST", "/v1/dictionary/lookup", "dict-secret-token-0123456789abcdef01",
        R"({"text":"м’ячем","source_lang":"uk","target_lang":"en","mode":"lookup","allow_external_transfer":false})");
    assert(ball.status == 200);
    const auto ball_json = Json::parse(ball.body);
    assert(ball_json["mode"] == "lookup");
    assert(ball_json["status"] == "found");
    assert(ball_json["external_transfer"] == false);
    assert(ball_json["entries"].size() == 1);
    assert(ball_json["entries"][0]["lemma"] == "м'яч");
    assert(ball_json["entries"][0]["translation"] == "ball");

    // 4. Modifier apostrophe + straight apostrophe + inflection: сімʼєю / сім'єю -> сім'я (translate mode).
    for (const char* form : {"сімʼєю", "сім'єю"}) {
        const Json req = {{"text", form}, {"source_lang", "uk"}, {"target_lang", "en"}, {"mode", "translate"}};
        const auto res = http_request(gw.port(), "POST", "/v1/dictionary/lookup", "dict-secret-token-0123456789abcdef01", req.dump());
        assert(res.status == 200);
        const auto j = Json::parse(res.body);
        assert(j["mode"] == "translate");
        assert(j["status"] == "found");
        assert(j["translation"] == "family");
        assert(j["entries"][0]["lemma"] == "сім'я");
    }

    // 5. Stressed vs unstressed homographs: замок (ambiguous) vs за́мок (castle) vs замо́к (lock).
    const auto zamok_un = http_request(
        gw.port(), "POST", "/v1/dictionary/lookup", "dict-secret-token-0123456789abcdef01",
        R"({"text":"замок","source_lang":"uk","target_lang":"en","mode":"lookup"})");
    assert(zamok_un.status == 200);
    const auto zamok_un_j = Json::parse(zamok_un.body);
    assert(zamok_un_j["status"] == "ambiguous");
    assert(zamok_un_j["entries"].size() == 2);

    const auto zamok_lock = http_request(
        gw.port(), "POST", "/v1/dictionary/lookup", "dict-secret-token-0123456789abcdef01",
        R"({"text":"замо́к","source_lang":"uk","target_lang":"en","mode":"lookup"})");
    assert(zamok_lock.status == 200);
    const auto zamok_lock_j = Json::parse(zamok_lock.body);
    assert(zamok_lock_j["status"] == "found");
    assert(zamok_lock_j["entries"][0]["stressed"] == "замо́к");
    assert(zamok_lock_j["entries"][0]["translation"].get<std::string>().find("lock") != std::string::npos);

    const auto zamok_castle = http_request(
        gw.port(), "POST", "/v1/dictionary/lookup", "dict-secret-token-0123456789abcdef01",
        R"({"text":"за́мок","source_lang":"uk","target_lang":"en","mode":"lookup"})");
    assert(zamok_castle.status == 200);
    const auto zamok_castle_j = Json::parse(zamok_castle.body);
    assert(zamok_castle_j["status"] == "found");
    assert(zamok_castle_j["entries"][0]["stressed"] == "за́мок");
    assert(zamok_castle_j["entries"][0]["translation"].get<std::string>().find("castle") != std::string::npos);

    // 6. Inflections: кни́жками -> книжка, чита́ла -> читати, столом -> стіл, коси -> ambiguous (коса + косити).
    const auto books = http_request(
        gw.port(), "POST", "/v1/dictionary/lookup", "dict-secret-token-0123456789abcdef01",
        R"({"text":"кни́жками","source_lang":"auto","target_lang":"en"})");
    assert(books.status == 200);
    assert(Json::parse(books.body)["entries"][0]["lemma"] == "книжка");

    const auto read_v = http_request(
        gw.port(), "POST", "/v1/dictionary/lookup", "dict-secret-token-0123456789abcdef01",
        R"({"text":"чита́ла","source_lang":"uk","target_lang":"en"})");
    assert(read_v.status == 200);
    assert(Json::parse(read_v.body)["entries"][0]["lemma"] == "читати");

    const auto table = http_request(
        gw.port(), "POST", "/v1/dictionary/lookup", "dict-secret-token-0123456789abcdef01",
        R"({"text":"столом","source_lang":"uk","target_lang":"en"})");
    assert(table.status == 200);
    assert(Json::parse(table.body)["entries"][0]["lemma"] == "стіл");

    const auto kosy = http_request(
        gw.port(), "POST", "/v1/dictionary/lookup", "dict-secret-token-0123456789abcdef01",
        R"({"text":"коси","source_lang":"uk","target_lang":"en"})");
    assert(kosy.status == 200);
    const auto kosy_j = Json::parse(kosy.body);
    assert(kosy_j["status"] == "ambiguous");
    assert(kosy_j["entries"].size() >= 2);

    // 7. Unsupported language pair (uk -> de) rejected with 422.
    const auto unsup = http_request(
        gw.port(), "POST", "/v1/dictionary/lookup", "dict-secret-token-0123456789abcdef01",
        R"({"text":"книжка","source_lang":"uk","target_lang":"de","mode":"translate"})");
    assert(unsup.status == 422);
    assert(Json::parse(unsup.body)["error"] == "unsupported_language_pair");

    // 8. Private context sent explicitly is accepted, context_used=true, NEVER logged.
    const std::string sentinel = "PRIVATE_CANARY_PASSAGE_98421";
    const Json ctx_req = {
        {"text", "світанок"},
        {"source_lang", "uk"},
        {"target_lang", "en"},
        {"mode", "lookup"},
        {"approved_context", sentinel}
    };
    const auto ctx_res = http_request(gw.port(), "POST", "/v1/dictionary/lookup", "dict-secret-token-0123456789abcdef01", ctx_req.dump());
    assert(ctx_res.status == 200);
    const auto ctx_j = Json::parse(ctx_res.body);
    // S78: Built-in pack lookup ignores approved_context and must truthfully report context_used=false.
    assert(ctx_j["context_used"] == false);
    assert(ctx_j["entries"][0]["translation"] == "dawn; daybreak");

    // 9. Bounds checks: overlong text -> 413, invalid mode -> 400, GET -> 405.
    const Json long_req = {{"text", std::string(200, 'a')}, {"source_lang", "en"}, {"target_lang", "uk"}};
    assert(http_request(gw.port(), "POST", "/v1/dictionary/lookup", "dict-secret-token-0123456789abcdef01", long_req.dump()).status == 413);
    assert(http_request(gw.port(), "POST", "/v1/dictionary/lookup", "dict-secret-token-0123456789abcdef01",
                        R"({"text":"book","mode":"invalid"})").status == 400);
    assert(http_request(gw.port(), "GET", "/v1/dictionary/lookup", "dict-secret-token-0123456789abcdef01").status == 405);

    gw.stop();
    server.join();
    std::cerr.rdbuf(old_cerr);

    const std::string logs = captured_err.str();
    assert(logs.find(sentinel) == std::string::npos);
    assert(logs.find("світанок") == std::string::npos);
    assert(logs.find("м’ячем") == std::string::npos);
}

void test_s77_s88_s96_s99_dictionary_regressions() {
    TempDir dir("holos_dict_reg");
    // Monolingual uk->uk pack (definition-only for замок)
    {
        std::ofstream out(dir.path / "uk_mono.hdict");
        out << "# id: uk-mono\n# name: UK Mono\n# source_lang: uk\n# target_lang: uk\n"
            << "замок\tза́мок\tіменник\tУкріплена споруда.\t\t\n"
            << "замок\tзамо́к\tіменник\tПристрій для замикання.\t\t\n";
    }
    // Bilingual uk->en pack (two distinct translations sharing a definition + definition-only row + word missing from mono)
    {
        std::ofstream out(dir.path / "uk_en.hdict");
        out << "# id: uk-en\n# name: UK-EN\n# source_lang: uk\n# target_lang: en\n"
            << "ліхтар\tліхта́р\tіменник\tОсвітлювальний прилад.\tlantern\t\n"
            << "ліхтар\tліхта́р\tіменник\tОсвітлювальний прилад.\tflashlight\t\n"
            << "ліхтар\tліхта́р\tіменник\tОсвітлювальний прилад.\tlantern\t\n"
            << "тінь\tтінь\tіменник\tТемний силует.\t\t\n"
            << "вежа\tве́жа\tіменник\tВисока споруда.\ttower\t\n";
    }
    holos::DictionaryService svc(dir.path);

    // S77: Distinct translations sharing the same definition survive deduplication (exact duplicate removed)
    {
        holos::DictionaryLookupRequest req;
        req.text = "ліхтар";
        req.source_lang = "uk";
        req.target_lang = "en";
        req.mode = "lookup";
        const auto res = svc.lookup(req);
        assert(res.entries.size() == 2);
        assert(res.entries[0].translation != res.entries[1].translation);
    }

    // S88: Monolingual miss ("вежа") falls back to bilingual pack in lookup mode
    {
        holos::DictionaryLookupRequest req;
        req.text = "вежа";
        req.source_lang = "uk";
        req.target_lang = "uk";
        req.mode = "lookup";
        const auto res = svc.lookup(req);
        assert(res.status == "found");
        assert(res.entries.size() == 1 && res.entries[0].translation == "tower");
    }

    // S96: Definition-only row ("тінь") returns not_found in translate mode, found in lookup mode
    {
        holos::DictionaryLookupRequest tr_req;
        tr_req.text = "тінь";
        tr_req.source_lang = "uk";
        tr_req.target_lang = "en";
        tr_req.mode = "translate";
        const auto tr_res = svc.lookup(tr_req);
        assert(tr_res.status == "not_found");

        tr_req.mode = "lookup";
        const auto lk_res = svc.lookup(tr_req);
        assert(lk_res.status == "found");
    }

    // S99: Quoted/punctuated stressed queries preserve stress ranking
    {
        holos::DictionaryLookupRequest q1;
        q1.text = "«за́мок»,";
        q1.source_lang = "uk";
        q1.target_lang = "uk";
        q1.mode = "lookup";
        const auto r1 = svc.lookup(q1);
        assert(r1.status == "found");
        assert(r1.entries.front().definition == "Укріплена споруда.");

        holos::DictionaryLookupRequest q2;
        q2.text = "\"замо́к\"!";
        q2.source_lang = "uk";
        q2.target_lang = "uk";
        q2.mode = "lookup";
        const auto r2 = svc.lookup(q2);
        assert(r2.status == "found");
        assert(r2.entries.front().definition == "Пристрій для замикання.");
    }
}

void test_s111_stressed_homograph_translation_over_http() {
    TempDir dir("holos_dict_s111");
    {
        std::ofstream out(dir.path / "uk_en_homographs.hdict");
        out << "# id: s111-uk-en\n# name: S111 UK-EN\n# source_lang: uk\n# target_lang: en\n"
            << "замок\tза́мок\tіменник\tУкріплена споруда.\t\t\n"
            << "замок\tзамо́к\tіменник\tПристрій для замикання.\tlock\t\n"
            << "мука\tму́ка\tіменник\tСильне страждання.\ttorment\t\n"
            << "мука\tмука́\tіменник\tПродукт помелу зерна.\tflour\t\n";
    }
    auto engine = std::make_shared<DummyEngine>();
    holos::AudioAddonEngines addons;
    addons.dictionary_service = std::make_shared<holos::DictionaryService>(dir.path);
    const std::string tok111 = "s111-dict-stress-token-0123456789abcdef";
    holos::Gateway gw("127.0.0.1", 0, tok111, engine, {}, {}, addons);
    std::thread server([&] { gw.serve(); });

    auto post_lookup = [&](const Json& payload) {
        const auto res = http_request(
            gw.port(), "POST", "/v1/dictionary/lookup", tok111, payload.dump());
        assert(res.status == 200);
        return Json::parse(res.body);
    };

    // 1. Explicitly stressed "за́мок" (castle, no translation) must NOT return "lock" in translate mode
    {
        const auto j = post_lookup({
            {"text", "за́мок"}, {"source_lang", "uk"}, {"target_lang", "en"},
            {"mode", "translate"}, {"allow_external_transfer", false}
        });
        assert(j["status"] == "not_found");
        assert(j["entries"].empty());
    }

    // 2. Explicitly stressed "за́мок" in lookup mode still ranks castle definition first
    {
        const auto j = post_lookup({
            {"text", "за́мок"}, {"source_lang", "uk"}, {"target_lang", "en"},
            {"mode", "lookup"}, {"allow_external_transfer", false}
        });
        assert(j["status"] == "found");
        assert(!j["entries"].empty());
        assert(j["entries"][0]["definition"] == "Укріплена споруда.");
    }

    // 3. Positive control: explicitly stressed "замо́к" returns "lock"
    {
        const auto j = post_lookup({
            {"text", "замо́к"}, {"source_lang", "uk"}, {"target_lang", "en"},
            {"mode", "translate"}, {"allow_external_transfer", false}
        });
        assert(j["status"] == "found");
        assert(j["translation"] == "lock");
        assert(j["entries"].size() == 1);
    }

    // 4. Unaccented "замок" in translate mode still surfaces the available translated sense
    {
        const auto j = post_lookup({
            {"text", "замок"}, {"source_lang", "uk"}, {"target_lang", "en"},
            {"mode", "translate"}, {"allow_external_transfer", false}
        });
        assert(j["status"] == "found");
        assert(j["translation"] == "lock");
    }

    // 5. Unaccented "мука" with multiple translated senses preserves ambiguity
    {
        const auto j = post_lookup({
            {"text", "мука"}, {"source_lang", "uk"}, {"target_lang", "en"},
            {"mode", "translate"}, {"allow_external_transfer", false}
        });
        assert(j["status"] == "ambiguous");
        assert(j["entries"].size() == 2);
    }

    gw.stop();
    server.join();
}

void test_changed_source_updates_version() {
    TempDir dir("holos_dict_ver");
    const auto pack_path = dir.path / "custom.hdict";
    {
        std::ofstream out(pack_path);
        out << "# id: custom-pack\n# name: Custom Pack\n# source_lang: uk\n# target_lang: en\n"
            << "книжка\tкни́жка\tіменник\tВидання v1.\tbook v1\tПриклад.\n";
    }
    holos::DictionaryService svc1(dir.path);
    const std::string v1 = svc1.source_version();

    {
        std::ofstream out(pack_path);
        out << "# id: custom-pack\n# name: Custom Pack\n# source_lang: uk\n# target_lang: en\n"
            << "книжка\tкни́жка\tіменник\tВидання v2.\tbook v2\tПриклад.\n";
    }
    holos::DictionaryService svc2(dir.path);
    const std::string v2 = svc2.source_version();
    assert(v1 != v2);
    const auto res = svc2.lookup({"книжка", "uk", "en", "translate", false, std::nullopt});
    assert(res.translation == "book v2");
    assert(res.source_version == v2);
}

} // namespace

int main(int argc, char** argv) {
    assert(argc >= 2);
    const std::filesystem::path fixtures_dir(argv[1]);
    test_disabled_by_default();
    test_requires_auth(fixtures_dir);
    test_dictionary_and_translation_contract(fixtures_dir);
    test_s77_s88_s96_s99_dictionary_regressions();
    test_s111_stressed_homograph_translation_over_http();
    test_changed_source_updates_version();
    std::cout << "dictionary_service_contract: PASS\n";
    return 0;
}
